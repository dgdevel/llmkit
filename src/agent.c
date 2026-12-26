/* agent.c - llmkit agent-as-tool (design sec.9). */
#include "llmkit.h"
#include "prompts.gen.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* the session's start: the mirror's `[HH:MM:SS]` stamps count from
   here (process start - one agent-as-tool process is one session) */
static double g_t0;

/* captured record sink */
typedef struct cap_rec {
    cJSON *tree;
    struct cap_rec *next;
} cap_rec_t;

typedef struct agent_sink {
    cap_rec_t *head, *tail;
    bool verbose;     /* seed options flag: the mirror renders the whole
                         traffic; the quiet default draws one thinking
                         line, trimmed arguments, one reply summary */
    bool think_shown; /* quiet: the invoke's one thinking line drew */
    double t0;        /* the invoke's submit moment: the elapsed spans
                         of the mirror's status lines count from here */
} agent_sink_t;

/* the live mirror's line writer: one (helper) line per text line,
   long strings included - stdout is the mcp channel, stderr is the
   out-of-band one */
static void helper_print_lines(const char *prefix, const char *text) {
    if (!text || !*text) return;
    const char *p = text;
    for (;;) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        fputs("[helper] ", stderr);
        if (prefix && *prefix) fputs(prefix, stderr);
        fwrite(p, 1, n, stderr);
        fputc('\n', stderr);
        if (!nl || !nl[1]) break;
        p = nl + 1;
    }
    fflush(stderr);
}

/* the mirror's line stamp: the session-elapsed clock in the doc
   sketch's `[00:00:02] ` shape - `[HH:MM:SS] ` counted from the
   process start */
static void helper_stamp(char *dst, size_t cap) {
    double secs = mono_now() - g_t0;
    if (secs < 0) secs = 0;
    int isec = (int)(secs + 0.5), h = isec / 3600, m = (isec / 60) % 60;
    isec %= 60;
    snprintf(dst, cap, "[%02d:%02d:%02d] ", h, m, isec);
}

static void agent_sink_fn(void *ctx, cJSON *rec) {
    agent_sink_t *s = ctx;
    cap_rec_t *c = calloc(1, sizeof *c);
    c->tree = rec;
    if (s->tail) s->tail->next = c;
    else s->head = c;
    s->tail = c;
    /* the same record prints live too: the helper's whole conversation
       as it happens, capture for the reply unchanged. the quiet default
       (no verbose in the seed) mirrors the session's own display: one
       `thinking` line per invoke, trimmed tool arguments, one reply
       summary line - the errors render whole either way */
    int k = rec_classify(rec);
    const char *text = rec_str(rec, "text");
    if (k == R_RESPONSE) {
        if (s->verbose) helper_print_lines(NULL, text);
    } else if (k == R_THINKING) {
        if (s->verbose) {
            helper_print_lines("thinking ", text);
        } else if (!s->think_shown &&
                   (!rec_bool(rec, "partial", false) || (text && *text))) {
            s->think_shown = true;
            char ts[20];
            helper_stamp(ts, sizeof ts);
            fprintf(stderr, "[helper] %sthinking\n", ts);
            fflush(stderr);
        }
    } else if (k == R_TOOL_REQUEST) {
        const char *tool = rec_str(rec, "tool");
        const cJSON *args =
            cJSON_GetObjectItemCaseSensitive(rec, "arguments");
        buf_t a;
        buf_init(&a);
        if (cJSON_IsObject(args))
            s->verbose ? buf_append_tree(&a, args)
                       : buf_append_tree_trim(&a, args);
        char ts[20] = "";
        helper_stamp(ts, sizeof ts);
        const cJSON *u =
            cJSON_GetObjectItemCaseSensitive(rec, "usage");
        /* usage rides the round's LAST request record (the wires' rule):
           present, the reading brackets into the line; absent, no `[0 tk]` */
        int tk = cJSON_IsObject(u) ? (int)(rec_num(u, "input_tokens", 0.0) +
                                          rec_num(u, "output_tokens", 0.0))
                                   : -1;
        if (tk >= 0)
            fprintf(stderr, "[helper] %s[%d tk] tool call request ", ts, tk);
        else
            fprintf(stderr, "[helper] %stool call request ", ts);
        if (tool) fputs(tool, stderr);
        if (a.len) {
            fputc(' ', stderr);
            fwrite(a.data, 1, a.len, stderr);
        }
        fputc('\n', stderr);
        fflush(stderr);
        buf_free(&a);
        } else if (k == R_TOOL_RESPONSE) {
        if (s->verbose) {
            helper_print_lines("output given, feeding to the model ", text);
        } else {
            /* one summary line: the reply's shape, not its body (the
               invoke's own response at the end renders whole) */
            char ts[20] = "";
            helper_stamp(ts, sizeof ts);
            fprintf(stderr,
                    "[helper] %stool call output given, feeding to the "
                    "model\n",
                    ts);
            fflush(stderr);
            }
            } else if (k == R_ERROR) {
            const char *code = rec_str(rec, "code");
            const char *msg = rec_str(rec, "message");
            if (code && !strcmp(code, EC_COMPACTION)) {
                /* the helper's own automatic compaction: its report is a
                   status line in the mirror, not a failure */
                char ts[20] = "";
                helper_stamp(ts, sizeof ts);
                fprintf(stderr, "[helper] %s%s\n", ts, msg ? msg : "");
            } else {
                fprintf(stderr, "[helper] ! %s: %s\n", code ? code : "error",
                        msg ? msg : "");
            }
            fflush(stderr);
            }
            }

static void agent_sink_reset(agent_sink_t *s) {
    while (s->head) {
        cap_rec_t *c = s->head;
        s->head = c->next;
        cJSON_Delete(c->tree);
        free(c);
    }
    s->tail = NULL;
}

typedef struct agent_state {
    engine_t *eng;
    cJSON *agent_cfg;
    tlist_t seed; /* seed transcript records */
    bool retain;
    bool verbose; /* seed options: the live mirror renders the whole
                     thinking and tool traffic; default (false) draws
                     one thinking line, trimmed arguments, and one
                     summary line per tool reply - the session's
                     --verbose writes the flag into the helper's seed */
    size_t mark; /* transcript length after the last successful invoke */
    /* lifetime token totals across all invokes of this helper session */
    double lt_in, lt_out;
    bool lt_have;
} agent_state_t;

/* ---- seed loading ---- */

typedef struct seed_ctx {
    agent_state_t *a;
    bool ok;          /* false once a fatal error was printed */
    bool first;
} seed_ctx_t;

static void seed_fatal(seed_ctx_t *sc, const char *msg) {
    fprintf(stderr, "llmkit agent-as-tool: %s\n", msg);
    sc->ok = false;
}

static void seed_on_line(void *ctx, char *line) {
    seed_ctx_t *sc = ctx;
    if (!sc->ok) {
        free(line);
        return;
    }
    cJSON *t = jsonl_parse_line(line);
    free(line);
    if (!t) {
        seed_fatal(sc, "malformed json line in seed");
        return;
    }
    agent_state_t *a = sc->a;
    engine_t *e = a->eng;
    int k = rec_classify(t);
    bool first = sc->first;
    sc->first = false;
    char err[512] = "";
    switch (k) {
    case R_HEADER:
        if (first) {
            double v = rec_num(t, "version", -1);
            if (v != 1) {
                seed_fatal(sc, "unsupported header version in seed");
                cJSON_Delete(t);
                return;
            }
        }
        cJSON_Delete(t);
        return;
    case R_ERROR:
        cJSON_Delete(t); /* inert on input */
        return;
    case R_FLUSH:
    case R_START:
        seed_fatal(sc, "flush and start records are invalid in a seed");
        cJSON_Delete(t);
        return;
    case R_EXPOSE:
    case R_HIDE:
        seed_fatal(sc, "expose/hide records are invalid in a seed");
        cJSON_Delete(t);
        return;
    case R_AGENT:
        cJSON_Delete(a->agent_cfg);
        a->agent_cfg = cJSON_Duplicate(t, 1);
        cJSON_Delete(t);
        return;
    case R_LLM:
        if (validate_llm(t)) {
            seed_fatal(sc, "invalid llm record in seed");
            cJSON_Delete(t);
            return;
        }
        engine_apply_config_record(e, t);
        cJSON_Delete(t);
        return;
    case R_OPTIONS:
        if (validate_options(t)) {
            seed_fatal(sc, "invalid options record in seed");
            cJSON_Delete(t);
            return;
        }
        engine_apply_config_record(e, t);
        cJSON_Delete(t);
        return;
    case R_TOOLS:
        if (validate_tools(t)) {
            seed_fatal(sc, "invalid tools record in seed");
            cJSON_Delete(t);
            return;
        }
        engine_apply_config_record(e, t);
        cJSON_Delete(t);
        return;
    case R_SYSTEM: {
        const cJSON *c = cJSON_GetObjectItemCaseSensitive(t, "content");
        char *m = validate_content(c);
        if (m) {
            snprintf(err, sizeof err, "invalid system record in seed: %s", m);
            free(m);
            seed_fatal(sc, err);
            cJSON_Delete(t);
            return;
        }
        engine_apply_config_record(e, t);
        cJSON_Delete(t);
        return;
    }
    default: {
        /* user + transcript history records */
        char *m = NULL;
        if (k == R_USER) {
            m = validate_content(
                cJSON_GetObjectItemCaseSensitive(t, "content"));
            if (m) {
                snprintf(err, sizeof err, "invalid user record in seed: %s", m);
                free(m);
                seed_fatal(sc, err);
                cJSON_Delete(t);
                return;
            }
        }
        tlist_ingest(&a->seed, t);
        cJSON_Delete(t);
        return;
    }
    }
}

/* ---- invoke ---- */

typedef struct invoke_out {
    bool ok;
    char *text;      /* final response text (owned) */
    char *err_code;  /* fatal error code (owned) */
    char *err_msg;
    /* the invoke's last model round, as the engine stamped the final
       record: wall time and the endpoint's token reading */
    double duration_s;
    double tok_in, tok_out;
    bool have_usage;
} invoke_out_t;

/* rebuild a transcript from the seed records. Text-like trecs carry no
   record tree (the transcript stores their concatenated text), so their
   records are re-synthesized; the other kinds keep theirs. */
static void seed_reingest(tlist_t *dst, const tlist_t *seed) {
    for (size_t i = 0; i < seed->n; i++) {
        const trec_t *r = seed->v[i];
        cJSON *rec = NULL;
        if (r->kind == T_THINK)
            rec = rec_thinking_final(r->text ? r->text : "", r->signature);
        else if (r->kind == T_TEXT)
            rec = rec_text("response", r->text ? r->text : "", false);
        else if (r->tree)
            rec = cJSON_Duplicate(r->tree, 1);
        if (rec) {
            tlist_ingest(dst, rec);
            cJSON_Delete(rec);
        }
    }
}

static void invoke_reset_transcript(agent_state_t *a) {
    if (!a->retain) {
        tlist_clear(&a->eng->tr);
        seed_reingest(&a->eng->tr, &a->seed);
    }
}

static void invoke_run(agent_state_t *a, const char *input,
                       invoke_out_t *out) {
    engine_t *e = a->eng;
    agent_sink_t sink = { 0 };
    sink.verbose = a->verbose;
    sink.t0 = mono_now();
    e->emit = agent_sink_fn;
    e->emit_ctx = &sink;

    cJSON *urec = cJSON_Parse(
        "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"\"}]}");
    cJSON *blocks = cJSON_GetObjectItemCaseSensitive(urec, "content");
    cJSON *blk = blocks ? blocks->child : NULL;
    if (blk)
        cJSON_ReplaceItemInObjectCaseSensitive(blk, "text",
                                               cJSON_CreateString(input));
    /* the inherited plugins' gate on the helper prompt: a veto fails the
       invoke with the plugin's reason, the record never lands */
    if (a->eng->plugins && plugins_any(a->eng->plugins)) {
        buf_t why;
        buf_init(&why);
        int v = engine_plugin_resume(a->eng, "start", urec, &why);
        if (v) {
            memset(out, 0, sizeof *out);
            out->ok = false;
            out->err_code = strdup(EC_PLUGIN_STOP);
            out->err_msg = strdup(why.data && why.len
                                      ? why.data
                                      : "helper prompt stopped by a plugin");
            buf_free(&why);
            cJSON_Delete(urec);
            return;
        }
        buf_free(&why);
    }
    tlist_ingest(&e->tr, urec);
    cJSON_Delete(urec);
    {
        /* the invoke's own opening line, the doc sketch: the prompt is
           in, the subagent starts */
        char ts[20] = "";
        helper_stamp(ts, sizeof ts);
        fprintf(stderr, "[helper] %sfeeding prompt\n", ts);
        fflush(stderr);
        }

    free(e->terminal_id); /* per invoke: no stale id from a previous run */
    e->terminal_id = NULL;

    int rc = engine_run(e);

    /* find the fatal error, the final response or the terminal answer */
    const char *fatal_code = NULL, *fatal_msg = NULL;
    const char *tresp_text = NULL;
    bool tresp_is_error = false;
    double out_dur = 0, out_in = 0, out_out = 0;
    bool out_have = false;
    buf_t final;
    buf_init(&final);
    for (cap_rec_t *c = sink.head; c; c = c->next) {
        int k = rec_classify(c->tree);
        if (k == R_ERROR) {
            const cJSON *fat =
                cJSON_GetObjectItemCaseSensitive(c->tree, "fatal");
            if (cJSON_IsTrue(fat)) {
                fatal_code = rec_str(c->tree, "code");
                fatal_msg = rec_str(c->tree, "message");
            }
            buf_clear(&final);
        } else if (k == R_RESPONSE) {
            /* a streamed response arrives in chunks: each partial
               carries the text since the previous flush, a block-final
               only the remainder since the last one - and interleaved
               reasoning deltas split one logical answer across several
               of each. The reply is every response record of the last
               turn, concatenated; thinking records in between do not
               end it */
            buf_append_str(&final, rec_str(c->tree, "text"));
            if (!rec_bool(c->tree, "partial", false)) {
                out_dur = rec_num(c->tree, "duration_s", 0.0);
                const cJSON *u =
                    cJSON_GetObjectItemCaseSensitive(c->tree, "usage");
                if (cJSON_IsObject(u)) {
                    out_in = rec_num(u, "input_tokens", 0.0);
                    out_out = rec_num(u, "output_tokens", 0.0);
                    out_have = true;
                }
            }
        } else if (k == R_TOOL_REQUEST) {
            /* the turn's text is over - a tool round follows, and the
               answer is the last turn's */
            buf_clear(&final);
        } else if (k == R_TOOL_RESPONSE && e->terminal_id) {
            /* ids are unique per request: the record carrying the
               terminal id is the terminal tool's own answer - later
               synthesized suspensions carry other ids */
            const char *id = rec_str(c->tree, "id");
            if (id && !strcmp(id, e->terminal_id)) {
                tresp_text = rec_str(c->tree, "text");
                tresp_is_error = rec_bool(c->tree, "is_error", false);
            }
        }
    }

    memset(out, 0, sizeof *out);
    out->duration_s = out_dur;
    out->tok_in = out_in;
    out->tok_out = out_out;
    out->have_usage = out_have;
    {
        /* the invoke's closing line, the doc sketch: the subagent's
           reply is in, its last-round token reading and the elapsed
           span since its submit */
        char ts[20] = "", dur[16];
        helper_stamp(ts, sizeof ts);
        double secs = out_dur > 0 ? out_dur : mono_now() - sink.t0;
        if (secs < 0) secs = 0;
        int isec = (int)(secs + 0.5), im = isec / 60;
        isec -= im * 60;
        snprintf(dur, sizeof dur, "%dm%02ds", im, isec);
        if (out_have)
            fprintf(stderr,
                    "[helper] %s[%d tk] helper invocation replied in %s\n",
                    ts, (int)(out_in + out_out), dur);
        else
            fprintf(stderr,
                    "[helper] %shelper invocation replied in %s\n", ts, dur);
        fflush(stderr);
    }
    bool term_answer = rc == EXIT_TERMINAL_TOOL && tresp_text != NULL;
    if (term_answer && tresp_is_error) {
        /* failed terminal tool: failed call carrying the message */
        out->ok = false;
        out->err_code = strdup(EC_TOOL_FAILED);
        out->err_msg = strdup(tresp_text ? tresp_text : "tool failed");
    } else if (term_answer) {
        out->ok = true;
        out->text = strdup(tresp_text ? tresp_text : "");
    } else if (rc == EXIT_OK && !fatal_code) {
        out->ok = true;
        out->text = final.data ? strdup(final.data) : strdup("");
    } else {
        out->ok = false;
        out->err_code = strdup(fatal_code ? fatal_code : "io_error");
        out->err_msg = strdup(fatal_msg ? fatal_msg : "conversation failed");
    }
    buf_free(&final);
    agent_sink_reset(&sink);
}

/* ---- rpc handlers ---- */

static int agent_handle(void *ctx, const char *method, cJSON *params,
                        cJSON *id, cJSON **result_out, char **errmsg_out) {
    agent_state_t *a = ctx;
    (void)id;
    int rc = rpc_common(method, params, "llmkit-agent-as-tool", result_out);
    if (rc >= 0) return rc;
    if (!strcmp(method, "tools/list")) {
        cJSON *res = cJSON_CreateObject();
        cJSON *tools = cJSON_CreateArray();
        cJSON *tool = cJSON_CreateObject();
        cJSON_AddStringToObject(tool, "name", "invoke");
        const char *d = rec_str(a->agent_cfg, "tool_description");
        if (d) cJSON_AddStringToObject(tool, "description", d);
        cJSON *schema = cJSON_Parse(
            "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":"
            "\"string\"}},\"required\":[\"input\"]}");
        if (schema) cJSON_AddItemToObject(tool, "inputSchema", schema);
        const char *id2 = rec_str(a->agent_cfg, "input_description");
        if (id2 && schema) {
            cJSON *props =
                cJSON_GetObjectItemCaseSensitive(schema, "properties");
            cJSON *inp =
                props ? cJSON_GetObjectItemCaseSensitive(props, "input")
                      : NULL;
            if (inp) cJSON_AddStringToObject(inp, "description", id2);
        }
        cJSON_AddItemToArray(tools, tool);
        /* retain mode advertises context_reset: the parent can reset the
           accumulated transcript to the bare seed between phases */
        if (a->retain) {
            cJSON *rst = cJSON_CreateObject();
            cJSON_AddStringToObject(rst, "name", "context_reset");
            cJSON_AddStringToObject(
                rst, "description",
                prompt_mcp_agent_as_tool_description);
            cJSON_AddItemToArray(tools, rst);
        }
        cJSON_AddItemToObject(res, "tools", tools);
        *result_out = res;
        return 0;
    }
    if (!strcmp(method, "tools/call")) {
        const char *name = rec_str(params, "name");
        if (!name) {
            *errmsg_out = strdup(prompt_mcp_agent_as_tool_errors_unknown_tool);
            return 1;
        }
        if (!strcmp(name, "context_reset")) {
            if (!a->retain) {
                *errmsg_out = strdup(
                    prompt_mcp_agent_as_tool_errors_context_reset_requires_retain);
                return 1;
            }
            tlist_clear(&a->eng->tr);
            seed_reingest(&a->eng->tr, &a->seed);
            a->mark = a->eng->tr.n;
            helper_print_lines("* ", "context reset to the bare seed");
            cJSON *rres = cJSON_CreateObject();
            cJSON *rcontent = cJSON_CreateArray();
            cJSON *rblk = cJSON_CreateObject();
            cJSON_AddStringToObject(rblk, "type", "text");
            cJSON_AddStringToObject(rblk, "text", "context reset");
            cJSON_AddItemToArray(rcontent, rblk);
            cJSON_AddItemToObject(rres, "content", rcontent);
            *result_out = rres;
            return 0;
        }
        if (strcmp(name, "invoke")) {
            *errmsg_out =
                strdup(prompt_mcp_agent_as_tool_errors_unknown_tool);
            return 1;
        }
        const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");
        const char *input = rec_str(args, "input");
        if (!input) {
            *errmsg_out =
                strdup(prompt_mcp_agent_as_tool_errors_invoke_requires_input);
            return 1;
        }
        invoke_reset_transcript(a);
        fputs("\n> ", stderr); /* the prompt echoed: the caller's user
                                  block, ruleless opener like the session's */
        fputs(input ? input : "", stderr);
        fputc('\n', stderr);
        fflush(stderr);
        invoke_out_t out;
        invoke_run(a, input, &out);
        cJSON *res = cJSON_CreateObject();
        cJSON *content = cJSON_CreateArray();
        cJSON *blk = cJSON_CreateObject();
        cJSON_AddStringToObject(blk, "type", "text");
        if (out.ok) {
            cJSON_AddStringToObject(blk, "text", out.text);
        } else {
            char msg[768];
            snprintf(msg, sizeof msg, "%s: %s", out.err_code, out.err_msg);
            cJSON_AddStringToObject(blk, "text", msg);
            cJSON_AddBoolToObject(res, "isError", true);
        }
        cJSON_AddItemToArray(content, blk);
        cJSON_AddItemToObject(res, "content", content);
        if (out.have_usage) {
            /* per-invoke usage rides structuredContent; lifetime totals
               accumulate on the state */
            cJSON *sc = cJSON_CreateObject();
            cJSON *u = cJSON_CreateObject();
            cJSON_AddNumberToObject(u, "input_tokens", out.tok_in);
            cJSON_AddNumberToObject(u, "output_tokens", out.tok_out);
            cJSON_AddItemToObject(sc, "usage", u);
            cJSON_AddNumberToObject(sc, "duration_s", out.duration_s);
            cJSON_AddItemToObject(res, "structuredContent", sc);
            a->lt_in += out.tok_in;
            a->lt_out += out.tok_out;
            a->lt_have = true;
        }
        *result_out = res;
        if (out.have_usage)
            fprintf(stderr,
                    "llmkit agent-as-tool: turn %.2fs | input %.0f tok | "
                    "output %.0f tok | total %.0f tok | session total %.0f tok\n",
                    out.duration_s, out.tok_in, out.tok_out,
                    out.tok_in + out.tok_out, a->lt_in + a->lt_out);
        if (out.ok) {
            if (a->retain) a->mark = a->eng->tr.n;
        } else {
            /* rollback to the last successful invoke (the bare seed if none) */
            tlist_truncate(&a->eng->tr, a->retain ? a->mark : 0);
        }
        free(out.text);
        free(out.err_code);
        free(out.err_msg);
        return 0;
    }
    *errmsg_out = strdup(prompt_mcp_agent_as_tool_errors_method_not_found);
    return 1;
}

int cmd_agent(int argc, char **argv) {
    signals_init();
    g_t0 = mono_now();
    /* --vision: the engine-owned load_image tool rides the listing; the
       one positional argument is the seed path. --plugin/--plugin-timeout/
       --plugin-timeout-default: the session's plugins, forwarded by the
       parent (repl_helper_build) so the helper inherits the safeguards */
    bool vision = false;
    bool skill_inject = false;
    const char *seed_path = NULL;
    char *plugin_cmds = NULL;
    double plugin_timeout = 10.0;
    bool plugin_deny = true;
    {
        /* extract the plugin flags in place; --vision and the seed path
           survive the compaction untouched */
        char err[256] = "";
        int n = repl_plugin_extract(argc - 2, argv + 2, &plugin_cmds,
                                    &plugin_timeout, &plugin_deny, err,
                                    sizeof err);
        if (n < 0) {
            fprintf(stderr, "llmkit agent-as-tool: %s\n", err);
            fprintf(stderr,
                    "usage: llmkit agent-as-tool [--vision] "
                    "[--skill-inject] "
                    "[--plugin <command>]... <seed.jsonl>\n");
            free(plugin_cmds);
            return EXIT_OUT_OF_CHANNEL;
        }
        for (int i = 2; i < 2 + n; i++) {
            if (!strcmp(argv[i], "--vision")) vision = true;
            else if (!strcmp(argv[i], "--skill-inject")) skill_inject = true;
            else seed_path = argv[i]; /* last one wins, typo guard */
        }
    }
    if (!seed_path) {
        fprintf(stderr,
                "usage: llmkit agent-as-tool [--vision] "
                "[--skill-inject] "
                "[--plugin <command>]... <seed.jsonl>\n");
        free(plugin_cmds);
        return EXIT_OUT_OF_CHANNEL;
    }
    agent_state_t a;
    memset(&a, 0, sizeof a);
    a.eng = engine_new(agent_sink_fn, NULL);
    if (vision) engine_set_vision(a.eng, true); /* --vision: load_image */
    if (skill_inject) a.eng->skill_inject = true;
    /* the helper is a session, not a one-off call: engine_run ends every
       invoke with mcp_kill_all unless this is set, so the seed's servers
       (the builtin one included) would die with the first invoke and
       every later invoke would fail with "mcp server 'builtin' died".
       The repl sets the same flag for the same reason (repl.c). */
    a.eng->keep_mcp = true; /* teardown: mcp_kill_all + engine_free below */
    a.retain = false;

    seed_ctx_t sc = { &a, true, true };
    if (!jsonl_read_file(seed_path, seed_on_line, &sc) || !sc.ok) {
        fprintf(stderr, "llmkit agent-as-tool: fatal seed error in %s\n",
                seed_path);
        free(plugin_cmds);
        return 1;
    }
    if (!a.eng->llm || !a.agent_cfg) {
        fprintf(stderr,
                "llmkit agent-as-tool: seed requires llm and agent-as-tool "
                "records\n");
        free(plugin_cmds);
        return 1;
    }
    /* the inherited plugins: spawned and initialized before serving, a
       spawn failure is fatal (same contract as the repl's --plugin) */
    if (plugin_cmds && *plugin_cmds) {
        plugins_t *pl = plugins_new(plugin_timeout, plugin_deny);
        char *save = NULL;
        for (char *tok = strtok_r(plugin_cmds, "\x1f", &save); tok;
             tok = strtok_r(NULL, "\x1f", &save))
            plugins_add(pl, tok);
        char perr[256] = "";
        if (plugins_connect(pl, perr, sizeof perr)) {
            fprintf(stderr, "llmkit agent-as-tool: %s\n", perr);
            plugins_free(pl);
            engine_free(a.eng);
            cJSON_Delete(a.agent_cfg);
            tlist_clear(&a.seed);
            return EXIT_CONNECT_FAILED;
        }
        a.eng->plugins = pl; /* engine_free tears the children down */
    }
    free(plugin_cmds);
    /* options: retain_context, verbose */
    if (a.eng->options) {
        const cJSON *rc =
            cJSON_GetObjectItemCaseSensitive(a.eng->options, "retain_context");
        if (cJSON_IsTrue(rc)) a.retain = true;
        const cJSON *vb =
            cJSON_GetObjectItemCaseSensitive(a.eng->options, "verbose");
        if (cJSON_IsTrue(vb)) a.verbose = true;
    }
    /* retain mode keeps one accumulated transcript: it starts as the bare
       seed (the rollback marker); each invoke appends to it. Forget mode
       re-ingests the seed per invoke instead. */
    if (a.retain) seed_reingest(&a.eng->tr, &a.seed);
    /* connect the seed's own mcp servers; failures are out of channel */
    if (a.eng->tools_cfg) {
        a.eng->emit = NULL; /* no record channel during bootstrap */
        int rc = mcp_reconcile((mcp_servers_t *)a.eng->mcp, a.eng, a.eng->tools_cfg);
        if (rc) {
            fprintf(stderr,
                    "llmkit agent-as-tool: required mcp server failed to "
                    "connect\n");
            return 1;
        }
    }
    a.mark = a.eng->tr.n; /* bare seed marker */

    rpc_handler_t h = { agent_handle, &a };
    rpc_serve_stdio(&h);
    mcp_kill_all((mcp_servers_t *)a.eng->mcp);
    engine_free(a.eng);
    tlist_clear(&a.seed);
    cJSON_Delete(a.agent_cfg);
    return 0;
}
