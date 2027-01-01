/* acp.c - llmkit acp: the Agent Client Protocol server over stdio
   (docs/plan-acp.md, docs/acp.md).

   ndjson JSON-RPC 2.0 on stdin/stdout: one message per line, the reply
   flushed after every write. stdout carries protocol only - every log
   goes to stderr, the editor would choke on anything else.

   Sessions: session/new builds one engine the way repl_run_ex does
   (call_compile, then the options record, then the bundle extras), the
   conversation itself is a turn per session/prompt - tlist_ingest the
   user record, engine_start + engine_run, the sink translates every
   emitted record into a session/update notification. Cancel rides the
   process-global stop flag the engine already checks at its wire and
   tool boundaries (the repl SIGINT path); the reader thread holds the
   next request until the turn is done, then it resumes.

   Sessions: one process, many sessions. Each session/new carries its
   workspace on the session (cwd): the builtin child spawns with its
   own --cwd, the headstart listing and the AGENTS.md/USER.md reads
   take the explicit dir - no process chdir, so two live sessions
   rooted at different directories coexist. */
#include "llmkit.h"
#include "prompts.gen.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>  /* strncasecmp: POSIX strings.h, darwin libc does not leak it via string.h */
#include <unistd.h>

/* ================= parsed command line ================= */

/* which optional bundle rides along (plan: Flags) */
enum { ACP_BUNDLE_NONE = 0, ACP_BUNDLE_FULL, ACP_BUNDLE_READ_ONLY };

typedef struct acp_cfg {
    int protocol;                          /* PROTO_* */
    char *api_base;                        /* owned */
    char *key, *model, *system;            /* owned, NULL = absent */
    char *reasoning_effort;                /* owned, NULL = absent */
    long max_tokens;                       /* -1 absent, >0 sent */
    char **hdr_names, **hdr_values;        /* owned, parallel arrays */
    size_t nhdrs;
    char **proxies;                        /* owned config paths */
    size_t nproxies, capproxies;
    int bundle;                            /* ACP_BUNDLE_* */
    bool agents_md;                        /* inject <cwd>/AGENTS.md;
                                              --no-agents-md drops it */
    bool user_md;                          /* inject .agents/USER.md;
                                              --no-user-md drops it */
    char *brave_key;                       /* owned, NULL = duckduckgo */
    char *session_store;                   /* owned dir, NULL = no persistence */
    } acp_cfg_t;

    static void acp_cfg_free(acp_cfg_t *c) {
    free(c->api_base);
    free(c->key);
    free(c->model);
    free(c->reasoning_effort);
    free(c->system);
    free(c->brave_key);
    free(c->session_store);
    for (size_t i = 0; i < c->nhdrs; i++) {
        free(c->hdr_names[i]);
        free(c->hdr_values[i]);
    }
    free(c->hdr_names);
    free(c->hdr_values);
    for (size_t i = 0; i < c->nproxies; i++) free(c->proxies[i]);
    free(c->proxies);
    memset(c, 0, sizeof *c);
}

/* strdup-append one string to a growable string list */
static int cfg_str_add(char ***v, size_t *n, size_t *cap, const char *s) {
    char *d = strdup(s);
    if (!d) return -1;
    ptr_push((void ***)v, n, cap, d);
    return 0;
}

/* server name: basename minus last extension, any extension; NULL when
   the result would be empty (same rule call's --mcp-proxy applies) */
static char *proxy_name(const char *path) {
    const char *base = path_basename(path);
    size_t n = strlen(base);
    const char *dot = strrchr(base, '.');
    if (dot) n = (size_t)(dot - base);
    if (n == 0) return NULL;
    return strndup(base, n);
}

/* value flag: strdup once, "given twice" on repeat */
static int set_str_once(const char *flag, const char *v, char **dst,
                        bool *have, char *err, size_t errsz) {
    if (*have) return usage_err(err, errsz, "%s given twice", flag);
    *have = true;
    *dst = strdup(v);
    return 0;
}

static int cfg_hdr_add(acp_cfg_t *c, const char *name, const char *value) {
    for (size_t i = 0; i < c->nhdrs; i++) {
        if (!strcmp(c->hdr_names[i], name)) { /* later replaces earlier */
            char *nv = strdup(value);
            if (!nv) return -1;
            free(c->hdr_values[i]);
            c->hdr_values[i] = nv;
            return 0;
        }
    }
    char **n = realloc(c->hdr_names, (c->nhdrs + 1) * sizeof *n);
    char **v = realloc(c->hdr_values, (c->nhdrs + 1) * sizeof *v);
    /* a failed realloc leaves the old block valid: keep whichever grew,
       both arrays stay owned and consistent, the caller frees them */
    if (n) c->hdr_names = n;
    if (v) c->hdr_values = v;
    char *nn = !n ? NULL : strdup(name);
    char *nv = !v ? NULL : strdup(value);
    if (!nn || !nv) {
        free(nn);
        free(nv);
        return -1;
    }
    c->hdr_names[c->nhdrs] = nn;
    c->hdr_values[c->nhdrs] = nv;
    c->nhdrs++;
    return 0;
}

/* 0 ok, 1 usage error (err filled, cfg freed). The protocol flag takes
   no value here - the api_base is a positional argument, call-style */
static int acp_parse(int argc, char **argv, acp_cfg_t *c, char *err,
                     size_t errsz) {
    memset(c, 0, sizeof *c);
    c->protocol = -1;
    c->max_tokens = -1;
    c->bundle = ACP_BUNDLE_NONE;
    c->agents_md = true; /* on unless --no-agents-md */
    c->user_md = true;   /* on unless --no-user-md */
    bool have_base = false, have_key = false, have_model = false,
         have_system = false, have_effort = false, have_mt = false,
         have_bundle = false, have_brave = false, have_store = false;

    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--anthropic") || !strcmp(a, "--openai") ||
            !strcmp(a, "--openai-responses")) {
            if (c->protocol != -1) {
                usage_err(err, errsz, "protocol flag given twice");
                goto fail;
            }
            c->protocol = !strcmp(a, "--anthropic")     ? PROTO_ANTHROPIC
                          : !strcmp(a, "--openai")      ? PROTO_OPENAI
                                                         : PROTO_RESPONSES;
        } else if (!strcmp(a, "--key") || !strcmp(a, "--model") ||
                   !strcmp(a, "--reasoning-effort") ||
                   !strcmp(a, "--max-tokens") ||
                   !strcmp(a, "--system-prompt") || !strcmp(a, "--header") ||
                   !strcmp(a, "--mcp-proxy") || !strcmp(a, "--bundle") ||
                   !strcmp(a, "--brave-key") ||
                   !strcmp(a, "--session-store")) {
            if (i + 1 >= argc) {
                usage_err(err, errsz, "missing value for %s", a);
                goto fail;
            }
            const char *v = argv[++i];
            if (!strcmp(a, "--key")) {
                if (set_str_once(a, v, &c->key, &have_key, err, errsz))
                    goto fail;
            } else if (!strcmp(a, "--model")) {
                if (set_str_once(a, v, &c->model, &have_model, err, errsz))
                    goto fail;
            } else if (!strcmp(a, "--reasoning-effort")) {
                /* the value is not constrained: providers differ in what
                   they accept, violations surface as the endpoint's own
                   api_error (requirements sec.4) */
                if (set_str_once(a, v, &c->reasoning_effort, &have_effort,
                                 err, errsz))
                    goto fail;
            } else if (!strcmp(a, "--max-tokens")) {
                if (have_mt) {
                    usage_err(err, errsz, "--max-tokens given twice");
                    goto fail;
                }
                char *end = NULL;
                errno = 0;
                long n = strtol(v, &end, 10);
                if (errno || !v[0] || !end || *end || n <= 0) {
                    usage_err(err, errsz,
                              "--max-tokens wants a positive integer");
                    goto fail;
                }
                have_mt = true;
                c->max_tokens = n;
            } else if (!strcmp(a, "--system-prompt")) {
                if (set_str_once(a, v, &c->system, &have_system, err, errsz))
                    goto fail;
            } else if (!strcmp(a, "--brave-key")) {
                if (set_str_once(a, v, &c->brave_key, &have_brave, err,
                                 errsz))
                    goto fail;
            } else if (!strcmp(a, "--session-store")) {
                if (set_str_once(a, v, &c->session_store, &have_store, err,
                                 errsz))
                    goto fail;
            } else if (!strcmp(a, "--header")) {
                const char *eq = strchr(v, '=');
                if (!eq || eq == v || !eq[1]) {
                    usage_err(err, errsz, "--header wants <name>=<value>");
                    goto fail;
                }
                char *name = strndup(v, (size_t)(eq - v));
                if (!name) {
                    usage_err(err, errsz, "out of memory");
                    goto fail;
                }
                int rc = cfg_hdr_add(c, name, eq + 1);
                free(name);
                if (rc) {
                    usage_err(err, errsz, "out of memory");
                    goto fail;
                }
            } else if (!strcmp(a, "--bundle")) {
                if (have_bundle) {
                    usage_err(err, errsz, "--bundle given twice");
                    goto fail;
                }
                have_bundle = true;
                if (!strcmp(v, "full")) c->bundle = ACP_BUNDLE_FULL;
                else if (!strcmp(v, "read-only"))
                    c->bundle = ACP_BUNDLE_READ_ONLY;
                else {
                    usage_err(err, errsz,
                              "--bundle wants full or read-only");
                    goto fail;
                }
            } else if (!strcmp(a, "--mcp-proxy")) {
                char *nm = proxy_name(v);
                if (!nm) {
                    usage_err(err, errsz,
                              "--mcp-proxy config path '%s' yields an empty "
                              "server name", v);
                    goto fail;
                }
                for (size_t j = 0; j < c->nproxies; j++) {
                    char *other = proxy_name(c->proxies[j]);
                    bool dup = other && !strcmp(other, nm);
                    free(other);
                    if (dup) {
                        usage_err(err, errsz,
                                  "--mcp-proxy server name '%s' used twice",
                                  nm);
                        free(nm);
                        goto fail;
                    }
                }
                free(nm);
                if (cfg_str_add(&c->proxies, &c->nproxies, &c->capproxies,
                                v)) {
                    usage_err(err, errsz, "out of memory");
                    goto fail;
                }
            }
            /* every branch above has copied v out of argv: hide the
               secret ones from the process list (ps/htop). the brave
               key is a secret too: the generic masker only knows --key
               and --header, so it is asked by that name */
            argv_mask_secret(strcmp(a, "--brave-key") ? a : "--key",
                             argv[i]);
            } else if (!strcmp(a, "--no-agents-md")) {
            if (!c->agents_md) {
                usage_err(err, errsz, "--no-agents-md given twice");
                goto fail;
            }
            c->agents_md = false;
            } else if (!strcmp(a, "--no-user-md")) {
            if (!c->user_md) {
                usage_err(err, errsz, "--no-user-md given twice");
                goto fail;
            }
            c->user_md = false;
            } else if (a[0] == '-' && a[1] == '-') {
            usage_err(err, errsz, "unknown flag '%s'", a);
            goto fail;
        } else {
            if (have_base) {
                usage_err(err, errsz, "unexpected extra argument '%s'", a);
                goto fail;
            }
            have_base = true;
            c->api_base = strdup(a);
        }
    }
    if (c->protocol == -1) {
        usage_err(err, errsz, "missing protocol flag "
                              "(--anthropic, --openai or --openai-responses)");
        goto fail;
    }
    if (!have_base) {
        usage_err(err, errsz, "missing <api_base>");
        goto fail;
    }
    return 0;
fail:
    acp_cfg_free(c);
    return 1;
}

/* the cfg -> call_cfg_t bridge: the acp flags map 1:1 onto call's own
   (protocol, api_base, key, model, reasoning_effort, max_tokens,
   system, hdrs, proxies), so call_compile and call_build_agent_tools
   serve verbatim. the copy owns nothing: the acp cfg outlives every
   session, the call cfgs are read-only views */
static void acp_call_cfg(const acp_cfg_t *a, call_cfg_t *c) {
    memset(c, 0, sizeof *c);
    c->protocol = a->protocol;
    c->api_base = a->api_base;
    c->key = a->key;
    c->model = a->model;
    c->reasoning_effort = a->reasoning_effort;
    c->max_tokens = a->max_tokens;
    c->hdr_names = a->hdr_names;
    c->hdr_values = a->hdr_values;
    c->nhdrs = a->nhdrs;
    c->proxies = a->proxies;
    c->nproxies = a->nproxies;
}

/* ================= sessions ================= */

/* one acp session: the engine, its deepwiki temp config (one per
   session, the repl keeps one per process for the same reason) and the
   turn bookkeeping cancel reads */
typedef struct acp_session {
    char *id;        /* owned, opaque hex token */
    engine_t *e;     /* owned; NULL until session/new succeeded */
    char *cwd;       /* owned, the session's workspace; NULL = inherit */
    char deepwiki_cfg[512]; /* the deepwiki proxy's temp config path */
    bool running;    /* a session/prompt turn is executing */
    char store_path[4096]; /* <session_store>/<id>.jsonl, "" = none */
    FILE *store;     /* the store's append handle; NULL = none/failed */
    bool store_fail; /* a write failed: persistence stopped, the log said */
} acp_session_t;

typedef struct acp_state {
    acp_cfg_t cfg;
    char exe_path[4096]; /* self_exe: the builtin server's command line */
    acp_session_t *sessions;
    size_t nsessions, capsessions;
    unsigned long id_counter;
    queue_t *requests;  /* the reader thread's raw-line queue */
} acp_state_t;

/* an opaque session id: clock, pid and a process-local counter hashed
   into one hex word - unique across sessions of this process without
   pulling a random source in */
static char *acp_session_id(unsigned long n) {
    unsigned long long mix =
        (unsigned long long)n * 0x9e3779b97f4a7c15ULL +
        (unsigned long long)(mono_now() * 1e6) + (unsigned long)getpid();
    mix ^= mix >> 29;
    mix *= 0xbf58476d1ce4e5b9ULL;
    mix ^= mix >> 32;
    char buf[17];
    snprintf(buf, sizeof buf, "%016llx", (unsigned long long)mix);
    return strdup(buf);
}

static acp_session_t *acp_session_new(acp_state_t *st) {
    char *id = acp_session_id(++st->id_counter);
    if (!id) return NULL;
    if (st->nsessions == st->capsessions) {
        size_t cap = st->capsessions ? st->capsessions * 2 : 4;
        acp_session_t *v =
            realloc(st->sessions, cap * sizeof *st->sessions);
        if (!v) {
            free(id);
            return NULL;
        }
        st->sessions = v;
        st->capsessions = cap;
    }
    acp_session_t *s = &st->sessions[st->nsessions++];
    memset(s, 0, sizeof *s);
    s->id = id;
    return s;
}

static acp_session_t *acp_session_find(acp_state_t *st, const char *id) {
    if (!id) return NULL;
    for (size_t i = 0; i < st->nsessions; i++)
        if (!strcmp(st->sessions[i].id, id)) return &st->sessions[i];
    return NULL;
}

/* the engine's on_compacted callback: defined below the load handler,
   named here for acp_store_arm */
static void acp_store_compacted(void *ctx, engine_t *e);

static void acp_session_free(acp_session_t *s) {
    free(s->id);
    free(s->cwd);
    if (s->store) fclose(s->store);
    if (s->e) {
        /* no reader queue ever attached to the engine itself: the acp
           reader serves the protocol stream, not the engine's inq */
        engine_free(s->e);
    }
    repl_deepwiki_cleanup(s->deepwiki_cfg);
    memset(s, 0, sizeof *s);
}

/* drop one session from the table, keeping the others' order */
static void acp_session_remove(acp_state_t *st, acp_session_t *s) {
    acp_session_free(s);
    size_t i = (size_t)(s - st->sessions);
    memmove(st->sessions + i, st->sessions + i + 1,
            (st->nsessions - i - 1) * sizeof *st->sessions);
    st->nsessions--;
}

static void acp_state_free(acp_state_t *st) {
    acp_cfg_free(&st->cfg);
    for (size_t i = 0; i < st->nsessions; i++)
        acp_session_free(&st->sessions[i]);
    free(st->sessions);
    memset(st, 0, sizeof *st);
}

/* ================= framing ================= */

/* one protocol message out: unformatted json + '\n', flushed per line.
   stderr would be a caller bug - the editor reads exactly this stream.
   g_acp_out redirects the channel for the selfcheck only */
static void acp_send(cJSON *msg) {
    FILE *out = g_acp_out ? g_acp_out : stdout;
    char *s = cJSON_PrintUnformatted(msg);
    if (s) {
        fputs(s, out);
        fputc('\n', out);
        fflush(out);
        cJSON_free(s);
    }
    cJSON_Delete(msg);
}

/* a response envelope; owns id (may be NULL for notifications) */
static void acp_send_result(cJSON *id, cJSON *result) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "jsonrpc", "2.0");
    cJSON_AddItemToObject(r, "id", id ? id : cJSON_CreateNull());
    cJSON_AddItemToObject(r, "result", result);
    acp_send(r);
}

/* the JSON-RPC error envelope; id null when the request never parsed */
static void acp_send_error(cJSON *id, int code, const char *message) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "jsonrpc", "2.0");
    cJSON_AddItemToObject(r, "id", id ? id : cJSON_CreateNull());
    cJSON *e = cJSON_CreateObject();
    cJSON_AddNumberToObject(e, "code", (double)code);
    cJSON_AddStringToObject(e, "message", message);
    cJSON_AddItemToObject(r, "error", e);
    acp_send(r);
}

/* ================= record -> session/update translation ================= */

/* the acp kind of a tool: the builtin families and deepwiki map onto
   the protocol's read/edit/execute/fetch/think, everything else (a
   user's own mcp server, now, the helper subagent) is "other" */
static const char *acp_tool_kind(const char *tool) {
    if (!tool) return "other";
    /* the flattened bundled names first (the agent's own surface) */
    if (!strncmp(tool, "file_", 5)) {
        /* the write family: create, edit, copy, move, delete */
        if (!strcmp(tool + 5, "create") || !strcmp(tool + 5, "edit") ||
            !strcmp(tool + 5, "copy") || !strcmp(tool + 5, "move") ||
            !strcmp(tool + 5, "delete"))
            return "edit";
        return "read"; /* file_read, file_analyze */
    }
    if (!strcmp(tool, "files_list") || !strcmp(tool, "files_search"))
        return "read";
    if (!strcmp(tool, "process_exec")) return "execute";
    if (!strncmp(tool, "process_", 8)) return "execute";
    if (!strcmp(tool, "web_search") || !strcmp(tool, "web_fetch"))
        return "fetch";
    if (!strncmp(tool, "repo_", 5)) return "read"; /* deepwiki trio */
    if (!strcmp(tool, "helper")) return "think";
    if (!strcmp(tool, "skills_search") || !strcmp(tool, "skills_read"))
        return "read";
    return "other";
}

/* the tool_call title: the tool name, then the first string argument
   elided to ~60 chars - the editor's tooltip one-liner */
static void acp_tool_title(buf_t *b, const char *tool, const cJSON *args) {
    buf_append_str(b, tool ? tool : "");
    if (!cJSON_IsObject(args)) return;
    for (const cJSON *f = args->child; f; f = f->next) {
        if (!cJSON_IsString(f) || !f->valuestring || !*f->valuestring)
            continue;
        buf_append_str(b, " ");
        /* first 40 + last 15 of a long value, "..." between (the trim
           list's elision shape, tighter for a tooltip) */
        size_t n = strlen(f->valuestring);
        if (n <= 60) {
            buf_append(b, f->valuestring, n);
        } else {
            buf_append(b, f->valuestring, 40);
            buf_append_str(b, "...");
            buf_append(b, f->valuestring + n - 15, 15);
        }
        return; /* the first string argument only */
    }
}

/* {type:"text", text:...} content block */
static cJSON *acp_text_block(const char *text) {
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "type", "text");
    cJSON_AddStringToObject(c, "text", text ? text : "");
    return c;
}

/* the session store's write side: every kept record appends as one jsonl
   line (the repl's store_persist rule). a write failure stops the
   persistence for the rest of the session - the transcript is intact in
   memory, the conversation goes on, the log says it once */
static void acp_session_persist(acp_session_t *s, const cJSON *rec) {
    if (!s->store || s->store_fail || !store_keeps(rec)) return;
    if (!store_write(s->store, rec) || fflush(s->store) != 0) {
        s->store_fail = true;
        fprintf(stderr,
                "llmkit acp: session store '%s' write failed: persistence "
                "stopped for this session\n",
                s->store_path);
    }
}

/* open the session's store for append: <dir>/<id>.jsonl. a running
   session/store dir that cannot hold the file fails the session (the
   flag asked for persistence, a silent degraded mode would lose the
   conversation). returns 0, else the exit code */
static int acp_store_open(acp_state_t *st, acp_session_t *s) {
    if (!st->cfg.session_store || !*st->cfg.session_store) return 0;
    if (snprintf(s->store_path, sizeof s->store_path, "%s/%s.jsonl",
                 st->cfg.session_store, s->id) >= (int)sizeof s->store_path)
        return EXIT_OUT_OF_CHANNEL;
    s->store = fopen(s->store_path, "a");
    if (!s->store) {
        fprintf(stderr, "llmkit acp: cannot open the session store '%s': "
                        "%s\n",
                s->store_path, strerror(errno));
        return EXIT_IO_ERROR;
    }
    return 0;
}

cJSON *acp_record_to_update(const char *session_id, const cJSON *record) {
    if (!record) return NULL;
    int k = rec_classify(record);
    if (k != R_USER && k != R_RESPONSE && k != R_THINKING &&
        k != R_TOOL_REQUEST && k != R_TOOL_RESPONSE)
        return NULL; /* config, control, errors: not session updates */
    cJSON *u = cJSON_CreateObject();
    if (k == R_USER) {
        /* replay only (session/load): the history's user record as one
           message chunk. live prompts carry their own text already, the
           sink never sees the user record (tlist_ingest before the turn) */
        cJSON_AddStringToObject(u, "sessionUpdate", "user_message_chunk");
        buf_t text;
        buf_init(&text);
        const cJSON *content =
            cJSON_GetObjectItemCaseSensitive(record, "content");
        if (cJSON_IsArray(content))
            for (const cJSON *b = content->child; b; b = b->next)
                if (rec_str(b, "type") && !strcmp(rec_str(b, "type"), "text") &&
                    rec_str(b, "text")) {
                    if (text.len) buf_append_byte(&text, '\n');
                    buf_append_str(&text, rec_str(b, "text"));
                }
        cJSON_AddItemToObject(u, "content", acp_text_block(text.data));
        buf_free(&text);
    } else if (k == R_RESPONSE || k == R_THINKING) {
        /* partial and final alike: acp streams the chunks as they
           arrive, the client concatenates; the final record's empty
           remainder still goes out (the stream's own close) */
        cJSON_AddStringToObject(
            u, "sessionUpdate",
            k == R_RESPONSE ? "agent_message_chunk" : "agent_thought_chunk");
        cJSON_AddItemToObject(u, "content", acp_text_block(
                                              rec_str(record, "text")));
    } else if (k == R_TOOL_REQUEST) {
        buf_t title;
        buf_init(&title);
        acp_tool_title(&title, rec_str(record, "tool"),
                       cJSON_GetObjectItemCaseSensitive(record, "arguments"));
        cJSON_AddStringToObject(u, "sessionUpdate", "tool_call");
        cJSON_AddStringToObject(
            u, "toolCallId",
            rec_str(record, "id") ? rec_str(record, "id") : "");
        cJSON_AddStringToObject(u, "title", title.data ? title.data : "");
        cJSON_AddStringToObject(u, "kind",
                                acp_tool_kind(rec_str(record, "tool")));
        cJSON_AddStringToObject(u, "status", "pending");
        cJSON *loc = cJSON_CreateObject();
        cJSON_AddItemToObject(loc, "start", cJSON_CreateObject());
        cJSON_AddItemToObject(loc, "end", cJSON_CreateObject());
        cJSON_AddItemToObject(u, "locations", loc);
        buf_free(&title);
    } else { /* R_TOOL_RESPONSE */
        cJSON_AddStringToObject(u, "sessionUpdate", "tool_call_update");
        cJSON_AddStringToObject(
            u, "toolCallId",
            rec_str(record, "id") ? rec_str(record, "id") : "");
        /* acp renders a completed call's content; a failed one reports
           the message through the error field */
        if (rec_bool(record, "is_error", false)) {
            cJSON_AddStringToObject(u, "status", "failed");
            cJSON *er = cJSON_CreateObject();
            cJSON_AddStringToObject(er, "message",
                                    rec_str(record, "text")
                                        ? rec_str(record, "text")
                                        : "");
            cJSON_AddItemToObject(u, "error", er);
        } else {
            cJSON_AddStringToObject(u, "status", "completed");
            cJSON_AddItemToObject(u, "content",
                                  acp_text_block(rec_str(record, "text")));
        }
    }
    /* wrap: the notification envelope the sink sends as-is */
    cJSON *n = cJSON_CreateObject();
    cJSON_AddStringToObject(n, "jsonrpc", "2.0");
    cJSON_AddStringToObject(n, "method", "session/update");
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "sessionId", session_id ? session_id : "");
    cJSON_AddItemToObject(p, "update", u);
    cJSON_AddItemToObject(n, "params", p);
    return n;
}

/* the engine sink: translate one emitted record and ship it. the sink
   OWNS the record (every llmkit sink consumes it) */
   static void acp_sink_fn(void *ctx, cJSON *record) {
   acp_session_t *s = ctx;
   if (s) acp_session_persist(s, record);
   cJSON *n = acp_record_to_update(s ? s->id : NULL, record);
   if (n) acp_send(n);
   cJSON_Delete(record);
   }

/* ================= method handlers ================= */

/* {"protocolVersion":1, agentCapabilities:{loadSession, promptCapabilities:
    all false, sessionCapabilities:{resume,close}}, authMethods:[]} - the
    banner (plan: message loop). loadSession rides only with
    --session-store: without a store there is nothing to load */
static int acp_handle_initialize(acp_state_t *st, const cJSON *params,
                                 cJSON **result_out) {
    (void)params; /* the client's version is echoed below: only 1 exists */
    cJSON *res = cJSON_CreateObject();
    cJSON_AddNumberToObject(res, "protocolVersion", 1);
    cJSON *caps = cJSON_CreateObject();
    cJSON_AddBoolToObject(caps, "loadSession",
                          st->cfg.session_store && *st->cfg.session_store);
    cJSON *sc = cJSON_CreateObject();
    cJSON_AddItemToObject(sc, "resume", cJSON_CreateObject());
    cJSON_AddItemToObject(sc, "close", cJSON_CreateObject());
    cJSON_AddItemToObject(caps, "sessionCapabilities", sc);
    cJSON *pc = cJSON_CreateObject();
    cJSON_AddBoolToObject(pc, "image", false);
    cJSON_AddBoolToObject(pc, "audio", false);
    cJSON_AddBoolToObject(pc, "embeddedContext", false);
    cJSON_AddItemToObject(caps, "promptCapabilities", pc);
    /* the client's mcpServers[] ride the tools record: every transport
       the record knows (stdio, http, sse) is accepted */
    cJSON *mc = cJSON_CreateObject();
    cJSON_AddBoolToObject(mc, "http", true);
    cJSON_AddBoolToObject(mc, "sse", true);
    cJSON_AddItemToObject(caps, "mcpCapabilities", mc);
    cJSON_AddItemToObject(res, "agentCapabilities", caps);
    cJSON_AddItemToObject(res, "authMethods", cJSON_CreateArray());
    *result_out = res;
    return 0;
}

/* apply one tools record the repl way: validate first, then snapshot */
static int acp_apply_tools(engine_t *e, cJSON *tools) {
    char *m = validate_tools(tools);
    if (m) {
        engine_emit_record(e, rec_error(EC_INVALID_RECORD, m, true));
        free(m);
        return EXIT_INVALID_RECORD;
    }
    engine_apply_config_record(e, tools);
    return 0;
}

/* the bundle: the agent surface minus its interactive-only extras. full
    carries the builtin server, the deepwiki server and AGENTS.md;
    read-only the same with the builtin's file-writing tools hidden
    (deepwiki is read-only by nature, it stays); none attaches nothing.
    AGENTS.md and USER.md ride unless --no-agents-md / --no-user-md */
static int acp_session_bundle(acp_state_t *st, acp_session_t *s,
                              call_cfg_t *c) {
    engine_t *e = s->e;
    /* the bundled default prompt: an explicit --system-prompt replaces
        it (call_compile already applied the flag's own). the acp session
        never attaches the helper subagent: the no-helper variant of the
        agent prompt rides, its workflow names no tool to delegate to */
    if (!c->system) {
        c->system = (char *)prompt_system_prompts_agent_nohelper;
        int rc = call_compile(c, e, st->exe_path);
        c->system = NULL;
        if (rc) return rc;
    }
    cJSON *tools = call_build_agent_tools(
        c, st->exe_path, st->cfg.bundle == ACP_BUNDLE_READ_ONLY, s->cwd,
        st->cfg.brave_key);
    int rc = acp_apply_tools(e, tools);
    cJSON_Delete(tools);
    if (rc) return rc;
    /* deepwiki: skipped whole when a server of that name exists (a
       --mcp-proxy config may carry its own), built into the session's
       own temp config otherwise */
    const cJSON *cur =
        e->tools_cfg
            ? cJSON_GetObjectItemCaseSensitive(e->tools_cfg, "tools") : NULL;
    bool taken = false;
    if (cJSON_IsArray(cur))
        for (const cJSON *t = cur->child; t && !taken; t = t->next)
            if (!strcmp(rec_str(t, "name"), "deepwiki")) taken = true;
    if (taken) {
        engine_emit_record(
            e, rec_error(EC_INVALID_RECORD,
                         "a server named 'deepwiki' already exists: the "
                         "bundled deepwiki server is skipped",
                         false));
        return 0;
    }
    cJSON *dw = NULL;
    rc = repl_deepwiki_build(st->exe_path, e, s->deepwiki_cfg,
                             sizeof s->deepwiki_cfg, &dw);
    if (rc) return rc;
    if (!dw) return 0; /* degraded: no temp file, the session lives */
    cJSON *merged =
        e->tools_cfg ? cJSON_Duplicate(e->tools_cfg, 1)
                     : cJSON_Parse("{\"type\":\"tools\",\"tools\":[]}");
    cJSON_AddItemToArray(
        cJSON_GetObjectItemCaseSensitive(merged, "tools"), dw);
    rc = acp_apply_tools(e, merged);
    cJSON_Delete(merged);
    return rc;
}

/* the client's mcpServers[] (acp: {name, command, args[], env[]} or
 {type:http|sse, name, url, headers[]}) -> one tools-record server entry.
 the stdio entry rides the shell line llmkit already spawns (`sh -c`):
 command and args shell-quoted, the env list as a quoted `env K=V ...`
 prefix (cmd.exe has no env: windows rejects the entry). http/sse map
 their header list onto the record's headers object. NULL + err on a
 malformed entry (nothing is spawned: -32602 territory) */
static cJSON *acp_mcp_entry(const cJSON *srv, char *err, size_t errsz) {
    const char *name = rec_str(srv, "name");
    if (!name || !*name) {
        snprintf(err, errsz, "mcpServers entry missing name");
        return NULL;
    }
    const char *ty = rec_str(srv, "type");
    if (ty && strcmp(ty, "stdio") && strcmp(ty, "http") && strcmp(ty, "sse")) {
        snprintf(err, errsz, "mcp server '%s': unknown transport '%s'", name, ty);
        return NULL;
    }
    cJSON *e = cJSON_CreateObject();
    if (!e) {
        snprintf(err, errsz, "out of memory");
        return NULL;
    }
    if (!ty || !strcmp(ty, "stdio")) {
        const char *cmd = rec_str(srv, "command");
        const cJSON *env = cJSON_GetObjectItemCaseSensitive(srv, "env");
        if (!cmd || !*cmd) {
            snprintf(err, errsz, "mcp server '%s': missing command", name);
            cJSON_Delete(e);
            return NULL;
        }
#ifdef _WIN32
        if (cJSON_IsArray(env) && env->child) {
            snprintf(err, errsz, "mcp server '%s': env is not supported on windows",
                                                name);
            cJSON_Delete(e);
            return NULL;
        }
#endif
        buf_t cl;
        buf_init(&cl);
        if (cJSON_IsArray(env) && env->child) {
            buf_append_str(&cl, "env ");
            for (const cJSON *v = env->child; v; v = v->next) {
                const char *k = rec_str(v, "name"), *val = rec_str(v, "value");
                if (!k || !*k) {
                    snprintf(err, errsz, "mcp server '%s': an env entry missing name",
                                                        name);
                    buf_free(&cl);
                    cJSON_Delete(e);
                    return NULL;
                }
    /* an absent value is an empty one: `env K` alone would fail */
                buf_t kv;
                buf_init(&kv);
                buf_append_str(&kv, k);
                buf_append_byte(&kv, '=');
                buf_append_str(&kv, val ? val : "");
                call_shell_quote(&cl, kv.data);
                buf_append_byte(&cl, ' ');
                buf_free(&kv);
            }
        }
        call_shell_quote(&cl, cmd);
        const cJSON *args = cJSON_GetObjectItemCaseSensitive(srv, "args");
        for (const cJSON *a = cJSON_IsArray(args) ? args->child : NULL; a;
             a = a->next) {
            if (!cJSON_IsString(a)) {
                snprintf(err, errsz, "mcp server '%s': args must be strings", name);
                buf_free(&cl);
                cJSON_Delete(e);
                return NULL;
            }
            buf_append_byte(&cl, ' ');
            call_shell_quote(&cl, a->valuestring);
        }
        cJSON_AddStringToObject(e, "type", "stdio");
        cJSON_AddStringToObject(e, "name", name);
        cJSON_AddStringToObject(e, "command_line", cl.data ? cl.data : "");
        buf_free(&cl);
        return e;
    }
    const char *url = rec_str(srv, "url");
    if (!url || !*url) {
        snprintf(err, errsz, "mcp server '%s': missing url", name);
        cJSON_Delete(e);
        return NULL;
    }
    cJSON_AddStringToObject(e, "type", ty);
    cJSON_AddStringToObject(e, "name", name);
    cJSON_AddStringToObject(e, "url", url);
    const cJSON *hdrs = cJSON_GetObjectItemCaseSensitive(srv, "headers");
    if (cJSON_IsArray(hdrs) && hdrs->child) {
        cJSON *h = cJSON_AddObjectToObject(e, "headers");
        for (const cJSON *v = hdrs->child; v; v = v->next) {
            const char *k = rec_str(v, "name"), *val = rec_str(v, "value");
            if (!k || !*k) {
                snprintf(err, errsz, "mcp server '%s': a header entry missing name",
                                                    name);
                cJSON_Delete(e);
                return NULL;
            }
            cJSON_DeleteItemFromObjectCaseSensitive(h, k);
            cJSON_AddStringToObject(h, k, val ? val : "");
        }
    }
    return e;
}

/* merge the client's mcpServers[] into the session's tools record (the
 flags' --mcp-proxy servers and the bundle's builtin/deepwiki ride the
 same record). a name already taken - by the flags, the bundle or an
 earlier client entry - is a non-fatal error record, the entry is
 skipped (the deepwiki rule: an owned name never gets shadowed). a
 malformed entry answers -32602 with the reason in *why (nothing was
 spawned; the caller rolls the session slot back). no array or empty =
 nothing requested */
static int acp_session_mcp(engine_t *e, const cJSON *mcp, char *why,
                           size_t whysz) {
    if (!cJSON_IsArray(mcp) || !mcp->child) return 0;
    if (!e->tools_cfg) {
        e->tools_cfg = cJSON_Parse("{\"type\":\"tools\",\"tools\":[]}");
        if (!e->tools_cfg) return -1;
    }
    cJSON *list = cJSON_GetObjectItemCaseSensitive(e->tools_cfg, "tools");
    if (!cJSON_IsArray(list)) return -1;
    for (const cJSON *srv = mcp->child; srv; srv = srv->next) {
        char err[256] = "";
        if (!cJSON_IsObject(srv))
            snprintf(err, sizeof err, "mcpServers entries must be objects");
        cJSON *entry = cJSON_IsObject(srv) ? acp_mcp_entry(srv, err, sizeof err)
                                                : NULL;
        if (!entry) {
            snprintf(why, whysz, "%s", err);
            return -2;
        }
        const char *nm = rec_str(entry, "name");
        const cJSON *t;
        cJSON_ArrayForEach(t, list)
            if (!strcmp(rec_str(t, "name"), nm)) break;
        if (t) {
            char msg[256];
            snprintf(msg, sizeof msg,
            "mcp server '%s' already exists: the client's server is "
            "skipped",
            nm);
            engine_emit_record(e, rec_error(EC_INVALID_RECORD, msg, false));
            cJSON_Delete(entry);
            continue;
        }
        cJSON_AddItemToArray(list, entry);
    }
    char *m = validate_tools(e->tools_cfg);
    if (m) {
        engine_emit_record(e, rec_error(EC_INVALID_RECORD, m, true));
        free(m);
        return EXIT_INVALID_RECORD;
    }
    return 0;
}

/* build a session's engine from the flags, the bundle and the client's
    mcpServers[] (mcp, may be NULL): the llm and options records first, then
    the bundle's prompt and servers, then the client's servers, then the
 headstart listing, AGENTS.md and USER.md. s->id, s->cwd and s->e must
 stand. returns 0, else the exit code (-2: a malformed client server,
 the reason lands in why) */
static int acp_session_build(acp_state_t *st, acp_session_t *s,
                             const cJSON *mcp, char *why, size_t whysz) {
    s->e = engine_new(acp_sink_fn, s);
    if (!s->e) return -1;
    if (g_acp_wire_factory) /* the selfcheck's fake wire (seam) */
        s->e->wire_factory = g_acp_wire_factory;
    if (g_acp_tool_exec) /* the selfcheck's fake tool exec (seam) */
        s->e->tool_exec = g_acp_tool_exec;
    s->e->keep_mcp = true;  /* the session continues past turn endings */
    s->e->llm_retry = true; /* agent semantics: fibonacci llm retries */
    /* agent semantics: a skills_read success loads the skill body into
     * the system record as a <skill name> block, the model reads "skill
     * loaded" - the same mode the interactive agent runs in */
    s->e->skill_inject = true;
    call_cfg_t c;
    acp_call_cfg(&st->cfg, &c);
    int rc = call_compile(&c, s->e, st->exe_path);
    if (rc == 0 && st->cfg.bundle != ACP_BUNDLE_NONE)
        rc = acp_session_bundle(st, s, &c);
    if (rc == 0) /* the client's servers land after the bundle's: the
                    bundle's acp_apply_tools replaced the record whole */
        rc = acp_session_mcp(s->e, mcp, why, whysz);
    if (rc == 0) {
        /* NULL opts: the plain display interval, no --max-tool-rounds
           (acp has no such flag; the engine's default stands) */
        cJSON *opts = repl_build_options(NULL);
        engine_apply_config_record(s->e, opts);
        cJSON_Delete(opts);
    }
    if (rc == 0 && st->cfg.bundle != ACP_BUNDLE_NONE) {
        /* the agent's head start: the workspace listing as the first
           extra system block, ahead of AGENTS.md - the tool call the
           model would open with, answered before the first prompt. the
           entries print as ./name relative to the session's own cwd (the
           builtin child's --cwd); an unreadable directory leaves the
           prompt as is, the model lists on its own */
        char *ls = builtin_headstart_listing(s->cwd);
        if (ls) {
            rc = system_append_block(s->e, c.system, ls);
            free(ls);
            if (rc == 0) c.system = NULL; /* carried: AGENTS.md appends */
        }
        if (rc == 0 && st->cfg.agents_md) {
            /* AGENTS.md rides after the prompt - read from the session's
            own workspace dir, never a process-global cwd */
            rc = inject_agents_md(s->e, s->cwd, c.system);
        }
        if (rc == 0 && st->cfg.user_md) {
            /* USER.md rides after AGENTS.md - same workspace rule */
            rc = inject_user_md(s->e, s->cwd, NULL);
        }
    }
    return rc;
}

/* the store after a session/build or a load: the compaction callback
   (the transcript changed in place, the append-only file rewrites whole)
   and the boot's system record when the store carried none */
static void acp_store_arm(acp_session_t *s, bool system_seen) {
    if (!s->store) return;
    s->e->on_compacted_ctx = s;
    s->e->on_compacted = acp_store_compacted;
    if (!system_seen && s->e->system)
        acp_session_persist(s, s->e->system);
}

/* {cwd, mcpServers[]} -> {sessionId, modes:[]}: the engine bridge.
   everything a session needs is built here, once - the flags' llm and
   options first, then the bundle's prompt and servers, then the
    client's mcpServers (acp_session_mcp) */
static int acp_handle_session_new(acp_state_t *st, const cJSON *params,
                                  cJSON **result_out) {
    /* the workspace is carried on the session, never a parent chdir:
     * zed reuses this one process across conversations and their cwds
     * may differ, so the only process-global state left is none - the
     * builtin child spawns with its own --cwd (acp_session_bundle) and
     * the AGENTS.md read takes the explicit dir */
    const char *cwd = rec_str(params, "cwd");
    if (cwd && !*cwd) cwd = NULL; /* empty = inherit, same as absent */
    const cJSON *mcp = cJSON_GetObjectItemCaseSensitive(params, "mcpServers");
    acp_session_t *s = acp_session_new(st);
    if (!s) {
        *result_out = NULL;
        return -1;
    }
    if (cwd) {
        s->cwd = strdup(cwd);
        if (!s->cwd) goto fail;
    }
    /* the store opens before the build: the boot's system record lands
       in it through the sink (acp_session_persist) */
    char why[256] = "";
    int rc = acp_store_open(st, s);
    if (rc == 0) rc = acp_session_build(st, s, mcp, why, sizeof why);
    if (rc == -2) { /* a malformed client server: nothing was spawned,
                       the failed slot never existed */
        fprintf(stderr, "llmkit acp: session/new: %s\n", why);
        acp_session_remove(st, s);
        *result_out = NULL;
        return -7;
    }
    if (rc == 0) acp_store_arm(s, false);
    if (rc) {
    fail:
        acp_session_remove(st, s); /* the failed slot never existed */
        *result_out = NULL;
        return -1;
    }
    cJSON *res = cJSON_CreateObject();
    cJSON_AddStringToObject(res, "sessionId", s->id);
    cJSON_AddItemToObject(res, "modes", cJSON_CreateArray());
    *result_out = res;
    return 0;
}

/* the engine's on_compacted callback (ctx = the session): the automatic
   compaction changed the transcript in place, the append-only store
   rewrites whole or the next load resurrects the dropped records. a
   failed rewrite closes the handle and marks the store failed - the
   session continues on the in-memory transcript */
static void acp_store_compacted(void *ctx, engine_t *e) {
    acp_session_t *s = ctx;
    if (!s || e != s->e || !s->store) return;
    if (!store_rewrite_file(e, s->store_path, ".pre-auto-compaction",
                            &s->store)) {
        if (s->store) {
            fclose(s->store);
            s->store = NULL;
        }
        s->store_fail = true;
        fprintf(stderr,
                "llmkit acp: cannot rewrite the session store '%s' after "
                "the automatic compaction: persistence stopped for this "
                "session\n",
                s->store_path);
    }
}

/* a session slot with a caller-chosen id (the load path: the id names
   the store file). NULL on oom */
static acp_session_t *acp_session_new_id(acp_state_t *st, const char *id) {
    acp_session_t *s = acp_session_new(st); /* the id lands below */
    if (!s) return NULL;
    free(s->id);
    s->id = strdup(id);
    if (!s->id) {
        /* the half-built slot never existed: acp_session_new left it
           zeroed past the id, acp_session_free tolerates that */
        acp_session_remove(st, s);
        return NULL;
    }
    return s;
}

/* {sessionId, cwd?, mcpServers[]?} -> {}: load a stored session, replay
   the conversation as session/update notifications, answer {} once the
   last update went out. a session id already live in this process is
   replaced (freed, rebuilt from the file). the load's cwd drives the
   tools only: the stored system record wins byte for byte (the repl's
   resume rule), so the client's cwd change never rewrites the prompt */
static int acp_handle_session_load(acp_state_t *st, const cJSON *params,
                                   cJSON **result_out) {
    const char *id = rec_str(params, "sessionId");
    /* the id names the store file: hex only, no traversal through the
       store dir (a client-supplied id never walks the filesystem) */
    if (!id || !*id) {
        *result_out = NULL;
        return -2;
    }
    for (const char *p = id; *p; p++)
        if (!isxdigit((unsigned char)*p)) {
            *result_out = NULL;
            return -2;
        }
    /* the store file must exist: a load of an id the store never knew
       answers the protocol's unknown-session error, not a silent fresh
       session - the client would believe its history was replayed. the
       probe rides ahead of the replace: a failed load leaves a live
       session untouched */
    char spath[4096];
    if (!st->cfg.session_store || !*st->cfg.session_store ||
        snprintf(spath, sizeof spath, "%s/%s.jsonl",
                 st->cfg.session_store, id) >= (int)sizeof spath)
        return -6;
    FILE *probe = fopen(spath, "r");
    if (!probe) return -6;
    fclose(probe);
    acp_session_t *live = acp_session_find(st, id);
    if (live) { /* replace: the old engine and store handle go */
        acp_session_remove(st, live);
    }
    acp_session_t *s = acp_session_new_id(st, id);
    if (!s) {
        *result_out = NULL;
        return -1;
    }
    const char *cwd = rec_str(params, "cwd");
    if (cwd && !*cwd) cwd = NULL;
    if (cwd) {
        s->cwd = strdup(cwd);
        if (!s->cwd) goto fail;
    }
    const cJSON *mcp = cJSON_GetObjectItemCaseSensitive(params, "mcpServers");
    /* the store opens for append first: a load of a session the file
       never knew still gets a store, the conversation continues there */
    char why[256] = "";
    int rc = acp_store_open(st, s);
    if (rc == 0) rc = acp_session_build(st, s, mcp, why, sizeof why);
    if (rc == -2) { /* a malformed client server: nothing was spawned,
                       the live session was replaced above - the load
                       failed, the slot is gone */
        fprintf(stderr, "llmkit acp: session/load: %s\n", why);
        acp_session_remove(st, s);
        *result_out = NULL;
        return -7;
    }
    if (rc == 0) {
        bool system_seen = false;
        rc = store_load_quiet(s->e, s->store_path, &system_seen);
        if (rc == 0) acp_store_arm(s, system_seen);
    }
    if (rc) {
    fail:
        acp_session_remove(st, s);
        *result_out = NULL;
        return -1;
    }
    /* the replay: the whole transcript as session/update notifications,
       in order, before the {} answer */
    for (size_t i = 0; i < s->e->tr.n; i++) {
        cJSON *rec = trec_record(s->e->tr.v[i]);
        if (!rec) continue;
        cJSON *n = acp_record_to_update(s->id, rec);
        if (n) acp_send(n);
        cJSON_Delete(rec);
    }
    *result_out = cJSON_CreateObject();
    return 0;
}

/* session/resume {sessionId}: a live session answers {} at once, no
   replay (the client still holds the history). an id this process never
   saw is unknown - the protocol's -32002 */
static int acp_handle_session_resume(acp_state_t *st, const cJSON *params,
                                     cJSON **result_out) {
    acp_session_t *s = acp_session_find(st, rec_str(params, "sessionId"));
    if (!s) {
        *result_out = NULL;
        return -6;
    }
    *result_out = cJSON_CreateObject();
    return 0;
}

/* session/close {sessionId}: cancel a running turn (the stop flag, the
   cancel path's own), free the engine and drop the slot. idempotent: an
   unknown id answers {} too */
static int acp_handle_session_close(acp_state_t *st, const cJSON *params,
                                    cJSON **result_out) {
    acp_session_t *s = acp_session_find(st, rec_str(params, "sessionId"));
    if (s) {
        if (s->running) {
            fprintf(stderr,
                    "llmkit acp: session/close: stopping the turn\n");
            g_stop_flag = 1;
        }
        acp_session_remove(st, s);
    }
    *result_out = cJSON_CreateObject();
    return 0;
}

/* join the prompt's text blocks with \n; false when a block of another
   type appears (we advertised promptCapabilities all false) or no text
   arrived at all */
static bool acp_prompt_join(const cJSON *blocks, buf_t *out) {
    if (!cJSON_IsArray(blocks)) return false;
    bool any = false;
    for (const cJSON *b = blocks->child; b; b = b->next) {
        const char *ty = rec_str(b, "type");
        if (!ty || strcmp(ty, "text")) return false;
        const char *tx = rec_str(b, "text");
        if (!tx) return false;
        if (any) buf_append_byte(out, '\n');
        buf_append_str(out, tx);
        any = true;
    }
    return any;
}

/* the engine's ending -> the acp stop reason. the transcript's last
   finish_reason is the endpoint's own word for it (the wires normalize
   length and content_filter), the exit code carries the rest */
static const char *acp_stop_reason(int rc, const cJSON *last) {
    if (rc == EXIT_INTERRUPTED) return "cancelled";
    const char *fr = rec_str(last, "finish_reason");
    if (fr) {
        if (!strcmp(fr, "length")) return "max_tokens";
        if (!strcmp(fr, "content_filter")) return "refusal";
    }
    if (rc == EXIT_OK) return "end_turn";
    /* fatal endings have no acp stop reason of their own: the error
       records already reached the log, the client sees a plain turn
       end (the protocol has no channel for an agent-side failure) */
    fprintf(stderr, "llmkit acp: turn ended with exit code %d\n", rc);
    return "end_turn";
}

/* the transcript's last final response/tool_request record: the one
   whose finish_reason the stop reason reads */
static const cJSON *acp_last_finish(const engine_t *e) {
    for (size_t i = e->tr.n; i > 0; i--) {
        const trec_t *r = e->tr.v[i - 1];
        if (r->kind != T_TEXT && r->kind != T_TREQ) continue;
        if (r->tree) return r->tree;
    }
    return NULL;
}

/* {sessionId, prompt:[blocks]} -> the turn: the user record, one
   engine_run, the streamed updates went out through the sink already.
   returns 0 with *result_out set, or a negative error code */
static int acp_handle_session_prompt(acp_state_t *st, const cJSON *params,
                                     cJSON **result_out) {
    acp_session_t *s = acp_session_find(st, rec_str(params, "sessionId"));
    if (!s || !s->e) {
        *result_out = NULL;
        return -2;
    }
    if (s->running) { /* one turn at a time: the protocol is serial */
        *result_out = NULL;
        return -4;
    }
    buf_t text;
    buf_init(&text);
    bool ok = acp_prompt_join(
        cJSON_GetObjectItemCaseSensitive(params, "prompt"), &text);
    if (!ok) {
        buf_free(&text);
        *result_out = NULL;
        return -5; /* -32602: a block type we never advertised */
    }
    cJSON *user = call_build_user(text.data ? text.data : "");
    buf_free(&text);
    char *m = validate_content(
        cJSON_GetObjectItemCaseSensitive(user, "content"));
    if (m) {
        engine_emit_record(s->e, rec_error(EC_INVALID_RECORD, m, true));
        free(m);
        cJSON_Delete(user);
        *result_out = NULL;
        return -1;
    }
    tlist_ingest(&s->e->tr, user); /* the turn's user record, repl rule */
    /* the store: the user record rides it too (the sink never sees it -
       the repl's loop persists it the same way) */
    acp_session_persist(s, user);
    cJSON_Delete(user);
    s->running = true;
    int rc = engine_start(s->e);
    if (rc == 0) rc = engine_run(s->e);
    s->running = false;
    /* a session/cancel or SIGINT the turn consumed: the flag is not
       ours to keep (the repl clears it the same way) */
    if (g_stop_flag && rc == EXIT_INTERRUPTED) g_stop_flag = 0;
    cJSON *res = cJSON_CreateObject();
    cJSON_AddStringToObject(res, "stopReason",
                            acp_stop_reason(rc, acp_last_finish(s->e)));
    *result_out = res;
    return 0;
}

/* the engine-visible stop shared by the cancel paths. the flag the
   repl's SIGINT handler raises is the same one engine_run checks at
   every wire and tool boundary (and the wire's curl write callback
   aborts on), so setting it ends the in-flight turn at its next
   boundary; without a running turn it is a no-op */
static void acp_raise_stop(acp_state_t *st, const char *session_id) {
    acp_session_t *s = acp_session_find(st, session_id);
    if (!s || !s->running) return; /* nothing in flight: the no-op */
    fprintf(stderr, "llmkit acp: session/cancel: stopping the turn\n");
    g_stop_flag = 1; /* engine_run's own orderly-stop trigger */
}

/* session/cancel {sessionId} */
static void acp_handle_cancel(acp_state_t *st, const cJSON *params) {
    acp_raise_stop(st, rec_str(params, "sessionId"));
}

/* ================= dispatch ================= */

/* one parsed message: route by method, answer requests, log
   notifications */
static void acp_serve_message(acp_state_t *st, cJSON *msg) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(msg, "id");
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(msg, "method");
    cJSON *idc =
        (id && !cJSON_IsNull(id)) ? cJSON_Duplicate(id, true) : NULL;
    if (!cJSON_IsString(method) || !method->valuestring) {
        /* no method: only a stray response to a request we never made */
        if (idc) {
            acp_send_error(idc, -32600, "invalid request: no method");
        } else {
            fprintf(stderr, "llmkit acp: dropped a message with no method\n");
            cJSON_Delete(idc);
        }
        return;
    }
    const char *m = method->valuestring;
    cJSON *params = cJSON_GetObjectItemCaseSensitive(msg, "params");
    cJSON *params_own = params ? cJSON_Duplicate(params, true) : NULL;
    int rc = 0;
    cJSON *result = NULL;
    if (!strcmp(m, "initialize")) {
        rc = acp_handle_initialize(st, params_own, &result);
    } else if (!strcmp(m, "session/new")) {
        rc = acp_handle_session_new(st, params_own, &result);
    } else if (!strcmp(m, "session/load")) {
        rc = acp_handle_session_load(st, params_own, &result);
    } else if (!strcmp(m, "session/resume")) {
        rc = acp_handle_session_resume(st, params_own, &result);
    } else if (!strcmp(m, "session/close")) {
        rc = acp_handle_session_close(st, params_own, &result);
    } else if (!strcmp(m, "session/prompt")) {
        rc = acp_handle_session_prompt(st, params_own, &result);
    } else if (!strcmp(m, "session/cancel")) {
        acp_handle_cancel(st, params_own);
        rc = 2;
    } else {
        rc = -1;
    }
    cJSON_Delete(params_own);
    if (rc == 2) { /* handled; answered only when the client asked */
        if (idc) acp_send_result(idc, cJSON_CreateObject());
        else fprintf(stderr, "llmkit acp: %s handled without a reply\n", m);
        return;
    }
    if (!idc) { /* a notification: log, never answer */
        fprintf(stderr, "llmkit acp: notification '%s' ignored\n", m);
        return;
    }
    if (rc == -2) {
        acp_send_error(idc, -32602, "invalid params: unknown session id");
        return;
    }
    if (rc == -3) {
        acp_send_error(idc, -32602, "invalid params: cwd not accessible");
        return;
    }
    if (rc == -4) {
        acp_send_error(idc, -32602,
                       "invalid params: a turn is already running");
        return;
    }
    if (rc == -5) {
        acp_send_error(idc, -32602,
                       "invalid params: prompt blocks must be text");
        return;
    }
    if (rc == -6) { /* the protocol's unknown-session code */
        acp_send_error(idc, -32002, "session not found");
        return;
    }
    if (rc == -7) { /* a malformed mcpServers entry: the reason is on
                       stderr (env/headers never ride the protocol) */
        acp_send_error(idc, -32602, "invalid params: mcpServers");
        return;
    }
    if (rc == -1) { /* unknown method (JSON-RPC 2.0 sec.5.1) */
        acp_send_error(idc, -32601, "method not found");
        return;
    }
    if (rc != 0 || !result) {
        acp_send_error(idc, -32603, "internal error");
        return;
    }
    acp_send_result(idc, result);
}

/* one line in: parse, serve, answer a parse error with id null
   (JSON-RPC 2.0 sec.5.1); serving never stops the loop */
static void acp_serve_line(void *ctx, char *line) {
    acp_state_t *st = ctx;
    cJSON *msg = jsonl_parse_line(line);
    if (!msg) {
        /* jsonl.c keeps lines single-object; an array would be a
           JSON-RPC batch, and ACP never batches (plan: message loop) */
        cJSON *t = cJSON_Parse(line);
        if (t && cJSON_IsArray(t)) {
            cJSON_Delete(t);
            acp_send_error(NULL, -32600,
                           "invalid request: batches not supported");
            return;
        }
        cJSON_Delete(t);
        acp_send_error(NULL, -32700, "parse error");
        return;
    }
    acp_serve_message(st, msg);
    cJSON_Delete(msg);
}

/* ================= the reader thread ================= */

/* raw lines from stdin into the queue; the main thread owns parsing,
   the engine and every write (plan: threading contract). one exception
   rides inline: a session/cancel whose turn is running moves the stop
   flag right here, because the main thread sits inside engine_run
   until the next wire or tool boundary and only this thread is awake
   to answer. the request still queues: the main thread sends the {}
   reply once the turn answered */
static void acp_reader_on_line(void *ctx, char *line) {
    acp_state_t *st = ctx;
    cJSON *msg = jsonl_parse_line(line);
    if (msg) {
        const cJSON *m = cJSON_GetObjectItemCaseSensitive(msg, "method");
        if (cJSON_IsString(m) && m->valuestring &&
            !strcmp(m->valuestring, "session/cancel"))
            acp_raise_stop(
                st, rec_str(cJSON_GetObjectItemCaseSensitive(msg, "params"),
                            "sessionId"));
        cJSON_Delete(msg);
    }
    queue_push(st->requests, line);
}

static void *acp_reader_thread(void *arg) {
    acp_state_t *st = arg;
    jsonl_pusher_t p;
    jsonl_pusher_init(&p, acp_reader_on_line, st);
    char buf[8192];
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                if (g_stop_flag) break; /* nothing after the stop */
                continue;
            }
            break;
        }
        if (n == 0) break;
        if (jsonl_feed(&p, buf, (size_t)n) != 0) break; /* bad bytes */
    }
    jsonl_pusher_free(&p); /* drops a trailing fragment without \n */
    queue_close(st->requests);
    return NULL;
}

/* ================= framing loop ================= */

/* pop requests, serve them, stop at EOF. a turn blocks the loop by
   design: the protocol is one request at a time, and the reader thread
   holds whatever arrives mid-turn (a cancel included - it takes effect
   when the engine's next boundary check reads the flag) */
static int acp_framing_loop(acp_state_t *st) {
    for (;;) {
        char *line = queue_pop_timeout(st->requests, 0.2);
        if (line) {
            acp_serve_line(st, line);
            free(line);
            continue;
        }
        /* timeout: the stop flag (SIGINT) and EOF both end the loop */
        if (g_stop_flag && !queue_closed(st->requests)) continue;
        if (queue_closed(st->requests)) {
            /* the reader finished: drain what it queued, then stop */
            while ((line = queue_try_pop(st->requests))) {
                acp_serve_line(st, line);
                free(line);
            }
            return g_stop_flag ? EXIT_INTERRUPTED : EXIT_OK;
        }
    }
}

/* ================= test hooks (selfcheck) ================= */

/* the protocol output stream: stdout in production, a memstream under
   the selfcheck so the emitted ndjson is assertable. every write goes
   through it, the framing stays byte-identical */
FILE *g_acp_out = NULL;
/* the wire factory seam (selfcheck): every session engine picks it up,
   a fake wire turns a turn into a scripted response without network */
wire_t *(*g_acp_wire_factory)(struct engine *);
/* the tool exec seam (selfcheck): every session engine picks it up, a
   fake executor answers tool calls without a spawned mcp server */
tool_exec_fn g_acp_tool_exec;

void *acp_test_state_new(const char *flag_line) {
    acp_state_t *st = calloc(1, sizeof *st);
    if (!st) return NULL;
    /* split the flag line the way a shell would: spaces, no quoting
       needed for the flags the tests use */
    char *dup = strdup(flag_line);
    char *argv[32];
    int argc = 0;
    if (dup) {
        char *tok = strtok(dup, " ");
        while (tok && argc < 32) {
            argv[argc++] = tok;
            tok = strtok(NULL, " ");
        }
    }
    char err[256] = "";
    if (!dup || acp_parse(argc, argv, &st->cfg, err, sizeof err) != 0) {
        fprintf(stderr, "llmkit acp: test state: %s\n", err);
        free(dup);
        acp_state_free(st);
        free(st);
        return NULL;
    }
    free(dup);
    self_exe(st->exe_path, sizeof st->exe_path, "llmkit");
    st->requests = queue_new();
    return st;
}

void acp_test_serve(void *vst, const char *line) {
    acp_state_t *st = vst;
    char *dup = strdup(line);
    if (!dup) return;
    acp_serve_line(st, dup);
    free(dup);
}

void acp_test_state_free(void *vst) {
    acp_state_t *st = vst;
    if (!st) return;
    if (st->requests) queue_free(st->requests);
    acp_state_free(st);
    free(st);
}

/* ================= command ================= */

static void acp_usage(FILE *out) {
    fputs("usage: llmkit acp (--anthropic|--openai|--openai-responses) "
          "<api_base>\n"
          "              [--key <token>] [--model <name>] "
          "[--max-tokens <n>]\n"
          "              [--reasoning-effort <value>] "
          "[--system-prompt <text>]\n"
          "              [--header <name=value>]...\n"
          "              [--mcp-proxy <config>]... "
          "[--bundle full|read-only] [--no-agents-md] [--no-user-md]\n"
          "              [--brave-key <token>] "
          "[--session-store <dir>]\n"
          "\n"
          "       an agent client protocol server on stdio: ndjson\n"
          "       json-rpc in, ndjson json-rpc out, one session per\n"
          "       session/new; --bundle attaches the agent toolset\n"
          "       (builtin mcp + deepwiki), read-only without the\n"
          "       file-writing tools; --no-agents-md and --no-user-md\n"
          "       keep the session's AGENTS.md / USER.md out of the\n"
          "       context; --brave-key makes the bundled\n"
          "       web_search use brave's api instead of duckduckgo;\n"
          "       --session-store persists each session as\n"
          "       <dir>/<sessionId>.jsonl and advertises loadSession\n"
          "       (session/load replays the stored conversation)\n",
          out);
}

int cmd_acp(int argc, char **argv) {
    signals_init();
    acp_state_t st;
    memset(&st, 0, sizeof st);
    char err[256] = "";
    if (acp_parse(argc - 2, argv + 2, &st.cfg, err, sizeof err) != 0) {
        fprintf(stderr, "llmkit acp: %s\n", err);
        acp_usage(stderr);
        return EXIT_OUT_OF_CHANNEL;
    }
    if (!utf8_valid((const uint8_t *)st.cfg.api_base,
                    strlen(st.cfg.api_base)) ||
        (st.cfg.key &&
         !utf8_valid((const uint8_t *)st.cfg.key, strlen(st.cfg.key)))) {
        fprintf(stderr, "llmkit acp: invalid UTF-8 in a flag value\n");
        acp_state_free(&st);
        return EXIT_OUT_OF_CHANNEL;
    }
    if (strncasecmp(st.cfg.api_base, "http://", 7) != 0 &&
        strncasecmp(st.cfg.api_base, "https://", 8) != 0) {
        fprintf(stderr,
                "llmkit acp: <api_base> must start with http:// or "
                "https://\n");
        acp_state_free(&st);
        acp_usage(stderr);
        return EXIT_OUT_OF_CHANNEL;
    }
    self_exe(st.exe_path, sizeof st.exe_path, argv ? argv[0] : NULL);
    /* protocol only on stdout: the ndjson loop below owns fd 1, every
       log lands on stderr (plan: framing) */
    st.requests = queue_new();
    thread_start_detached(acp_reader_thread, &st);
    int rc = acp_framing_loop(&st);
    queue_close(st.requests);
    acp_state_free(&st);
    return rc;
}
