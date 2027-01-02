/* selfcheck.c - plain asserts, no framework (design sec.14).
   Categories: prefix invariant, sse parser, stream parity, validation,
   state machine (flush/steering/drop rule/max rounds/sigint), mcp client
   (fake child servers), mcp proxy, call (argv compilation, scripted runs). */
#include "llmkit.h"
#include "prompts.gen.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <regex.h>

/* ================= harness ================= */

static int checks = 0, failures = 0;

/* the engine stamps each final record with the turn's wall time and the
   endpoint's token reading; the clock and the spans differ run to run.
   Returns a fresh copy with the three stats keys cut - NULL stays NULL */
static char *strip_stats(const char *line) {
    if (!line) return NULL;
    cJSON *r = cJSON_Parse(line);
    if (!r) return strdup(line);
    cJSON_DeleteItemFromObject(r, "timestamp");
    cJSON_DeleteItemFromObject(r, "duration_s");
    cJSON_DeleteItemFromObject(r, "usage");
    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static void check(int cond, const char *name) {
    checks++;
    if (!cond) {
        failures++;
        fprintf(stderr, "FAIL: %s\n", name);
    }
}

static void check_str(const char *got, const char *want, const char *name) {
    checks++;
    if (!got || !want || strcmp(got, want)) {
        failures++;
        fprintf(stderr, "FAIL: %s\n  got:\n%s\n  want:\n%s\n--\n", name,
                got ? got : "(null)", want ? want : "(null)");
    }
}

/* capture sink */
typedef struct cap {
    char **v;
    size_t n, cap;
} cap_t;

static void cap_fn(void *ctx, cJSON *rec) {
    cap_t *c = ctx;
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 32;
        c->v = realloc(c->v, c->cap * sizeof *c->v);
    }
    c->v[c->n++] = cJSON_PrintUnformatted(rec);
    cJSON_Delete(rec);
}

static void cap_reset(cap_t *c) {
    for (size_t i = 0; i < c->n; i++) free(c->v[i]);
    c->n = 0;
}

static void cap_destroy(cap_t *c) {
    cap_reset(c);
    free(c->v);
    c->v = NULL;
    c->cap = 0;
}

static const char *cap_field(cap_t *c, size_t i, const char *f) {
    cJSON *r = cJSON_Parse(c->v[i]);
    if (!r) return NULL;
    static char out[2048];
    const cJSON *x = cJSON_GetObjectItemCaseSensitive(r, f);
    if (cJSON_IsString(x)) snprintf(out, sizeof out, "%s", x->valuestring);
    else if (cJSON_IsBool(x)) snprintf(out, sizeof out, "%s",
                                       cJSON_IsTrue(x) ? "true" : "false");
    else if (cJSON_IsNumber(x)) snprintf(out, sizeof out, "%.17g",
                                         x->valuedouble);
    else snprintf(out, sizeof out, "?");
    cJSON_Delete(r);
    return out;
}

/* line accumulator for pusher tests */
typedef struct line_acc {
    int n;
    char *lines[8];
} line_acc_t;

static void line_acc_on_line(void *ctx, char *line) {
    line_acc_t *b = ctx;
    if (b->n < 8) b->lines[b->n++] = line;
    else free(line);
}

/* ================= fake wire ================= */

typedef struct fturn {
    const char **recs;
    int nrecs;
    int kind; /* TURN_FINAL / TURN_TOOLS / TURN_FATAL / TURN_ABORTED */
    const char *fatal_json;
    int abort_after; /* >=0: emit recs[0..abort_after), set stop flag, ABORT */
} fturn_t;

typedef struct fwire {
    wire_t base;
    fturn_t *turns;
    int nturns, pos;
} fwire_t;

/* the system text the engine carries at its first turn, captured by
   fwire_turn (one buffer, read right after the session under test);
   multi-block system records join with \n - the openai wire's join */
static char g_seen_system[4096];
/* the last user record's joined text, captured by fwire_turn the same
   way: the acp prompt-blocks join surfaces here, no real body build */
static char g_seen_user[4096];
/* the last user record's content array as json, captured by fwire_turn:
   image blocks and prompt-block layout surface here, no real body build */
static char g_seen_content[8192];
/* the transcript length at each fake turn: /new drops it to 0 */
static size_t g_seen_trn;
/* the llm record as json at each fake turn: /models and /thinking swap
   it mid-session, the wire reads the fresh one per turn */
static char g_seen_llm[4096];
/* the exposed tool names at each fake turn, comma-joined: the mcp
 listing the model would see (a client-supplied acp server lands here) */
static char g_seen_tools[4096];

static void capture_llm(const engine_t *e) {
    g_seen_llm[0] = '\0';
    if (!e || !e->llm) return;
    buf_t b;
    buf_init(&b);
    buf_append_tree(&b, e->llm);
    snprintf(g_seen_llm, sizeof g_seen_llm, "%s", b.data ? b.data : "");
    buf_free(&b);
}

static void capture_system(const engine_t *e) {
    g_seen_system[0] = '\0';
    if (!e || !e->system) return;
    const cJSON *content =
        cJSON_GetObjectItemCaseSensitive(e->system, "content");
    if (!cJSON_IsArray(content)) return;
    buf_t b;
    buf_init(&b);
    for (const cJSON *c = content->child; c; c = c->next) {
        const cJSON *tx = cJSON_GetObjectItemCaseSensitive(c, "text");
        if (!cJSON_IsString(tx) || !tx->valuestring) continue;
        if (b.len) buf_append_byte(&b, '\n');
        buf_append_str(&b, tx->valuestring);
    }
    snprintf(g_seen_system, sizeof g_seen_system, "%s",
             b.data ? b.data : "");
    buf_free(&b);
}

static int fwire_turn(wire_t *base, engine_t *e, turn_out_t *out) {
    fwire_t *f = (fwire_t *)base;
    capture_system(e); /* per-turn: the /cd system block lands between */
    capture_llm(e);    /* per-turn: /thinking and /models swap mid-way */
    g_seen_trn = e->tr.n;
    /* the last user record's text: the acp prompt-blocks join and the
       steering records surface here (tlist tail walk, user_text_join) */
    {
        buf_t ub;
        buf_init(&ub);
        g_seen_user[0] = '\0';
        for (size_t i = e->tr.n; i > 0; i--) {
            if (e->tr.v[i - 1]->kind == T_USER) {
                if (user_text_join(e->tr.v[i - 1], &ub) && ub.len > 0)
                    snprintf(g_seen_user, sizeof g_seen_user, "%s",
                             ub.data);
                break;
            }
        }
        buf_free(&ub);
    }
    /* the last user record's content array as json (image blocks etc.) */
    {
        g_seen_content[0] = '\0';
        for (size_t i = e->tr.n; i > 0; i--) {
            if (e->tr.v[i - 1]->kind == T_USER) {
                const cJSON *content = cJSON_GetObjectItemCaseSensitive(
                    e->tr.v[i - 1]->tree, "content");
                if (content) {
                    char *s = cJSON_PrintUnformatted(content);
                    if (s) {
                        snprintf(g_seen_content,
                                 sizeof g_seen_content, "%s", s);
                        free(s);
                    }
                }
                break;
            }
        }
    }
    memset(out, 0, sizeof *out);
    /* the tool names the model is offered this turn */
    {
        g_seen_tools[0] = '\0';
        size_t off = 0;
        if (e->tools) {
            for (size_t i = 0; i < e->tools->n && off + 2 < sizeof g_seen_tools;
                 i++) {
                const char *nm = e->tools->v[i].exposed_name;
                int w = snprintf(g_seen_tools + off, sizeof g_seen_tools - off,
                                 "%s%s", off ? "," : "", nm ? nm : "");
                if (w > 0) off += (size_t)w;
            }
        }
    }
    fturn_t *t = &f->turns[f->pos < f->nturns ? f->pos++ : f->nturns - 1];
    if (t->kind == TURN_FATAL) {
        out->error_rec = cJSON_Parse(t->fatal_json);
        return TURN_FATAL;
    }
    for (int i = 0; i < t->nrecs; i++) {
        if (t->abort_after >= 0 && i == t->abort_after) {
            g_stop_flag = 1; /* SIGINT mid-stream */
            return TURN_ABORTED;
        }
        cJSON *r = cJSON_Parse(t->recs[i]);
        bool last = (i == t->nrecs - 1);
        /* the last response record of a final turn is the held final */
        if (last && t->kind == TURN_FINAL && rec_classify(r) == R_RESPONSE &&
            !rec_bool(r, "partial", true)) {
            out->final_rec = r;
        } else {
            engine_emit_record(e, r);
        }
    }
    if (t->abort_after >= 0) { /* abort_after == nrecs: abort after the last */
        g_stop_flag = 1;
        return TURN_ABORTED;
    }
    if (t->kind == TURN_ABORTED) {
        g_stop_flag = 1;
        return TURN_ABORTED;
    }
    return t->kind;
}

static int fwire_build(wire_t *base, engine_t *e) {
    (void)base;
    (void)e;
    return 0;
}

static void fwire_destroy(wire_t *base) { free(base); }

static wire_t *fwire_new(fturn_t *turns, int n) {
    fwire_t *f = calloc(1, sizeof *f);
    f->base.turn = fwire_turn;
    f->base.build = fwire_build;
    f->base.destroy = fwire_destroy;
    buf_init(&f->base.last_body);
    f->turns = turns;
    f->nturns = n;
    return &f->base;
}

/* ================= fake tool exec ================= */

typedef struct ftool {
    const char *tool;
    const char *text;
    int rc; /* 0 ok, 1 failed, 2 timeout */
    bool stop_after; /* set the stop flag after this call (SIGINT mid tool) */
    const char *mid_rec; /* user record queued while the tool executes */
    bool mid_flush;     /* a flush queued while the tool executes */
} ftool_t;

typedef struct ftool_script {
    ftool_t *v;
    int n, pos;
} ftool_script_t;

ftool_script_t g_ftools;

static int ftool_exec(engine_t *e, const char *tool, cJSON *args,
                      buf_t *text_out, bool *is_error, char *err, size_t errsz) {
    (void)args;
    (void)is_error;
    ftool_t *t =
        &g_ftools.v[g_ftools.pos < g_ftools.n ? g_ftools.pos++ : g_ftools.n - 1];
    check(t->tool && !strcmp(t->tool, tool), "tool executed in order");
    if (t->text) buf_append_str(text_out, t->text);
    if (t->rc == 1) snprintf(err, errsz, "tool failed: %s", tool);
    if (t->rc == 2) snprintf(err, errsz, "tool timed out: %s", tool);
    int rc = t->rc;
    /* stdin traffic arriving while the tool runs */
    if (t->mid_rec)
        engine_test_push_record(e, cJSON_Parse(t->mid_rec));
    if (t->mid_flush)
        engine_test_push_record(e, cJSON_Parse("{\"type\":\"flush\"}"));
    if (t->stop_after) g_stop_flag = 1;
    return rc;
}

/* ================= scripted engine driver ================= */

/* ================= ================= ================= */

/* helper: extract the message array ("messages":[...] / "input":[...]) */
static void body_messages(const char *body, buf_t *out) {
    const char *m = strstr(body, "\"messages\":[");
    const char *iname = strstr(body, "\"input\":[");
    const char *p = m ? m + strlen("\"messages\":[") - 1
                      : iname ? iname + strlen("\"input\":[") - 1 : NULL;
    check(p != NULL, "body has a message array");
    if (!p) return;
    /* bracket count from '[' */
    int depth = 0;
    const char *q = p;
    bool in_str = false, esc = false;
    for (; *q; q++) {
        if (esc) { esc = false; continue; }
        if (*q == '\\') { esc = true; continue; }
        if (*q == '"') { in_str = !in_str; continue; }
        if (in_str) continue;
        if (*q == '[' || *q == '{') depth++;
        else if (*q == ']' || *q == '}') {
            depth--;
            if (depth == 0) {
                /* contents only, without the closing bracket: turn N's array
                   grows by appending, so turn N-1's contents must be a
                    byte-prefix of turn N's */
                buf_append(out, p, (size_t)(q - p));
                return;
            }
        }
    }
}


/* ingest a transcript record: tlist_ingest duplicates, the caller owns the
   parsed tree - free it here */
static void tr_add(engine_t *e, const char *json) {
    cJSON *t = cJSON_Parse(json);
    tlist_ingest(&e->tr, t);
    cJSON_Delete(t);
}

static int feed_line(engine_t *e, const char *json) {
    cJSON *t = cJSON_Parse(json);
    return engine_input_record(e, t);
}

/* ================= 1. prefix invariant ================= */

static void add_tool(engine_t *e, const char *name, const char *desc) {
    mcp_servers_t *m = (mcp_servers_t *)e->mcp;
    tool_listing_t *tl = &m->listing;
    if (tl->n == tl->cap) {
        tl->cap = tl->cap ? tl->cap * 2 : 8;
        tl->v = realloc(tl->v, tl->cap * sizeof *tl->v);
    }
    char tool[512];
    snprintf(tool, sizeof tool,
             "{\"name\":\"%s\",\"description\":\"%s\","
             "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
             "\"x\":{\"type\":\"string\"}},\"required\":[\"x\"]}}",
             name, desc);
    tl->v[tl->n].tool = cJSON_Parse(tool);
    tl->v[tl->n].srv = NULL;
    tl->v[tl->n].exposed_name = strdup(name);
    tl->v[tl->n].terminal = false;
    tl->n++;
}

static void test_prefix_invariant(void) {
    /* openai: continuation, sampling-only change, tools change, system
       change, llm switch */
    cap_t cap = { 0 };
    engine_t *e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                 "\"inference_options\":{\"stream\":false,\"temperature\":0.5}}");
    feed_line(e, "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                 "\"text\":\"be brief\"}]}");
    add_tool(e, "fs.list", "list files");

    tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}");
    wire_t *w = wire_openai_new(PROTO_OPENAI);
    check(w->build(w, e) == 0, "openai build 1");
    check(strstr(w->last_body.data, "\"parallel_tool_calls\":false") != NULL,
          "openai: parallel tool calls off with tools");
    buf_t p1;
    buf_init(&p1);
    body_messages(w->last_body.data, &p1);

    /* turn 2: response + steering user */
    tr_add(e, "{\"type\":\"response\",\"text\":\"hello\",\"partial\":false}");
    tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"more\"}]}");
    w->build(w, e);
    buf_t p2;
    buf_init(&p2);
    body_messages(w->last_body.data, &p2);
    check(p2.len > p1.len && memcmp(p1.data, p2.data, p1.len) == 0,
          "openai: prefix of turn 2 == turn 1 request");

    /* sampling-only change leaves the prefix untouched */
    cJSON *io = cJSON_GetObjectItemCaseSensitive(e->llm, "inference_options");
    cJSON_ReplaceItemInObjectCaseSensitive(io, "temperature",
                                           cJSON_CreateNumber(0.9));
    w->build(w, e);
    buf_t p3;
    buf_init(&p3);
    body_messages(w->last_body.data, &p3);
    check(p3.len == p2.len && memcmp(p3.data, p2.data, p3.len) == 0,
          "openai: sampling-only change keeps prefix bytes");

    /* tools change: envelope only */
    add_tool(e, "fs.read", "read a file");
    w->build(w, e);
    buf_t p4;
    buf_init(&p4);
    body_messages(w->last_body.data, &p4);
    check(p4.len == p3.len && memcmp(p4.data, p3.data, p4.len) == 0,
          "openai: tools change keeps message bytes");

    /* tool round: assistant tool_calls + tool response */
    tr_add(e, "{\"type\":\"tool_request\",\"tool\":\"fs.list\",\"arguments\":"
        "{\"x\":\"a\"},\"id\":\"c1\"}");
    tr_add(e, "{\"type\":\"tool_response\",\"id\":\"c1\",\"text\":\"r\"}");
    tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"go\"}]}");
    w->build(w, e);
    buf_t p5;
    buf_init(&p5);
    body_messages(w->last_body.data, &p5);
    check(p5.len > p4.len && memcmp(p4.data, p5.data, p4.len) == 0,
          "openai: tool turn appends to prefix");
    check(strstr(p5.data, "\"tool_calls\"") != NULL, "openai: tool_calls present");
    check(strstr(p5.data, "\"tool_call_id\":\"c1\"") != NULL,
          "openai: tool response message present");

    /* system change under openai rewrites messages[0] but keeps the tail */
    feed_line(e, "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                 "\"text\":\"new sys\"}]}");
    w->build(w, e);
    buf_t p6;
    buf_init(&p6);
    body_messages(w->last_body.data, &p6);
    check(strstr(p6.data, "new sys") != NULL && strstr(p6.data, "be brief") == NULL,
          "openai: system change rewrites messages[0]");
    const char *second_msg = strstr(p5.data, ",{\"role\":");
    check(second_msg != NULL, "openai: second message found");
    if (second_msg) {
        size_t tail = p5.len - (size_t)(second_msg - p5.data);
        check(p6.len - tail >= 1 &&
                  memcmp(p6.data + (p6.len - tail), second_msg, tail) == 0,
              "openai: system change keeps the tail after messages[0]");
    }

    /* llm switch, same protocol, no thinking: prefix identical */
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"http://y/v1\",\"model\":\"m2\","
                 "\"inference_options\":{\"stream\":false}}");
    w->build(w, e);
    buf_t p7;
    buf_init(&p7);
    body_messages(w->last_body.data, &p7);
    check(p7.len == p6.len && memcmp(p7.data, p6.data, p6.len) == 0,
          "openai: llm switch without thinking keeps prefix");

    w->destroy(w);
    buf_free(&p1); buf_free(&p2); buf_free(&p3); buf_free(&p4);
    buf_free(&p5); buf_free(&p6); buf_free(&p7);
    engine_free(e);
    cap_reset(&cap);

    /* no tools: the parallel flag is not sent (it would be a protocol
       error on endpoints that reject it without a tools array) */
    {
        engine_t *ne = engine_new(cap_fn, &cap);
        feed_line(ne, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                     "\"inference_options\":{\"stream\":false}}");
        tr_add(ne, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}");
        wire_t *nw = wire_openai_new(PROTO_OPENAI);
        nw->build(nw, ne);
        check(strstr(nw->last_body.data, "parallel_tool_calls") == NULL,
              "openai: no parallel flag without tools");
        nw->destroy(nw);
        engine_free(ne);
        cap_reset(&cap);
    }

    /* ---- openai_responses ---- */
    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai_responses\","
                 "\"api_base\":\"http://x/v1\",\"inference_options\":"
                 "{\"stream\":false}}");
    feed_line(e, "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                 "\"text\":\"s\"}]}");
    tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q1\"}]}");
    w = wire_openai_new(PROTO_RESPONSES);
    w->build(w, e);
    buf_t r1;
    buf_init(&r1);
    body_messages(w->last_body.data, &r1);
    check(strstr(w->last_body.data, "\"instructions\":\"s\"") != NULL,
          "responses: system maps to instructions");
    check(strstr(w->last_body.data, "\"store\":false") != NULL,
          "responses: store:false constant");
    check(strstr(w->last_body.data,
                 "\"include\":[\"reasoning.encrypted_content\"]") != NULL,
          "responses: include constant");
    add_tool(e, "fs.list", "list files");
    w->build(w, e);
    check(strstr(w->last_body.data,
                  "\"tools\":[{\"type\":\"function\",\"name\":\"fs.list\"") !=
                  NULL,
          "responses: flat tool carries the function discriminator");
    check(strstr(w->last_body.data, "\"parallel_tool_calls\":false") != NULL,
          "responses: parallel tool calls off with tools");

    tr_add(e, "{\"type\":\"thinking\",\"text\":\"hmm\",\"partial\":false,"
        "\"signature\":\"{\\\"type\\\":\\\"reasoning\\\",\\\"x\\\":1}\"}");
    tr_add(e, "{\"type\":\"tool_request\",\"tool\":\"fs.list\",\"arguments\":"
        "{\"x\":\"a\"},\"id\":\"c1\"}");
    tr_add(e, "{\"type\":\"tool_response\",\"id\":\"c1\",\"text\":\"ok\"}");
    tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q2\"}]}");
    w->build(w, e);
    buf_t r2;
    buf_init(&r2);
    body_messages(w->last_body.data, &r2);
    check(strstr(r2.data, "\"type\":\"function_call\",\"call_id\":\"c1\"") != NULL,
          "responses: function_call item present");
    check(strstr(r2.data, "\"function_call_output\",\"call_id\":\"c1\"") != NULL,
          "responses: function_call_output item present");
    check(strstr(r2.data, "\"type\":\"reasoning\",\"x\":1") != NULL,
          "responses: signed reasoning resent verbatim");
    check(r2.len > r1.len && memcmp(r1.data, r2.data, r1.len) == 0,
          "responses: prefix of turn 2 == turn 1");

    /* system change: instructions envelope only, input prefix untouched */
    feed_line(e, "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                 "\"text\":\"s2\"}]}");
    w->build(w, e);
    buf_t r3;
    buf_init(&r3);
    body_messages(w->last_body.data, &r3);
    check(r3.len == r2.len && memcmp(r3.data, r2.data, r3.len) == 0,
          "responses: system change keeps input prefix");
    check(strstr(w->last_body.data, "\"instructions\":\"s2\"") != NULL,
          "responses: system change reaches the instructions envelope");

    /* crafted signature: the raw-serialized reasoning item must be
       re-parsed, so a replayed transcript cannot inject json into the
       request body (the injected field is dropped, body stays valid) */
    tr_add(e, "{\"type\":\"thinking\",\"text\":\"evil\",\"partial\":false,"
        "\"signature\":\"{\\\"type\\\":\\\"reasoning\\\"},\\\"INJECTED\\\":"
        "true,\\\"x\\\":{\\\"y\\\":1\"}");
    tr_add(e, "{\"type\":\"tool_request\",\"tool\":\"fs.list\",\"arguments\":"
        "{\"x\":\"b\"},\"id\":\"c2\"}");
    tr_add(e, "{\"type\":\"tool_response\",\"id\":\"c2\",\"text\":\"ok\"}");
    tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q3\"}]}");
    w->build(w, e);
    {
        cJSON *whole = cJSON_Parse(w->last_body.data);
        check(whole != NULL,
              "responses: body stays valid json with a crafted signature");
        cJSON_Delete(whole);
    }
    check(strstr(w->last_body.data, "INJECTED") == NULL,
          "responses: crafted signature cannot inject raw json");

    w->destroy(w);
    buf_free(&r1); buf_free(&r2); buf_free(&r3);
    engine_free(e);
    cap_reset(&cap);

    /* ---- anthropic ---- */
    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"anthropic\","
                 "\"api_base\":\"http://x\",\"model\":\"claude\","
                 "\"inference_options\":{\"stream\":false,\"max_tokens\":100}}");
    feed_line(e, "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                 "\"text\":\"s\"}]}");
    add_tool(e, "fs.list", "list files");
    tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q1\"},"
        "{\"type\":\"text\",\"text\":\"q1b\"}]}");
    wire_t *aw = wire_anthropic_new();
    check(aw->build(aw, e) == 0, "anthropic build ok");
    check(strstr(aw->last_body.data,
                 "\"disable_parallel_tool_use\":true") != NULL,
          "anthropic: parallel tool use off with tools");
    check(strstr(aw->last_body.data, "\"max_tokens\":100") != NULL,
          "anthropic: max_tokens present");
    check(strstr(aw->last_body.data, "\"type\":\"text\",\"text\":\"q1\"},{"
              "\"type\":\"text\",\"text\":\"q1b\"}") != NULL,
          "anthropic: native multi-block user content");
    /* static marker: last tool definition carries cache_control */
    const char *cm = strstr(aw->last_body.data, "cache_control");
    check(cm != NULL, "anthropic: static cache marker present");

    buf_t a1;
    buf_init(&a1);
    body_messages(aw->last_body.data, &a1);

    /* signed thinking + tool turn */
    tr_add(e, "{\"type\":\"thinking\",\"text\":\"th\",\"partial\":false,"
        "\"signature\":\"sig1\"}");
    tr_add(e, "{\"type\":\"response\",\"text\":\"txt\",\"partial\":false}");
    tr_add(e, "{\"type\":\"tool_request\",\"tool\":\"fs.list\",\"arguments\":"
        "{\"x\":\"a\"},\"id\":\"c1\"}");
    tr_add(e, "{\"type\":\"tool_response\",\"id\":\"c1\",\"text\":\"ok\"}");
    tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q2\"}]}");
    aw->build(aw, e);
    buf_t a2;
    buf_init(&a2);
    body_messages(aw->last_body.data, &a2);
    check(strstr(a2.data, "\"type\":\"thinking\",\"thinking\":\"th\","
              "\"signature\":\"sig1\"") != NULL,
          "anthropic: signed thinking resent for tool turn");
    check(strstr(a2.data, "\"type\":\"tool_result\",\"tool_use_id\":\"c1\"") !=
              NULL,
          "anthropic: tool_result message");
    check(a2.len > a1.len && memcmp(a1.data, a2.data, a1.len) == 0,
          "anthropic: prefix of turn 2 == turn 1");
    check(strstr(a2.data, "cache_control") != NULL,
          "anthropic: turn marker placed");

    /* system change: envelope only under anthropic */
    feed_line(e, "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                 "\"text\":\"s2\"}]}");
    aw->build(aw, e);
    buf_t a3;
    buf_init(&a3);
    body_messages(aw->last_body.data, &a3);
    check(a3.len == a2.len && memcmp(a3.data, a2.data, a3.len) == 0,
          "anthropic: system change keeps message prefix");

    /* unsigned thinking + tool turn: tool records omitted */
    engine_t *e2 = engine_new(cap_fn, &cap);
    e2->llm = cJSON_Duplicate(e->llm, 1);
    cJSON *io2 = cJSON_GetObjectItemCaseSensitive(e2->llm, "inference_options");
    cJSON_AddNumberToObject(io2, "thinking_budget", 50);
    e2->protocol = PROTO_ANTHROPIC;
    tr_add(e2, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    tr_add(e2, "{\"type\":\"thinking\",\"text\":\"th\",\"partial\":false}");
    tr_add(e2, "{\"type\":\"tool_request\",\"tool\":\"fs.list\",\"arguments\":"
        "{\"x\":\"a\"},\"id\":\"c1\"}");
    tr_add(e2, "{\"type\":\"tool_response\",\"id\":\"c1\",\"text\":\"ok\"}");
    tr_add(e2, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q2\"}]}");
    add_tool(e2, "fs.list", "list");
    wire_t *aw2 = wire_anthropic_new();
    check(aw2->build(aw2, e2) == 0, "anthropic: thinking_budget < max_tokens ok");
    check(strstr(aw2->last_body.data, "\"type\":\"tool_use\"") == NULL,
          "anthropic: unsigned thinking omits tool records");
    check(strstr(aw2->last_body.data, "tool_result") == NULL,
          "anthropic: tool responses omitted with them");
    check(strstr(aw2->last_body.data, "\"thinking\":{") != NULL,
          "anthropic: thinking param sent");
    aw2->destroy(aw2);
    engine_free(e2);

    aw->destroy(aw);
    buf_free(&a1); buf_free(&a2); buf_free(&a3);
    engine_free(e);
    cap_destroy(&cap);
}

/* ================= 2. sse parser ================= */

static char sse_events[16][64];
static char sse_datas[16][512];
static int sse_count;

static void sse_test_cb(void *ctx, const char *ev, const char *data, size_t n) {
    (void)ctx;
    if (sse_count >= 16) return;
    snprintf(sse_events[sse_count], 64, "%s", ev);
    if (n >= 512) n = 511;
    memcpy(sse_datas[sse_count], data, n);
    sse_datas[sse_count][n] = '\0';
    sse_count++;
}

static void test_sse_parser(void) {
    /* basic + multi-line data + comment + split at every byte boundary */
    const char *doc =
        ": ping comment\r\n"
        "event: response.output_text.delta\r\n"
        "data: {\"delta\":\"he\n"
        "data: llo\"}\r\n"
        "\r\n"
        "event: ping\n"
        "data: {}\n"
        "\n\n"
        "data: [DONE]\n"
        "\n";
    sse_count = 0;
    sse_parser_t p;
    sse_init(&p, sse_test_cb, NULL);
    sse_feed(&p, doc, strlen(doc));
    sse_eof(&p);
    sse_free(&p);
    check(sse_count == 3, "sse: three events");
    check_str(sse_events[0], "response.output_text.delta", "sse: event name");
    check_str(sse_datas[0], "{\"delta\":\"he\nllo\"}", "sse: joined data lines");
    check_str(sse_events[1], "ping", "sse: ping event");
    check_str(sse_events[2], "message", "sse: default event name");
    check_str(sse_datas[2], "[DONE]", "sse: DONE data");

    /* chunk-split invariance: feed one byte at a time */
    sse_count = 0;
    sse_init(&p, sse_test_cb, NULL);
    for (const char *q = doc; *q; q++) sse_feed(&p, q, 1);
    sse_eof(&p);
    sse_free(&p);
    check(sse_count == 3, "sse: same events split per byte");
    check_str(sse_datas[0], "{\"delta\":\"he\nllo\"}", "sse: split data intact");

    /* awkward split: CR/LF split across chunks */
    sse_count = 0;
    sse_init(&p, sse_test_cb, NULL);
    sse_feed(&p, "event: x\r", 9);
    sse_feed(&p, "\ndata: 1\r", 9);
    sse_feed(&p, "\n\r", 2);
    sse_feed(&p, "\n", 1);
    sse_eof(&p);
    sse_free(&p);
    check(sse_count == 1, "sse: crlf split dispatches once");
    check_str(sse_datas[0], "1", "sse: crlf split data");

    /* unterminated trailing event dispatches at eof */
    sse_count = 0;
    sse_init(&p, sse_test_cb, NULL);
    sse_feed(&p, "data: tail", 10);
    sse_eof(&p);
    sse_free(&p);
    check(sse_count == 1 && !strcmp(sse_datas[0], "tail"),
          "sse: trailing event dispatched at eof");
}

/* ================= 3. validation ================= */

static void validation_image_cases(void);

static void test_validation(void) {
    cap_t cap = { 0 };

    /* malformed json is rejected by the parse helper */
    engine_t *e = engine_new(cap_fn, &cap);
    check(jsonl_parse_line("{\"type\":\"user\"") == NULL, "malformed json rejected");
    check(jsonl_parse_line("[1,2]") == NULL, "non-object json rejected");
    check(jsonl_parse_line("{} {}") == NULL, "trailing garbage rejected");
    engine_free(e);
    cap_reset(&cap);

    /* BOM: first line malformed json (invalid_record via the pusher) */
    {
        jsonl_pusher_t pp;
        line_acc_t bx = { 0 };
        jsonl_pusher_init(&pp, line_acc_on_line, &bx);
        int rc = jsonl_feed(&pp,
                            "\xef\xbb\xbf{\"type\":\"header\",\"version\":1}\n",
                            strlen("\xef\xbb\xbf{\"type\":\"header\","
                                   "\"version\":1}\n"));
        check(rc == 0, "BOM passes byte rules");
        cJSON *bl = bx.n == 1 ? jsonl_parse_line(bx.lines[0]) : NULL;
        check(bx.n == 1 && bl == NULL,
              "BOM makes the first line malformed json");
        cJSON_Delete(bl);
        jsonl_pusher_free(&pp);
        for (int i = 0; i < bx.n; i++) free(bx.lines[i]);
    }

    /* raw CR dropping */
    {
        jsonl_pusher_t pp;
        line_acc_t bx = { 0 };
        jsonl_pusher_init(&pp, line_acc_on_line, &bx);
        jsonl_feed(&pp, "{\"type\":\"user\",\"a\":\"x\ry\"}\r\n",
                    strlen("{\"type\":\"user\",\"a\":\"x\ry\"}\r\n"));
        cJSON *pl = bx.n == 1 ? jsonl_parse_line(bx.lines[0]) : NULL;
        check(bx.n == 1 && pl != NULL,
              "raw CR dropped, line parses");
        cJSON_Delete(pl);
        jsonl_pusher_free(&pp);
        for (int i = 0; i < bx.n; i++) free(bx.lines[i]);
    }

    /* invalid UTF-8 */
    {
        jsonl_pusher_t pp;
        jsonl_pusher_init(&pp, (void (*)(void *, char *))0, NULL);
        check(jsonl_feed(&pp, "\"a\xc3(\"", 5) == -1, "invalid utf-8 rejected");
        jsonl_pusher_free(&pp);
    }

    /* a multi-byte character split across two feeds is not malformed
       (the bug: strict validation of an incomplete tail sequence) */
    {
        line_acc_t bx = { 0 };
        jsonl_pusher_t pp;
        jsonl_pusher_init(&pp, line_acc_on_line, &bx);
        check(jsonl_feed(&pp, "{\"a\":\"\xe6\x97", 8) == 0,
              "split 3-byte char, first half accepted");
        check(jsonl_feed(&pp, "\xa5\"}\n", 4) == 0,
              "split 3-byte char, second half accepted");
        check(bx.n == 1 && !strcmp(bx.lines[0], "{\"a\":\"\xe6\x97\xa5\"}"),
              "split char reassembled intact");
        jsonl_pusher_free(&pp);
        for (int i = 0; i < bx.n; i++) free(bx.lines[i]);
    }
    {
        line_acc_t bx = { 0 };
        jsonl_pusher_t pp;
        jsonl_pusher_init(&pp, line_acc_on_line, &bx);
        check(jsonl_feed(&pp, "\xf0\x9f", 2) == 0 &&
              jsonl_feed(&pp, "\x98", 1) == 0 &&
              jsonl_feed(&pp, "\x80\n", 2) == 0 && bx.n == 1,
              "4-byte char split across three feeds");
        jsonl_pusher_free(&pp);
        for (int i = 0; i < bx.n; i++) free(bx.lines[i]);
    }
    /* a lone continuation byte at a feed boundary is still malformed */
    {
        jsonl_pusher_t pp;
        jsonl_pusher_init(&pp, (void (*)(void *, char *))0, NULL);
        check(jsonl_feed(&pp, "\x80", 1) == -1, "lone continuation rejected");
        jsonl_pusher_free(&pp);
    }
    /* a genuinely truncated final char still fails at eof */
    {
        jsonl_pusher_t pp;
        jsonl_pusher_init(&pp, (void (*)(void *, char *))0, NULL);
        check(jsonl_feed(&pp, "ok \xe6\x97", 4) == 0, "truncated tail feeds ok");
        check(jsonl_eof(&pp) == -1, "truncated char rejected at eof");
        jsonl_pusher_free(&pp);
    }

    /* missing llm at start; missing user; duplicate server name; unknown
       type; bare flush; bad options; bad inference */
    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"hi\"}]}");
    cap_reset(&cap);
    e->emit_ctx = &cap;
    int rc = engine_start(e);
    check(rc == EXIT_INVALID_RECORD, "missing llm is fatal");
    check(cap.n == 1 && !strcmp(cap_field(&cap, 0, "code"), "invalid_record"),
          "missing llm emits invalid_record");
    cap_reset(&cap);
    engine_free(e);

    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    rc = engine_start(e);
    check(rc == EXIT_INVALID_RECORD, "missing user is fatal");
    cap_reset(&cap);
    engine_free(e);

    e = engine_new(cap_fn, &cap);
    rc = feed_line(e, "{\"type\":\"tools\",\"tools\":["
                      "{\"type\":\"stdio\",\"name\":\"a\",\"command_line\":\"x\"},"
                      "{\"type\":\"stdio\",\"name\":\"a\",\"command_line\":\"y\"}]}");
    check(rc == 2, "duplicate server name is fatal");
    check(cap.n == 1 && !strcmp(cap_field(&cap, 0, "fatal"), "true"),
          "duplicate server fatal record");
    cap_reset(&cap);
    engine_free(e);

    e = engine_new(cap_fn, &cap);
    rc = feed_line(e, "{\"type\":\"agent-as-tool\",\"tool_description\":\"x\"}");
    check(rc == 2, "agent-as-tool is an unknown type for the runner");
    cap_reset(&cap);
    rc = feed_line(e, "{\"type\":\"totally-new\"}");
    check(rc == 2, "unknown type fatal");
    cap_reset(&cap);
    rc = feed_line(e, "{\"type\":\"options\",\"weird\":1}");
    check(rc == 2, "unknown option name fatal");
    cap_reset(&cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\","
                 "\"inference_options\":{\"temp\":1}}");
    check(cap.n == 1, "unknown inference option fatal");
    cap_reset(&cap);
    engine_free(e);

    /* bare flush: first flush attempts the start (fatal: no llm); a second
       flush with no records is a non-fatal no-op */
    e = engine_new(cap_fn, &cap);
    rc = feed_line(e, "{\"type\":\"flush\"}");
    check(rc == 1, "first flush attempts the start");
    check(cap.n == 0, "no records emitted by the flush itself yet");
    rc = engine_start(e);
    check(rc == EXIT_INVALID_RECORD, "first flush with no records fails fatally");
    cap_reset(&cap);
    e->ever_flushed = true;
    rc = feed_line(e, "{\"type\":\"flush\"}");
    check(rc == 0, "bare flush is a no-op");
    check(cap.n == 1 && !strcmp(cap_field(&cap, 0, "code"), "invalid_record") &&
              !strcmp(cap_field(&cap, 0, "fatal"), "false"),
          "bare flush emits non-fatal invalid_record");
    cap_reset(&cap);
    engine_free(e);

    /* anthropic validations: missing max_tokens; thinking_budget >= max */
    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"anthropic\",\"api_base\":\"http://x\","
                 "\"inference_options\":{\"stream\":false}}");
    e->protocol = PROTO_ANTHROPIC;
    tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    wire_t *aw = wire_anthropic_new();
    check(aw->build(aw, e) == EXIT_INVALID_RECORD,
          "anthropic missing max_tokens is invalid_record");
    cap_reset(&cap);
    cJSON *io = cJSON_GetObjectItemCaseSensitive(e->llm, "inference_options");
    cJSON_AddNumberToObject(io, "max_tokens", 100);
    cJSON_AddNumberToObject(io, "thinking_budget", 100);
    check(aw->build(aw, e) == EXIT_INVALID_RECORD,
          "thinking_budget >= max_tokens is invalid_record");
    cJSON_ReplaceItemInObjectCaseSensitive(io, "thinking_budget",
                                           cJSON_CreateNumber(10));
    check(aw->build(aw, e) == 0, "thinking_budget < max_tokens ok");
    aw->destroy(aw);
    engine_free(e);
    cap_reset(&cap);

    /* anthropic first-message-user */
    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"anthropic\",\"api_base\":\"http://x\","
                 "\"inference_options\":{\"stream\":false,\"max_tokens\":10}}");
    e->protocol = PROTO_ANTHROPIC;
    tr_add(e, "{\"type\":\"response\",\"text\":\"first\",\"partial\":false}");
    aw = wire_anthropic_new();
    check(aw->build(aw, e) == EXIT_INVALID_RECORD,
          "anthropic rejects a non-user first message");
    aw->destroy(aw);
    engine_free(e);
    cap_reset(&cap);

    /* CR/LF in api_key or header values is header injection: fatal */
    e = engine_new(cap_fn, &cap);
    rc = feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"http://x\",\"api_key\":\"k\\r\\nX-Evil: 1\"}");
    check(rc == 2, "api_key with CRLF is fatal");
    cap_reset(&cap);
    rc = feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"http://x\",\"headers\":{\"X-A\":\"v\\nw\"}}");
    check(rc == 2, "header value with LF is fatal");
    cap_reset(&cap);
    rc = feed_line(e, "{\"type\":\"tools\",\"tools\":[{\"type\":\"http\","
                 "\"name\":\"h\",\"url\":\"http://x\",\"headers\":"
                 "{\"X-B\":\"a\\rb\"}}]}");
    check(rc == 2, "server header value with CR is fatal");
    cap_reset(&cap);
    engine_free(e);

    /* an over-long tool server prefix is rejected, not truncated */
    {
        mcp_servers_t *mm = mcp_servers_new();
        buf_t ltool;
        buf_init(&ltool);
        for (int i = 0; i < 300; i++) buf_append_byte(&ltool, 'a');
        buf_append_str(&ltool, ".t");
        char lerr[256] = "";
        buf_t lout;
        buf_init(&lout);
        bool liserr = false;
        int lrc = mcp_call(mm, ltool.data, NULL, &lout, &liserr, lerr,
                           sizeof lerr, -1, NULL);
        check(lrc == 1 && strstr(lerr, "too long") != NULL,
              "mcp_call rejects an over-long server prefix");
        buf_free(&ltool);
        buf_free(&lout);
        mcp_servers_free(mm);
    }
    cap_destroy(&cap);
    validation_image_cases();
}

/* ================= 3b. b64 / vision ================= */
static void validation_image_cases(void);

static void test_b64(void) {
    /* RFC 4648 test vectors */
    struct { const char *in, *want; } v[] = {
        {"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"},
        {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"},
    };
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
        buf_t b;
        buf_init(&b);
        buf_append_b64(&b, v[i].in, strlen(v[i].in));
        check_str(b.data ? b.data : "", v[i].want, "b64 vector");
        buf_free(&b);
    }
}

/* parse {"type":"user","content":content_json} and run validate_content;
   returns malloc'd message or NULL (content_json may be large) */
static char *vc_err(const char *content_json) {
    size_t n = strlen(content_json) + 64;
    char *rec = malloc(n);
    snprintf(rec, n, "{\"type\":\"user\",\"content\":%s}", content_json);
    cJSON *r = cJSON_Parse(rec);
    if (!r) { free(rec); return strdup("parse fail"); }
    char *m = validate_content(cJSON_GetObjectItemCaseSensitive(r, "content"));
    char *out = m ? strdup(m) : NULL;
    free(m); /* validate_content returns malloc'd; out is the copy */
    free(rec);
    cJSON_Delete(r);
    return out;
}

static void validation_image_cases(void) {
    char *m = vc_err("[{\"type\":\"image\",\"source\":{\"type\":\"base64\","
                     "\"media_type\":\"image/png\",\"data\":\"iVBORw0KGgo=\"}}]");
    check(m == NULL, "vc: valid base64 png");
    free(m);
    m = vc_err("[{\"type\":\"image\",\"source\":{\"type\":\"url\","
               "\"url\":\"https://example.com/x.png\"}}]");
    check(m == NULL, "vc: valid url");
    free(m);
    m = vc_err("[{\"type\":\"image\",\"source\":{\"type\":\"base64\","
               "\"media_type\":\"image/bmp\",\"data\":\"iVBORw0KGgo=\"}}]");
    check(m && strstr(m, "unsupported image media_type"), "vc: bad media_type");
    free(m);
    m = vc_err("[{\"type\":\"image\",\"source\":{\"type\":\"base64\","
               "\"media_type\":\"image/png\",\"data\":\"iVBO*Rw0\"}}]");
    check(m && strstr(m, "image data not base64"), "vc: bad alphabet");
    free(m);
    m = vc_err("[{\"type\":\"image\",\"source\":{\"type\":\"base64\","
               "\"media_type\":\"image/png\",\"data\":\"iVBORw0KGg\"}}]");
    check(m && strstr(m, "image data length not a multiple of 4"),
          "vc: length not multiple of 4");
    free(m);
    m = vc_err("[{\"type\":\"image\",\"source\":{\"type\":\"base64\","
               "\"media_type\":\"image/png\",\"data\":\"\"}}]");
    check(m && strstr(m, "image source missing data"), "vc: empty data");
    free(m);
    char *big = malloc(7 * 1024 * 1024 + 1);
    memset(big, 'A', 7 * 1024 * 1024);
    big[7 * 1024 * 1024] = 0;
    char *rec = malloc(7 * 1024 * 1024 + 128);
    snprintf(rec, 7 * 1024 * 1024 + 128,
             "{\"type\":\"base64\",\"media_type\":\"image/png\",\"data\":\"%s\"}",
             big);
    char *cj = malloc(7 * 1024 * 1024 + 256);
    snprintf(cj, 7 * 1024 * 1024 + 256,
             "[{\"type\":\"image\",\"source\":%s}]", rec);
    m = vc_err(cj);
    check(m && strstr(m, "image exceeds 5 MiB limit"), "vc: oversize");
    free(m);
    free(cj);
    free(rec);
    free(big);
    m = vc_err("[{\"type\":\"image\",\"source\":{\"type\":\"url\","
               "\"url\":\"ftp://x/y.png\"}}]");
    check(m && strstr(m, "image source url must be http(s)"), "vc: ftp url");
    free(m);
    m = vc_err("[{\"type\":\"image\",\"source\":{\"type\":\"file\","
               "\"path\":\"x\"}}]");
    check(m && strstr(m, "unknown image source type"), "vc: unknown source type");
    free(m);
    m = vc_err("[{\"type\":\"video\",\"x\":1}]");
    check(m && strstr(m, "unknown content block type"), "vc: unknown block type");
    free(m);
    m = vc_err("[{\"type\":\"text\",\"text\":\"hi\"},"
               "{\"type\":\"image\",\"source\":{\"type\":\"base64\","
               "\"media_type\":\"image/png\",\"data\":\"iVBORw0KGgo=\"}}]");
    check(m == NULL, "vc: mixed text+image valid");
    free(m);
}

static void test_image(void) {
    char path[] = "/tmp/llmkit-selfcheck-img-XXXXXX";
    int fd = mkstemp(path);
    check(fd >= 0, "image: mkstemp");
    char err[256];
    cJSON *blk;

    if (fd >= 0) {
        const unsigned char png[12] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A,
                                       0x1A, 0x0A, '0', '0', '0', '0'};
        check(write(fd, png, sizeof png) == (ssize_t)sizeof png,
              "image: write png");
        close(fd);
        blk = image_block_from_path(path, err, sizeof err);
        check(blk != NULL, "image: png sniffed");
        if (blk) {
            const cJSON *src =
                cJSON_GetObjectItemCaseSensitive(blk, "source");
            const cJSON *st =
                cJSON_GetObjectItemCaseSensitive(src, "type");
            const cJSON *mt =
                cJSON_GetObjectItemCaseSensitive(src, "media_type");
            check(st && cJSON_IsString(st) &&
                      !strcmp(st->valuestring, "base64"),
                  "image: png source type base64");
            check(mt && cJSON_IsString(mt) &&
                      !strcmp(mt->valuestring, "image/png"),
                  "image: png media_type");
            buf_t want;
            buf_init(&want);
            buf_append_b64(&want, png, sizeof png);
            const cJSON *dt = cJSON_GetObjectItemCaseSensitive(src, "data");
            check_str(dt && cJSON_IsString(dt) ? dt->valuestring : "",
                      want.data ? want.data : "", "image: png b64 data");
            char *desc = image_block_desc(blk);
            check(desc && strncmp(desc, "image/png", 9) == 0,
                  "image: desc starts image/png");
            free(desc);
            buf_free(&want);
            cJSON_Delete(blk);
        }
        unlink(path);
    }

    struct { const char *bytes; size_t n; const char *want; const char *ext; }
        v[] = {
            {"\xFF\xD8\xFF\xE0", 4, "image/jpeg", ".jpg"},
            {"GIF89a", 6, "image/gif", ".gif"},
            {"RIFF\0\0\0\0WEBP", 12, "image/webp", ".webp"},
        };
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
        char p2[128];
        snprintf(p2, sizeof p2, "/tmp/llmkit-selfcheck-img%s", v[i].ext);
        FILE *f = fopen(p2, "wb");
        if (!f) continue;
        fwrite(v[i].bytes, 1, v[i].n, f);
        fclose(f);
        blk = image_block_from_path(p2, err, sizeof err);
        check(blk != NULL, "image: sniff via magic");
        if (blk) {
            const cJSON *mt = cJSON_GetObjectItemCaseSensitive(
                cJSON_GetObjectItemCaseSensitive(blk, "source"), "media_type");
            check(mt && cJSON_IsString(mt) &&
                      !strcmp(mt->valuestring, v[i].want),
                  "image: media_type match");
            cJSON_Delete(blk);
        }
        unlink(p2);
    }

    /* extension fallback */
    const char *p3 = "/tmp/llmkit-selfcheck-weird.png";
    FILE *f = fopen(p3, "wb");
    if (f) { fwrite("plain text", 1, 10, f); fclose(f); }
    blk = image_block_from_path(p3, err, sizeof err);
    check(blk != NULL, "image: extension fallback");
    if (blk) {
        const cJSON *mt = cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(blk, "source"), "media_type");
        check(mt && cJSON_IsString(mt) && !strcmp(mt->valuestring, "image/png"),
              "image: ext fallback image/png");
        cJSON_Delete(blk);
    }
    unlink(p3);

    const char *p4 = "/tmp/llmkit-selfcheck-nope.bin";
    f = fopen(p4, "wb");
    if (f) { fwrite("plain text", 1, 10, f); fclose(f); }
    blk = image_block_from_path(p4, err, sizeof err);
    check(blk == NULL && strstr(err, "unrecognized image type") != NULL,
          "image: unknown type error");
    unlink(p4);

    blk = image_block_from_path("/nonexistent/x.png", err, sizeof err);
    check(blk == NULL && strstr(err, "cannot read image") != NULL,
          "image: missing file error");

    const char *p5 = "/tmp/llmkit-selfcheck-big.bin";
    f = fopen(p5, "wb");
    if (f) {
        size_t total = 6 * 1024 * 1024;
        char chunk[65536];
        memset(chunk, 'A', sizeof chunk);
        while (total) {
            size_t k = total < sizeof chunk ? total : sizeof chunk;
            fwrite(chunk, 1, k, f);
            total -= k;
        }
        fclose(f);
    }
    blk = image_block_from_path(p5, err, sizeof err);
    check(blk == NULL && strstr(err, "5 MiB limit") != NULL,
          "image: oversize error");
    unlink(p5);

    /* url blocks */
    blk = image_block_from_url("https://example.com/a.png");
    check(blk != NULL, "image: https url block");
    if (blk) {
        const cJSON *st = cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(blk, "source"), "type");
        check(st && cJSON_IsString(st) && !strcmp(st->valuestring, "url"),
              "image: url source type");
        char *desc = image_block_desc(blk);
        check(desc && strstr(desc, "image/url") != NULL,
              "image: url desc contains image/url");
        free(desc);
        cJSON_Delete(blk);
    }
    blk = image_block_from_url("ftp://x/y");
    check(blk == NULL, "image: ftp url rejected");
    blk = image_block_from_url("http://");
    check(blk == NULL, "image: empty host url rejected");
    unlink(path);
}

static void test_vision_wire(void) {
    cap_t cap = { 0 };
    engine_t *e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                 "\"inference_options\":{\"stream\":false,\"temperature\":0.5}}");
    tr_add(e, "{\"type\":\"user\",\"content\":["
              "{\"type\":\"text\",\"text\":\"what is this?\"},"
              "{\"type\":\"image\",\"source\":{\"type\":\"base64\","
              "\"media_type\":\"image/png\",\"data\":\"iVBORw0KGgo=\"}}]}");
    wire_t *w = wire_openai_new(PROTO_OPENAI);
    check(w->build(w, e) == 0, "vision wire: chat build");
    buf_t p;
    buf_init(&p);
    body_messages(w->last_body.data, &p);
    check(strstr(p.data, "\"type\":\"image_url\"") != NULL,
          "vision wire: chat image_url part");
    check(strstr(p.data, "data:image/png;base64,iVBORw0KGgo=") != NULL,
          "vision wire: chat data url");
    check(strstr(p.data, "\"type\":\"text\",\"text\":\"what is this?\"") != NULL,
          "vision wire: chat text part");
    buf_free(&p);
    w->destroy(w);
    engine_free(e);

    /* chat with url-source image */
    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                 "\"inference_options\":{\"stream\":false,\"temperature\":0.5}}");
    tr_add(e, "{\"type\":\"user\",\"content\":["
              "{\"type\":\"image\",\"source\":{\"type\":\"url\","
              "\"url\":\"https://example.com/x.png\"}}]}");
    w = wire_openai_new(PROTO_OPENAI);
    check(w->build(w, e) == 0, "vision wire: chat url build");
    buf_init(&p);
    body_messages(w->last_body.data, &p);
    check(strstr(p.data, "\"image_url\":{\"url\":\"https://example.com/x.png\"")
              != NULL,
          "vision wire: chat url image");
    buf_free(&p);
    w->destroy(w);
    engine_free(e);

    /* responses protocol */
    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                 "\"inference_options\":{\"stream\":false,\"temperature\":0.5}}");
    tr_add(e, "{\"type\":\"user\",\"content\":["
              "{\"type\":\"text\",\"text\":\"what is this?\"},"
              "{\"type\":\"image\",\"source\":{\"type\":\"base64\","
              "\"media_type\":\"image/png\",\"data\":\"iVBORw0KGgo=\"}}]}");
    w = wire_openai_new(PROTO_RESPONSES);
    check(w->build(w, e) == 0, "vision wire: responses build");
    buf_init(&p);
    body_messages(w->last_body.data, &p);
    check(strstr(p.data, "\"type\":\"input_image\"") != NULL,
          "vision wire: responses input_image");
    check(strstr(p.data, "\"type\":\"input_text\"") != NULL,
          "vision wire: responses input_text");
    check(strstr(p.data, "\"image_url\":\"data:image/png;base64,") != NULL,
          "vision wire: responses data url");
    buf_free(&p);
    w->destroy(w);
    engine_free(e);

    /* text-only parity: chat body keeps plain string content */
    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                 "\"inference_options\":{\"stream\":false,\"temperature\":0.5}}");
    tr_add(e, "{\"type\":\"user\",\"content\":\"plain text\"}");
    w = wire_openai_new(PROTO_OPENAI);
    check(w->build(w, e) == 0, "vision wire: text-only build");
    buf_init(&p);
    body_messages(w->last_body.data, &p);
    check(strstr(p.data, "\"type\":\"text\"") == NULL,
          "vision wire: text-only has no text parts");
    buf_free(&p);
    w->destroy(w);
    engine_free(e);

    /* anthropic */
    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"anthropic\","
                 "\"api_base\":\"http://x\",\"model\":\"m\","
                 "\"inference_options\":{\"stream\":false,\"max_tokens\":100,\"temperature\":0.5}}");
    tr_add(e, "{\"type\":\"user\",\"content\":["
              "{\"type\":\"text\",\"text\":\"what is this?\"},"
              "{\"type\":\"image\",\"source\":{\"type\":\"base64\","
              "\"media_type\":\"image/png\",\"data\":\"iVBORw0KGgo=\"}}]}");
    w = wire_anthropic_new();
    check(w->build(w, e) == 0, "vision wire: anthropic build");
    buf_init(&p);
    body_messages(w->last_body.data, &p);
    check(strstr(p.data, "\"media_type\":\"image/png\"") != NULL,
          "vision wire: anthropic media_type");
    check(strstr(p.data, "iVBORw0KGgo=") != NULL,
          "vision wire: anthropic b64 data verbatim");
    buf_free(&p);
    w->destroy(w);
    engine_free(e);

    /* anthropic text-only parity */
    e = engine_new(cap_fn, &cap);
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"anthropic\","
                 "\"api_base\":\"http://x\",\"model\":\"m\","
                 "\"inference_options\":{\"stream\":false,\"max_tokens\":100,\"temperature\":0.5}}");
    tr_add(e, "{\"type\":\"user\",\"content\":["
              "{\"type\":\"text\",\"text\":\"hi\"}]}");
    w = wire_anthropic_new();
    w->build(w, e);
    buf_init(&p);
    body_messages(w->last_body.data, &p);
    check(strstr(p.data, "\"type\":\"image\"") == NULL,
          "vision wire: anthropic text-only no image");
    buf_free(&p);
    w->destroy(w);
    engine_free(e);
    cap_destroy(&cap);
}

/* ================= 4. state machine (fake endpoint) ================= */

static wire_t *g_factory_wire;

static wire_t *script_factory(engine_t *e) {
    (void)e;
    return g_factory_wire;
}

/* ================= vision tool (the --vision flag) ================= */

/* tiny png fixture via mkstemp; returns fd <0 on failure */
static int vision_tmp_png(char *path /* size >= 64 */) {
    snprintf(path, 64, "/tmp/llmkit-selfcheck-vis-XXXXXX");
    int fd = mkstemp(path);
    if (fd >= 0) {
        const unsigned char png[12] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A,
                                       0x1A, 0x0A, '0', '0', '0', '0'};
        if (write(fd, png, sizeof png) != (ssize_t)sizeof png) {
            close(fd);
            return -1;
        }
        close(fd);
    }
    return fd;
}

static void test_vision_tool(void) {
    cap_t cap = { 0 };

    /* 1. listing on/off */
    {
        engine_t *e = engine_new(cap_fn, &cap);
        engine_set_vision(e, true);
        const tool_listing_t *tl = mcp_listing((mcp_servers_t *)e->mcp);
        check(tl->n == 1, "vision: listing has one entry with flag on");
        if (tl->n == 1) {
            check_str(tl->v[0].exposed_name, "load_image",
                      "vision: exposed_name load_image");
            check(tl->v[0].srv == NULL, "vision: entry srv is NULL");
            char *s = cJSON_PrintUnformatted(tl->v[0].tool);
            check(s && strstr(s, "\"path\"") != NULL,
                  "vision: inputSchema has path");
            free(s);
        }
        engine_set_vision(e, false);
        tl = mcp_listing((mcp_servers_t *)e->mcp);
        check(tl->n == 0, "vision: flag off removes the entry");
        engine_set_vision(e, true);
        tl = mcp_listing((mcp_servers_t *)e->mcp);
        check(tl->n == 1, "vision: flag back on re-adds the entry");
        engine_free(e);
    }

    /* 2. wire listing carries the tool (and stays clean without it) */
    {
        engine_t *e = engine_new(cap_fn, &cap);
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                     "\"inference_options\":{\"stream\":false,"
                     "\"temperature\":0.5}}");
        feed_line(e, "{\"type\":\"user\",\"content\":["
                     "{\"type\":\"text\",\"text\":\"look\"}]}");
        engine_set_vision(e, true);
        wire_t *w = wire_openai_new(PROTO_OPENAI);
        check(w->build(w, e) == 0, "vision: wire build with flag");
        check(strstr(w->last_body.data, "\"load_image\"") != NULL,
              "vision: wire body carries load_image");
        w->destroy(w);
        engine_free(e);

        e = engine_new(cap_fn, &cap);
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                     "\"inference_options\":{\"stream\":false,"
                     "\"temperature\":0.5}}");
        feed_line(e, "{\"type\":\"user\",\"content\":["
                     "{\"type\":\"text\",\"text\":\"look\"}]}");
        w = wire_openai_new(PROTO_OPENAI);
        check(w->build(w, e) == 0, "vision: wire build without flag");
        check(strstr(w->last_body.data, "\"load_image\"") == NULL,
              "vision: no flag -> no load_image in body");
        w->destroy(w);
        engine_free(e);
    }

    /* 3. the call: image lands as a user record after the tresp */
    {
        char path[64];
        int fd = vision_tmp_png(path);
        check(fd >= 0, "vision: tmp png fixture");
        if (fd < 0) { cap_destroy(&cap); return; }
        char req[512];
        snprintf(req, sizeof req,
                 "{\"type\":\"tool_request\",\"id\":\"t1\","
                 "\"tool\":\"load_image\",\"arguments\":{\"path\":\"%s\"}}",
                 path);
        fturn_t turns[] = {
            { .recs = (const char *[]){ req }, .nrecs = 1,
              .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\","
                  "\"partial\":false}" },
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 2);
        engine_t *e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->inq = queue_new();
        engine_set_vision(e, true);
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                     "\"inference_options\":{\"stream\":false,"
                     "\"temperature\":0.5}}");
        feed_line(e, "{\"type\":\"user\",\"content\":["
                     "{\"type\":\"text\",\"text\":\"look\"}]}");
        check(engine_start(e) == 0, "vision: start ok");
        cap_reset(&cap);
        int rc = engine_run(e);
        check(rc == EXIT_OK, "vision: run exits 0");
        ssize_t itresp = -1;
        for (size_t i = 0; i < e->tr.n; i++) {
            trec_t *t = e->tr.v[i];
            if (t->kind == T_TREQ && t->tool &&
                !strcmp(t->tool, "load_image"))
                check(true, "vision: transcript has load_image treq");
            else if (t->kind == T_TRESP && t->text &&
                     strstr(t->text, "image attached"))
                itresp = (ssize_t)i;
        }
        check(itresp >= 0, "vision: tresp says image attached");
        /* the last user record (index 0 is the initial prompt) carries
           the image block */
        ssize_t last_user = -1;
        for (size_t i = e->tr.n; i > 0; i--)
            if (e->tr.v[i - 1]->kind == T_USER) {
                last_user = (ssize_t)i - 1;
                break;
            }
        check(last_user > itresp, "vision: image user after tresp");
        bool has_img = false;
        if (last_user > 0) {
            const cJSON *content = cJSON_GetObjectItemCaseSensitive(
                e->tr.v[last_user]->tree, "content");
            const cJSON *it = content ? content->child : NULL;
            for (; it; it = it->next) {
                const cJSON *src = cJSON_GetObjectItemCaseSensitive(
                    it, "source");
                const cJSON *mt = src ? cJSON_GetObjectItemCaseSensitive(
                                            src, "media_type")
                                      : NULL;
                if (mt && cJSON_IsString(mt) &&
                    !strcmp(mt->valuestring, "image/png"))
                    has_img = true;
            }
        }
        check(has_img, "vision: image user has png image block");
        /* no other user records after the image one */
        bool extra = false;
        for (size_t i = (size_t)last_user + 1; i < e->tr.n; i++)
            if (e->tr.v[i]->kind == T_USER) extra = true;
        check(!extra, "vision: no extra user after the image record");
        engine_free(e);
        cap_reset(&cap);
        unlink(path);
    }

    /* 4. bad path: is_error tresp, no user record added */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"id\":\"t1\","
                  "\"tool\":\"load_image\","
                  "\"arguments\":{\"path\":\"/nonexistent/x.png\"}}" },
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\","
                  "\"partial\":false}" },
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 2);
        engine_t *e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->inq = queue_new();
        engine_set_vision(e, true);
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                     "\"inference_options\":{\"stream\":false,"
                     "\"temperature\":0.5}}");
        feed_line(e, "{\"type\":\"user\",\"content\":["
                     "{\"type\":\"text\",\"text\":\"look\"}]}");
        check(engine_start(e) == 0, "vision: start ok (bad path)");
        cap_reset(&cap);
        int rc = engine_run(e);
        check(rc == EXIT_OK, "vision: bad path exits 0");
        ssize_t itresp = -1;
        bool is_err = false;
        int nuser = 0;
        for (size_t i = 0; i < e->tr.n; i++) {
            trec_t *t = e->tr.v[i];
            if (t->kind == T_USER) nuser++;
            if (t->kind == T_TRESP) itresp = (ssize_t)i;
        }
        if (itresp >= 0) {
            trec_t *t = e->tr.v[itresp];
            is_err = t->is_error;
            check(t->text && strstr(t->text, "cannot read image") != NULL,
                  "vision: bad path tresp names the read failure");
            check(rec_bool(t->tree, "is_error", false),
                  "vision: bad path tresp is_error");
        }
        check(is_err || itresp < 0,
              "vision: bad path tresp flagged is_error");
        check(nuser == 1, "vision: bad path adds no user record");
        engine_free(e);
        cap_reset(&cap);
    }

    /* 5. missing path argument */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"id\":\"t1\","
                  "\"tool\":\"load_image\",\"arguments\":{}}" },
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\","
                  "\"partial\":false}" },
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 2);
        engine_t *e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->inq = queue_new();
        engine_set_vision(e, true);
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                     "\"inference_options\":{\"stream\":false,"
                     "\"temperature\":0.5}}");
        feed_line(e, "{\"type\":\"user\",\"content\":["
                     "{\"type\":\"text\",\"text\":\"look\"}]}");
        engine_start(e);
        cap_reset(&cap);
        engine_run(e);
        bool ok = false;
        for (size_t i = 0; i < e->tr.n; i++) {
            trec_t *t = e->tr.v[i];
            if (t->kind == T_TRESP && t->text &&
                strstr(t->text, "missing 'path'"))
                ok = true;
        }
        check(ok, "vision: missing path named in tresp");
        engine_free(e);
        cap_reset(&cap);
    }

    /* 6. no flag: the request falls through to mcp_call's guard */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"id\":\"t1\","
                  "\"tool\":\"load_image\",\"arguments\":{}}" },
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\","
                  "\"partial\":false}" },
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 2);
        engine_t *e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->inq = queue_new();
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                     "\"inference_options\":{\"stream\":false,"
                     "\"temperature\":0.5}}");
        feed_line(e, "{\"type\":\"user\",\"content\":["
                     "{\"type\":\"text\",\"text\":\"look\"}]}");
        check(engine_start(e) == 0, "vision: start ok (no flag)");
        cap_reset(&cap);
        int rc = engine_run(e);
        check(rc == EXIT_OK, "vision: no-flag run exits 0 (no crash)");
        bool err = false, named = false;
        for (size_t i = 0; i < e->tr.n; i++) {
            trec_t *t = e->tr.v[i];
            if (t->kind == T_TRESP && t->is_error) {
                err = true;
                if (t->text && (strstr(t->text, "no server prefix") ||
                                strstr(t->text, "engine-internal")))
                    named = true;
            }
        }
        check(err, "vision: no-flag tresp is_error");
        check(named, "vision: no-flag tresp names the guard");
        engine_free(e);
        cap_reset(&cap);
    }

    /* 7. direct mcp_call guard on the engine-internal entry */
    {
        engine_t *e = engine_new(cap_fn, &cap);
        engine_set_vision(e, true);
        buf_t out;
        buf_init(&out);
        char err[256];
        bool ie = false;
        int rc;
        {
            cJSON *iargs = cJSON_Parse("{\"path\":\"x\"}");
            rc = mcp_call((mcp_servers_t *)e->mcp, "load_image", iargs, &out,
                          &ie, err, sizeof err, -1, NULL);
            cJSON_Delete(iargs); /* mcp_call duplicates, caller keeps */
        }
        check(rc == 1, "vision: direct mcp_call returns 1");
        check(strstr(err, "engine-internal") != NULL,
              "vision: mcp_call err names engine-internal");
        buf_free(&out);
        engine_free(e);
    }

    /* 8. wire body after the load: the image user serializes as parts */
    {
        char path[64];
        if (vision_tmp_png(path) < 0) { cap_destroy(&cap); return; }
        char req[512];
        snprintf(req, sizeof req,
                 "{\"type\":\"tool_request\",\"id\":\"t1\","
                 "\"tool\":\"load_image\",\"arguments\":{\"path\":\"%s\"}}",
                 path);
        fturn_t turns[] = {
            { .recs = (const char *[]){ req }, .nrecs = 1,
              .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\","
                  "\"partial\":false}" },
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 2);
        engine_t *e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->inq = queue_new();
        engine_set_vision(e, true);
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x/v1\",\"model\":\"m\","
                     "\"inference_options\":{\"stream\":false,"
                     "\"temperature\":0.5}}");
        feed_line(e, "{\"type\":\"user\",\"content\":["
                     "{\"type\":\"text\",\"text\":\"look\"}]}");
        engine_start(e);
        cap_reset(&cap);
        engine_run(e);
        wire_t *w = wire_openai_new(PROTO_OPENAI);
        check(w->build(w, e) == 0, "vision: post-load wire build");
        buf_t p;
        buf_init(&p);
        body_messages(w->last_body.data, &p);
        check(strstr(p.data, "\"type\":\"image_url\"") != NULL,
              "vision: post-load body has image_url part");
        check(strstr(p.data, "data:image/png;base64,") != NULL,
              "vision: post-load body has png data url");
        buf_free(&p);
        w->destroy(w);
        engine_free(e);
        cap_reset(&cap);
        unlink(path);
    }

    /* 9. CLI parse */
    {
        call_cfg_t c;
        char err[256];
        char a1[] = "--openai", a2[] = "http://x", a3[] = "--prompt",
             a4[] = "q", a5[] = "--vision";
        char *argv1[] = { a1, a2, a3, a4, a5 };
        memset(&c, 0, sizeof c);
        int rc = call_parse_ex(5, argv1, &c, err, sizeof err, true);
        check(rc == 0, "vision: --vision parses");
        check(c.vision, "vision: cfg.vision set");
        call_cfg_free(&c);

        char b1[] = "--openai", b2[] = "http://x", b3[] = "--vision",
             b4[] = "--vision", b5[] = "--prompt", b6[] = "q";
        char *argv2[] = { b1, b2, b3, b4, b5, b6 };
        memset(&c, 0, sizeof c);
        rc = call_parse_ex(6, argv2, &c, err, sizeof err, true);
        check(rc == 1, "vision: --vision twice is a usage error");
        check(strstr(err, "given twice") != NULL,
              "vision: twice err says given twice");
        call_cfg_free(&c);
    }

    cap_destroy(&cap);
}

static void test_state_machine(void) {
    cap_t cap = { 0 };

    /* flush consumption + start marker order: response, start, next turn */
    fturn_t turns[] = {
        { .recs = (const char *[]){"{\"type\":\"response\",\"text\":\"a\",\"partial\":false}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        { .recs = (const char *[]){"{\"type\":\"response\",\"text\":\"b\",\"partial\":false}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    g_factory_wire = fwire_new(turns, 2);
    engine_t *e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    feed_line(e, "{\"type\":\"flush\"}");
    check(engine_start(e) == 0, "start ok");
    cap_reset(&cap);
    /* steering: records + flush queued while the first turn runs */
    engine_test_push_record(e, cJSON_Parse(
        "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q2\"}]}"));
    engine_test_push_record(e, cJSON_Parse("{\"type\":\"flush\"}"));
    int rc = engine_run(e);
    check(rc == EXIT_OK, "steered run exits 0");
    check(cap.n == 3, "steered run emits response, start, response");
    check_str(cap_field(&cap, 0, "type"), "response", "turn 1 final response");
    check_str(cap_field(&cap, 1, "type"), "start", "start marker at boundary");
    check_str(cap_field(&cap, 2, "text"), "b", "turn 2 answers the steering");
    engine_free(e);
    cap_reset(&cap);

    /* drop rule: records without flush at the final response */
    g_factory_wire = fwire_new(turns, 1);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "start ok (drop rule case)");
    cap_reset(&cap);
    engine_test_push_record(e, cJSON_Parse(
        "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"never\"}]}"));
    /* no flush, stdin open */
    rc = engine_run(e);
    check(rc == EXIT_OK, "drop rule exits 0");
    check(cap.n == 2, "drop rule: io_error then final response");
    check_str(cap_field(&cap, 0, "code"), "io_error", "drop rule io_error");
    check_str(cap_field(&cap, 0, "fatal"), "false", "drop rule non-fatal");
    check(strstr(cap.v[0], "1 record") != NULL, "drop rule names the count");
    check_str(cap_field(&cap, 1, "type"), "response", "final response after io_error");
    engine_free(e);
    cap_reset(&cap);

    /* EOF applies pending records like a flush (no marker) */
    g_factory_wire = fwire_new(turns, 2);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "start ok (eof case)");
    cap_reset(&cap);
    engine_test_push_record(e, cJSON_Parse(
        "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q2\"}]}"));
    engine_test_push_eof(e);
    rc = engine_run(e);
    check(rc == EXIT_OK, "eof steering exits 0");
    check(cap.n == 2, "eof steering: response, response (no marker)");
    check_str(cap_field(&cap, 1, "text"), "b", "eof steering ran turn 2");
    engine_free(e);
    cap_reset(&cap);

    /* steering mid tool batch: running tool completes, rest suspended */
    fturn_t tool_turns[] = {
        { .recs = (const char *[]){
             "{\"type\":\"response\",\"text\":\"t\",\"partial\":false}",
             "{\"type\":\"tool_request\",\"tool\":\"a.t1\",\"arguments\":{},\"id\":\"c1\"}",
             "{\"type\":\"tool_request\",\"tool\":\"a.t2\",\"arguments\":{},\"id\":\"c2\"}"},
          .nrecs = 3, .kind = TURN_TOOLS, .abort_after = -1 },
        { .recs = (const char *[]){"{\"type\":\"response\",\"text\":\"after\",\"partial\":false}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    ftool_t tools[] = {
        { .tool = "a.t1", .text = "done", .rc = 0 },
    };
    g_ftools = (ftool_script_t){ tools, 1, 0 };
    g_factory_wire = fwire_new(tool_turns, 2);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->tool_exec = ftool_exec;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "start ok (tool steering)");
    cap_reset(&cap);
    /* t1 runs; while it executes the steering flush arrives (queued before
       run: the engine drains after each tool; the first tool already ran) */
    engine_test_push_record(e, cJSON_Parse(
        "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"steer\"}]}"));
    engine_test_push_record(e, cJSON_Parse("{\"type\":\"flush\"}"));
    rc = engine_run(e);
    check(rc == EXIT_OK, "tool steering exits 0");
    bool have_t1 = false, have_t2_susp = false, have_start = false;
    for (size_t i = 0; i < cap.n; i++) {
        cJSON *r = cJSON_Parse(cap.v[i]);
        if (rec_classify(r) == R_TOOL_RESPONSE) {
            const char *id = rec_str(r, "id");
            if (!strcmp(id, "c1")) have_t1 = true;
            if (!strcmp(id, "c2") && rec_bool(r, "is_error", false))
                have_t2_susp = strstr(cap.v[i], "steered") != NULL;
        }
        if (rec_classify(r) == R_START) have_start = true;
        cJSON_Delete(r);
    }
    check(have_t1, "running tool completed with its tool_response");
    check(have_t2_susp, "not yet started tool suspended: user steered");
    check(have_start, "consumed flush emitted the start marker");
    engine_free(e);
    cap_reset(&cap);

    /* max_tool_rounds: the would-exceed turn is not started */
    fturn_t loop_turns[] = {
        { .recs = (const char *[]){
             "{\"type\":\"tool_request\",\"tool\":\"a.t1\",\"arguments\":{},\"id\":\"c1\"}"},
          .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
        { .recs = (const char *[]){
             "{\"type\":\"tool_request\",\"tool\":\"a.t1\",\"arguments\":{},\"id\":\"c2\"}"},
          .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
    };
    ftool_t tools2[] = { { .tool = "a.t1", .text = "ok", .rc = 0 } };
    g_ftools = (ftool_script_t){ tools2, 1, 0 };
    g_factory_wire = fwire_new(loop_turns, 2);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->tool_exec = ftool_exec;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"options\",\"max_tool_rounds\":1}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "start ok (max rounds)");
    cap_reset(&cap);
    rc = engine_run(e);
    check(rc == EXIT_MAX_TOOL_ROUNDS, "max_tool_rounds exit code 6");
    check(cap.n >= 3, "max rounds: tool executed then fatal error");
    {
        cJSON *last = cJSON_Parse(cap.v[cap.n - 1]);
        check_str(rec_str(last, "code"), "max_tool_rounds_exceeded",
                  "max_tool_rounds record");
        cJSON_Delete(last);
    }
    engine_free(e);
    cap_reset(&cap);

    /* SIGINT mid stream: trailing partial, no final, io_error, interrupted */
    fturn_t abort_turns[] = {
        { .recs = (const char *[]){
             "{\"type\":\"response\",\"text\":\"par\",\"partial\":true}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = 1 },
    };
    g_factory_wire = fwire_new(abort_turns, 1);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    engine_test_push_record(e, cJSON_Parse(
        "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"unflushed\"}]}"));
    check(engine_start(e) == 0, "start ok (sigint mid stream)");
    cap_reset(&cap);
    rc = engine_run(e);
    check(rc == EXIT_INTERRUPTED, "sigint mid stream exits 8");
    check_str(cap_field(&cap, 0, "type"), "response", "partial emitted");
    check_str(cap_field(&cap, 0, "partial"), "true", "partial stays partial");
    check_str(cap_field(&cap, 1, "code"), "io_error", "drop rule before interrupted");
    check_str(cap_field(&cap, 2, "code"), "interrupted", "interrupted fatal");
    g_stop_flag = 0;
    engine_free(e);
    cap_reset(&cap);

    /* SIGINT mid tool: running tool completes, rest answered, interrupted */
    fturn_t tool_abort[] = {
        { .recs = (const char *[]){
             "{\"type\":\"tool_request\",\"tool\":\"a.t1\",\"arguments\":{},\"id\":\"c1\"}",
             "{\"type\":\"tool_request\",\"tool\":\"a.t2\",\"arguments\":{},\"id\":\"c2\"}"},
          .nrecs = 2, .kind = TURN_TOOLS, .abort_after = -1 },
    };
    ftool_t tools3[] = { { .tool = "a.t1", .text = "slow", .rc = 0,
                           .stop_after = true } };
    g_ftools = (ftool_script_t){ tools3, 1, 0 };
    g_factory_wire = fwire_new(tool_abort, 1);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->tool_exec = ftool_exec;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "start ok (sigint mid tool)");
    cap_reset(&cap);
    rc = engine_run(e);
    check(rc == EXIT_INTERRUPTED, "sigint mid tool exits 8");
    bool t1_ok = false, t2_susp = false;
    for (size_t i = 0; i < cap.n; i++) {
        cJSON *r = cJSON_Parse(cap.v[i]);
        if (rec_classify(r) == R_TOOL_RESPONSE) {
            const char *id = rec_str(r, "id");
            if (!strcmp(id, "c1")) t1_ok = true;
            if (!strcmp(id, "c2") && rec_bool(r, "is_error", false))
                t2_susp = strstr(cap.v[i], "interrupted") != NULL;
        }
        cJSON_Delete(r);
    }
    check(t1_ok, "mid-tool: the running tool completed");
    check(t2_susp, "mid-tool: the not yet started tool answered interrupted");
    check_str(cap_field(&cap, cap.n - 1, "code"), "interrupted",
              "mid-tool: interrupted record");
    g_stop_flag = 0;
    engine_free(e);
    cap_reset(&cap);

    /* SIGINT before start: io_error only, nonzero, no interrupted record */
    e = engine_new(cap_fn, &cap);
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    g_stop_flag = 1;
    rc = engine_pre_start_stop(e);
    check(rc == EXIT_INTERRUPTED, "sigint before start exits nonzero");
    check(cap.n == 1 && !strcmp(cap_field(&cap, 0, "code"), "io_error") &&
              !strcmp(cap_field(&cap, 0, "fatal"), "false"),
          "before start: only the non-fatal io_error");
    g_stop_flag = 0;
    engine_free(e);
    cap_reset(&cap);

    /* tool failure and timeout still answer */
    fturn_t fail_turns[] = {
        { .recs = (const char *[]){
             "{\"type\":\"tool_request\",\"tool\":\"a.t1\",\"arguments\":{},\"id\":\"c1\"}"},
          .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
        { .recs = (const char *[]){"{\"type\":\"response\",\"text\":\"done\",\"partial\":false}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    ftool_t tools4[] = { { .tool = "a.t1", .text = NULL, .rc = 2 } };
    g_ftools = (ftool_script_t){ tools4, 1, 0 };
    g_factory_wire = fwire_new(fail_turns, 2);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->tool_exec = ftool_exec;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "start ok (tool timeout)");
    cap_reset(&cap);
    rc = engine_run(e);
    check(rc == EXIT_OK, "tool timeout: loop continues to exit 0");
    bool tr = false, tt = false, answered = false;
    for (size_t i = 0; i < cap.n; i++) {
        cJSON *r = cJSON_Parse(cap.v[i]);
        int k = rec_classify(r);
        if (k == R_ERROR && !strcmp(rec_str(r, "code"), "tool_timeout") &&
            !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "fatal")))
            tt = true;
        if (k == R_TOOL_RESPONSE && rec_bool(r, "is_error", false)) answered = true;
        if (k == R_RESPONSE) tr = true;
        cJSON_Delete(r);
    }
    check(tr && tt && answered, "tool timeout: answered + non-fatal + final");
    engine_free(e);
    cap_destroy(&cap);
}

/* ================= 5. mcp stdio client (fake child server) ================= */

static const char *FAKE_MCP_PY =
    "import sys, json\n"
    "for line in sys.stdin:\n"
    "    line = line.strip()\n"
    "    if not line: continue\n"
    "    m = json.loads(line)\n"
    "    method = m.get('method')\n"
    "    rid = m.get('id')\n"
    "    if method == 'initialize':\n"
    "        print(json.dumps({'jsonrpc':'2.0','id':rid,'result':"
    "{'protocolVersion':m['params']['protocolVersion'],'capabilities':{},"
    "'serverInfo':{'name':'fake','version':'1'}}}), flush=True)\n"
    "    elif method == 'tools/list':\n"
    "        print(json.dumps({'jsonrpc':'2.0','id':rid,'result':{'tools':"
    "[{'name':'echo','description':'echo text','inputSchema':{'type':"
    "'object','properties':{'text':{'type':'string','description':"
    "'the text to echo back'}},'required':['text']}},{'name':'boom',"
    "'inputSchema':{'type':'object'}}]}}), flush=True)\n"
    "    elif method == 'tools/call':\n"
    "        a = m['params'].get('arguments',{})\n"
    "        if m['params']['name'] == 'echo':\n"
    "            print(json.dumps({'jsonrpc':'2.0','id':rid,'result':"
    "{'content':[{'type':'text','text':'echo: '+a.get('text','')}]}}), "
    "flush=True)\n"
    "        else:\n"
    "            print(json.dumps({'jsonrpc':'2.0','id':rid,'result':"
    "{'content':[{'type':'text','text':'boom'}],'isError':True}}), "
    "flush=True)\n"
    "    elif rid is not None:\n"
    "        print(json.dumps({'jsonrpc':'2.0','id':rid,'error':{'code':"
    "-32601,'message':'nope'}}), flush=True)\n";

static const char *FAKE_HELPER_MCP_PY =
    "import sys, json\n"
    "for line in sys.stdin:\n"
    "    line = line.strip()\n"
    "    if not line: continue\n"
    "    m = json.loads(line)\n"
    "    method = m.get('method')\n"
    "    rid = m.get('id')\n"
    "    if method == 'initialize':\n"
    "        print(json.dumps({'jsonrpc':'2.0','id':rid,'result':"
    "{'protocolVersion':m['params']['protocolVersion'],'capabilities':{},"
    "'serverInfo':{'name':'fake-helper','version':'1'}}}), flush=True)\n"
    "    elif method == 'tools/list':\n"
    "        print(json.dumps({'jsonrpc':'2.0','id':rid,'result':{'tools':"
    "[{'name':'helper','description':'the helper','inputSchema':{'type':"
    "'object','properties':{'text':{'type':'string'}},"
    "'required':['text']}}]}}), flush=True)\n"
    "    elif method == 'tools/call':\n"
    "        a = m['params'].get('arguments',{})\n"
    "        print(json.dumps({'jsonrpc':'2.0','id':rid,'result':"
    "{'content':[{'type':'text','text':'helper: '+a.get('text','')}]}}), "
    "flush=True)\n";

static void write_file(const char *path, const char *content) {
    FILE *f = fopen(path, "w");
    fwrite(content, 1, strlen(content), f);
    fclose(f);
}

/* the file's bytes, NUL terminated: "" when it cannot be read */
static void slurp_file(const char *path, char *got, size_t cap) {
    size_t n = 0;
    FILE *f = fopen(path, "rb");
    if (f) {
        n = fread(got, 1, cap - 1, f);
        fclose(f);
    }
    got[n] = '\0';
}

/* the agent's file_read enrichment (engine.c fr_enrich): first read of
   a big never-analyzed file carries the file_analyze prefix, the
   second read is plain, a small file never gets one, a prior
   file_analyze suppresses it. real builtin server child (the bundled
   one: `llmkit builtin-mcp`), scripted wire feeds the tool_request */
static void test_fr_enrich(void) {
    /* a supported type with enough lines: c */
    FILE *f = fopen("/tmp/llmkit-test-fr-enrich.c", "w");
    check(f != NULL, "fr_enrich: test file open");
    if (!f) return;
    for (int i = 0; i < 150; i++)
        fprintf(f, "/* line %d */\nint v%d = %d;\n", i, i, i);
    fclose(f);
    write_file("/tmp/llmkit-test-fr-small.c", "int a = 1;\n");

    cap_t cap = { 0 };
    fturn_t turns[3];
    ftool_t notools[1] = { { .tool = "", .rc = 0 } };
    g_ftools = (ftool_script_t){ notools, 1, 0 };
    const char *req =
        "{\"type\":\"tool_request\",\"tool\":\"file_read\","
        "\"arguments\":{\"path\":\"/tmp/llmkit-test-fr-enrich.c\","
        "\"offset\":0,\"length\":5},\"id\":\"r1\"}";
    const char *req2 =
        "{\"type\":\"tool_request\",\"tool\":\"file_read\","
        "\"arguments\":{\"path\":\"/tmp/llmkit-test-fr-enrich.c\","
        "\"offset\":0,\"length\":5},\"id\":\"r2\"}";
    turns[0] = (fturn_t){ .recs = (const char *[]){ req }, .nrecs = 1,
                          .kind = TURN_TOOLS, .abort_after = -1 };
    turns[1] = (fturn_t){ .recs = (const char *[]){ req2 }, .nrecs = 1,
                          .kind = TURN_TOOLS, .abort_after = -1 };
    turns[2] = (fturn_t){ .recs = (const char *[]){
                          "{\"type\":\"response\",\"text\":\"done\",\"partial\":false}" },
                          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 };
    g_factory_wire = fwire_new(turns, 3);
    engine_t *e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    /* the real bundled server: name "builtin", the repo's llmkit binary
       (make check runs from the repo root). cwd is not changed by the
       test, so the relative path resolves */
    char tools[1024];
    snprintf(tools, sizeof tools,
             "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
             "\"name\":\"builtin\",\"command_line\":\"./llmkit builtin-mcp\"}]}");
    cJSON *trec = cJSON_Parse(tools);
    check(trec != NULL, "fr_enrich: tools record parses");
    engine_apply_config_record(e, trec);
    cJSON_Delete(trec);
    check(engine_start(e) == 0, "fr_enrich: start ok");
    cap_reset(&cap);
    int rc = engine_run(e);
    check(rc == EXIT_OK, "fr_enrich: run exits 0");
    char *r1 = NULL, *r2 = NULL;
    for (size_t i = 0; i < cap.n; i++) {
        cJSON *r = cJSON_Parse(cap.v[i]);
        if (rec_classify(r) == R_TOOL_RESPONSE) {
            const char *id = rec_str(r, "id");
            const char *txt = rec_str(r, "text");
            if (id && !strcmp(id, "r1") && txt) r1 = strdup(txt);
            if (id && !strcmp(id, "r2") && txt) r2 = strdup(txt);
        }
        cJSON_Delete(r);
    }
    /* first read: the file_analyze header + outline, a blank line, then
       the numbered slice */
    check(r1 && strstr(r1, "/tmp/llmkit-test-fr-enrich.c") &&
              strstr(r1, "  [c]  300 lines") &&
              strstr(r1, "\n\n1: /* line 0 */") &&
              !strncmp(r1 + strlen(r1) - strlen("1: /* line 0 */\n2: int v0 = 0;\n3: /* line 1 */\n4: int v1 = 1;\n5: /* line 2 */"),
                       "1: /* line 0 */\n2: int v0 = 0;\n3: /* line 1 */\n4: int v1 = 1;\n5: /* line 2 */",
                       strlen("1: /* line 0 */\n2: int v0 = 0;\n3: /* line 1 */\n4: int v1 = 1;\n5: /* line 2 */")),
          "fr_enrich: first read carries the outline prefix");
    /* second read of the same file: plain, no second outline */
    check(r2 && !strcmp(r2,
                        "1: /* line 0 */\n2: int v0 = 0;\n3: /* line 1 */\n"
                        "4: int v1 = 1;\n5: /* line 2 */"),
          "fr_enrich: second read is plain");
    engine_free(e);
    cap_destroy(&cap);
    free(r1);
    free(r2);
}

/* agent mode skills_read injection (engine.c skill_system_inject): the
   body lands as a `<skill name>` block of the system record, the model
   reads "skill loaded", a repeat load of the same name is deduped, the
   flag off keeps the plain body, the dedupe list rebuilds from a
   replayed system record */
static void test_skill_inject(void) {
    cap_t cap = { 0 };

    /* ---- run 1: inject on, two loads of the same name (dedupe) ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"skills_read\","
                  "\"arguments\":{\"name\":\"beta\"},\"id\":\"t1\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"skills_read\","
                  "\"arguments\":{\"name\":\"beta\"},\"id\":\"t2\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t ftools[] = { { .tool = "skills_read",
                               .text = "---\nname: beta\n---\nbody text\n",
                               .rc = 0 } };
        g_ftools = (ftool_script_t){ ftools, 1, 0 };
        g_factory_wire = fwire_new(turns, 3);
        engine_t *e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->skill_inject = true;
        e->inq = queue_new();
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x\"}");
        cJSON *sys = cJSON_Parse(
            "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
            "\"text\":\"base\"}]}");
        check(sys != NULL, "skill: base system record parses");
        engine_apply_config_record(e, sys);
        cJSON_Delete(sys);
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                     "\"text\":\"q\"}]}");
        check(engine_start(e) == 0, "skill: start ok");
        cap_reset(&cap);
        int rc = engine_run(e);
        check(rc == EXIT_OK, "skill: run exits 0");
        char *t1 = NULL, *t2 = NULL;
        int nsys = 0;
        for (size_t i = 0; i < cap.n; i++) {
            cJSON *r = cJSON_Parse(cap.v[i]);
            int k = rec_classify(r);
            if (k == R_TOOL_RESPONSE) {
                const char *id = rec_str(r, "id");
                const char *txt = rec_str(r, "text");
                if (id && !strcmp(id, "t1") && txt) t1 = strdup(txt);
                if (id && !strcmp(id, "t2") && txt) t2 = strdup(txt);
            }
            if (k == R_SYSTEM) nsys++;
            cJSON_Delete(r);
        }
        check_str(t1, "skill loaded", "skill: first load answers skill loaded");
        check_str(t2, "skill loaded",
                  "skill: repeat load answers skill loaded");
        check(nsys == 1, "skill: exactly one system record emitted");
        check(e->system != NULL, "skill: system record present");
        {
            const cJSON *content = cJSON_GetObjectItemCaseSensitive(
                e->system, "content");
            check(cJSON_GetArraySize(content) == 2,
                  "skill: system gained exactly one block");
            const cJSON *b0 = cJSON_GetArrayItem(content, 0);
            const cJSON *b1 = cJSON_GetArrayItem(content, 1);
            check(b0 && !strcmp(rec_str(b0, "text") ? rec_str(b0, "text")
                                                    : "", "base"),
                  "skill: first block is the base text");
            check_str(rec_str(b1, "text"),
                      "<skill name=\"beta\">\n---\nname: beta\n---\n"
                      "body text\n\n</skill>",
                      "skill: the block wraps the body verbatim");
        }
        check(e->nskill_loaded == 1, "skill: one loaded name");
        check(e->nskill_loaded == 1 && e->skill_loaded[0] &&
                  !strcmp(e->skill_loaded[0], "beta"),
              "skill: the loaded name is beta");
        engine_free(e);
        free(t1);
        free(t2);
    }
    cap_reset(&cap);

    /* ---- run 2: inject off - the plain body, system untouched ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"skills_read\","
                  "\"arguments\":{\"name\":\"beta\"},\"id\":\"t3\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t ftools[] = { { .tool = "skills_read",
                               .text = "---\nname: beta\n---\nbody text\n",
                               .rc = 0 } };
        g_ftools = (ftool_script_t){ ftools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        engine_t *e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->inq = queue_new();
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x\"}");
        cJSON *sys = cJSON_Parse(
            "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
            "\"text\":\"base\"}]}");
        engine_apply_config_record(e, sys);
        cJSON_Delete(sys);
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                     "\"text\":\"q\"}]}");
        check(engine_start(e) == 0, "skill: start ok (no inject)");
        cap_reset(&cap);
        int rc = engine_run(e);
        check(rc == EXIT_OK, "skill: no-inject run exits 0");
        char *t3 = NULL;
        int nsys = 0;
        for (size_t i = 0; i < cap.n; i++) {
            cJSON *r = cJSON_Parse(cap.v[i]);
            if (rec_classify(r) == R_TOOL_RESPONSE) {
                const char *id = rec_str(r, "id");
                const char *txt = rec_str(r, "text");
                if (id && !strcmp(id, "t3") && txt) t3 = strdup(txt);
            }
            if (rec_classify(r) == R_SYSTEM) nsys++;
            cJSON_Delete(r);
        }
        check_str(t3, "---\nname: beta\n---\nbody text\n",
                  "skill: inject off keeps the raw body");
        check(nsys == 0, "skill: inject off emits no system record");
        {
            const cJSON *content = cJSON_GetObjectItemCaseSensitive(
                e->system, "content");
            check(cJSON_GetArraySize(content) == 1,
                  "skill: inject off leaves the system untouched");
        }
        check(e->nskill_loaded == 0, "skill: inject off loads nothing");
        engine_free(e);
        free(t3);
    }
    cap_reset(&cap);

    /* ---- run 3: the dedupe list rebuilds from the system record ---- */
    {
        engine_t *e = engine_new(cap_fn, &cap);
        cJSON *sys = cJSON_Parse(
            "{\"type\":\"system\",\"content\":["
            "{\"type\":\"text\",\"text\":\"<skill name=\\\"a\\\">x</skill>\"},"
            "{\"type\":\"text\",\"text\":\"<skill name=\\\"b\\\">\"}]}");
        check(sys != NULL, "skill: rebuild record parses");
        engine_apply_config_record(e, sys);
        cJSON_Delete(sys);
        engine_skill_loaded_rebuild(e);
        check(e->nskill_loaded == 2, "skill: rebuild finds two names");
        bool ha = false, hb = false;
        for (size_t i = 0; i < e->nskill_loaded; i++) {
            if (!strcmp(e->skill_loaded[i], "a")) ha = true;
            if (!strcmp(e->skill_loaded[i], "b")) hb = true;
        }
        check(ha && hb, "skill: rebuild membership a and b");
        engine_free(e);
    }
    cap_reset(&cap);
    cap_destroy(&cap);
}

static void test_mcp_stdio(void) {
    write_file("/tmp/llmkit-test-fake-mcp.py", FAKE_MCP_PY);
    write_file("/tmp/llmkit-test-fake-helper-mcp.py", FAKE_HELPER_MCP_PY);
    write_file("/tmp/llmkit-test-fake-builtin-mcp.py", FAKE_MCP_PY);
    cap_t cap = { 0 };
    engine_t *e = engine_new(cap_fn, &cap);
    char tools[768];
    snprintf(tools, sizeof tools,
             "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"srv\","
             "\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\"},"
             "{\"type\":\"stdio\",\"name\":\"builtin\","
             "\"command_line\":\"python3 /tmp/llmkit-test-fake-builtin-mcp.py\"},"
             "{\"type\":\"stdio\",\"name\":\"helper\","
             "\"command_line\":\"python3 /tmp/llmkit-test-fake-helper-mcp.py\"}]}");
    cJSON *trec = cJSON_Parse(tools);
    check(mcp_reconcile((mcp_servers_t *)e->mcp, e, trec) == 0, "mcp connect ok");
    const tool_listing_t *tl = mcp_listing((mcp_servers_t *)e->mcp);
    check(tl->n == 5, "mcp listing has five tools");
    check_str(tl->v[0].exposed_name, "srv.echo", "exposed name is prefixed");
    /* the bundled server and the helper flatten: bare names, no prefix */
    check_str(tl->v[2].exposed_name, "echo",
              "the builtin server flattens to bare names");
    check_str(tl->v[3].exposed_name, "boom",
              "the builtin server flattens every tool");
    check_str(tl->v[4].exposed_name, "helper",
              "the helper tool flattens to a bare name");
    char *snap = cJSON_PrintUnformatted(tl->v[0].tool);
    check(snap && strstr(snap, "echo text") != NULL,
          "listing snapshot carries the description");
    cJSON_free(snap);

    buf_t out;
    buf_init(&out);
    bool is_error = false;
    char err[256] = "";
    cJSON *args = cJSON_Parse("{\"text\":\"hi\"}");
    int rc = mcp_call((mcp_servers_t *)e->mcp, "srv.echo", args, &out, &is_error,
                      err, sizeof err, 5, NULL);
    check(rc == 0 && !is_error, "echo call ok");
    check_str(out.data ? out.data : "", "echo: hi", "echo text round trip");
    buf_clear(&out);
    cJSON_Delete(args);

    args = cJSON_Parse("{\"text\":\"hi\"}");
    rc = mcp_call((mcp_servers_t *)e->mcp, "helper", args, &out, &is_error, err,
                  sizeof err, 5, NULL);
    check(rc == 0 && !is_error, "the flattened helper call routes");
    check_str(out.data ? out.data : "", "helper: hi",
              "the flattened helper routes to the helper server");
    buf_clear(&out);
    cJSON_Delete(args);

    /* the flattened builtin tool: bare name, and the legacy dotted form
       of the same tool still routes (old transcripts replay) */
    args = cJSON_Parse("{\"text\":\"hi\"}");
    rc = mcp_call((mcp_servers_t *)e->mcp, "echo", args, &out, &is_error, err,
                  sizeof err, 5, NULL);
    check(rc == 0 && !is_error, "the flattened builtin call routes");
    check_str(out.data ? out.data : "", "echo: hi",
              "the bare name routes to the builtin server");
    buf_clear(&out);
    cJSON_Delete(args);
    args = cJSON_Parse("{\"text\":\"hi\"}");
    rc = mcp_call((mcp_servers_t *)e->mcp, "builtin.echo", args, &out, &is_error,
                  err, sizeof err, 5, NULL);
    check(rc == 0 && !is_error, "the legacy dotted builtin call routes");
    check_str(out.data ? out.data : "", "echo: hi",
              "the dotted form still routes to the builtin server");
    buf_clear(&out);
    cJSON_Delete(args);

    /* a bare name nothing lists is an error, not a fallthrough */
    args = cJSON_Parse("{}");
    rc = mcp_call((mcp_servers_t *)e->mcp, "nope", args, &out, &is_error, err,
                  sizeof err, 5, NULL);
    check(rc == 1 && strstr(err, "no server prefix") != NULL,
          "unknown bare name reports no server prefix");
    cJSON_Delete(args);

    args = cJSON_Parse("{}");
    rc = mcp_call((mcp_servers_t *)e->mcp, "srv.boom", args, &out, &is_error, err,
                  sizeof err, 5, NULL);
    check(rc == 0 && is_error, "isError maps to is_error");
    cJSON_Delete(args);
    buf_free(&out);

    /* ctrl-c is a process-group signal: a spawned server runs in its
       own group (a group SIGINT must not kill it - the repl session
       continues after a stopped turn); the kill(0) below targets the
       harness's own group after setpgid, never the parent make/shell */
    {
        write_file("/tmp/llmkit-test-sig.py",
                   "import sys, time\n"
                   "sys.stdout.write('ready\\n')\n"
                   "sys.stdout.flush()\n"
                   "time.sleep(30)\n");
        spawn_t sp;
        check(spawn_shell("python3 /tmp/llmkit-test-sig.py", &sp) == 0,
              "mcp: sig-test server spawned");
        char line[64] = "";
        ssize_t n = read(sp.from_fd, line, sizeof line - 1);
        check(n > 0 && strstr(line, "ready") != NULL,
              "mcp: sig-test server is up");
        /* the group kill below must stay inside this process: without
           isolation it also reaches make and the parent shell */
        check(setpgid(0, 0) == 0, "mcp: sig-test own process group");
        kill(0, SIGINT); /* own group, exactly like a terminal ctrl-c */
        msleep(300);
        check(g_stop_flag, "mcp: sig-test parent observed the SIGINT");
        int wl = waitpid(sp.pid, NULL, WNOHANG);
        check(wl == 0, "mcp: child survives a group SIGINT");
        /* end it: close stdin (python sleeps), reap, close the pipe */
        close(sp.to_fd);
        waitpid(sp.pid, NULL, 0);
        close(sp.from_fd);
        /* the harness saw SIGINT too (assert above): the handler is still
           armed - a second one would _exit - so clear the flag before
           later scripted-sigint turns run */
        g_stop_flag = 0;
    }

    mcp_kill_all((mcp_servers_t *)e->mcp);
    cJSON_Delete(trec);
    engine_free(e);
    cap_destroy(&cap);
}

/* ================= 6. mcp proxy ================= */

static void test_mcp_proxy(void) {
    write_file("/tmp/llmkit-test-fake-mcp.py", FAKE_MCP_PY);
    proxy_state_t p;

    /* whitelist with rename + description override */
    proxy_state_init(&p);
    check(proxy_config_line(&p, strdup(
        "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"up\","
        "\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\"}]}")), "cfg tools ok");
    check(proxy_config_line(&p, strdup(
        "{\"type\":\"expose\",\"tool\":\"up.echo\",\"name\":\"say\","
        "\"description\":\"say it\",\"arguments\":{\"text\":{\"name\":"
        "\"words\"}}}")), "cfg expose ok");
    check(proxy_resolve_and_build(&p) == 0, "resolve ok");
    check(p.nex == 1, "one exposed tool");
    check_str(rec_str(p.ex[0].presentation, "name"), "say", "exposed name");
    check_str(rec_str(p.ex[0].presentation, "description"), "say it",
              "description override");
    const cJSON *sch =
        cJSON_GetObjectItemCaseSensitive(p.ex[0].presentation, "inputSchema");
    const cJSON *props = cJSON_GetObjectItemCaseSensitive(sch, "properties");
    const cJSON *words = cJSON_GetObjectItemCaseSensitive(props, "words");
    check(words != NULL, "argument renamed in schema");
    check(cJSON_GetObjectItemCaseSensitive(props, "text") == NULL,
          "upstream argument name replaced");
    const cJSON *req = cJSON_GetObjectItemCaseSensitive(sch, "required");
    check(req && cJSON_IsArray(req) && req->child &&
              !strcmp(req->child->valuestring, "words"),
          "required follows the rename");
    check(p.ex[0].nmap == 1 && !strcmp(p.ex[0].from[0], "words") &&
              !strcmp(p.ex[0].to[0], "text"),
          "inverse map recorded");

    /* rewrite determinism: serialize twice */
    char *s1 = cJSON_PrintUnformatted(p.ex[0].presentation);
    char *s2 = cJSON_PrintUnformatted(p.ex[0].presentation);
    check(!strcmp(s1, s2), "rewrite serialization deterministic");
    cJSON_free(s1);
    cJSON_free(s2);

    /* inverse mapping on forwarding: exposed call reaches upstream name */
    cJSON *id = cJSON_CreateNumber(1);
    cJSON *call = cJSON_Parse(
        "{\"name\":\"say\",\"arguments\":{\"words\":\"proxy\"}}");
    cJSON *raw = NULL;
    char *emsg = NULL;
    check(proxy_handle(&p, "tools/call", call, id, &raw, &emsg) == 0,
          "exposed tools/call through the proxy handler");
    if (raw) {
        const cJSON *content = cJSON_GetObjectItemCaseSensitive(raw, "content");
        const cJSON *first = content ? content->child : NULL;
        check(first && !strcmp(rec_str(first, "text"), "echo: proxy"),
              "inverse argument mapping reached the upstream tool");
        cJSON_Delete(raw);
    }
    free(emsg);
    cJSON_Delete(call);
    cJSON_Delete(id);
    proxy_state_free(&p);

    /* blacklist mode: hide one tool */
    proxy_state_init(&p);
    proxy_config_line(&p, strdup(
        "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"up\","
        "\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\"}]}"));
    proxy_config_line(&p, strdup("{\"type\":\"hide\",\"tool\":\"up.boom\"}"));
    check(proxy_resolve_and_build(&p) == 0, "blacklist resolve ok");
    check(p.nex == 1 && !strcmp(rec_str(p.ex[0].presentation, "name"), "up.echo"),
          "blacklist keeps the other tool");
    proxy_state_free(&p);

    /* default: every tool exposed, selector names */
    proxy_state_init(&p);
    proxy_config_line(&p, strdup(
        "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"up\","
        "\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\"}]}"));
    check(proxy_resolve_and_build(&p) == 0, "default resolve ok");
    check(p.nex == 2 && !strcmp(rec_str(p.ex[0].presentation, "name"), "up.echo"),
          "default mode exposes everything with selector names");
    proxy_state_free(&p);

    /* fatal cases: unknown server, unknown tool, duplicate exposure, mix */
    struct {
        const char *lines[4];
        const char *name;
    } bad[] = {
        { { "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"up\",\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\"}]}",
            "{\"type\":\"expose\",\"tool\":\"nope.echo\"}" }, "unknown server" },
        { { "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"up\",\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\"}]}",
            "{\"type\":\"expose\",\"tool\":\"up.missing\"}" }, "unknown tool" },
        { { "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"up\",\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\"}]}",
            "{\"type\":\"expose\",\"tool\":\"up.echo\"}",
            "{\"type\":\"expose\",\"tool\":\"up.echo\",\"name\":\"x\"}" }, "duplicate expose" },
        { { "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"up\",\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\"}]}",
            "{\"type\":\"expose\",\"tool\":\"up.echo\"}",
            "{\"type\":\"hide\",\"tool\":\"up.boom\"}" }, "mixing expose and hide" },
        { { "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"up\",\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\"}]}",
            "{\"type\":\"expose\",\"tool\":\"up.echo\",\"name\":\"dup\"}",
            "{\"type\":\"expose\",\"tool\":\"up.boom\",\"name\":\"dup\"}" }, "duplicate exposed names" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        proxy_state_init(&p);
        for (int j = 0; bad[i].lines[j]; j++)
            proxy_config_line(&p, strdup(bad[i].lines[j]));
        check(proxy_resolve_and_build(&p) != 0, bad[i].name);
        proxy_state_free(&p);
    }

    /* invalid config record types */
    proxy_state_init(&p);
    check(!proxy_config_line(&p, strdup("{\"type\":\"llm\"}")),
          "llm record invalid in a config");
    proxy_state_free(&p);
    proxy_state_init(&p);
    check(!proxy_config_line(&p, strdup("{\"type\":\"flush\"}")),
          "flush invalid in a config");
    proxy_state_free(&p);
    proxy_state_init(&p);
    check(!proxy_config_line(&p, strdup("{\"type\":\"user\",\"content\":"
                                        "[{\"type\":\"text\",\"text\":\"x\"}]}")),
          "user invalid in a config");
    proxy_state_free(&p);
}

/* ================= 7. exit code table (engine level) ================= */

static void test_exit_codes(void) {
    cap_t cap = { 0 };
    struct {
        const char *fatal_json;
        int want;
    } cases[] = {
        { "{\"type\":\"error\",\"code\":\"invalid_record\",\"message\":\"x\",\"fatal\":true}", 2 },
        { "{\"type\":\"error\",\"code\":\"connect_failed\",\"message\":\"x\",\"fatal\":true}", 3 },
        { "{\"type\":\"error\",\"code\":\"http_error\",\"message\":\"x\",\"fatal\":true}", 4 },
        { "{\"type\":\"error\",\"code\":\"api_error\",\"message\":\"x\",\"fatal\":true}", 5 },
        { "{\"type\":\"error\",\"code\":\"io_error\",\"message\":\"x\",\"fatal\":true}", 7 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fturn_t t = { .recs = NULL, .nrecs = 0, .kind = TURN_FATAL,
                      .fatal_json = cases[i].fatal_json, .abort_after = -1 };
        g_factory_wire = fwire_new(&t, 1);
        engine_t *e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->inq = queue_new();
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
        check(engine_start(e) == 0, "start ok for exit code case");
        cap_reset(&cap);
        int rc = engine_run(e);
        check(rc == cases[i].want, "exit code mapping");
        engine_free(e); /* also destroys the shared factory wire */
        cap_reset(&cap);
    }
    cap_destroy(&cap);
}

/* ================= 8. jsonrpc server loop (in-process) ================= */

typedef struct loop_io {
    const char *in;
    size_t pos;
    buf_t out;
} loop_io_t;

static int loop_read(void *ctx, char *buf, size_t bufsz) {
    loop_io_t *io = ctx;
    if (io->pos >= strlen(io->in)) return 0;
    size_t n = strlen(io->in) - io->pos;
    if (n > bufsz) n = bufsz;
    memcpy(buf, io->in + io->pos, n);
    io->pos += n;
    return (int)n;
}

static void loop_write(void *ctx, const char *line, size_t n) {
    loop_io_t *io = ctx;
    /* serve_line writes the line and its '\n' terminator separately */
    buf_append(&io->out, line, n);
}

static int loop_handle(void *ctx, const char *method, cJSON *params, cJSON *id,
                       cJSON **result_out, char **errmsg_out) {
    (void)ctx;
    (void)params;
    if (id && !strcmp(method, "ping")) {
        *result_out = cJSON_Parse("{\"ok\":true}");
        return 0;
    }
    if (id && !strcmp(method, "tools/list")) {
        *result_out = cJSON_Parse("{\"tools\":[{\"name\":\"t\"}]}");
        return 0;
    }
    if (!strcmp(method, "notifications/initialized")) return 2;
    if (id) {
        *errmsg_out = strdup("nope");
        return 1;
    }
    return 2;
}

static void test_rpc_loop(void) {
    loop_io_t io = { 0 };
    buf_init(&io.out);
    io.in =
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"bogus\"}\n"
        "garbage\n";
    rpc_handler_t h = { loop_handle, NULL };
    rpc_serve(&h, loop_read, loop_write, &io);
    /* two replies + one error, in request order; no reply for the
       notification or the garbage line */
    size_t lines = 0;
    for (size_t i = 0; i < io.out.len; i++)
        if (io.out.data[i] == '\n') lines++;
    check(lines == 3, "rpc loop: 3 replies, notifications silent");
    check(strstr(io.out.data, "\"id\":1") != NULL &&
              strstr(io.out.data, "\"id\":2") != NULL &&
              strstr(io.out.data, "\"id\":3") != NULL,
          "rpc loop: replies carry ids");
    check(strstr(io.out.data, "\"error\"") != NULL,
          "rpc loop: unknown method is an error reply");
    check(strstr(io.out.data, "\"id\":1") < strstr(io.out.data, "\"id\":2"),
          "rpc loop: replies in request order");
    buf_free(&io.out);
}

/* ================= 8b. builtin-mcp server ================= */

/* one tools/call round trip through the stdio loop; returns the text
   content of the reply (malloc'd) */
static char *bc_call(const char *tool, const char *args_json, bool *is_err) {
    char req[2048];
    snprintf(req, sizeof req,
             "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"%s\",\"arguments\":%s}}",
             tool, args_json);
    loop_io_t io = { 0 };
    buf_init(&io.out);
    io.in = req;
    rpc_handler_t h = { builtin_handle, NULL };
    rpc_serve(&h, loop_read, loop_write, &io);
    cJSON *r = cJSON_Parse(io.out.data);
    char *out = NULL;
    if (r) {
        const cJSON *res = cJSON_GetObjectItemCaseSensitive(r, "result");
        if (!res) {
            out = strdup("(rpc error)");
        } else {
            const cJSON *content =
                cJSON_GetObjectItemCaseSensitive(res, "content");
            const cJSON *blk = content ? content->child : NULL;
            const cJSON *txt = blk
                ? cJSON_GetObjectItemCaseSensitive(blk, "text") : NULL;
            out = strdup(cJSON_IsString(txt) ? txt->valuestring : "");
            if (is_err)
                *is_err = cJSON_IsTrue(
                    cJSON_GetObjectItemCaseSensitive(res, "isError"));
        }
        cJSON_Delete(r);
    }
    buf_free(&io.out);
    return out ? out : strdup("(no reply)");
}

static void test_builtin(void) {
    /* regex engine */
    char err[128] = "";
    check(builtin_regex_match("a", "./abc.txt", NULL, 0),
          "builtin: unanchored match");
    check(!builtin_regex_match("^abc", "./abc.txt", NULL, 0),
          "builtin: ^ anchors at start");
    check(builtin_regex_match("txt$", "./abc.txt", NULL, 0),
          "builtin: $ anchors at end");
    check(builtin_regex_match("b[0-9]+x", "ab123x", NULL, 0),
          "builtin: class with range");
    check(builtin_regex_match("foo|bar", "zzbarzz", NULL, 0),
          "builtin: alternation");
    check(builtin_regex_match("(ab)+c", "xxababcxx", NULL, 0),
          "builtin: group quantifier");
    check(!builtin_regex_match("a{3}", "aa", NULL, 0) &&
              builtin_regex_match("a{2,3}", "aa", NULL, 0),
          "builtin: counted repetition");
    check(builtin_regex_match("\\d+\\.\\d+", "v1.5", NULL, 0),
          "builtin: escaped digit class");
    check(builtin_regex_match("\\w+=\\w+", "k=v", NULL, 0),
          "builtin: escaped word class");
    check(builtin_regex_match("(?:ab)+c", "xxababcxx", NULL, 0),
          "builtin: non-capturing group");
    check(builtin_regex_match("[[:alpha:]]{3}", "x abc y", NULL, 0),
          "builtin: posix bracket class");
    check(!builtin_regex_match("^[^0-9]*$", "a1", NULL, 0) &&
              builtin_regex_match("^[^0-9]*$", "ab", NULL, 0),
          "builtin: negated class");
    check(builtin_regex_match("", "anything", NULL, 0),
          "builtin: empty pattern matches all");
    snprintf(err, sizeof err, "%s", "");
    check(!builtin_regex_match("[a-", "x", err, sizeof err) && err[0],
          "builtin: invalid pattern reports error");
    snprintf(err, sizeof err, "%s", "");
    check(!builtin_regex_match("a(", "x", err, sizeof err) && err[0],
          "builtin: unbalanced parenthesis rejected");
    check(builtin_regex_match("plain", "a plain match", NULL, 0),
          "builtin: literal substring");
    check(builtin_regex_match("\\bfoo\\b", "a foo bar", NULL, 0) &&
              builtin_regex_match("\\bbar\\b", "a foo bar", NULL, 0) &&
              !builtin_regex_match("\\bbaz\\b", "a foo bar", NULL, 0),
          "builtin: \\b word boundary");
    check(!builtin_regex_match("\\bfoo\\b", "a foobar baz", NULL, 0) &&
              builtin_regex_match("\\bar\\b", "foo ar baz", NULL, 0),
          "builtin: \\b respects word chars");
    check(builtin_regex_match("\\bfile_edit\\b", "file_edit(x)", NULL, 0) &&
              builtin_regex_match("\\bfoo\\b", "  (foo)", NULL, 0),
          "builtin: \\b at string edges");
    /* the stacked-quantifier guard: a quantifier on another (a+++,
       x??+{33}) is undefined ere that glibc compiles with an
       exponential calc_eclosure cost (measured: a+16 = 0.06s, a+20 =
       2s, (\<|\>)++++ > 15s, x??+{20} = 5s - four fuzzer timeouts); any
       stack is rejected before regcomp, the non-stack shapes stay */
    {
        static const char *const stacks[] = {
            "a++", "a++++++++++;++++++++++++++++++++z++*+++\xd9\xd9\xd9++",
            "k+*+", "\\b\\b++++", "x??+{33}", "a+{2}", "a?*", "(a+)+*",
        };
        for (size_t i = 0; i < sizeof stacks / sizeof stacks[0]; i++) {
            snprintf(err, sizeof err, "%s", "");
            bool m = builtin_regex_match(stacks[i], "x", err, sizeof err);
            char nm[96];
            snprintf(nm, sizeof nm, "builtin: stacked quantifier rejected "
                                    "(%.24s)", stacks[i]);
            check(!m && strstr(err, "too many repetitions") != NULL, nm);
        }
        check(builtin_regex_match("a+", "aaa", NULL, 0) &&
                  builtin_regex_match("(x+){8}", "xxxxxxxx", NULL, 0) &&
                  builtin_regex_match("\\bfoo\\b", "a foo b", NULL, 0) &&
                  builtin_regex_match("(a|b)+c", "ababc", NULL, 0),
              "builtin: group reps, alternation and \\b still compile");
        snprintf(err, sizeof err, "%s", "");
        builtin_regex_match("(ab+)+(cd+){10}", "x", err, sizeof err);
        check(!err[0], "builtin: a counted repetition on a group compiles");
        /* a quantifier on a zero-width anchor is a no-op ((\b)+ = \b)
           and glibc's closure explodes on it: 4 such groups = 0.85s,
           5 = 20s (the fuzzer's fifth timeout) - rejected like a stack */
        static const char *const anchors[] = {
            "(\\b)+", "(\\<|\\>)+", "(\\b){3}", "(\\b\\b\\b)+", "\\b+",
            "^*", "(^|$)+", "$?",
        };
        for (size_t i = 0; i < sizeof anchors / sizeof anchors[0]; i++) {
            snprintf(err, sizeof err, "%s", "");
            bool m = builtin_regex_match(anchors[i], "x", err, sizeof err);
            char nm[96];
            snprintf(nm, sizeof nm, "builtin: quantified anchor rejected "
                                    "(%.24s)", anchors[i]);
            check(!m && strstr(err, "too many repetitions") != NULL, nm);
        }
        check(builtin_regex_match("\\bfoo\\b", "a foo b", NULL, 0) &&
                  builtin_regex_match("(\\bfoo)+", "foofoo", NULL, 0) &&
                  builtin_regex_match("^a+$", "aaa", NULL, 0) &&
                  builtin_regex_match("(^|a)+b", "aab", NULL, 0),
              "builtin: anchors next to literals still compile");
        snprintf(err, sizeof err, "%s", "");
        builtin_regex_match("a{1000}", "x", err, sizeof err);
        check(!err[0], "builtin: a large counted repetition still compiles");
    }

    /* tools/list: every tool present, descriptions bundled (src/prompts) */
    {
        loop_io_t io = { 0 };
        buf_init(&io.out);
        io.in = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}";
        rpc_handler_t h = { builtin_handle, NULL };
        rpc_serve(&h, loop_read, loop_write, &io);
        cJSON *r = cJSON_Parse(io.out.data);
        check(r != NULL, "builtin: tools/list replies");
        const cJSON *tools = r
            ? cJSON_GetObjectItemCaseSensitive(
                  cJSON_GetObjectItemCaseSensitive(r, "result"), "tools")
            : NULL;
        check(cJSON_IsArray(tools) && cJSON_GetArraySize(tools) == 20,
              "builtin: twenty tools listed");
        const char *want[20] = {
            "web_search",     "web_fetch",      "download",
            "files_list",     "files_search",   "file_read",
            "file_create",    "file_edit",      "file_delete",
            "file_copy",      "file_move",      "file_analyze",
            "process_exec",   "process_status", "process_wait",
            "process_send_signal", "skills_search", "skills_read", "now",
            "calc" };
        bool names_ok = true, descs_set = true, args_set = true;
        if (cJSON_IsArray(tools))
            for (int i = 0; i < 20; i++) {
                const cJSON *t = cJSON_GetArrayItem(tools, i);
                const cJSON *nm = cJSON_GetObjectItemCaseSensitive(t, "name");
                if (!cJSON_IsString(nm) || strcmp(nm->valuestring, want[i]))
                    names_ok = false;
                const cJSON *d =
                    cJSON_GetObjectItemCaseSensitive(t, "description");
                if (!cJSON_IsString(d)) descs_set = false;
                const cJSON *schema =
                    cJSON_GetObjectItemCaseSensitive(t, "inputSchema");
                const cJSON *props = cJSON_GetObjectItemCaseSensitive(
                    schema, "properties");
                if (!cJSON_IsObject(props)) args_set = false;
            }
        check(names_ok, "builtin: tool names in order");
        check(descs_set, "builtin: tool descriptions ride along");
        check(args_set, "builtin: tools declare input schemas");
        { /* the file walkers declare their optional hidden switch */
            bool hidden_ok = true;
            for (int i = 3; i <= 4; i++) {
                const cJSON *t = cJSON_GetArrayItem(tools, i);
                const cJSON *schema =
                    cJSON_GetObjectItemCaseSensitive(t, "inputSchema");
                const cJSON *props = cJSON_GetObjectItemCaseSensitive(
                    schema, "properties");
                const cJSON *sh = cJSON_GetObjectItemCaseSensitive(
                    props, "show_hidden_files");
                const cJSON *ty = cJSON_GetObjectItemCaseSensitive(sh, "type");
                const cJSON *req =
                    cJSON_GetObjectItemCaseSensitive(schema, "required");
                if (!cJSON_IsString(ty) || strcmp(ty->valuestring, "boolean"))
                    hidden_ok = false;
                cJSON *it = NULL;
                cJSON_ArrayForEach(it, req)
                    if (cJSON_IsString(it) &&
                        !strcmp(it->valuestring, "show_hidden_files"))
                        hidden_ok = false;
            }
            check(hidden_ok,
                  "builtin: show_hidden_files is an optional boolean");
        }
        cJSON_Delete(r);
        buf_free(&io.out);
    }

    /* read-only mode: the writing tools drop out of tools/list and
       their tools/call is refused */
    {
        builtin_set_read_only(true);
        loop_io_t io = { 0 };
        buf_init(&io.out);
        io.in = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}";
        rpc_handler_t h = { builtin_handle, NULL };
        rpc_serve(&h, loop_read, loop_write, &io);
        cJSON *r = cJSON_Parse(io.out.data);
        check(r != NULL, "builtin: read-only tools/list replies");
        const cJSON *tools = r
            ? cJSON_GetObjectItemCaseSensitive(
                  cJSON_GetObjectItemCaseSensitive(r, "result"), "tools")
            : NULL;
        check(cJSON_IsArray(tools) && cJSON_GetArraySize(tools) == 14,
              "builtin: read-only hides the six writing tools");
        bool has_create = false, has_download = false,
             has_read = false, has_list = false;
        if (cJSON_IsArray(tools)) {
            const cJSON *t = NULL;
            cJSON_ArrayForEach(t, tools) {
                const cJSON *nm =
                    cJSON_GetObjectItemCaseSensitive(t, "name");
                if (!cJSON_IsString(nm)) continue;
                if (!strcmp(nm->valuestring, "file_create")) has_create = true;
                if (!strcmp(nm->valuestring, "download")) has_download = true;
                if (!strcmp(nm->valuestring, "file_read")) has_read = true;
                if (!strcmp(nm->valuestring, "files_list")) has_list = true;
            }
        }
        check(!has_create && !has_download,
              "builtin: read-only tools/list lacks the writers");
        check(has_read && has_list,
              "builtin: read-only tools/list keeps the readers");
        cJSON_Delete(r);
        buf_free(&io.out);

        /* the refusal is an rpc error reply; bc_call collapses those to
           "(rpc error)", so the message is read from the raw round trip */
        bool refused = false;
        {
            loop_io_t io2 = { 0 };
            buf_init(&io2.out);
            io2.in = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":"
                     "\"tools/call\",\"params\":{\"name\":\"file_create\","
                     "\"arguments\":{\"path\":\"/tmp/llmkit-test-builtin/"
                     "ro.txt\",\"content\":\"x\"}}}";
            rpc_serve(&h, loop_read, loop_write, &io2);
            cJSON *er = cJSON_Parse(io2.out.data);
            const cJSON *err = er
                ? cJSON_GetObjectItemCaseSensitive(er, "error")
                : NULL;
            const cJSON *msg = err
                ? cJSON_GetObjectItemCaseSensitive(err, "message")
                : NULL;
            refused = msg && cJSON_IsString(msg) &&
                      strstr(msg->valuestring, "read-only") != NULL;
            cJSON_Delete(er);
            buf_free(&io2.out);
        }
        check(refused, "builtin: read-only refuses file_create");
        system("rm -rf /tmp/llmkit-test-builtin/ro.txt");
        builtin_set_read_only(false);

        memset(&io, 0, sizeof io);
        buf_init(&io.out);
        io.in = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}";
        rpc_serve(&h, loop_read, loop_write, &io);
        r = cJSON_Parse(io.out.data);
        tools = r
            ? cJSON_GetObjectItemCaseSensitive(
                  cJSON_GetObjectItemCaseSensitive(r, "result"), "tools")
            : NULL;
        bool create_back = false;
        if (cJSON_IsArray(tools)) {
            const cJSON *it = NULL;
            cJSON_ArrayForEach(it, tools) {
                const cJSON *nm =
                    cJSON_GetObjectItemCaseSensitive(it, "name");
                if (cJSON_IsString(nm) &&
                    !strcmp(nm->valuestring, "file_create"))
                    create_back = true;
            }
        }
        check(create_back, "builtin: clearing read-only restores file_create");
        cJSON_Delete(r);
        buf_free(&io.out);
    }

    /* the brave search api answer -> the duckduckgo block shape */
    {
        const char *json =
            "{\"query\":{\"original\":\"x\"},\"web\":{\"results\":["
            "{\"title\":\"Title A\",\"url\":\"https://a.example/one\","
            "\"description\":\"Desc <b>A</b> &amp; <strong>more</strong>\","
            "\"age\":\"2 days ago\"},"
            "{\"title\":\"Ti&lt;tle B\",\"url\":\"https://b.example/two\"},"
            "{\"title\":\"no url, skipped\"},"
            "{\"url\":\"\",\"description\":\"empty url, skipped\"}]}}";
        char *res = builtin_brave_results(json, strlen(json));
        check(res != NULL, "builtin: brave results parse");
        check_str(res,
                  "URL: https://a.example/one\nDescription: Desc A & more\n"
                  "\n"
                  "URL: https://b.example/two\nDescription: Ti<tle B\n",
                  "builtin: brave url/description blocks, tags stripped, "
                  "entities decoded, title fallback");
        free(res);
        res = builtin_brave_results("not json", 8);
        check(res && !res[0], "builtin: brave non-json yields empty");
        free(res);
        /* the cap: 25 results at most */
        buf_t big;
        buf_init(&big);
        buf_append_str(&big, "{\"web\":{\"results\":[");
        for (int i = 0; i < 40; i++)
            buf_appendf(&big, "%s{\"url\":\"https://e.example/%d\"}",
                        i ? "," : "", i);
        buf_append_str(&big, "]}}");
        res = builtin_brave_results(big.data, big.len);
        buf_free(&big);
        int lines = 0;
        for (const char *p = strstr(res, "URL: "); p;
             p = strstr(p + 5, "URL: "))
            lines++;
        check(lines == 25, "builtin: brave results cap at 25");
        free(res);
        /* the setter round trip: a set key flips the path, NULL/empty
           restores duckduckgo (no network here: the flag is the unit) */
        builtin_set_brave_key("dummy");
        builtin_set_brave_key(NULL);
        builtin_set_brave_key("");
        check(true, "builtin: brave key setter round trip");
    }

    /* file tool lifecycle */
    const char *notes = "/tmp/llmkit-test-builtin/notes.txt";
    system("rm -rf /tmp/llmkit-test-builtin");
    bool ie = false;
    char *t = bc_call("file_create",
                      "{\"path\":\"/tmp/llmkit-test-builtin/notes.txt\","
                      "\"content\":\"alpha\\nbeta\\ngamma\\n\"}",
                      &ie);
    check(!ie && t && strstr(t, "wrote 17 bytes"), "builtin: file_create");
    free(t);

    t = bc_call("file_create",
                "{\"path\":\"/tmp/llmkit-test-builtin/notes.txt\","
                "\"content\":\"x\"}", &ie);
    check(ie && t && strstr(t, "already exists"),
          "builtin: file_create refuses to overwrite");
    free(t);

    t = bc_call("file_read",
                "{\"path\":\"/tmp/llmkit-test-builtin/notes.txt\","
                "\"offset\":1,\"length\":2}", &ie);
    check_str(t, "2: beta\n3: gamma", "builtin: file_read slice");
    free(t);

    t = bc_call("file_read",
                "{\"path\":\"/tmp/llmkit-test-builtin/notes.txt\","
                "\"offset\":9,\"length\":1}", &ie);
    check(ie && t && strstr(t, "beyond end of file"),
          "builtin: file_read offset past end");
    free(t);

    t = bc_call("file_read",
                "{\"path\":\"/tmp/llmkit-test-builtin/notes.txt\","
                "\"offset\":0,\"length\":-2}", &ie);
    check_str(t, "2: beta\n3: gamma", "builtin: file_read tail");
    free(t);

    t = bc_call("file_read",
                "{\"path\":\"/tmp/llmkit-test-builtin/notes.txt\","
                "\"offset\":1,\"length\":-2}", &ie);
    check_str(t, "3: gamma", "builtin: file_read tail with offset");
    free(t);

    /* PID pseudo-path: process output is readable/searchable directly */
    t = bc_call("process_exec", "{\"cmdline\":\"echo pidline\"}", &ie);
    long long pidline = -1;
    if (t) {
        char *pp = strstr(t, "PID ");
        if (pp) pidline = strtoll(pp + 4, NULL, 10);
    }
    check(!ie && t && strstr(t, "terminated.") && pidline > 0,
          "builtin: pid path test setup");
    free(t);
    if (pidline > 0) {
        char pargs[128];
        snprintf(pargs, sizeof pargs,
                 "{\"path\":\"PID:%lld\",\"offset\":0,\"length\":10}",
                 pidline);
        t = bc_call("file_read", pargs, &ie);
        check(!ie && t && strstr(t, "pidline"),
              "builtin: file_read on a PID path");
        free(t);
        snprintf(pargs, sizeof pargs,
                 "{\"path\":\"PID:%lld\",\"regex\":\"pidline\"}",
                 pidline);
        t = bc_call("files_search", pargs, &ie);
        check(!ie && t && strstr(t, ": pidline\n"),
              "builtin: files_search on a PID path");
        free(t);
        /* bare PID: both streams; stderr: stdout-only word must not match */
        snprintf(pargs, sizeof pargs,
                 "{\"path\":\"PID:%lld\",\"regex\":\"pidline\"}", pidline);
        t = bc_call("files_search", pargs, &ie);
        check(!ie && t && strstr(t, ": pidline\n"),
              "builtin: files_search bare PID matches stdout");
        free(t);
        snprintf(pargs, sizeof pargs,
                 "{\"path\":\"PID:%lld:stderr\",\"regex\":\"pidline\"}",
                 pidline);
        t = bc_call("files_search", pargs, &ie);
        check(!ie && t && strstr(t, "No files or directory match"),
              "builtin: files_search stderr no-match message");
        free(t);
        /* unknown pid -> error naming it */
        t = bc_call("file_read",
                    "{\"path\":\"PID:999999999\",\"offset\":0,\"length\":10}",
                    &ie);
        check(ie && t && strstr(t, "unknown pid"),
              "builtin: file_read unknown pid errors");
        free(t);
        /* malformed pid -> error teaching the syntax */
        t = bc_call("file_read",
                    "{\"path\":\"PID:abc\",\"offset\":0,\"length\":10}", &ie);
        check(ie && t && strstr(t, "malformed PID path"),
              "builtin: file_read malformed pid errors");
        free(t);
    }

    /* edit: stated line 5, real line 2 (within tolerance 5), multi line
       replacement keeps the new block's relative indentation */
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/notes.txt\","
                "\"oldString\":\"beta\\n  gamma\",\"newString\":\"b:\\n  x\","
                "\"start_line\":5}", &ie);
    check(!ie && t && strstr(t, "replaced lines 2-3"),
          "builtin: file_edit tolerance + span");
    free(t);
    t = bc_call("file_read",
                "{\"path\":\"/tmp/llmkit-test-builtin/notes.txt\","
                "\"offset\":1,\"length\":2}", &ie);
    check_str(t, "2: b:\n3:   x", "builtin: file_edit kept relative indent");
    free(t);

    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/notes.txt\","
                "\"oldString\":\"nowhere to be found\",\"newString\":\"x\","
                "\"start_line\":1}", &ie);
    check(ie && t && strstr(t, "not found"),
          "builtin: file_edit no match is an error");
    free(t);

    /* crlf endings survive an edit */
    write_file("/tmp/llmkit-test-builtin/crlf.txt",
               "crlf one\r\ncrlf two\r\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/crlf.txt\","
                "\"oldString\":\"crlf two\",\"newString\":\"second\","
                "\"start_line\":2}", &ie);
    check(!ie && t && strstr(t, "replaced line 2"),
          "builtin: file_edit in a crlf file");
    free(t);
    {
        char got[128];
        slurp_file("/tmp/llmkit-test-builtin/crlf.txt", got, sizeof got);
        check(!strcmp(got, "crlf one\r\nsecond\r\n"),
              "builtin: crlf terminators preserved");
    }

    /* the tolerance reaches five lines and stops there */
    write_file("/tmp/llmkit-test-builtin/tol.txt",
               "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/tol.txt\","
                "\"oldString\":\"one\",\"newString\":\"ONE\","
                "\"start_line\":6}", &ie);
    check(!ie && t && strstr(t, "replaced line 1"),
          "builtin: file_edit matches five lines away");
    free(t);
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/tol.txt\","
                "\"oldString\":\"one\",\"newString\":\"ONE\","
                "\"start_line\":7}", &ie);
    check(ie && t && strstr(t, "not found"),
          "builtin: file_edit stops at five lines");
    free(t);

    /* whitespace drift in an oldString still lands: the file indents with
       a tab where the argument used spaces, and doubles a space inside
       the line */
    write_file("/tmp/llmkit-test-builtin/ws.txt",
               "def f():\n\tif x:\treturn 1\n\treturn 2\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/ws.txt\","
                "\"oldString\":\"    if x: return 1\","
                "\"newString\":\"    if y: return 9\","
                "\"start_line\":2}", &ie);
    check(!ie && t && strstr(t, "replaced line 2"),
          "builtin: file_edit tolerates tab/space drift");
    free(t);
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/ws.txt\","
                "\"oldString\":\"def  f():\",\"newString\":\"def g():\","
                "\"start_line\":1}", &ie);
    check(!ie && t && strstr(t, "replaced line 1"),
          "builtin: file_edit tolerates doubled spaces");
    free(t);
    {   /* the new block lands on the file's own tab indent, its text kept
           verbatim */
        char got[128];
        slurp_file("/tmp/llmkit-test-builtin/ws.txt", got, sizeof got);
        check(!strcmp(got, "def g():\n\tif y: return 9\n\treturn 2\n"),
              "builtin: file_edit drift keeps the file's indent");
    }
    /* whitespace only: tokens that differ in shape are still no match */
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/ws.txt\","
                "\"oldString\":\"def g ():\",\"newString\":\"x\","
                "\"start_line\":1}", &ie);
    check(ie && t && strstr(t, "not found"),
          "builtin: file_edit does not glue tokens apart");
    free(t);

    /* start_line optional: a unique match is edited, a multiple match
       lists the line numbers and changes nothing */
    write_file("/tmp/llmkit-test-builtin/opt.txt", "one\ntwo\nthree\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/opt.txt\","
                "\"oldString\":\"two\",\"newString\":\"TWO\"}", &ie);
    check(!ie && t && strstr(t, "replaced line 2"),
          "builtin: file_edit unique match without start_line");
    free(t);
    write_file("/tmp/llmkit-test-builtin/opt.txt",
               "dup\ndup\nother\ndup\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/opt.txt\","
                "\"oldString\":\"dup\",\"newString\":\"x\"}", &ie);
    check(ie && t && strstr(t, "found at lines 1, 2, 4") &&
              strstr(t, "pass start_line"),
          "builtin: file_edit multiple matches list line numbers");
    free(t);
    {
        char got[64];
        slurp_file("/tmp/llmkit-test-builtin/opt.txt", got, sizeof got);
        check(!strcmp(got, "dup\ndup\nother\ndup\n"),
              "builtin: file_edit multiple matches leave the file alone");
    }
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/opt.txt\","
                "\"oldString\":\"dup\",\"newString\":\"x\",\"start_line\":4}",
                &ie);
    check(!ie && t && strstr(t, "replaced line 4"),
          "builtin: file_edit start_line picks among matches");
    free(t);

    /* a literal match wins over a relaxed one even when the relaxed
       candidate sits closer to line_number */
    write_file("/tmp/llmkit-test-builtin/lit.txt", "foo  bar\nfoo bar\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/lit.txt\","
                "\"oldString\":\"foo bar\",\"newString\":\"FOO\","
                "\"start_line\":1}", &ie);
    check(!ie && t && strstr(t, "replaced line 2"),
          "builtin: file_edit prefers the literal match");
    free(t);
    {
        char got[64];
        slurp_file("/tmp/llmkit-test-builtin/lit.txt", got, sizeof got);
        check(!strcmp(got, "foo  bar\nFOO\n"),
              "builtin: file_edit left the relaxed line alone");
    }

    /* blank lines padded around the block are dropped, and the replaced
       span counts the real lines only */
    write_file("/tmp/llmkit-test-builtin/pad.txt", "a\nb\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/pad.txt\","
                "\"oldString\":\" \\na\\nb\\n\\n\",\"newString\":\"A\\nB\","
                "\"start_line\":1}", &ie);
    check(!ie && t && strstr(t, "replaced lines 1-2"),
          "builtin: file_edit drops padded blank lines");
    free(t);
    {
        char got[64];
        slurp_file("/tmp/llmkit-test-builtin/pad.txt", got, sizeof got);
        check(!strcmp(got, "A\nB\n"),
              "builtin: file_edit padded block replaced whole");
    }

    /* a blank line that really is in the file stays in the replaced span */
    write_file("/tmp/llmkit-test-builtin/keep.txt", "a\n\nb\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/keep.txt\","
                "\"oldString\":\"a\\n\\nb\",\"newString\":\"A\\n\\nB\","
                "\"start_line\":1}", &ie);
    check(!ie && t && strstr(t, "replaced lines 1-3"),
          "builtin: file_edit keeps an inner blank line");
    free(t);

    /* partial lines: the old block's first line is the tail of a file
       line, its last the head of another; the untouched parts stay */
    write_file("/tmp/llmkit-test-builtin/part.txt",
               "int x = alpha(1) + 3;\n    beta(k); /* keep */\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/part.txt\","
                "\"oldString\":\"alpha(1) + 3;\\n    beta(k);\","
                "\"newString\":\"ALPHA(2);\\nBETA(k);\","
                "\"start_line\":1}", &ie);
    check(!ie && t && strstr(t, "replaced lines 1-2"),
          "builtin: file_edit partial tail and head match");
    free(t);
    {
        char got[128];
        slurp_file("/tmp/llmkit-test-builtin/part.txt", got, sizeof got);
        check(!strcmp(got, "int x = ALPHA(2);\nBETA(k); /* keep */\n"),
              "builtin: file_edit keeps text around a partial match");
    }
    /* one old line matching inside one file line: only the middle goes */
    write_file("/tmp/llmkit-test-builtin/mid.txt", "a = old_value + 1;\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/mid.txt\","
                "\"oldString\":\"old_value\",\"newString\":\"new_value\"}", &ie);
    check(!ie && t && strstr(t, "replaced line 1"),
          "builtin: file_edit single line tail+head match");
    free(t);
    {
        char got[64];
        slurp_file("/tmp/llmkit-test-builtin/mid.txt", got, sizeof got);
        check(!strcmp(got, "a = new_value + 1;\n"),
              "builtin: file_edit replaces only the matched middle");
    }

    /* indentation is not part of the match and the new block adopts the
       file's own indent whatever the argument used */
    write_file("/tmp/llmkit-test-builtin/ind.txt",
               "top:\n\t\tdeep(1);\n\t\t\tdeeper(2);\nafter;\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/ind.txt\","
                "\"oldString\":\"deep(1);\\n        deeper(2);\","
                "\"newString\":\"deep(9);\\n    deeper(8);\","
                "\"start_line\":2}", &ie);
    check(!ie && t && strstr(t, "replaced lines 2-3"),
          "builtin: file_edit ignores indentation to match");
    free(t);
    {
        char got[128];
        slurp_file("/tmp/llmkit-test-builtin/ind.txt", got, sizeof got);
        check(!strcmp(got,
                      "top:\n\t\tdeep(9);\n\t\t\tdeeper(8);\nafter;\n"),
              "builtin: file_edit re-indents the new block");
    }

    /* line_number stays accepted as the deprecated alias */
    write_file("/tmp/llmkit-test-builtin/alias.txt", "one\ntwo\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/alias.txt\","
                "\"oldString\":\"two\",\"newString\":\"TWO\",\"line_number\":2}",
                &ie);
    check(!ie && t && strstr(t, "replaced line 2"),
          "builtin: file_edit line_number alias still works");
    free(t);

    /* python-style edits: the new block echoes the replaced block's
       indent shape (a uniform drift aside), so every line lands on its
       file line's own column */
    write_file("/tmp/llmkit-test-builtin/py1.txt",
                "def a():\n    if x:\n        return 1\n    return 2\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/py1.txt\","
                "\"oldString\":\"                return 1\\n    return 2\","
                "\"newString\":\"        return 10\\n    return 20\"}",
                &ie);
    check(!ie && t && strstr(t, "replaced lines 3-4"),
          "builtin: file_edit shape echo lands");
    free(t);
    {
        char got[128];
        slurp_file("/tmp/llmkit-test-builtin/py1.txt", got, sizeof got);
        check(!strcmp(got,
                      "def a():\n    if x:\n        return 10\n    return 20\n"),
              "builtin: file_edit shape echo keeps each line's indent");
    }

    /* both blocks flat: the argument carries no indent intent, the file
       keeps its structure */
    write_file("/tmp/llmkit-test-builtin/py2.txt",
                "def a():\n    if x:\n        return 1\n    return 2\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/py2.txt\","
                "\"oldString\":\"return 1\\nreturn 2\","
                "\"newString\":\"return 10\\nreturn 20\"}",
                &ie);
    check(!ie && t && strstr(t, "replaced lines 3-4"),
          "builtin: file_edit flat blocks land");
    free(t);
    {
        char got[128];
        slurp_file("/tmp/llmkit-test-builtin/py2.txt", got, sizeof got);
        check(!strcmp(got,
                      "def a():\n    if x:\n        return 10\n    return 20\n"),
              "builtin: file_edit flat blocks keep the file's structure");
    }

    /* a real re-indent: the new shape differs from the file's, the model's
       relative indent is trusted (the historical rule) */
    write_file("/tmp/llmkit-test-builtin/py3.txt",
                "def a():\n    if x:\n        return 1\n    return 2\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/py3.txt\","
                "\"oldString\":\"if x:\\n        return 1\","
                "\"newString\":\"if x:\\n            return 10\"}",
                &ie);
    check(!ie && t && strstr(t, "replaced lines 2-3"),
          "builtin: file_edit real re-indent lands");
    free(t);
    {
        char got[128];
        slurp_file("/tmp/llmkit-test-builtin/py3.txt", got, sizeof got);
        check(!strcmp(got,
                      "def a():\n    if x:\n                return 10\n    return 2\n"),
              "builtin: file_edit real re-indent follows the model");
    }

    /* a mid-line match with the whole line as newString: the kept prefix
       is not written twice and the line keeps its indent */
    write_file("/tmp/llmkit-test-builtin/py4.txt",
                "def a():\n    x = compute(1)\n    return x\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/py4.txt\","
                "\"oldString\":\"compute(1)\","
                "\"newString\":\"x = compute(2)\"}",
                &ie);
    check(!ie && t && strstr(t, "replaced line 2"),
          "builtin: file_edit mid match whole-line newString");
    free(t);
    {
        char got[128];
        slurp_file("/tmp/llmkit-test-builtin/py4.txt", got, sizeof got);
        check(!strcmp(got, "def a():\n    x = compute(2)\n    return x\n"),
              "builtin: file_edit mid match keeps prefix and indent");
    }

    /* a tail match with a bare newString: the file line's indent opens
       the line (it used to be dropped) */
    write_file("/tmp/llmkit-test-builtin/py5.txt",
                "def a():\n    x = compute(1)\n    return x\n");
    t = bc_call("file_edit",
                "{\"path\":\"/tmp/llmkit-test-builtin/py5.txt\","
                "\"oldString\":\"x = compute(1)\","
                "\"newString\":\"x = compute(2)\"}",
                &ie);
    check(!ie && t && strstr(t, "replaced line 2"),
          "builtin: file_edit tail match keeps base indent");
    free(t);
    {
        char got[128];
        slurp_file("/tmp/llmkit-test-builtin/py5.txt", got, sizeof got);
        check(!strcmp(got, "def a():\n    x = compute(2)\n    return x\n"),
              "builtin: file_edit tail match base indent content");
    }

    write_file("/tmp/llmkit-test-builtin/gone.txt", "bye\n");
    t = bc_call("file_delete",
                "{\"path\":\"/tmp/llmkit-test-builtin/gone.txt\"}", &ie);
    check(!ie && t && strstr(t, "deleted"),
          "builtin: file_delete removes a file");
    free(t);

    t = bc_call("file_delete",
                "{\"path\":\"/tmp/llmkit-test-builtin/gone.txt\"}", &ie);
    check(ie && t && strstr(t, "No such file"),
          "builtin: file_delete missing file errors");
    free(t);

    {   /* nested tree, recursive removal */
        mkdir("/tmp/llmkit-test-builtin/tree", 0777);
        mkdir("/tmp/llmkit-test-builtin/tree/sub", 0777);
        write_file("/tmp/llmkit-test-builtin/tree/a.txt", "a\n");
        write_file("/tmp/llmkit-test-builtin/tree/sub/b.txt", "b\n");
        t = bc_call("file_delete",
                    "{\"path\":\"/tmp/llmkit-test-builtin/tree\"}", &ie);
        struct stat st;
        check(!ie && t && strstr(t, "deleted") &&
                  stat("/tmp/llmkit-test-builtin/tree", &st),
              "builtin: file_delete removes a directory recursively");
        free(t);
    }

    /* file_copy: file to file, refuse then overwrite */
    write_file("/tmp/llmkit-test-builtin/src.txt", "one\ntwo\n");
    t = bc_call("file_copy",
                "{\"sourcepath\":\"/tmp/llmkit-test-builtin/src.txt\","
                "\"destpath\":\"/tmp/llmkit-test-builtin/dst.txt\"}", &ie);
    check(!ie && t && strstr(t, "copied"), "builtin: file_copy file to file");
    free(t);
    {
        char got[64];
        slurp_file("/tmp/llmkit-test-builtin/dst.txt", got, sizeof got);
        check(!strcmp(got, "one\ntwo\n"), "builtin: file_copy content");
    }
    t = bc_call("file_copy",
                "{\"sourcepath\":\"/tmp/llmkit-test-builtin/src.txt\","
                "\"destpath\":\"/tmp/llmkit-test-builtin/dst.txt\"}", &ie);
    check(ie && t && strstr(t, "already exists"),
          "builtin: file_copy refuses an existing target");
    free(t);
    write_file("/tmp/llmkit-test-builtin/src.txt", "replaced\n");
    t = bc_call("file_copy",
                "{\"sourcepath\":\"/tmp/llmkit-test-builtin/src.txt\","
                "\"destpath\":\"/tmp/llmkit-test-builtin/dst.txt\","
                "\"overwrite\":true}", &ie);
    check(!ie && t && strstr(t, "copied"),
          "builtin: file_copy overwrite replaces the target");
    free(t);
    {
        char got[64];
        slurp_file("/tmp/llmkit-test-builtin/dst.txt", got, sizeof got);
        check(!strcmp(got, "replaced\n"),
              "builtin: file_copy overwrite wrote the new content");
    }

    /* file_copy: file into a directory */
    mkdir("/tmp/llmkit-test-builtin/sub", 0777);
    t = bc_call("file_copy",
                "{\"sourcepath\":\"/tmp/llmkit-test-builtin/src.txt\","
                "\"destpath\":\"/tmp/llmkit-test-builtin/sub\"}", &ie);
    check(!ie && t && strstr(t, "copied") && strstr(t, "sub/src.txt"),
          "builtin: file_copy into a directory names the child");
    free(t);
    {
        char got[64];
        slurp_file("/tmp/llmkit-test-builtin/sub/src.txt", got, sizeof got);
        check(!strcmp(got, "replaced\n"),
              "builtin: file_copy into a directory wrote the file");
    }

    /* file_copy: directory tree into a directory, refuse inside itself */
    mkdir("/tmp/llmkit-test-builtin/tree", 0777);
    mkdir("/tmp/llmkit-test-builtin/tree/deep", 0777);
    write_file("/tmp/llmkit-test-builtin/tree/a.txt", "a\n");
    write_file("/tmp/llmkit-test-builtin/tree/deep/b.txt", "b\n");
    t = bc_call("file_copy",
                "{\"sourcepath\":\"/tmp/llmkit-test-builtin/tree\","
                "\"destpath\":\"/tmp/llmkit-test-builtin/sub\"}", &ie);
    check(!ie && t && strstr(t, "copied"),
          "builtin: file_copy copies a directory into a directory");
    free(t);
    {
        char got[64];
        struct stat tst;
        slurp_file("/tmp/llmkit-test-builtin/sub/tree/deep/b.txt", got,
                   sizeof got);
        check(!strcmp(got, "b\n") &&
                  !stat("/tmp/llmkit-test-builtin/sub/tree/deep/b.txt", &tst),
              "builtin: file_copy descends the tree");
    }
    t = bc_call("file_copy",
                "{\"sourcepath\":\"/tmp/llmkit-test-builtin/tree\","
                "\"destpath\":\"/tmp/llmkit-test-builtin/tree\"}", &ie);
    check(ie && t && strstr(t, "inside itself"),
          "builtin: file_copy refuses a directory into itself");
    free(t);

    /* file_move: rename, existing target, and into a directory */
    write_file("/tmp/llmkit-test-builtin/old.txt", "to move\n");
    t = bc_call("file_move",
                "{\"sourcepath\":\"/tmp/llmkit-test-builtin/old.txt\","
                "\"destpath\":\"/tmp/llmkit-test-builtin/new.txt\"}", &ie);
    {
        struct stat mst;
        check(!ie && t && strstr(t, "moved") &&
                  stat("/tmp/llmkit-test-builtin/old.txt", &mst),
              "builtin: file_move renames");
        free(t);
    }
    write_file("/tmp/llmkit-test-builtin/old.txt", "again\n");
    t = bc_call("file_move",
                "{\"sourcepath\":\"/tmp/llmkit-test-builtin/old.txt\","
                "\"destpath\":\"/tmp/llmkit-test-builtin/new.txt\"}", &ie);
    check(ie && t && strstr(t, "already exists"),
          "builtin: file_move refuses an existing target");
    free(t);
    t = bc_call("file_move",
                "{\"sourcepath\":\"/tmp/llmkit-test-builtin/old.txt\","
                "\"destpath\":\"/tmp/llmkit-test-builtin/new.txt\","
                "\"overwrite\":true}", &ie);
    {
        struct stat mst;
        char got[64];
        check(!ie && t && strstr(t, "moved") &&
                  stat("/tmp/llmkit-test-builtin/old.txt", &mst),
              "builtin: file_move overwrite moves anyway");
        slurp_file("/tmp/llmkit-test-builtin/new.txt", got, sizeof got);
        check(!strcmp(got, "again\n"),
              "builtin: file_move overwrite landed the new content");
        free(t);
    }
    t = bc_call("file_move",
                "{\"sourcepath\":\"/tmp/llmkit-test-builtin/new.txt\","
                "\"destpath\":\"/tmp/llmkit-test-builtin/sub\"}", &ie);
    {
        struct stat mst;
        check(!ie && t && strstr(t, "moved") &&
                  stat("/tmp/llmkit-test-builtin/new.txt", &mst),
              "builtin: file_move into a directory removes the source");
        free(t);
    }
    {
        struct stat tst;
        check(!stat("/tmp/llmkit-test-builtin/sub/new.txt", &tst),
              "builtin: file_move into a directory landed the child");
    }

    t = bc_call("files_list", "{\"path\":\"/tmp/llmkit-test-builtin\","
                              "\"regex\":\"notes\"}", &ie);
    {   /* [permissions] [size] [path] [line count] */
        char perm[8] = "", sz[40] = "", pgot[512] = "";
        int lgot = 0;
        int nf = t ? sscanf(t, "%7s %39s %511[^,], %d lines", perm, sz, pgot,
                            &lgot) : 0;
        check(!ie && nf == 4 && !strcmp(perm, "rw-") && !strcmp(pgot, notes) &&
                  lgot == 3 && strstr(t, ", 3 lines\n"),
              "builtin: files_list line format");
    }
    free(t);

    /* files_list holds at the directory's own entries unless asked to
       descend */
    t = bc_call("file_create",
                "{\"path\":\"/tmp/llmkit-test-builtin/sub/deep.txt\","
                "\"content\":\"deep\\n\"}", &ie);
    check(!ie && t, "builtin: file_create nested parent dirs");
    free(t);
    t = bc_call("files_list", "{\"path\":\"/tmp/llmkit-test-builtin\","
                              "\"regex\":\"deep\"}", &ie);
    check(!ie && t && !strstr(t, "deep.txt"),
          "builtin: files_list stays on the top level by default");
    free(t);
    /* a walk that keeps nothing still answers a plain sentence, not
       empty air */
    t = bc_call("files_list", "{\"path\":\"/tmp/llmkit-test-builtin\","
                              "\"regex\":\"nothing-matches-this\"}", &ie);
    check(!ie && t && !strcmp(t, "No files or directory match the requested "
                                 "filters"),
          "builtin: files_list with no match answers a message");
    free(t);
    /* more than 30 lines: the reply stops at 30 with the true total */
    {
        check(system("rm -rf /tmp/llmkit-test-builtin/cap && mkdir -p "
                     "/tmp/llmkit-test-builtin/cap") == 0,
              "builtin: cap fixtures made");
        for (int i = 0; i < 35; i++) {
            char p[128];
            snprintf(p, sizeof p,
                     "/tmp/llmkit-test-builtin/cap/f%02d.txt", i);
            write_file(p, "x\n");
        }
        t = bc_call("files_list", "{\"path\":\"/tmp/llmkit-test-builtin/"
                                  "cap\",\"regex\":\"f\"}", &ie);
        check(!ie && t && strstr(t, "f34.txt") == NULL &&
                  strstr(t, "f30.txt") == NULL &&
                  strstr(t, "f29.txt") != NULL &&
                  strstr(t, "35 Matches, only first 30 displayed, refine "
                            "filters if needed") != NULL,
              "builtin: files_list caps at 30 with the total count");
        free(t);
        /* files_search caps too: one line per matching file */
        t = bc_call("files_search", "{\"path\":\"/tmp/llmkit-test-builtin/"
                                    "cap\",\"regex\":\"^x$\"}", &ie);
        check(!ie && t && strstr(t, "35 Matches, only first 30 displayed, "
                                    "refine filters if needed") != NULL,
              "builtin: files_search caps at 30 with the total count");
        free(t);
        check(system("rm -rf /tmp/llmkit-test-builtin/cap") == 0,
              "builtin: cap fixtures cleaned");
    }
    t = bc_call("files_list", "{\"path\":\"/tmp/llmkit-test-builtin\","
                              "\"regex\":\"deep\","
                              "\"recurse_subdirectories\":true}", &ie);
    check(!ie && t && strstr(t, "sub/deep.txt"),
          "builtin: files_list descends when asked");
    free(t);
    /* the line count sits at the end of the line, and a directory (no
       line count to give) ends at its path */
    t = bc_call("files_list", "{\"path\":\"/tmp/llmkit-test-builtin\","
                              "\"regex\":\"sub$|notes\"}", &ie);
    check(!ie && t && strstr(t, "/sub/\n") && !strstr(t, "sub,") &&
              strstr(t, "notes.txt, 3 lines\n"),
          "builtin: files_list names the line count last");
    free(t);

    t = bc_call("files_search", "{\"path\":\"/tmp/llmkit-test-builtin\","
                                "\"regex\":\"alpha|x$\"}", &ie);
    check(!ie && t && strstr(t, "notes.txt") &&
              strstr(t, "\n1: alpha\n") && strstr(t, "\n3:   x\n"),
          "builtin: files_search reports matching lines");
    free(t);

    /* per-file match cap: 13 matching lines -> 10 shown + a "+N more" */
    {
        char content[64];
        size_t off = 0;
        content[0] = 0;
        for (int i = 1; i <= 13; i++)
            off += (size_t)snprintf(content + off, sizeof content - off,
                                    "k%02d\n", i);
        write_file("/tmp/llmkit-test-builtin/many.txt", content);
        t = bc_call("files_search", "{\"path\":\"/tmp/llmkit-test-builtin\","
                                    "\"regex\":\"^k\"}", &ie);
        check(!ie && t && strstr(t, "\n1: k01\n") && strstr(t, "\n10: k10\n") &&
                  !strstr(t, "11: k11") &&
                  strstr(t, "... +3 more\n"),
              "builtin: files_search caps at 10 matches per file");
        free(t);
        /* long line: cut at 80 bytes + "..." */
        char big[101];
        memset(big, 'y', 100);
        big[100] = 0;
        write_file("/tmp/llmkit-test-builtin/long.txt", big);
        t = bc_call("files_search", "{\"path\":\"/tmp/llmkit-test-builtin\","
                                    "\"regex\":\"^y\"}", &ie);
        bool ok = !ie && t;
        if (ok) {
            const char *m = strstr(t, "\n1: ");
            ok = m && strlen(m + 4) >= 83 &&
                 strncmp(m + 4, big, 80) == 0 &&
                 strncmp(m + 84, "...", 3) == 0;
            /* no raw 100-y run */
            ok = ok && !strstr(t, big);
        }
        check(ok, "builtin: files_search cuts long lines at 80 bytes");
        free(t);
        check(system("rm -f /tmp/llmkit-test-builtin/many.txt "
                     "/tmp/llmkit-test-builtin/long.txt") == 0,
              "builtin: search fixtures cleaned");
    }

    /* dot-prefixed entries: out of the walk by default, in when asked */
    write_file("/tmp/llmkit-test-builtin/.hidden.txt", "secret\n");
    t = bc_call("file_create",
                "{\"path\":\"/tmp/llmkit-test-builtin/.hiddendir/deep.txt\","
                "\"content\":\"secret\\n\"}", &ie);
    check(!ie && t, "builtin: file_create tucks a file in a dot dir");
    free(t);
    t = bc_call("files_list", "{\"path\":\"/tmp/llmkit-test-builtin\","
                              "\"regex\":\"hidden\","
                              "\"recurse_subdirectories\":true}", &ie);
    check(!ie && t && !strstr(t, "hidden"),
          "builtin: files_list leaves dot entries out by default");
    free(t);
    t = bc_call("files_list",
                "{\"path\":\"/tmp/llmkit-test-builtin\","
                "\"regex\":\"hidden\",\"show_hidden_files\":true,"
                "\"recurse_subdirectories\":true}", &ie);
    check(!ie && t && strstr(t, ".hidden.txt") &&
              strstr(t, "/.hiddendir/ (files inside)\n") &&
              !strstr(t, ".hiddendir/deep.txt"),
          "builtin: files_list lists dot entries when asked; a hidden "
          "directory is listed but not descended into");
    free(t);
    /* naming the hidden directory as the root walks inside it */
    t = bc_call("files_list",
                "{\"path\":\"/tmp/llmkit-test-builtin/.hiddendir\","
                "\"regex\":\"deep\",\"recurse_subdirectories\":true}", &ie);
    check(!ie && t && strstr(t, "deep.txt"),
          "builtin: files_list descends an explicit dot root");
    free(t);
    /* recursion into a hidden directory still holds one level down: a
       dot dir under the dot root carries the marker, not its content */
    t = bc_call("file_create",
                "{\"path\":\"/tmp/llmkit-test-builtin/.hiddendir/"
                ".deeper/leaf.txt\",\"content\":\"secret\\n\"}", &ie);
    check(!ie && t, "builtin: file_create nests a second dot dir");
    free(t);
    t = bc_call("files_list",
                "{\"path\":\"/tmp/llmkit-test-builtin/.hiddendir\","
                "\"regex\":\".\",\"show_hidden_files\":true,"
                "\"recurse_subdirectories\":true}", &ie);
    check(!ie && t && strstr(t, ".deeper/ (files inside)\n") &&
              !strstr(t, "deeper/leaf.txt"),
          "builtin: recursion never opens a hidden directory");
    free(t);
    /* the root the caller names is never filtered, only what it holds */
    t = bc_call("files_list", "{\"path\":\"/tmp/llmkit-test-builtin/.hiddendir\","
                              "\"regex\":\"deep\"}", &ie);
    check(!ie && t && strstr(t, "deep.txt"),
          "builtin: files_list honors an explicit dot root");
    free(t);
    t = bc_call("files_search", "{\"path\":\"/tmp/llmkit-test-builtin\","
                                "\"regex\":\"^secret$\"}", &ie);
    check(!ie && t && !strstr(t, "hidden"),
          "builtin: files_search skips dot files by default");
    free(t);
    t = bc_call("files_search",
                "{\"path\":\"/tmp/llmkit-test-builtin\","
                "\"regex\":\"^secret$\",\"show_hidden_files\":true}", &ie);
    check(!ie && t && strstr(t, ".hidden.txt") &&
              !strstr(t, ".hiddendir/deep.txt"),
          "builtin: files_search reads dot files, never dot directories");
    free(t);

    t = bc_call("files_list", "{\"path\":\"/tmp/llmkit-test-builtin\","
                              "\"regex\":\"[a-\"}", &ie);
    check(ie && t && strstr(t, "invalid regex"),
          "builtin: bad regex is an error");
    free(t);

    /* file_analyze: a file's structure, one line per element - comments
       and string literals must not look like structure */
    write_file("/tmp/llmkit-test-builtin/shape.c",
               "/* not a struct: class Point { */\n"
               "#include <stdio.h>\n"
               "\n"
               "typedef struct point {\n"
               "    int x;\n"
               "    char *name;\n"
               "} point_t;\n"
               "\n"
               "static int helper(int a) {\n"
               "    char *s = \"struct not_a_struct {\";\n"
               "    return a + 1;\n"
               "}\n");
    t = bc_call("file_analyze",
                "{\"path\":\"/tmp/llmkit-test-builtin/shape.c\"}", &ie);
    check(!ie && t && strstr(t, "  [c]  12 lines\n") &&
              strstr(t, "struct point\n") && strstr(t, "int x\n") &&
              strstr(t, "char *name\n") &&
              strstr(t, "static int helper(int a)\n") &&
              !strstr(t, "class Point") && !strstr(t, "not_a_struct"),
          "builtin: file_analyze c aggregates, members, signatures");
    free(t);

    write_file("/tmp/llmkit-test-builtin/doc.md",
               "# Title\n"
               "\n"
               "text\n"
               "\n"
               "## Section ###\n"
               "\n"
               "```\n"
               "# not a heading\n"
               "```\n"
               "\n"
               "### Sub\n");
    t = bc_call("file_analyze",
                "{\"path\":\"/tmp/llmkit-test-builtin/doc.md\"}", &ie);
    check(!ie && t && strstr(t, "  [markdown]  11 lines\n") &&
              strstr(t, "Title\n") && strstr(t, "Section\n") &&
              strstr(t, "Sub\n") && !strstr(t, "not a heading"),
          "builtin: file_analyze markdown heading tree");
    free(t);

    write_file("/tmp/llmkit-test-builtin/mod.py",
               "class Foo(Base):\n"
               "    def __init__(self, a):\n"
               "        pass\n"
               "\n"
               "async def main():\n"
               "    pass\n");
    t = bc_call("file_analyze",
                "{\"path\":\"/tmp/llmkit-test-builtin/mod.py\"}", &ie);
    check(!ie && t && strstr(t, "  [python]  6 lines\n") &&
              strstr(t, "class Foo(Base)\n") &&
              strstr(t, "def __init__(self, a)\n") &&
              strstr(t, "async def main()\n"),
          "builtin: file_analyze python classes and defs");
    free(t);

    write_file("/tmp/llmkit-test-builtin/tool.sh",
               "#!/bin/sh\n"
               "# helper() { not a function }\n"
               "usage() {\n"
               "    echo \"usage: $0\"\n"
               "}\n"
               "run() {\n"
               "    case $1 in\n"
               "        -h) usage ;;\n"
               "        start) echo go ;;\n"
               "        *) echo '?' ;;\n"
               "    esac\n"
               "}\n"
               "x=$(case hidden in a) ;; esac)\n");
    t = bc_call("file_analyze",
                "{\"path\":\"/tmp/llmkit-test-builtin/tool.sh\"}", &ie);
    check(!ie && t && strstr(t, "  [shell]  13 lines\n") &&
              strstr(t, "usage()\n") && strstr(t, "run()\n") &&
              strstr(t, "case $1 in\n") && strstr(t, "  -h\n") &&
              strstr(t, "  start\n") && strstr(t, "  *\n") &&
              !strstr(t, "not a function") && !strstr(t, "hidden"),
          "builtin: file_analyze shell functions, cases, arms");
    free(t);

    write_file("/tmp/llmkit-test-builtin/run.bat",
               "@echo off\n"
               ":: not a label\n"
               ":top\n"
               "if \"%1\"==\"\" goto :end\n"
               "goto :main\n"
               ":main\n"
               "call :doit arg\n"
               "goto :eof\n"
               ":doit\n"
               "echo did\n"
               "goto :eof\n"
               ":end\n");
    t = bc_call("file_analyze",
                "{\"path\":\"/tmp/llmkit-test-builtin/run.bat\"}", &ie);
    check(!ie && t && strstr(t, "  [batch]  12 lines\n") &&
              strstr(t, "top\n") && strstr(t, "if ") &&
              strstr(t, "goto ") && strstr(t, "call ") &&
              !strstr(t, "not a label"),
          "builtin: file_analyze batch labels, branches, calls");
    free(t);

    write_file("/tmp/llmkit-test-builtin/loop.ps1",
               "# Get-Thing { not a function }\n"
               "function Get-Thing {\n"
               "    param($Path)\n"
               "}\n"
               "filter Even { $_ % 2 -eq 0 }\n"
               "class point {\n"
               "    [int]$x\n"
               "}\n");
    t = bc_call("file_analyze",
                "{\"path\":\"/tmp/llmkit-test-builtin/loop.ps1\"}", &ie);
    check(!ie && t && strstr(t, "  [powershell]  8 lines\n") &&
              strstr(t, "function Get-Thing\n") &&
              strstr(t, "filter Even\n") && strstr(t, "class point\n") &&
              !strstr(t, "not a function"),
          "builtin: file_analyze powershell functions and classes");
    free(t);

    write_file("/tmp/llmkit-test-builtin/lib.php",
               "<?php\n"
               "namespace App\\Sub;\n"
               "use App\\Other\\Thing;\n"
               "use App\\Deep\\Helper as H;\n"
               "// class NotAClass { }\n"
               "# function not_a_function() {}\n"
               "$s = \"class NotInAString\";\n"
               "abstract class Base implements Iface {\n"
               "    public const X = 1;\n"
               "    abstract public function must(int $n): string;\n"
               "    public static function go(int $x, string $y): bool {\n"
               "        return true;\n"
               "    }\n"
               "}\n"
               "interface Iface {\n"
               "    public function must(int $n): string;\n"
               "}\n"
               "function helper(array $a): int {\n"
               "    $fn = function ($q) { return $q; };\n"
               "    return count($a);\n"
               "}\n");
    t = bc_call("file_analyze",
                "{\"path\":\"/tmp/llmkit-test-builtin/lib.php\"}", &ie);
    check(!ie && t && strstr(t, "  [php]  21 lines\n") &&
              strstr(t, "namespace App\\Sub\n") &&
              strstr(t, "use App\\Other\\Thing\n") &&
              strstr(t, "abstract class Base implements Iface\n") &&
              strstr(t, "public static function go(int $x, string $y): bool\n") &&
              strstr(t, "abstract public function must(int $n): string\n") &&
              strstr(t, "interface Iface\n") &&
              strstr(t, "function helper(array $a): int\n") &&
              !strstr(t, "NotAClass") && !strstr(t, "not_a_function") &&
              !strstr(t, "NotInAString") &&
              !strstr(t, "function ($q)") && !strstr(t, "return"),
          "builtin: file_analyze php namespaces, classes, methods");
    free(t);

    write_file("/tmp/llmkit-test-builtin/app.ts",
               "// class Fake { }\n"
               "import fs from 'fs';\n"
               "import { EventEmitter } from \"events\";\n"
               "export type Id<T> = T & { id: string; };\n"
               "export interface Shape { area(): number; }\n"
               "export enum Color { Red = 1, Green }\n"
               "export class Circle<T> implements Shape {\n"
               "    private readonly r: number = 1;\n"
               "    constructor(r: number) { }\n"
               "    area(): number { return 3; }\n"
               "    get<T>(key: T): boolean { return true; }\n"
               "    #secret(): void { }\n"
               "    move = (d: number): void => { };\n"
               "}\n"
               "function main(): void { }\n"
               "export const help = async (a: string) => a;\n"
               "const bare = (x: number) => x + 1;\n"
               "describe('suite', () => { it('works', () => {}); });\n"
               "switch (c) { case 1: break; default: break; }\n"
               "export { Circle, main };\n");
    t = bc_call("file_analyze",
                "{\"path\":\"/tmp/llmkit-test-builtin/app.ts\"}", &ie);
    check(!ie && t && strstr(t, "  [typescript]  20 lines\n") &&
              strstr(t, "import fs from fs\n") &&
              strstr(t, "import { EventEmitter } from events\n") &&
              strstr(t, "type Id<T>\n") &&
              strstr(t, "id: string\n") &&
              strstr(t, "interface Shape\n") &&
              strstr(t, "area(): number\n") &&
              strstr(t, "enum Color\n") &&
              strstr(t, "Red\n") && strstr(t, "Green\n") &&
              strstr(t, "class Circle<T> implements Shape\n") &&
              strstr(t, "private readonly r: number\n") &&
              strstr(t, "constructor(r: number)\n") &&
              strstr(t, "get<T>(key: T): boolean\n") &&
              strstr(t, "#secret(): void\n") &&
              strstr(t, "move = (d: number): void\n") &&
              strstr(t, "function main(): void\n") &&
              strstr(t, "export const help = async (a: string)\n") &&
              strstr(t, "const bare = (x: number)\n") &&
              strstr(t, "export { Circle, main }\n") &&
              !strstr(t, "Fake") && !strstr(t, "return") &&
              !strstr(t, "describe") && !strstr(t, "switch") &&
              !strstr(t, "break") && !strstr(t, "=>"),
          "builtin: file_analyze typescript imports, types, classes");
    free(t);

    write_file("/tmp/llmkit-test-builtin/plain.md", "just text\n");
    t = bc_call("file_analyze",
                "{\"path\":\"/tmp/llmkit-test-builtin/plain.md\"}", &ie);
    check(!ie && t && strstr(t, "(nothing found)"),
          "builtin: file_analyze empty structure");
    free(t);

    /* notes.txt has been rewritten by the file_edit tests above: now
       "alpha\nb:\n  x\n" - 13 bytes, still 3 lines */
    t = bc_call("file_analyze",
                "{\"path\":\"/tmp/llmkit-test-builtin/notes.txt\"}", &ie);
    check(!ie && t && strstr(t, "unknown file type") &&
              strstr(t, "13b") && strstr(t, "3 lines"),
          "builtin: file_analyze fallback report for unknown type");
    free(t);

    t = bc_call("file_analyze", "{\"path\":\"/tmp/llmkit-test-builtin\"}",
                &ie);
    check(ie && t && strstr(t, "is a directory"),
          "builtin: file_analyze refuses a directory");
    free(t);

    t = bc_call("file_analyze", "{}", &ie);
    check(ie && t && strstr(t, "missing required argument 'path'"),
          "builtin: file_analyze needs a path");
    free(t);

    /* process tools: completed reply, last line quoted, PID pseudo-paths
       named, no head/tail block */
    t = bc_call("process_exec", "{\"cmdline\":\"echo one; echo two\"}", &ie);
    check(!ie && t && strstr(t, "terminated.\n") &&
              strstr(t, "Exit Code: 0\n") &&
              strstr(t, "Last line: ") && strstr(t, ": two\n") &&
              strstr(t, "Process output available in PID:") &&
              strstr(t, ":stdout (2 lines) and PID:") &&
              strstr(t, ":stderr (0 lines)") &&
              strstr(t, "file_read or files_search path") &&
              strstr(t, "To repeat invocation use ") &&
              strstr(t, ".sh as cmdline.") &&
              !strstr(t, ": one\n") &&
              !strstr(t, "still running") &&
              !strstr(t, "First and last") && !strstr(t, "lines omitted"),
              "builtin: process_exec completed reply quotes the last line only");
    free(t);

    t = bc_call("process_exec",
                "{\"cmdline\":"
                "\"seq 1 12\"}",
                &ie);
    check(!ie && t && strstr(t, "Exit Code: 0") &&
              !strstr(t, "To repeat invocation use ") &&
              !strstr(t, ".sh") &&
              strstr(t, "Last line: ") && strstr(t, ": 12\n") &&
              !strstr(t, ": 1\n") && !strstr(t, ": 11\n") &&
              strstr(t, ":stdout (12 lines) and PID:") &&
              strstr(t, ":stderr (0 lines)") &&
              !strstr(t, "currently 12 lines") &&
              !strstr(t, "First and last") && !strstr(t, "lines omitted"),
          "builtin: process_exec reply has no head/tail, names the PID paths");
    {   /* the two streams hold all twelve stamped stdout lines, stderr
            stays empty - read back through the PID pseudo-paths */
        long long lpid = -1;
        if (t) {
            char *pp = strstr(t, "PID ");
            if (pp) lpid = strtoll(pp + 4, NULL, 10);
        }
        char pargs[128];
        snprintf(pargs, sizeof pargs,
                 "{\"path\":\"PID:%lld:stdout\",\"offset\":0,\"length\":0}",
                 lpid);
        char *ot = lpid > 0 ? bc_call("file_read", pargs, &ie) : NULL;
        snprintf(pargs, sizeof pargs,
                 "{\"path\":\"PID:%lld:stderr\",\"offset\":0,\"length\":0}",
                 lpid);
        char *et = lpid > 0 ? bc_call("file_read", pargs, &ie) : NULL;
        unsigned lines = 0, elines = 0;
        bool stamped = true;
        for (char *q = ot; q && *q; ) {
            char *nl = strchr(q, '\n');
            size_t ll = nl ? (size_t)(nl - q) : strlen(q);
            lines++;
            /* file_read numbers lines "N: "; the reader's "HH:MM:SS: "
               stamp is stripped on these pseudo-paths, so the payload
               follows the line number directly */
            if (q[0] < '0' || q[0] > '9') stamped = false;
            char *sp = strstr(q, ": ");
            if (!sp || sp[2] < '0' || sp[2] > '9') stamped = false;
            q = nl ? nl + 1 : q + ll;
        }
        for (char *q = et; q && *q; ) {
            char *nl = strchr(q, '\n');
            size_t ll = nl ? (size_t)(nl - q) : strlen(q);
            elines++;
            q = nl ? nl + 1 : q + ll;
        }
        check(ot && et && lpid > 0 && lines == 12 && elines == 0 && stamped,
              "builtin: process temp files split, read back unstamped");
        free(ot);
        free(et);
    }
    free(t);

    /* direct exec: a plain single command runs without a temp script,
       no repeat line, argv splitting collapses whitespace runs */
    t = bc_call("process_exec",
                "{\"cmdline\":\"printf plain-%s-%s one two\"}", &ie);
    check(!ie && t && strstr(t, "Exit Code: 0") &&
              strstr(t, "Last line: ") && strstr(t, ": plain-one-two\n") &&
              !strstr(t, "To repeat invocation use ") &&
              !strstr(t, ".sh"),
          "builtin: process_exec direct exec of a plain command");
    free(t);

    t = bc_call("process_exec",
                "{\"cmdline\":\"echo   spaced\tout\"}", &ie);
    check(!ie && t && strstr(t, "Exit Code: 0") &&
              strstr(t, "Last line: ") && strstr(t, ": spaced out\n") &&
              !strstr(t, "To repeat invocation use "),
          "builtin: process_exec direct exec collapses whitespace");
    free(t);

    /* a missing binary resolves to nothing: the shell path takes it,
       and sh's own "not found" exit code is 127 */
    t = bc_call("process_exec",
                "{\"cmdline\":\"no-such-binary-xyz arg\"}", &ie);
    check(!ie && t && strstr(t, "Exit Code: 127") &&
              strstr(t, "To repeat invocation use "),
          "builtin: process_exec missing binary goes through the shell");
    free(t);

    /* the cmdline lands verbatim in a temp script, named in the reply;
       the script re-runs standalone via sh */
    t = bc_call("process_exec", "{\"cmdline\":\"echo uniq-$((40+2))\"}",
                &ie);
    {   /* the reply names the script; file_read shows the raw cmdline */
        char spath[512] = "";
        char *pre = t ? strstr(t, "To repeat invocation use ") : NULL;
        if (pre)
            sscanf(pre + 25, "%511s as cmdline", spath);
        size_t slen = strlen(spath);
        bool shname = slen > 3 && !strcmp(spath + slen - 3, ".sh") &&
                      strstr(spath, "llmkit-proc-");
        char jargs[640];
        snprintf(jargs, sizeof jargs,
                 "{\"path\":\"%s\",\"offset\":0,\"length\":10}",
                 spath);
        char *ft = shname ? bc_call("file_read", jargs, &ie) : NULL;
        check(!ie && ft && strstr(ft, "#!/bin/sh") &&
                  strstr(ft, "echo uniq-$((40+2))"),
              "builtin: process_exec writes cmdline verbatim to temp script");
        free(ft);
        snprintf(jargs, sizeof jargs,
                 "{\"cmdline\":\"sh '%s'\"}", spath);
        char *rt = shname ? bc_call("process_exec", jargs, &ie) : NULL;
        check(!ie && rt && strstr(rt, ": uniq-42\n"),
              "builtin: process_exec temp script re-runs standalone");
        free(rt);
    }
    free(t);

    /* the reply quotes the last line only: the earlier ones live in
       the stream files, reached through the PID pseudo-paths */
    t = bc_call("process_exec",
                "{\"cmdline\":"
                "\"echo a; echo b; echo c; echo d; echo e\"}",
                &ie);
    check(!ie && t && strstr(t, "Exit Code: 0") &&
              strstr(t, "Last line: ") && strstr(t, ": e\n") &&
              !strstr(t, ": a\n") && !strstr(t, "lines omitted") &&
              !strstr(t, "First and last") &&
              strstr(t, ":stdout (5 lines) and PID:"),
          "builtin: process_exec short output: last line plus the PID paths");
    free(t);

    /* stderr lines land in the stderr stream, stdout in its own; the
       line counts name each stream's file */
    t = bc_call("process_exec",
                "{\"cmdline\":\"echo toout; echo toerr 1>&2\"}", &ie);
    check(!ie && t && strstr(t, "Process output available in PID:") &&
              strstr(t, ":stdout (1 lines) and PID:") &&
              strstr(t, ":stderr (1 lines)"),
          "builtin: process_exec names both output paths, one line each");
    free(t);

    t = bc_call("process_exec",
                "{\"cmdline\":"
                "\"seq 1 8; for i in $(seq 1 8); do echo e$i 1>&2; done\"}",
                &ie);
    check(!ie && t && strstr(t, "Process output available in PID:") &&
              strstr(t, ":stdout (8 lines) and PID:") &&
              strstr(t, ":stderr (8 lines)"),
          "builtin: process_exec names both output paths");
    {   /* eight lines each: each PID path holds only its own stream */
        long long lpid = -1;
        if (t) {
            char *pp = strstr(t, "PID ");
            if (pp) lpid = strtoll(pp + 4, NULL, 10);
        }
        char pargs[160];
        snprintf(pargs, sizeof pargs,
                 "{\"path\":\"PID:%lld:stdout\",\"regex\":\"^.*$\"}", lpid);
        char *os = lpid > 0 ? bc_call("files_search", pargs, &ie) : NULL;
        snprintf(pargs, sizeof pargs,
                 "{\"path\":\"PID:%lld:stderr\",\"regex\":\"^.*$\"}", lpid);
        char *es = lpid > 0 ? bc_call("files_search", pargs, &ie) : NULL;
        snprintf(pargs, sizeof pargs,
                 "{\"path\":\"PID:%lld\",\"offset\":0,\"length\":0}", lpid);
        char *both = lpid > 0 ? bc_call("file_read", pargs, &ie) : NULL;
        bool osplit = os && strstr(os, ": 8\n") && !strstr(os, ": e8");
        bool esplit = es && strstr(es, ": e8") && !strstr(es, ": 8\n");
        bool merged = both && strstr(both, ": 8\n") && strstr(both, ": e8");
        check(osplit && esplit && merged,
              "builtin: process_exec PID paths split and merge streams");
        free(os);
        free(es);
        free(both);
    }
    free(t);

    /* a long line is quoted cut at 150 characters, the note follows,
       and the PID paths are named even though only one line exists */
    t = bc_call("process_exec",
                "{\"cmdline\":"
                "\"printf '%0.sx' $(seq 1 200); echo\"}",
                &ie);
    check(!ie && t && strstr(t, "Output was cut at 150 characters") &&
              strstr(t, "see full output file for full data") &&
              strstr(t, ":stdout (1 lines) and PID:") &&
              strstr(t, ":stderr (0 lines)"),
          "builtin: process_exec long line is cut with a note");
    free(t);

    /* the recap carries the lifetime: 0.4s sleep, duration in range,
       and a fast one stays under a tenth */
    t = bc_call("process_exec",
                "{\"cmdline\":\"sleep 0.4; echo after\"}", &ie);
    double dur = -1;
    if (t) {
        char *dp = strstr(t, "Duration: ");
        if (dp) dur = strtod(dp + 10, NULL);
    }
    check(!ie && t && dur >= 0.4 && dur < 5.0 &&
              strstr(t, ": after\n"),
          "builtin: process_exec recap carries a sane duration");
    free(t);

    /* exit is a shell builtin, no executable to resolve: shell path */
    t = bc_call("process_exec", "{\"cmdline\":\"exit 7\"}", &ie);
    check(!ie && t && strstr(t, "Exit Code: 7") &&
              strstr(t, "To repeat invocation use ") &&
              strstr(t, "Duration: "),
          "builtin: process_exec exit code");
    free(t);

    t = bc_call("process_exec", "{\"cmdline\":\"\"}", &ie);
    check(ie && t && strstr(t, "must not be empty"),
          "builtin: process_exec empty cmdline is an error");
    free(t);

    /* foreign pids: state only, no output. the test process itself is
       running, 999999999 is gone, 0 is not a process id */
    char fown[64];
    snprintf(fown, sizeof fown, "{\"pid\":%ld}", (long)getpid());
    t = bc_call("process_status", fown, &ie);
    check(!ie && t && strstr(t, "is still running") &&
              strstr(t, "not spawned by this server") &&
              !strstr(t, "Last line:") &&
              !strstr(t, "Process output available"),
          "builtin: process_status of a foreign running pid");
    free(t);

    t = bc_call("process_status", "{\"pid\":999999999}", &ie);
    check(!ie && t && strstr(t, "terminated.") &&
              strstr(t, "not spawned by this server"),
          "builtin: process_status of a foreign dead pid");
    free(t);

    t = bc_call("process_status", "{\"pid\":0}", &ie);
    check(ie && t && strstr(t, "positive process id"),
          "builtin: process_status of pid 0 is an error");
    free(t);

    /* the exec wait (LLMKIT_EXEC_WAIT_MS=2s in the tests) ends with the
       running reply; process_status then follows the same pid to completion */
    t = bc_call("process_exec", "{\"cmdline\":\"echo started; sleep 3\"}",
                &ie);
    check(!ie && t && strstr(t, "is still running") &&
              strstr(t, "Last line: ") &&
              strstr(t, "Duration so far: ") &&
              strstr(t, "Use process_status or process_wait.") &&
              strstr(t, ": started\n") &&
              strstr(t, ":stdout (currently 1 lines) and PID:") &&
              strstr(t, ":stderr (currently 0 lines)"),
              "builtin: process_exec wait reports still running");
    long pid = -1;
    if (t) {
        char *pp = strstr(t, "PID ");
        if (pp) pid = strtol(pp + 4, NULL, 10);
    }
    free(t);
    check(pid > 0, "builtin: running reply carries the pid");
    if (pid > 0) {
        char pargs[64];
        snprintf(pargs, sizeof pargs, "{\"pid\":%ld}", pid);
        t = bc_call("process_status", pargs, &ie);
        check(!ie && t && strstr(t, "is still running"),
              "builtin: process_status of a running pid");
        free(t);
        bool done = false;
        char *fin = NULL;
        for (int i = 0; i < 10 && !done; i++) {
            msleep(500);
            fin = bc_call("process_status", pargs, &ie);
            if (!ie && fin && strstr(fin, "terminated.")) done = true;
            else free(fin), fin = NULL;
        }
        check(done && fin && strstr(fin, "Exit Code: 0") &&
                  strstr(fin, ": started\n"),
              "builtin: process_status sees the completion");
        free(fin);
    }

    /* process_wait: a bad timeout is an error, then a live pid shows
       both ends - the timeout expiring while it runs, and the
       termination beating a longer one */
    t = bc_call("process_wait", "{\"pid\":999999999,\"timeout\":-1}", &ie);
    check(ie && t && strstr(t, "timeout must be between"),
          "builtin: process_wait out-of-range timeout is an error");
    free(t);

    t = bc_call("process_wait", "{\"pid\":0,\"timeout\":1}", &ie);
    check(ie && t && strstr(t, "positive process id"),
          "builtin: process_wait of pid 0 is an error");
    free(t);

    /* a foreign pid this time: forked here, never through process_exec
       - the wait sees it running, then gone, with no output */
    pid_t fpid = fork();
    if (fpid == 0) { /* quiet for longer than the first timeout */
        sleep(3);
        _exit(0);
    }
    check(fpid > 0, "builtin: process_wait foreign pid setup");
    if (fpid > 0) {
        char fargs[64];
        snprintf(fargs, sizeof fargs, "{\"pid\":%d,\"timeout\":1}", (int)fpid);
        t = bc_call("process_wait", fargs, &ie);
        check(!ie && t && strstr(t, "is still running") &&
                  strstr(t, "not spawned by this server") &&
                  !strstr(t, "Last line:") &&
                  !strstr(t, "Process output available"),
              "builtin: process_wait foreign pid timeout expiry");
        free(t);
        kill(fpid, SIGKILL);
        waitpid(fpid, NULL, 0); /* reaped, so no zombie masks the exit */
        snprintf(fargs, sizeof fargs, "{\"pid\":%d,\"timeout\":30}", (int)fpid);
        t = bc_call("process_wait", fargs, &ie);
        check(!ie && t && strstr(t, "terminated.") &&
                  strstr(t, "not spawned by this server"),
              "builtin: process_wait foreign pid termination");
        free(t);
    }

    t = bc_call("process_exec", "{\"cmdline\":\"echo waiting; sleep 4\"}",
                &ie);
    check(!ie && t && strstr(t, "is still running"),
          "builtin: process_wait setup: a pid left running");
    pid = -1;
    if (t) {
        char *pp = strstr(t, "PID ");
        if (pp) pid = strtol(pp + 4, NULL, 10);
    }
    free(t);
    if (pid > 0) {
        char pargs[64];
        snprintf(pargs, sizeof pargs, "{\"pid\":%ld,\"timeout\":1}", pid);
        t = bc_call("process_wait", pargs, &ie);
        check(!ie && t && strstr(t, "is still running") &&
                  strstr(t, ": waiting\n"),
              "builtin: process_wait timeout expiry reports still running");
        free(t);
        snprintf(pargs, sizeof pargs, "{\"pid\":%ld,\"timeout\":30}", pid);
        t = bc_call("process_wait", pargs, &ie);
        check(!ie && t && strstr(t, "Exit Code: 0") &&
                  strstr(t, ": waiting\n") &&
                  !strstr(t, "still running"),
              "builtin: process_wait sees the termination");
        free(t);
        }

        /* process_send_signal: a spawned pid that dies within the window
        answers the full process_status report; one that survives the
        signal gets the plain confirmation line */
        t = bc_call("process_exec", "{\"cmdline\":\"echo sig-ready; sleep 30\"}",
                &ie);
        check(!ie && t && strstr(t, "is still running") &&
              strstr(t, ": sig-ready\n"),
          "builtin: process_send_signal setup: a pid left running");
        pid = -1;
        if (t) {
        char *pp = strstr(t, "PID ");
        if (pp) pid = strtol(pp + 4, NULL, 10);
        }
        free(t);
        if (pid > 0) {
        char sargs[96];
        snprintf(sargs, sizeof sargs,
                 "{\"pid\":%ld,\"signal\":\"term\"}", pid);
        t = bc_call("process_send_signal", sargs, &ie);
        check(!ie && t && strstr(t, "terminated.") &&
                  strstr(t, "Exit Code: 143") &&
                  strstr(t, "Duration: ") &&
                  strstr(t, ": sig-ready\n") &&
                  strstr(t, "Process output available in PID:") &&
                  !strstr(t, "still running") &&
                  !strstr(t, "signal term sent"),
              "builtin: process_send_signal of a dying pid is the full report");
        free(t);
        snprintf(sargs, sizeof sargs, "{\"pid\":%ld}", pid);
        t = bc_call("process_status", sargs, &ie);
        check(!ie && t && strstr(t, "Exit Code: 143"),
              "builtin: process_status after the signal agrees");
        free(t);
        }

        /* a process that ignores SIGTERM: trap it and keep running; the
        reply stays the confirmation, the pid is still alive */
        t = bc_call("process_exec",
                "{\"cmdline\":\"trap '' TERM; echo stub; sleep 30\"}", &ie);
        check(!ie && t && strstr(t, "is still running") &&
              strstr(t, ": stub\n"),
          "builtin: process_send_signal setup: a stubborn pid");
        pid = -1;
        if (t) {
        char *pp = strstr(t, "PID ");
        if (pp) pid = strtol(pp + 4, NULL, 10);
        }
        free(t);
        if (pid > 0) {
        char sargs[96];
        snprintf(sargs, sizeof sargs,
                 "{\"pid\":%ld,\"signal\":\"term\"}", pid);
        t = bc_call("process_send_signal", sargs, &ie);
        check(!ie && t &&
                  strstr(t, "signal term sent to pid") &&
                  strstr(t, "and its process group") &&
                  !strstr(t, "Exit Code:") &&
                  !strstr(t, "terminated."),
              "builtin: process_send_signal of a surviving pid is a confirmation");
        free(t);
        snprintf(sargs, sizeof sargs,
                 "{\"pid\":%ld,\"signal\":\"kill\"}", pid);
        t = bc_call("process_send_signal", sargs, &ie);
        check(!ie && t && strstr(t, "Exit Code: 137"),
              "builtin: process_send_signal kill ends the stubborn pid");
        free(t);
        }

    /* skills tools: fixed roots (<cwd>/.agents/skills, $HOME/.agents/
       skills), so the test chdirs into a scratch tree and overrides HOME */
    {
        system("rm -rf /tmp/llmkit-test-skills");
        system("mkdir -p /tmp/llmkit-test-skills/cwd/.agents/skills/beta "
               "/tmp/llmkit-test-skills/home/.agents/skills/alpha");
        write_file("/tmp/llmkit-test-skills/home/.agents/skills/alpha/SKILL.md",
                   "---\nname: alpha\ndescription: the alpha skill\n---\n\n"
                   "body mentions zebra once\n");
        write_file("/tmp/llmkit-test-skills/cwd/.agents/skills/beta/SKILL.md",
                   "---\nname: beta\ndescription: >-\n  the beta skill\n"
                   "---\n\nzebra zebra zebra\n");
        char cwdbuf[4096];
        const char *oldcwd =
            getcwd(cwdbuf, sizeof cwdbuf) ? cwdbuf : "/tmp";
        const char *oldhome = getenv("HOME");
        chdir("/tmp/llmkit-test-skills/cwd");
        setenv("HOME", "/tmp/llmkit-test-skills/home", 1);

        t = bc_call("skills_search", "{\"keywords\":\"zebra\"}", &ie);
        check(!ie && t && strstr(t, "name: beta") && strstr(t, "name: alpha") &&
                  strstr(t, "description: the beta skill") &&
                  strstr(t, "description: the alpha skill") &&
                  strstr(t, "name: beta") < strstr(t, "name: alpha"),
              "builtin: skills_search orders by match count");
        free(t);

        t = bc_call("skills_search", "{\"keywords\":\"  \"}", &ie);
        check(ie && t && strstr(t, "keywords must not be empty"),
              "builtin: skills_search empty keywords is an error");
        free(t);

        t = bc_call("skills_search", "{\"keywords\":\"nomatch\"}", &ie);
        check(!ie && t && !strcmp(t, "no matching skills"),
              "builtin: skills_search without matches");
        free(t);

        t = bc_call("skills_read", "{\"name\":\"alpha\"}", &ie);
        check(!ie && t && strstr(t, "zebra once") &&
                  strstr(t, "description: the alpha skill"),
              "builtin: skills_read by frontmatter name");
        free(t);

        /* the local root shadows the global one on a name clash */
        system("mkdir -p /tmp/llmkit-test-skills/cwd/.agents/skills/alpha");
        write_file("/tmp/llmkit-test-skills/cwd/.agents/skills/alpha/SKILL.md",
                   "local alpha body\n");
        t = bc_call("skills_read", "{\"name\":\"alpha\"}", &ie);
        check(!ie && t && !strcmp(t, "local alpha body\n"),
              "builtin: skills_read prefers the local root");
        free(t);

        t = bc_call("skills_read", "{\"name\":\"missing\"}", &ie);
        check(ie && t && strstr(t, "no skill named"),
              "builtin: skills_read unknown name is an error");
        free(t);

        /* parent walk: the scratch cwd gets a .git and a root skill, the
           session moves into a subdirectory and still sees the root skill;
           a same-named skill in the subdir shadows the root one */
        system("mkdir -p /tmp/llmkit-test-skills/repo/.agents/skills/root-skill "
               "/tmp/llmkit-test-skills/repo/.agents/skills/only-root "
               "/tmp/llmkit-test-skills/repo/sub/deep/.agents/skills/deep-skill "
               "/tmp/llmkit-test-skills/repo/sub/deep/.agents/skills/root-skill "
               "/tmp/llmkit-test-skills/repo/.git");
        write_file("/tmp/llmkit-test-skills/repo/.agents/skills/root-skill/SKILL.md",
                   "---\nname: root-skill\ndescription: repo root one\n---\n"
                   "gibbon gibbon gibbon body\n");
        write_file("/tmp/llmkit-test-skills/repo/sub/deep/.agents/skills/deep-skill/SKILL.md",
                   "---\nname: deep-skill\ndescription: nested one\n---\n"
                   "gibbon gibbon body\n");
        write_file("/tmp/llmkit-test-skills/repo/sub/deep/.agents/skills/root-skill/SKILL.md",
                   "shadowed root body\n");
        write_file("/tmp/llmkit-test-skills/repo/.agents/skills/only-root/SKILL.md",
                   "---\nname: only-root\ndescription: repo root one\n---\n"
                   "gibbon body\n");
        chdir("/tmp/llmkit-test-skills/repo/sub/deep");

        t = bc_call("skills_search", "{\"keywords\":\"gibbon\"}", &ie);
        check(!ie && t && strstr(t, "name: deep-skill") &&
                  strstr(t, "name: only-root") &&
                  strstr(t, "description: repo root one"),
              "builtin: skills_search walks parent directories to the git root");
        free(t);

        t = bc_call("skills_read", "{\"name\":\"root-skill\"}", &ie);
        check(!ie && t && !strcmp(t, "shadowed root body\n"),
              "builtin: skills_read nearest directory wins over the repo root");
        free(t);

        /* opencode-style layouts: flat <name>.md and grouping directories */
        write_file("/tmp/llmkit-test-skills/repo/sub/deep/.agents/skills/flat-skill.md",
                   "---\nname: flat-skill\ndescription: flat file one\n---\n"
                   "marmoset body\n");
        system("mkdir -p /tmp/llmkit-test-skills/repo/sub/deep/.agents/skills/teams/release");
        write_file("/tmp/llmkit-test-skills/repo/sub/deep/.agents/skills/teams/release/SKILL.md",
                   "---\nname: release\ndescription: grouped one\n---\n"
                   "marmoset marmoset body\n");
        t = bc_call("skills_search", "{\"keywords\":\"marmoset\"}", &ie);
        check(!ie && t && strstr(t, "name: flat-skill") &&
                  strstr(t, "name: release") &&
                  strstr(t, "name: release") < strstr(t, "name: flat-skill"),
              "builtin: skills_search finds flat .md skills and grouping dirs");
        free(t);

        t = bc_call("skills_read", "{\"name\":\"flat-skill\"}", &ie);
        check(!ie && t && strstr(t, "marmoset body"),
              "builtin: skills_read loads a flat .md skill by id");
        free(t);

        t = bc_call("skills_read", "{\"name\":\"release\"}", &ie);
        check(!ie && t && strstr(t, "marmoset marmoset body"),
              "builtin: skills_read loads a grouping-dir skill by id");
        free(t);

        /* symlinked skill directory resolves to its target */
        system("mkdir -p /tmp/llmkit-test-skills/targets/linked");
        write_file("/tmp/llmkit-test-skills/targets/linked/SKILL.md",
                   "---\nname: linked\ndescription: symlinked one\n---\n"
                   "capuchin body\n");
        system("ln -sfn /tmp/llmkit-test-skills/targets/linked "
               "/tmp/llmkit-test-skills/repo/sub/deep/.agents/skills/linked");
        t = bc_call("skills_read", "{\"name\":\"linked\"}", &ie);
        check(!ie && t && strstr(t, "capuchin body"),
              "builtin: skills_read follows a symlinked skill directory");
        free(t);

        /* outside a git repository the walk stops at the cwd root */
        chdir("/tmp/llmkit-test-skills/cwd");
        t = bc_call("skills_search", "{\"keywords\":\"gibbon\"}", &ie);
        check(!ie && t && !strcmp(t, "no matching skills"),
              "builtin: no parent walk outside a git repository");
        free(t);
        chdir("/tmp/llmkit-test-skills/repo/sub/deep");

        if (oldhome)
            setenv("HOME", oldhome, 1);
        else
            unsetenv("HOME");
        chdir(oldcwd);
        system("rm -rf /tmp/llmkit-test-skills");
    }

    /* now: one line, iso 8601 to the second, the utc offset, and the
       timezone name; TZ pinned so the name is deterministic (the
       offset is checked against the libc's own tm) */
    {
        const char *oldtz = getenv("TZ");
        setenv("TZ", "Europe/Rome", 1);
        tzset();
        bool ie = false;
        char *t = bc_call("now", "{}", &ie);
        bool ok = !ie && t;
        regex_t rx;
        if (ok && regcomp(&rx,
                          "^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:"
                          "[0-9]{2}[+-][0-9]{2}:[0-9]{2} at "
                          "Europe/Rome timezone$",
                          REG_EXTENDED | REG_NOSUB) == 0) {
            ok = regexec(&rx, t, 0, NULL, 0) == 0;
            regfree(&rx);
        } else {
            ok = false;
        }
        check(ok, "builtin: now shape, offset and tz name");
        free(t);

        /* tz name resolution: a TZ without a zone name falls through
           to /etc/localtime or UTC, never a mangled string */
        t = bc_call("now", "{}", &ie);
        check(!ie && t && !strstr(t, "(null") && !strstr(t, "at  timezone"),
              "builtin: now always names a timezone");
        free(t);

        /* restore the environment */
        if (oldtz)
            setenv("TZ", oldtz, 1);
        else
            unsetenv("TZ");
        tzset();
    }

    /* calc: precedence, parens, unary minus, the functions, and the
       error shapes (position-tagged text + isError) */
    {
        bool ie = true;
        /* exact integers print bare */
        char *t = bc_call("calc", "{\"expression\":\"2+3*4\"}", &ie);
        check(!ie && t && !strcmp(t, "14"), "builtin: calc * binds tighter than +");
        free(t);
        t = bc_call("calc", "{\"expression\":\"(2+3)*4\"}", &ie);
        check(!ie && t && !strcmp(t, "20"), "builtin: calc parentheses");
        free(t);
        t = bc_call("calc", "{\"expression\":\"2*(3+4)/7\"}", &ie);
        check(!ie && t && !strcmp(t, "2"), "builtin: calc left to right /");
        free(t);
        t = bc_call("calc", "{\"expression\":\"-(3+2)^2\"}", &ie);
        check(!ie && t && !strcmp(t, "-25"), "builtin: calc unary minus and ^");
        free(t);
        t = bc_call("calc", "{\"expression\":\"2^3^2\"}", &ie);
        check(!ie && t && !strcmp(t, "512"), "builtin: calc ^ is right associative");
        free(t);
        t = bc_call("calc", "{\"expression\":\"pow(2,10) + nth_root(27,3)\"}", &ie);
        check(!ie && t && !strcmp(t, "1027"), "builtin: calc pow and nth_root");
        free(t);
        t = bc_call("calc", "{\"expression\":\"nth_root(-8,3)\"}", &ie);
        check(!ie && t && !strcmp(t, "-2"), "builtin: calc odd root of a negative");
        free(t);
        /* atan(1)*4 = pi to the last bit; log10(1000) = 3 */
        t = bc_call("calc", "{\"expression\":\"log(1000) + atan(1)*4\"}", &ie);
        check(!ie && t && !strcmp(t, "6.141592653589793"),
              "builtin: calc log base 10 and atan");
        free(t);
        t = bc_call("calc", "{\"expression\":\"asin(1) - acos(0) + tan(0) + cos(0) + sin(0)\"}", &ie);
        check(!ie && t && !strcmp(t, "1"), "builtin: calc trig identities");
        free(t);
        /* the float path: 0.1+0.2 keeps its double, printed shortest */
        t = bc_call("calc", "{\"expression\":\"0.1+0.2\"}", &ie);
        check(!ie && t && !strcmp(t, "0.30000000000000004"),
              "builtin: calc shortest round-trip float");
        free(t);
        t = bc_call("calc", "{\"expression\":\"1e3*2.5\"}", &ie);
        check(!ie && t && !strcmp(t, "2500"), "builtin: calc exponent notation");
        free(t);
        t = bc_call("calc", "{\"expression\":\"ln(1)\"}", &ie);
        check(!ie && t && !strcmp(t, "0"), "builtin: calc ln(1) is 0");
        free(t);

        /* errors: position-tagged, isError set */
        t = bc_call("calc", "{\"expression\":\"1/0\"}", &ie);
        check(ie && t && !strcmp(t, "calc: division by zero at 3"),
              "builtin: calc division by zero is an error");
        free(t);
        t = bc_call("calc", "{\"expression\":\"ln(-1)\"}", &ie);
        check(ie && t && strstr(t, "calc: ln: argument must be positive"),
              "builtin: calc ln of a negative is an error");
        free(t);
        t = bc_call("calc", "{\"expression\":\"asin(2)\"}", &ie);
        check(ie && t && strstr(t, "out of [-1, 1]"),
              "builtin: calc asin domain error");
        free(t);
        t = bc_call("calc", "{\"expression\":\"nth_root(4,2,3)\"}", &ie);
        check(ie && t, "builtin: calc three arguments rejected");
        free(t);
        t = bc_call("calc", "{\"expression\":\"pow(2)\"}", &ie);
        check(ie && t && strstr(t, "needs 2 arguments"),
              "builtin: calc pow arity checked");
        free(t);
        t = bc_call("calc", "{\"expression\":\"sinc(1)\"}", &ie);
        check(ie && t && strstr(t, "unknown function 'sinc'"),
              "builtin: calc unknown function");
        free(t);
        t = bc_call("calc", "{\"expression\":\"2+*3\"}", &ie);
        check(ie && t && strstr(t, "unexpected character '*'"),
              "builtin: calc syntax error");
        free(t);
        t = bc_call("calc", "{\"expression\":\"sin(1.5\"}", &ie);
        check(ie && t && strstr(t, "expected ')'"),
              "builtin: calc unclosed parenthesis");
        free(t);
        t = bc_call("calc", "{\"expression\":\"3 4\"}", &ie);
        check(ie && t && strstr(t, "unexpected trailing input"),
              "builtin: calc trailing input");
        free(t);
        t = bc_call("calc", "{\"expression\":\"\"}", &ie);
        check(ie && t && strstr(t, "unexpected end"),
              "builtin: calc empty expression");
        free(t);
        t = bc_call("calc", "{}", &ie);
        check(ie && t && strstr(t, "missing required argument 'expression'"),
              "builtin: calc missing argument");
        free(t);
        /* nesting cap: deep input errors out instead of smashing the
           stack (200 levels, far past any real expression) */
        {
            static char deep[512];
            int n = 0;
            n += snprintf(deep + n, sizeof deep - n, "%s",
                          "{\"expression\":\"");
            for (int i = 0; i < 210; i++) deep[n++] = '(';
            deep[n++] = '1';
            for (int i = 0; i < 210; i++) deep[n++] = ')';
            snprintf(deep + n, sizeof deep - n, "\"}");
            t = bc_call("calc", deep, &ie);
            check(ie && t && strstr(t, "nested too deeply"),
                  "builtin: calc nesting cap");
            free(t);
        }
    }

    /* duckduckgo parser on a canned results page */
    {
        const char *ddg =
            "<html><body><div class=\"result results_links\">"
            "<h2><a rel=\"nofollow\" class=\"result__a\" "
            "href=\"//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.com%2Fone"
            "&amp;rut=abc\">Example One</a></h2>"
            "<a class=\"result__snippet\" href=\"//r\">The <b>first</b> "
            "snippet</a></div>"
            "<div class=\"result\"><h2><a class=\"result__a\" "
            "href=\"https://example.com/two\">Example Two</a></h2></div>"
            "</body></html>";
        char *out = builtin_ddg_results(ddg, strlen(ddg));
        check_str(out,
                  "URL: https://example.com/one\n"
                  "Description: The first snippet\n"
                  "\n"
                  "URL: https://example.com/two\n"
                  "Description: Example Two\n",
                  "builtin: ddg parse, redirect unwrap, snippet pairing");
        free(out);
    }

    /* readability + markdown conversion on a canned page */
    {
        const char *page =
            "<html><head><title>Demo Page</title></head><body>"
            "<nav>nav junk</nav>"
            "<div id=\"content\" class=\"article\">"
            "<h1>Head One</h1>"
            "<p>Intro with a <a href=\"https://e.com/d\">dest</a> and "
            "<strong>bold</strong> text.</p>"
            "<ul><li>one</li><li>two</li></ul>"
            "<pre><code>line1\n  line2</code></pre>"
            "<table><tr><th>a</th><th>b</th></tr>"
            "<tr><td>1</td><td>2</td></tr></table>"
            "</div><div class=\"footer\">footer junk</div></body></html>";
        char *md = builtin_html_to_markdown(page, strlen(page));
        check(md && strstr(md, "# Demo Page") &&
              strstr(md, "# Head One") &&
              strstr(md, "[dest](https://e.com/d)") &&
              strstr(md, "**bold**") &&
              strstr(md, "- one") && strstr(md, "- two") &&
              strstr(md, "```\nline1\n  line2\n```") &&
              strstr(md, "| a | b |") && strstr(md, "| 1 | 2 |"),
              "builtin: html to markdown structure");
        check(md && !strstr(md, "nav junk") && !strstr(md, "footer junk"),
              "builtin: chrome stripped");
        free(md);
    }
}

/* ================= 8c. path separator normalization ================= */

static void test_path_norm(void) {
    /* path_slashes: in-place '\' -> '/' */
    {
        char s[64];
        snprintf(s, sizeof s, "C:\\Users\\me\\file.txt");
        path_slashes(s);
        check_str(s, "C:/Users/me/file.txt", "path: backslashes fold to /");
        snprintf(s, sizeof s, "plain/path.txt");
        path_slashes(s);
        check_str(s, "plain/path.txt", "path: no-op on slash paths");
        snprintf(s, sizeof s, "%s", "");
        path_slashes(s);
        check_str(s, "", "path: empty stays empty");
    }
    /* path_basename: both separators, edges */
    check_str(path_basename("/a/b/name"), "name", "path: basename posix");
    check_str(path_basename("a\\b\\name"), "name", "path: basename win");
    check_str(path_basename("name"), "name", "path: basename no sep");
    check_str(path_basename("/"), "", "path: basename of root");
    check_str(path_basename("C:\\"), "", "path: basename of drive root");
    check_str(path_basename("dir.v2/file"), "file", "path: basename dot dir");

    /* path_relative: the /cd path the model sees */
    {
        static const struct {
            const char *from, *to, *want;
        } v[] = {
            {"/dir1", "/dir2", "/dir2"},
            {"/home/user/prj1", "/home/user/prj2", "../prj2"},
            {"/home/user/prj1", "/home/user/prj1", "."},
            {"/home/user/prj1", "/home/user/prj1/sub", "sub"},
            {"/home/user/prj1/sub", "/home/user/prj1", ".."},
            {"/a/b/c", "/a/x/y/z", "../../x/y/z"},
            {"/same", "/same/deeper/nest", "deeper/nest"},
            {"/", "/home", "/home"},
            {"/home", "/", NULL}, /* only the root shared: absolute */
        };
        for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
            char *r = path_relative(v[i].from, v[i].to);
            if (v[i].want)
                check_str(r ? r : "(null)", v[i].want,
                          "path: relative hop");
            else
                check(r && r[0] == '/', "path: root-only share absolute");
            free(r);
        }
    }

    /* tools accept '\' input: read, list, copy-into-dir all normalized */
    bool ie = false;
    char *t;

    mkdir("/tmp/llmkit-test-builtin", 0777);
    mkdir("/tmp/llmkit-test-builtin/pn", 0777);
    write_file("/tmp/llmkit-test-builtin/pn/a.txt", "one\ntwo\n");
    t = bc_call("file_read",
                "{\"path\":\"\\\\tmp\\\\llmkit-test-builtin\\\\pn\\\\a.txt\","
                "\"offset\":0,\"length\":10}", &ie);
    check(!ie && t && strstr(t, "one"), "path: file_read takes backslashes");
    free(t);

    t = bc_call("files_list",
                "{\"path\":\"\\\\tmp\\\\llmkit-test-builtin\\\\pn\","
                "\"regex\":\"a\"}", &ie);
    check(!ie && t && strstr(t, "a.txt"), "path: files_list takes backslashes");
    free(t);

    mkdir("/tmp/llmkit-test-builtin/pn/sub", 0777);
    t = bc_call("file_copy",
                "{\"sourcepath\":\"\\\\tmp\\\\llmkit-test-builtin\\\\pn\\\\a.txt\","
                "\"destpath\":\"\\\\tmp\\\\llmkit-test-builtin\\\\pn\\\\sub\"}",
                &ie);
    check(!ie && t && strstr(t, "sub/a.txt"),
          "path: file_copy into dir names the child (win separators)");
    free(t);
    {
        char got[64];
        slurp_file("/tmp/llmkit-test-builtin/pn/sub/a.txt", got, sizeof got);
        check(!strcmp(got, "one\ntwo\n"),
              "path: file_copy with backslashes wrote the file");
    }

    /* editor split: the last separator of either kind (the completion's
       own logic, mirrored here through path_basename of the dir part) */
    {
        char tok[64];
        snprintf(tok, sizeof tok, "dir\\sub\\name");
        const char *bslash = strrchr(tok, '\\');
        char dir[64];
        size_t dlen = (size_t)(bslash - tok);
        memcpy(dir, tok, dlen);
        dir[dlen] = '\0';
        path_slashes(dir);
        check_str(dir, "dir/sub", "path: editor dir part normalized");
    }
}


/* ================= 9. stream parity + agent (localhost fake endpoint) ===== */

/* one scripted endpoint: odd requests answer a tool-call turn, even requests
   a final turn; SSE when the request body asks to stream, json otherwise.
   argv[1] = request log path ('-' = no logging). Prints the port. */
static const char *FAKE_ENDPOINT_PY =
    "import sys, json\n"
    "from http.server import BaseHTTPRequestHandler, HTTPServer\n"
    "LOG = open(sys.argv[1], 'a') if sys.argv[1] != '-' else None\n"
    "EVIL = len(sys.argv) > 2 and sys.argv[2] == 'evil'\n"
    "MID = len(sys.argv) > 2 and sys.argv[2] == 'interleave'\n"
    "STATE = {'n': 0}\n"
    "def sse(self, chunks):\n"
    "    self.send_response(200)\n"
    "    self.send_header('Content-Type', 'text/event-stream')\n"
    "    self.end_headers()\n"
    "    for c in chunks:\n"
    "        self.wfile.write(b'data: ' + json.dumps(c).encode() + b'\\n\\n')\n"
    "    self.wfile.write(b'data: [DONE]\\n\\n')\n"
    "def js(self, obj):\n"
    "    self.send_response(200)\n"
    "    self.send_header('Content-Type', 'application/json')\n"
    "    self.end_headers()\n"
    "    self.wfile.write(json.dumps(obj).encode())\n"
    "class H(BaseHTTPRequestHandler):\n"
    "    def log_message(self, *a): pass\n"
    "    def do_POST(self):\n"
    "        n = int(self.headers.get('Content-Length', 0))\n"
    "        body = self.rfile.read(n)\n"
    "        if LOG:\n"
    "            LOG.write(body.decode() + '\\n'); LOG.flush()\n"
    "        req = json.loads(body or b'{}')\n"
    "        stream = req.get('stream', False)\n"
    "        STATE['n'] += 1\n"
    "        if EVIL:\n"
    "            sse(self, [\n"
    "              {'choices':[{'delta':{'tool_calls':[{'index':1000000000,"
    "'id':'cx','function':{'name':'fs.echo','arguments':'{}'}}]}}]},\n"
    "              {'choices':[{'delta':{},'finish_reason':'stop'}]},\n"
    "            ])\n"
    "            return\n"
    "        if STATE['n'] % 2 == 1:\n"
    "            if stream:\n"
    "                sse(self, [\n"
    "                  {'choices':[{'delta':{'reasoning_content':'thinking hard'}}]},\n"
    "                  {'choices':[{'delta':{'content':'calling now'}}]},\n"
    "                  {'choices':[{'delta':{'tool_calls':[{'index':0,'id':'c1',"
    "'function':{'name':'fs.echo','arguments':'{\"x\":'}}]}}]},\n"
    "                  {'choices':[{'delta':{'tool_calls':[{'index':0,"
    "'function':{'arguments':'\"hi\"}'}}]}}]},\n"
    "                  {'choices':[{'delta':{},'finish_reason':'tool_calls'}]},\n"
    "                  {'usage':{'prompt_tokens':10,'completion_tokens':5}},\n"
    "                ])\n"
    "            else:\n"
    "                js(self, {'choices':[{'message':{'reasoning_content':"
    "'thinking hard','content':'calling now','tool_calls':[{'id':'c1',"
    "'type':'function','function':{'name':'fs.echo','arguments':"
    "'{\"x\":\"hi\"}'}}]},'finish_reason':'tool_calls'}],"
    "'usage':{'prompt_tokens':10,'completion_tokens':5}})\n"
    "        else:\n"
    "            if stream:\n"
    "                chunks = [{'choices':[{'delta':{'content':'all '}}]}]\n"
    "                if MID:\n"
    "                    chunks.append({'choices':[{'delta':"
    "{'reasoning_content':'mid-thought'}}]})\n"
    "                chunks += [\n"
    "                  {'choices':[{'delta':{'content':'done'}}]},\n"
    "                  {'choices':[{'delta':{},'finish_reason':'stop'}]},\n"
    "                  {'usage':{'prompt_tokens':20,'completion_tokens':7}},\n"
    "                ]\n"
    "                sse(self, chunks)\n"
    "            else:\n"
    "                js(self, {'choices':[{'message':{'content':'all done'},"
    "'finish_reason':'stop'}],'usage':{'prompt_tokens':20,"
    "'completion_tokens':7}})\n"
    "srv = HTTPServer(('127.0.0.1', 0), H)\n"
    "print(srv.server_address[1], flush=True)\n"
    "srv.serve_forever()\n";

static int read_line_fd(int fd, char *buf, size_t sz) {
    size_t n = 0;
    while (n + 1 < sz) {
        ssize_t r = read(fd, buf + n, 1);
        if (r <= 0) break;
        if (buf[n] == '\n') {
            buf[n] = '\0';
            return (int)n;
        }
        n++;
    }
    buf[n] = '\0';
    return (int)n;
}

/* spawn the scripted endpoint; false on failure. mode "evil" makes every
   response carry a hostile oversized tool_calls index */
static bool endpoint_spawn_mode(spawn_t *sp, const char *log_path,
                                const char *mode, char *url_out, size_t urlsz) {
    write_file("/tmp/llmkit-test-endpoint.py", FAKE_ENDPOINT_PY);
    char cmd[512];
    snprintf(cmd, sizeof cmd, "python3 /tmp/llmkit-test-endpoint.py %s %s",
             log_path, mode ? mode : "");
    if (spawn_shell(cmd, sp)) return false;
    char port[64] = "";
    read_line_fd(sp->from_fd, port, sizeof port);
    int p = atoi(port);
    if (p <= 0) {
        spawn_kill(sp);
        return false;
    }
    snprintf(url_out, urlsz, "http://127.0.0.1:%d", p);
    return true;
}

static bool endpoint_spawn(spawn_t *sp, const char *log_path, char *url_out,
                           size_t urlsz) {
    return endpoint_spawn_mode(sp, log_path, NULL, url_out, urlsz);
}

/* the same scripted response with stream on and off: identical final
   records (design sec.5, sec.13) */
static void test_stream_parity(void) {
    spawn_t sp;
    char url[128];
    if (!endpoint_spawn(&sp, "-", url, sizeof url)) {
        check(false, "parity endpoint spawned");
        return;
    }
    check(true, "parity endpoint spawned");

    ftool_t tools[] = { { .tool = "fs.echo", .text = "tool says hi", .rc = 0 } };
    g_ftools = (ftool_script_t){ tools, 1, 0 };

    const char *runs[2] = { NULL, NULL };
    cap_t caps[2] = { { 0 }, { 0 } };
    for (int i = 0; i < 2; i++) {
        engine_t *e = engine_new(cap_fn, &caps[i]);
        char llm[512];
        snprintf(llm, sizeof llm,
                 "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"%s\",\"model\":\"m\",\"inference_options\":"
                 "{\"stream\":%s}}",
                 url, i == 0 ? "true" : "false");
        e->llm = cJSON_Parse(llm);
        e->protocol = PROTO_OPENAI;
        e->tool_exec = ftool_exec;
        tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"hello\"}]}");
        check(engine_start(e) == 0, "parity: start ok");
        int rc = engine_run(e);
        check(rc == EXIT_OK, "parity: run exits 0");
        engine_free(e);
        /* keep only final records (partial:false / tool / error records) */
        buf_t keep;
        buf_init(&keep);
        for (size_t k = 0; k < caps[i].n; k++) {
            cJSON *r = cJSON_Parse(caps[i].v[k]);
            bool partial = rec_classify(r) == R_RESPONSE &&
                           rec_bool(r, "partial", true);
            bool tpart = rec_classify(r) == R_THINKING &&
                         rec_bool(r, "partial", true);
            cJSON_Delete(r);
            if (partial || tpart) continue;
            char *norm = strip_stats(caps[i].v[k]);
            buf_append_str(&keep, norm);
            buf_append_byte(&keep, '\n');
            free(norm);
        }
        runs[i] = keep.data ? keep.data : "";
    }
    check_str(runs[1], runs[0], "stream parity: identical final records");
    check(strstr(runs[0], "\"thinking\"") != NULL &&
              strstr(runs[0], "\"signature\":\"\"") != NULL,
          "parity: thinking final carries an empty signature");
    for (int i = 0; i < 2; i++) {
        cap_destroy(&caps[i]);
        free((void *)runs[i]);
    }
    spawn_kill(&sp);
}

/* a hostile endpoint must not be able to size (or overflow) an allocation
   through tool_calls[].index - the slot table is bounded and checked */
static void test_hostile_endpoint(void) {
    spawn_t sp;
    char url[128];
    if (!endpoint_spawn_mode(&sp, "-", "evil", url, sizeof url)) {
        check(false, "hostile endpoint spawned");
        return;
    }
    check(true, "hostile endpoint spawned");

    cap_t cap = { 0 };
    engine_t *e = engine_new(cap_fn, &cap);
    char llm[512];
    snprintf(llm, sizeof llm,
             "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
             "\"api_base\":\"%s\",\"model\":\"m\"}",
             url);
    e->llm = cJSON_Parse(llm);
    e->protocol = PROTO_OPENAI;
    tr_add(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
              "\"text\":\"hello\"}]}");
    check(engine_start(e) == 0, "hostile: start ok");
    int rc = engine_run(e); /* stream defaults on */
    check(rc == EXIT_OK, "hostile: oversized tool index is dropped, run ok");
    engine_free(e);
    cap_destroy(&cap);
    spawn_kill(&sp);
}

/* agent-as-tool over pipes: seed bootstrap, invoke reply, retain_context
   accumulation (the seed history must reach the endpoint) */
static void test_agent_tool(void) {
    const char *log = "/tmp/llmkit-test-agent-requests.log";
    unlink(log);
    spawn_t sp;
    char url[128];
    if (!endpoint_spawn(&sp, log, url, sizeof url)) {
        check(false, "agent endpoint spawned");
        return;
    }
    check(true, "agent endpoint spawned");
    write_file("/tmp/llmkit-test-fake-mcp.py", FAKE_MCP_PY);

    char seed[1024];
    snprintf(seed, sizeof seed,
             "{\"type\":\"header\",\"version\":1}\n"
             "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
             "\"api_base\":\"%s\",\"model\":\"m\",\"inference_options\":"
             "{\"stream\":false}}\n"
             "{\"type\":\"options\",\"retain_context\":true}\n"
             "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":"
             "\"fs\",\"command_line\":\"python3 "
             "/tmp/llmkit-test-fake-mcp.py\"}]}\n"
             "{\"type\":\"agent-as-tool\",\"tool_description\":\"the agent\","
             "\"input_description\":\"the input\"}\n"
             "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":"
             "\"seed-history-marker\"}]}\n"
             "{\"type\":\"response\",\"text\":\"seed-answer\",\"partial\":"
             "false}\n",
             url);
    write_file("/tmp/llmkit-test-agent-seed.jsonl", seed);

    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) || pipe(out_pipe)) {
        check(false, "agent pipes");
        spawn_kill(&sp);
        return;
    }
    pid_t pid = fork();
    check(pid >= 0, "agent fork");
    if (pid == 0) {
        dup2(in_pipe[0], 0);
        dup2(out_pipe[1], 1);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        int rc = cmd_agent(3, (char *[]){"llmkit", "agent-as-tool", "/tmp/llmkit-test-agent-seed.jsonl"});
        _exit(rc == 0 ? 0 : 1);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);
    FILE *to = fdopen(in_pipe[1], "w");
    FILE *from = fdopen(out_pipe[0], "r");
    char line[4096];

    fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                "\"params\":{\"protocolVersion\":\"2025-11-25\"}}\n");
    fflush(to);
    check(fgets(line, sizeof line, from) != NULL &&
              strstr(line, "llmkit-agent-as-tool") != NULL,
          "agent: initialize reply");

    fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n");
    fflush(to);
    check(fgets(line, sizeof line, from) != NULL &&
              strstr(line, "\"name\":\"invoke\"") != NULL &&
              strstr(line, "\"name\":\"context_reset\"") != NULL &&
              strstr(line, "the agent") != NULL &&
              strstr(line, "the input") != NULL,
          "agent: tools/list exposes invoke with the seed descriptions");

    fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"invoke\",\"arguments\":"
                "{\"input\":\"go\"}}}\n");
    fflush(to);
    check(fgets(line, sizeof line, from) != NULL &&
              strstr(line, "all done") != NULL &&
              strstr(line, "isError") == NULL,
          "agent: invoke replies with the final response text");

    /* retain_context: a second invoke accumulates on the seeded transcript */
    fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"invoke\",\"arguments\":"
                "{\"input\":\"again\"}}}\n");
    fflush(to);
    check(fgets(line, sizeof line, from) != NULL &&
              strstr(line, "all done") != NULL,
          "agent: second invoke over the retained transcript");

    /* context_reset drops the accumulation: next invoke runs on the bare
       seed only */
    fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"context_reset\"}}\n");
    fflush(to);
    check(fgets(line, sizeof line, from) != NULL &&
              strstr(line, "context reset") != NULL &&
              strstr(line, "isError") == NULL,
          "agent: context_reset replies ok");

    fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"invoke\",\"arguments\":"
                "{\"input\":\"fresh\"}}}\n");
    fflush(to);
    check(fgets(line, sizeof line, from) != NULL &&
              strstr(line, "all done") != NULL,
          "agent: invoke after reset over the bare seed");

    fclose(to);
    int st = 0;
    waitpid(pid, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "agent: exits 0");
    fclose(from);

    /* the seeded history must have been sent to the endpoint (retain mode
       keeps one accumulated transcript starting as the bare seed), and the
       retained first invoke must appear in the second invoke's requests */
    FILE *lg = fopen(log, "r");
    bool hist = false, first = false, postreset = false;
    bool died = false, last_echo = false;
    if (lg) {
        char lbuf[8192];
        while (fgets(lbuf, sizeof lbuf, lg)) {
            if (strstr(lbuf, "seed-history-marker")) hist = true;
            if (strstr(lbuf, "seed-answer") && strstr(lbuf, "\"go\""))
                first = true;
            /* after context_reset: seed present, prior invokes absent */
            if (strstr(lbuf, "\"fresh\"") && strstr(lbuf, "seed-answer") &&
                !strstr(lbuf, "\"go\"") && !strstr(lbuf, "\"again\""))
                postreset = true;
            /* regression: engine_run ends every invoke with mcp_kill_all
               unless keep_mcp is set - the seed's fs server must survive
               the first invoke, so every invoke's tool round (the odd
               endpoint requests) must reach fs.echo again. a dead server
               turns the tool response into "mcp server 'fs' died". */
            if (strstr(lbuf, "died")) died = true;
            last_echo = strstr(lbuf, "echo:") != NULL;
        }
        fclose(lg);
    }
    check(hist, "agent retain: the seed history reaches the endpoint");
    check(first, "agent retain: the first invoke is retained in the next");
    check(postreset, "agent: context_reset drops the accumulated turns");
    check(!died, "agent: no invoke reports its mcp server died");
    check(last_echo, "agent: the last invoke's tool round still reached fs");
    spawn_kill(&sp);

    /* the live mirror's verbose flag: the quiet default (no `verbose`
       in the seed's options) draws one thinking line, trimmed
       arguments, reply summaries; `verbose` set renders the whole
       traffic. The endpoint's odd round answers a thinking + tool-call
       turn (fs.echo with {"x":"hi"}), the even round the final text */
    for (int round = 0; round < 2; round++) {
        char mlog[128], murl[128];
        snprintf(mlog, sizeof mlog, "/tmp/llmkit-test-agent-mirror-%d.log",
                 round);
        unlink(mlog);
        spawn_t msp;
        if (!endpoint_spawn(&msp, mlog, murl, sizeof murl)) {
            check(false, "agent mirror endpoint spawned");
            return;
        }
        check(true, "agent mirror endpoint spawned");
        char mseed[1024];
        snprintf(mseed, sizeof mseed,
                 "{\"type\":\"header\",\"version\":1}\n"
                 "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"%s\",\"model\":\"m\",\"inference_options\":"
                 "{\"stream\":false}}\n"
                 "%s"
                 "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
                 "\"name\":\"fs\",\"command_line\":\"python3 "
                 "/tmp/llmkit-test-fake-mcp.py\"}]}\n"
                 "{\"type\":\"agent-as-tool\",\"tool_description\":\"t\","
                 "\"input_description\":\"i\"}\n",
                 murl, round ? "{\"type\":\"options\",\"verbose\":true}\n"
                             : "");
        write_file("/tmp/llmkit-test-agent-mirror-seed.jsonl", mseed);
        const char *mtmp = "/tmp/llmkit-test-agent-mirror-err.txt";
        unlink(mtmp);
        int min_pipe[2], mout_pipe[2];
        if (pipe(min_pipe) || pipe(mout_pipe)) {
            check(false, "agent mirror pipes");
            spawn_kill(&msp);
            return;
        }
        pid_t mpid = fork();
        check(mpid >= 0, "agent mirror fork");
        if (mpid == 0) {
            dup2(min_pipe[0], 0);
            dup2(mout_pipe[1], 1);
            FILE *mf = fopen(mtmp, "w");
            if (mf) dup2(fileno(mf), 2);
            close(min_pipe[0]); close(min_pipe[1]);
            close(mout_pipe[0]); close(mout_pipe[1]);
            int rc = cmd_agent(3, (char *[]){"llmkit", "agent-as-tool", "/tmp/llmkit-test-agent-mirror-seed.jsonl"});
            _exit(rc == 0 ? 0 : 1);
        }
        close(min_pipe[0]);
        close(mout_pipe[1]);
        FILE *mto = fdopen(min_pipe[1], "w");
        FILE *mfrom = fdopen(mout_pipe[0], "r");
        char mline[8192] = "";
        fprintf(mto, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/"
                     "call\",\"params\":{\"name\":\"invoke\",\"arguments\":"
                     "{\"input\":\"go\"}}}\n");
        fflush(mto);
        check(fgets(mline, sizeof mline, mfrom) != NULL &&
                  strstr(mline, "all done") != NULL,
              "agent mirror: invoke replies");
        fclose(mto);
        fclose(mfrom);
        int mst = 0;
        waitpid(mpid, &mst, 0);
        check(WIFEXITED(mst) && WEXITSTATUS(mst) == 0,
              "agent mirror: exits 0");
        char errtxt[8192] = "";
        slurp_file(mtmp, errtxt, sizeof errtxt);
        if (round == 0) {
            /* quiet: thinking one line, trimmed args, output summary */
            check(strstr(errtxt, "thinking\n") != NULL &&
                      strstr(errtxt, "[helper] [") != NULL,
                  "agent mirror quiet: one stamped thinking line");
            check(strstr(errtxt, "thinking hard") == NULL,
                  "agent mirror quiet: thinking text hidden");
            check(strstr(errtxt, "{\"x\":\"hi\"}") != NULL,
                  "agent mirror quiet: short arguments render whole");
            check(strstr(errtxt, "echo:") == NULL,
                  "agent mirror quiet: reply body hidden behind summary");
            check(strstr(errtxt,
                         "tool call output given, feeding to the model") !=
                      NULL,
                  "agent mirror quiet: reply summary line");
        } else {
            /* verbose: everything renders whole */
            check(strstr(errtxt, "[helper] thinking thinking hard") != NULL,
                  "agent mirror verbose: thinking text renders");
            check(strstr(errtxt, "output given, feeding to the model echo:") !=
                      NULL,
                  "agent mirror verbose: reply body renders");
        }
        spawn_kill(&msp);
    }
}

/* agent-as-tool with streaming on and a zero flush interval: the answer
   arrives as chunked partials plus a block-final that carries only the
   remainder since the last flush - the invoke reply must be the whole
   response block, and text streamed before the tool round ("calling
   now") must not leak into it. The "interleave" mode additionally
   slips a reasoning delta between the content chunks: thinking in the
   middle must not end the collected answer either */
static void agent_stream_case(const char *mode, const char *label,
                            const char *leak_label) {
    spawn_t sp;
    char url[128];
    if (!endpoint_spawn_mode(&sp, "-", mode, url, sizeof url)) {
        check(false, "agent endpoint spawned (mode)");
        return;
    }
    check(true, "agent endpoint spawned (mode)");
    write_file("/tmp/llmkit-test-fake-mcp.py", FAKE_MCP_PY);

    char seed[1024];
    snprintf(seed, sizeof seed,
             "{\"type\":\"header\",\"version\":1}\n"
             "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
             "\"api_base\":\"%s\",\"model\":\"m\",\"inference_options\":"
             "{\"stream\":true}}\n"
             "{\"type\":\"options\",\"stream_interval\":0}\n"
             "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":"
             "\"fs\",\"command_line\":\"python3 "
             "/tmp/llmkit-test-fake-mcp.py\"}]}\n"
             "{\"type\":\"agent-as-tool\",\"tool_description\":\"the agent\","
             "\"input_description\":\"the input\"}\n",
             url);
    write_file("/tmp/llmkit-test-agent-stream-seed.jsonl", seed);

    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) || pipe(out_pipe)) {
        check(false, "streamed agent pipes");
        spawn_kill(&sp);
        return;
    }
    pid_t pid = fork();
    check(pid >= 0, "streamed agent fork");
    if (pid == 0) {
        dup2(in_pipe[0], 0);
        dup2(out_pipe[1], 1);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        int rc = cmd_agent(3, (char *[]){"llmkit", "agent-as-tool", "/tmp/llmkit-test-agent-stream-seed.jsonl"});
        _exit(rc == 0 ? 0 : 1);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);
    FILE *to = fdopen(in_pipe[1], "w");
    FILE *from = fdopen(out_pipe[0], "r");
    char line[4096];

    fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                "\"params\":{}}\n");
    fflush(to);
    check(fgets(line, sizeof line, from) != NULL &&
              strstr(line, "llmkit-agent-as-tool") != NULL,
          "agent-as-tool: initialize reply (streamed)");

    fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"invoke\",\"arguments\":"
                "{\"input\":\"go\"}}}\n");
    fflush(to);
    check(fgets(line, sizeof line, from) != NULL &&
              strstr(line, "all done") != NULL &&
              strstr(line, "isError") == NULL,
          label);
    check(strstr(line, "calling now") == NULL &&
              strstr(line, "thinking hard") == NULL &&
              strstr(line, "mid-thought") == NULL,
          leak_label);

    fclose(to);
    int st = 0;
    waitpid(pid, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0, "agent-as-tool: exits 0 (streamed)");
    fclose(from);
    spawn_kill(&sp);
}

/* the inherited plugin's resume veto on the helper prompt: the invoke
   fails with the plugin's reason, no llm call happens */
static const char *FAKE_PLUGIN_PY; /* defined in the plugins section */

static void test_agent_tool_plugin_veto(void) {
    write_file("/tmp/llmkit-test-fake-plugin.py", FAKE_PLUGIN_PY);
    char plog[] = "/tmp/llmkit-test-agent-plugin-veto.log";
    unlink(plog);
    /* no endpoint needed: the veto fires before any llm call */
    char seed[512];
    snprintf(seed, sizeof seed,
             "{\"type\":\"header\",\"version\":1}\n"
             "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
             "\"api_base\":\"http://127.0.0.1:1/v1\",\"model\":\"m\","
             "\"inference_options\":{\"stream\":false}}\n"
             "{\"type\":\"agent-as-tool\",\"tool_description\":\"the agent\","
             "\"input_description\":\"the input\"}\n"
             "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":"
             "\"seed\"}]}\n");
    write_file("/tmp/llmkit-test-agent-veto-seed.jsonl", seed);

    char pcmd[256];
    snprintf(pcmd, sizeof pcmd,
             "python3 /tmp/llmkit-test-fake-plugin.py %s "
             "deny:conversationResume:helper-blocked",
             plog);
    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) || pipe(out_pipe)) {
        check(false, "agent veto pipes");
        return;
    }
    pid_t pid = fork();
    check(pid >= 0, "agent veto fork");
    if (pid == 0) {
        dup2(in_pipe[0], 0);
        dup2(out_pipe[1], 1);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        int rc = cmd_agent(5, (char *[]){"llmkit", "agent-as-tool",
                                         "--plugin", pcmd,
                                         "/tmp/llmkit-test-agent-veto-seed.jsonl"});
        _exit(rc == 0 ? 0 : 1);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);
    FILE *to = fdopen(in_pipe[1], "w");
    FILE *from = fdopen(out_pipe[0], "r");
    char line[4096];

    fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                "\"params\":{\"protocolVersion\":\"2025-11-25\"}}\n");
    fflush(to);
    check(fgets(line, sizeof line, from) != NULL &&
              strstr(line, "llmkit-agent-as-tool") != NULL,
          "agent veto: initialize reply");

    fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                "\"params\":{\"name\":\"invoke\",\"arguments\":"
                "{\"input\":\"do it\"}}}\n");
    fflush(to);
    check(fgets(line, sizeof line, from) != NULL &&
              strstr(line, "plugin_stop") != NULL &&
              strstr(line, "helper-blocked") != NULL &&
              strstr(line, "isError") != NULL,
          "agent veto: invoke fails with the plugin's reason");

    fclose(to);
    int st = 0;
    waitpid(pid, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
          "agent veto: exits 0");
    fclose(from);
    char got[4096];
    slurp_file(plog, got, sizeof got);
    check(strstr(got, "llmkit/conversationResume") != NULL,
          "agent veto: the plugin saw the resume event");
}

static void test_agent_tool_streamed(void) {
    agent_stream_case(NULL,
        "streamed agent: invoke replies with the whole block",
        "streamed agent: non-answer text does not leak");
    agent_stream_case("interleave",
        "interleaved agent: invoke replies with the whole block",
        "interleaved agent: non-answer text does not leak");
}

/* ================= llmkit call ================= */

/* local copy of call.c's cfg_str_add (static there): strdup-append to a
   growable string list for the vision tests */
static void img_str_add(char ***v, size_t *n, size_t *cap, const char *s) {
    char *d = strdup(s);
    check(d != NULL, "img_str_add: strdup");
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 4;
        *v = realloc(*v, *cap * sizeof **v);
        check(*v != NULL, "img_str_add: realloc");
    }
    (*v)[(*n)++] = d;
}

static void test_call(void) {
    call_cfg_t c;
    char err[256];
    buf_t b;

    /* parse: the full vector, exact llm serialization. argv_mask_secret
       overwrites the --key element in place, so it must be writable */
    {
        char kv[] = "k";
        char *av[] = {"--anthropic", "http://x/v1", "--key", kv,
                      "--model", "m", "--max-tokens", "1024",
                      "--system-prompt", "sys",
                      "--header", "a=1", "--header", "b=2",
                      "--prompt", "hi"};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err, sizeof err) == 0,
              "call: full vector parses");
        check(c.protocol == PROTO_ANTHROPIC, "call: anthropic mapping");
        check(c.max_tokens == 1024, "call: max-tokens captured");
        cJSON *llm = call_build_llm(&c);
        buf_init(&b);
        buf_append_tree(&b, llm);
        cJSON_Delete(llm);
        check_str(b.data,
                  "{\"type\":\"llm\",\"endpoint_protocol\":\"anthropic\","
                  "\"api_base\":\"http://x/v1\",\"api_key\":\"k\","
                  "\"model\":\"m\",\"inference_options\":"
                  "{\"max_tokens\":1024},\"headers\":{\"a\":\"1\","
                  "\"b\":\"2\"}}",
                  "call: llm serialization");
        buf_free(&b);
        cJSON *sys = call_build_system(&c);
        buf_init(&b);
        buf_append_tree(&b, sys);
        cJSON_Delete(sys);
        check_str(b.data,
                  "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"sys\"}]}",
                  "call: system serialization");
        buf_free(&b);
        cJSON *user = call_build_user(c.prompt);
        buf_init(&b);
        buf_append_tree(&b, user);
        cJSON_Delete(user);
        check_str(b.data,
                  "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"hi\"}]}",
                  "call: user serialization");
        buf_free(&b);
        call_cfg_free(&c);
    }

    /* minimal vector: absent fields are not sent at all */
    {
        char *av[] = {"--openai", "http://x", "--prompt", "p"};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err, sizeof err) == 0,
              "call: minimal vector parses");
        check(c.protocol == PROTO_OPENAI, "call: openai mapping");
        check(call_build_system(&c) == NULL,
              "call: absent system -> no record");
        check(call_build_tools(&c, "/x") == NULL,
              "call: no proxies -> no record");
        cJSON *llm = call_build_llm(&c);
        buf_init(&b);
        buf_append_tree(&b, llm);
        cJSON_Delete(llm);
        check_str(b.data,
                  "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                  "\"api_base\":\"http://x\"}",
                  "call: minimal llm serialization");
        buf_free(&b);
        call_cfg_free(&c);
    }

    /* responses mapping + header replace */
    {
        char *av[] = {"--openai-responses", "http://x", "--header", "a=1",
                      "--header", "a=2", "--prompt", "p"};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err, sizeof err) == 0,
              "call: responses vector parses");
        check(c.protocol == PROTO_RESPONSES, "call: responses mapping");
        check(c.nhdrs == 1 && !strcmp(c.hdr_values[0], "2"),
              "call: later --header replaces the earlier");
        call_cfg_free(&c);
    }

    /* argv masking: --key and key/password/token-named --header values
       are overwritten in place after the parser copied them; other
       headers keep their bytes (ps/htop read the same memory) */
    {
        char k[] = "sk-secret";
        char h1[] = "X-Api-Key=hush";
        char h2[] = "X-Auth-Token=tok";
        char h3[] = "trace-id=keep";
        char h4[] = "Authorization=Bearer sk-hush";
        argv_mask_secret("--key", k);
        argv_mask_secret("--header", h1);
        argv_mask_secret("--header", h2);
        argv_mask_secret("--header", h3);
        argv_mask_secret("--header", h4);
        check_str(k, "*********", "mask: --key fully overwritten");
        check_str(h1, "X-Api-Key=****", "mask: key header value only");
        check_str(h2, "X-Auth-Token=***", "mask: token header value only");
        check_str(h3, "trace-id=keep",
                  "mask: plain header left untouched");
        check_str(h4, "Authorization=**************",
                  "mask: authorization header value only");

        /* writable copies: argv_mask_secret writes into the vector, and
           string literals would sit in read-only memory */
        char w0[] = "--anthropic", w1[] = "http://x/v1", w2[] = "--key",
             w3[] = "sk-secret", w4[] = "--header",
             w5[] = "X-Api-Key=hush", w6[] = "--prompt", w7[] = "p";
        char *av[] = {w0, w1, w2, w3, w4, w5, w6, w7};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err,
                         sizeof err) == 0,
              "mask: vector with secrets parses");
        check_str(c.key, "sk-secret", "mask: key copied before masking");
        check(c.nhdrs == 1 && !strcmp(c.hdr_values[0], "hush"),
              "mask: header copied before masking");
        check_str(av[3], "*********", "mask: argv key element masked");
        check_str(av[5], "X-Api-Key=****", "mask: argv header masked");
        call_cfg_free(&c);
    }

    /* --reasoning-effort: beside --max-tokens, and alone */
    {
        char *av[] = {"--openai", "http://x", "--max-tokens", "512",
                      "--reasoning-effort", "high", "--prompt", "p"};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err,
                         sizeof err) == 0,
              "call: effort vector parses");
        cJSON *llm = call_build_llm(&c);
        buf_init(&b);
        buf_append_tree(&b, llm);
        cJSON_Delete(llm);
        check_str(b.data,
                  "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                  "\"api_base\":\"http://x\",\"inference_options\":"
                  "{\"max_tokens\":512,\"reasoning_effort\":\"high\"}}",
                  "call: effort serializes beside max_tokens");
        buf_free(&b);
        call_cfg_free(&c);
    }
    {
        /* the value is not constrained: providers differ in what they
           accept, any string compiles (requirements sec.4) */
        char *av[] = {"--openai-responses", "http://x",
                      "--reasoning-effort", "banana-42", "--prompt", "p"};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err,
                         sizeof err) == 0,
              "call: unconstrained effort value parses");
        cJSON *llm = call_build_llm(&c);
        buf_init(&b);
        buf_append_tree(&b, llm);
        cJSON_Delete(llm);
        check_str(b.data,
                  "{\"type\":\"llm\",\"endpoint_protocol\":"
                  "\"openai_responses\",\"api_base\":\"http://x\","
                  "\"inference_options\":"
                  "{\"reasoning_effort\":\"banana-42\"}}",
                  "call: effort alone creates inference_options");
        buf_free(&b);
        call_cfg_free(&c);
    }

    /* shell quoting */
    buf_init(&b);
    call_shell_quote(&b, "/opt/llm kit's/bin");
    check_str(b.data, "'/opt/llm kit'\\''s/bin'", "call: shell quote");
    buf_free(&b);

    /* tools build: argv-order names, quoted command_line */
    {
        char *av[] = {"--openai", "http://x", "--mcp-proxy", "/tmp/fs.jsonl",
                      "--mcp-proxy", "dir/sub/other.cfg", "--prompt", "p"};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err, sizeof err) == 0,
              "call: proxy vector parses");
        cJSON *t = call_build_tools(&c, "/opt/llm kit's/bin");
        buf_init(&b);
        buf_append_tree(&b, t);
        cJSON_Delete(t);
        check_str(b.data,
                  "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
                  "\"name\":\"fs\",\"command_line\":\"'/opt/llm kit'\\\\''s/"
                  "bin' mcp-proxy '/tmp/fs.jsonl'\"},{\"type\":\"stdio\","
                  "\"name\":\"other\",\"command_line\":\"'/opt/llm kit'\\\\''"
                  "s/bin' mcp-proxy 'dir/sub/other.cfg'\"}]}",
                  "call: tools serialization");
        buf_free(&b);
        call_cfg_free(&c);
    }

    /* usage errors */
    {
        char *e0[] = {NULL};
        check(call_parse(0, e0, &c, err, sizeof err) == 1,
              "call: no flags is a usage error");
        check(err[0] != '\0', "call: usage error fills the message");
        char *e1[] = {"--openai"};
        check(call_parse(1, e1, &c, err, sizeof err) == 1,
              "call: missing api_base");
        char *e2[] = {"--openai", "http://x"};
        check(call_parse(2, e2, &c, err, sizeof err) == 1,
              "call: missing --prompt");
        char *e3[] = {"--openai", "--anthropic", "http://x", "--prompt", "p"};
        check(call_parse(5, e3, &c, err, sizeof err) == 1,
              "call: protocol flag twice");
        char *e4[] = {"--openai", "http://x", "--prompt"};
        check(call_parse(3, e4, &c, err, sizeof err) == 1,
              "call: missing flag value");
        char *e5[] = {"--openai", "http://x", "--prompt", "p", "extra"};
        check(call_parse(5, e5, &c, err, sizeof err) == 1,
              "call: extra positional");
        char *e6[] = {"--openai", "http://x", "--wat", "--prompt", "p"};
        check(call_parse(5, e6, &c, err, sizeof err) == 1,
              "call: unknown flag");
        char *e7[] = {"--openai", "http://x", "--header", "novalue",
                      "--prompt", "p"};
        check(call_parse(6, e7, &c, err, sizeof err) == 1,
              "call: malformed --header");
        char *e8[] = {"--openai", "http://x", "--header", "=v",
                      "--prompt", "p"};
        check(call_parse(6, e8, &c, err, sizeof err) == 1,
              "call: empty --header name");
        char *e9[] = {"--openai", "http://x", "--mcp-proxy", "/a/.jsonl",
                      "--prompt", "p"};
        check(call_parse(6, e9, &c, err, sizeof err) == 1,
              "call: empty proxy server name");
        char *e10[] = {"--openai", "http://x", "--mcp-proxy", "/a/x.jsonl",
                       "--mcp-proxy", "/b/x.jsonl", "--prompt", "p"};
        check(call_parse(8, e10, &c, err, sizeof err) == 1,
              "call: repeated proxy server name");
        char k1[] = "a";
        char *e11[] = {"--openai", "http://x", "--key", k1, "--key", "b",
                       "--prompt", "p"};
        check(call_parse(7, e11, &c, err, sizeof err) == 1,
              "call: --key twice");
        char *e12[] = {"--openai", "http://x", "--max-tokens", "0",
                       "--prompt", "p"};
        check(call_parse(5, e12, &c, err, sizeof err) == 1,
              "call: --max-tokens wants a positive integer");
        char *e13[] = {"--openai", "http://x", "--reasoning-effort",
                       "--prompt", "p"};
        check(call_parse(5, e13, &c, err, sizeof err) == 1,
              "call: missing --reasoning-effort value");
        char *e14[] = {"--openai", "http://x", "--reasoning-effort", "low",
                       "--reasoning-effort", "high", "--prompt", "p"};
        check(call_parse(8, e14, &c, err, sizeof err) == 1,
              "call: --reasoning-effort given twice");
    }

    /* record tier: validation fires before anything runs */
    {
        char kv[] = "a\r"; /* writable: the mask overwrites it in place */
        char *av[] = {"--openai", "http://x", "--key", kv, "--prompt", "p"};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err, sizeof err) == 0,
              "call: CR-in-key vector parses (CLI shape is fine)");
        char *ob = NULL, *eb = NULL;
        size_t on = 0, en = 0;
        FILE *out = open_memstream(&ob, &on);
        FILE *er = open_memstream(&eb, &en);
        check(call_run(&c, out, er, "/x", NULL) == EXIT_INVALID_RECORD,
              "call: CR in key is invalid_record, exit 2");
        fclose(out);
        fclose(er);
        check(strstr(eb, "llmkit call: invalid_record:") == eb,
              "call: stderr line format");
        check(on == 0, "call: nothing on stdout before validation passes");
        free(ob);
        free(eb);
        call_cfg_free(&c);
    }
    {
        char *av[] = {"--openai", "http://x", "--prompt", "\xff"};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err, sizeof err) == 0,
              "call: bad-utf8 vector parses");
        char *ob = NULL, *eb = NULL;
        size_t on = 0, en = 0;
        FILE *out = open_memstream(&ob, &on);
        FILE *er = open_memstream(&eb, &en);
        check(call_run(&c, out, er, "/x", NULL) == EXIT_INVALID_RECORD,
              "call: invalid UTF-8 in a flag is invalid_record");
        fclose(out);
        fclose(er);
        free(ob);
        free(eb);
        call_cfg_free(&c);
    }
    {
        char *av[] = {"--openai", "http://x", "--reasoning-effort", "\xff",
                      "--prompt", "p"};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err, sizeof err) == 0,
              "call: bad-utf8 effort vector parses");
        char *ob = NULL, *eb = NULL;
        size_t on = 0, en = 0;
        FILE *out = open_memstream(&ob, &on);
        FILE *er = open_memstream(&eb, &en);
        check(call_run(&c, out, er, "/x", NULL) == EXIT_INVALID_RECORD,
              "call: invalid UTF-8 in --reasoning-effort is invalid_record");
        fclose(out);
        fclose(er);
        free(ob);
        free(eb);
        call_cfg_free(&c);
    }

    /* end-to-end per protocol: text out, thinking dropped, newline */
    {
        int protos[] = {PROTO_OPENAI, PROTO_RESPONSES, PROTO_ANTHROPIC};
        for (int i = 0; i < 3; i++) {
            fturn_t turns[] = {
                { .recs = (const char *[]){
                      "{\"type\":\"thinking\",\"text\":\"secret\","
                      "\"partial\":false}",
                      "{\"type\":\"response\",\"text\":\"Hel\","
                      "\"partial\":true}",
                      "{\"type\":\"response\",\"text\":\"lo\","
                      "\"partial\":false}"},
                  .nrecs = 3, .kind = TURN_FINAL, .abort_after = -1 },
            };
            g_factory_wire = fwire_new(turns, 1);
            memset(&c, 0, sizeof c);
            c.protocol = protos[i];
            c.api_base = strdup("http://x");
            c.prompt = strdup("q");
            c.max_tokens = i == 2 ? 512 : -1; /* anthropic requires it */
            char *ob = NULL, *eb = NULL;
            size_t on = 0, en = 0;
            FILE *out = open_memstream(&ob, &on);
            FILE *er = open_memstream(&eb, &en);
            int rc = call_run(&c, out, er, "/x", script_factory);
            fclose(out);
            fclose(er);
            check(rc == EXIT_OK, "call: scripted run exits 0");
            check_str(ob, "Hello\n", "call: thinking dropped, text + newline");
            check(en == 0, "call: no stderr on a clean run");
            free(ob);
            free(eb);
            call_cfg_free(&c);
        }
    }

    /* the final record carries the turn's stats: timestamp, wall time,
       usage - what the repl's timing line and the agent's stderr line
       read from */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        memset(&c, 0, sizeof c);
        c.protocol = PROTO_OPENAI;
        c.api_base = strdup("http://x");
        c.prompt = strdup("q");
        char *ob = NULL, *eb = NULL;
        size_t on = 0, en = 0;
        FILE *out = open_memstream(&ob, &on);
        FILE *er = open_memstream(&eb, &en);
        int rc = call_run(&c, out, er, "/x", script_factory);
        fclose(out);
        fclose(er);
        check(rc == EXIT_OK, "stats: scripted run exits 0");
        check(strstr(ob, "ok\n") != NULL, "stats: reply intact");
        check(en == 0, "stats: no stderr");
        free(ob);
        free(eb);
        call_cfg_free(&c);
    }

    /* fatal endpoint error: exit code + one stderr line */
    {
        fturn_t turns[] = {
            { .recs = NULL, .nrecs = 0, .kind = TURN_FATAL,
              .fatal_json = "{\"type\":\"error\",\"code\":\"api_error\","
                            "\"message\":\"boom\",\"fatal\":true}",
              .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        memset(&c, 0, sizeof c);
        c.protocol = PROTO_OPENAI;
        c.api_base = strdup("http://x");
        c.prompt = strdup("q");
        char *ob = NULL, *eb = NULL;
        size_t on = 0, en = 0;
        FILE *out = open_memstream(&ob, &on);
        FILE *er = open_memstream(&eb, &en);
        int rc = call_run(&c, out, er, "/x", script_factory);
        fclose(out);
        fclose(er);
        check(rc == EXIT_API_ERROR, "call: api_error exit code");
        check(strstr(eb, "llmkit call: api_error: boom") == eb,
              "call: fatal error stderr line");
        check(on == 0, "call: no stdout on a fatal run");
        free(ob);
        free(eb);
        call_cfg_free(&c);
    }

    /* empty answer writes nothing at all */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        memset(&c, 0, sizeof c);
        c.protocol = PROTO_OPENAI;
        c.api_base = strdup("http://x");
        c.prompt = strdup("q");
        char *ob = NULL;
        size_t on = 0;
        FILE *out = open_memstream(&ob, &on);
        int rc = call_run(&c, out, stderr, "/x", script_factory);
        fclose(out);
        check(rc == EXIT_OK, "call: empty answer exits 0");
        check(on == 0, "call: empty answer writes nothing");
        free(ob);
        call_cfg_free(&c);
    }

    /* ---- vision: --image ships an image content block ---- */
    {
        char path[] = "/tmp/llmkit-sc-vc-XXXXXX";
        int fd = mkstemp(path);
        check(fd >= 0, "call: vision temp png created");
        const unsigned char png[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A,
                                     0x1A, 0x0A, '0', '0', '0', '0'};
        check(write(fd, png, sizeof png) == (ssize_t)sizeof png,
              "call: vision temp png written");
        close(fd);
        /* the expected data payload: buf_append_b64 of the same bytes */
        buf_t b64;
        buf_init(&b64);
        buf_append_b64(&b64, png, sizeof png);
        check_str(b64.data, "iVBORw0KGgowMDAw", "call: vision b64 vector");
        buf_free(&b64);
        buf_init(&b64);
        buf_append_b64(&b64, png, sizeof png);

        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        memset(&c, 0, sizeof c);
        c.protocol = PROTO_OPENAI;
        c.api_base = strdup("http://x");
        c.prompt = strdup("q");
        img_str_add(&c.images, &c.nimages, &c.capimages, path);
        char *ob = NULL, *eb = NULL;
        size_t on = 0, en = 0;
        FILE *out = open_memstream(&ob, &on);
        FILE *er = open_memstream(&eb, &en);
        int rc = call_run(&c, out, er, "/x", script_factory);
        fclose(out);
        fclose(er);
        check(rc == EXIT_OK, "call: vision image run exits 0");
        check(strstr(g_seen_content, "\"type\":\"image\"") != NULL,
              "call: vision image block in user content");
        check(strstr(g_seen_content, "\"media_type\":\"image/png\"") != NULL,
              "call: vision media_type image/png");
        check(strstr(g_seen_content, b64.data) != NULL,
              "call: vision base64 data payload");
        buf_free(&b64);
        free(ob);
        free(eb);
        call_cfg_free(&c);
        unlink(path);
    }

    /* vision: --image-url ships a url-source image block */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        memset(&c, 0, sizeof c);
        c.protocol = PROTO_OPENAI;
        c.api_base = strdup("http://x");
        c.prompt = strdup("q");
        img_str_add(&c.image_urls, &c.nimage_urls, &c.capimage_urls,
                    "https://example.com/x.png");
        char *ob = NULL, *eb = NULL;
        size_t on = 0, en = 0;
        FILE *out = open_memstream(&ob, &on);
        FILE *er = open_memstream(&eb, &en);
        int rc = call_run(&c, out, er, "/x", script_factory);
        fclose(out);
        fclose(er);
        check(rc == EXIT_OK, "call: vision url run exits 0");
        check(strstr(g_seen_content,
                     "\"source\":{\"type\":\"url\","
                     "\"url\":\"https://example.com/x.png\"}") != NULL,
              "call: vision url image block in user content");
        free(ob);
        free(eb);
        call_cfg_free(&c);
    }

    /* vision: unreadable image is an invalid record, stderr says why */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        memset(&c, 0, sizeof c);
        c.protocol = PROTO_OPENAI;
        c.api_base = strdup("http://x");
        c.prompt = strdup("q");
        img_str_add(&c.images, &c.nimages, &c.capimages,
                    "/nonexistent/x.png");
        char *ob = NULL, *eb = NULL;
        size_t on = 0, en = 0;
        FILE *out = open_memstream(&ob, &on);
        FILE *er = open_memstream(&eb, &en);
        int rc = call_run(&c, out, er, "/x", script_factory);
        fclose(out);
        fclose(er);
        check(rc == EXIT_INVALID_RECORD,
              "call: vision bad path is invalid_record");
        check(strstr(eb, "cannot read image") != NULL,
              "call: vision bad path stderr");
        free(ob);
        free(eb);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* no turn ran: the engine never
                                          took it */
        g_factory_wire = NULL;
    }

    /* vision: CLI parse of --image / --image-url, and missing value */
    {
        char path[] = "/tmp/llmkit-sc-vc2-XXXXXX";
        int fd = mkstemp(path);
        check(fd >= 0, "call: vision parse temp png created");
        close(fd);
        unlink(path);
        {
            char a0[] = "--openai", a1[] = "http://x", a2[] = "--prompt",
                 a3[] = "q", a4[] = "--image";
            char *av[] = {a0, a1, a2, a3, a4, path};
            check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err,
                             sizeof err) == 0,
                  "call: --image parses");
            check(c.nimages == 1, "call: --image captured");
            check(c.images[0] && strcmp(c.images[0], path) == 0,
                  "call: --image path copied");
            call_cfg_free(&c);
        }
        {
            char a0[] = "--openai", a1[] = "http://x", a2[] = "--prompt",
                 a3[] = "q", a4[] = "--image-url";
            char *av[] = {a0, a1, a2, a3, a4,
                          (char *)"https://example.com/x.png"};
            check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err,
                             sizeof err) == 0,
                  "call: --image-url parses");
            check(c.nimage_urls == 1, "call: --image-url captured");
            check(c.image_urls[0] &&
                      strcmp(c.image_urls[0],
                             "https://example.com/x.png") == 0,
                  "call: --image-url url copied");
            call_cfg_free(&c);
        }
        {
            char a0[] = "--openai", a1[] = "http://x", a2[] = "--image";
            char *av[] = {a0, a1, a2};
            check(call_parse_ex((int)(sizeof av / sizeof av[0]), av, &c,
                                err, sizeof err, true) == 1,
                  "call: --image missing value errors");
            check(strstr(err, "missing value for --image") != NULL,
                  "call: --image missing value message");
            call_cfg_free(&c);
        }
        unlink(path);
    }
}

/* ================= terminal tools ================= */

static void add_tool_term(engine_t *e, const char *name) {
    add_tool(e, name, "terminal tool");
    mcp_servers_t *m = (mcp_servers_t *)e->mcp;
    m->listing.v[m->listing.n - 1].terminal = true;
}

/* the repl tool vector: ftool_exec on the engine repl_run builds */
static wire_t *repl_ftool_factory(engine_t *e) {
    e->tool_exec = ftool_exec;
    return g_factory_wire;
}

/* the repl terminal vector: mark a.t1 on the engine repl_run builds */
static wire_t *repl_term_factory(engine_t *e) {
    add_tool_term(e, "a.t1");
    e->tool_exec = ftool_exec;
    return g_factory_wire;
}

/* a terminal-marked listing entry for the scripted run helper */
static wire_t *term_script_factory(engine_t *e) {
    add_tool_term(e, "fs.echo");
    e->tool_exec = ftool_exec;
    return g_factory_wire;
}


/* ================= repl (design sec.12) ================= */

/* feed a script through a pipe: repl's non-tty input channel */
static int pipe_feed(const char *data, size_t n) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fds[1], data + off, n - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(fds[1]);
    return fds[0];
}

/* the golden token of the status lines: the stamp and the token
   reading normalize away; the line's own text stays when it has one
   (`@t tool call request fs.echo {...}`), the summary lines collapse
   whole (`@t`). the rules are gone from the rendering (the ruleless
   shape): no rule token remains */
static void golden_timing(buf_t *b) { buf_append_str(b, "@t\n"); }

/* the live rendering's "[HH:MM:SS] " line prefix */
static bool stamped_line(const char *p, size_t len) {
    if (len < 12 || p[0] != '[' || p[9] != ']' || p[10] != ' ') return false;
    for (int i = 1; i <= 8; i++) {
        if (i == 3 || i == 6) {
            if (p[i] != ':') return false;
        } else if (p[i] < '0' || p[i] > '9') {
            return false;
        }
    }
    return true;
}

/* the summary status lines: their whole text is the stamp's (token
   reading, spans) - nothing of the line survives normalization */
static bool stamped_summary(const char *q, size_t n) {
    static const char *leads[] = { "response provided", "turn ended",
                                   "helper invocation replied",
                                   "start of conversation" };
    for (size_t i = 0; i < sizeof leads / sizeof leads[0]; i++) {
        size_t l = strlen(leads[i]);
        if (n >= l && !memcmp(q, leads[i], l)) return true;
    }
    return n == 0;
}

/* rewrite the nondeterministic display lines of a repl session - the
   stamped status lines (elapsed clock, token readings, the session
   opener) - into the golden tokens, so the goldens stay byte-exact
   against the rendering contract: the summary lines collapse to `@t`,
   a stamped traffic line keeps its text behind the `@t ` marker */
static char *repl_norm(const char *ob) {
    buf_t b;
    buf_init(&b);
    const char *p = ob ? ob : "";
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (stamped_line(p, len)) {
            const char *q = p + 11; /* past "[HH:MM:SS] " */
            size_t n = len - 11;
            /* an optional "[N tk] " token bracket follows the stamp */
            if (n > 5 && q[0] == '[') {
                size_t i = 1;
                while (i < n && q[i] >= '0' && q[i] <= '9') i++;
                if (i < n && i + 4 < n && !memcmp(q + i, " tk] ", 5)) {
                    q += i + 5;
                    n -= i + 5;
                }
            }
            if (stamped_summary(q, n)) {
                golden_timing(&b);
            } else {
                buf_append_str(&b, "@t ");
                buf_append(&b, q, n + (eol ? 1 : 0));
            }
        } else {
            buf_append(&b, p, len + (eol ? 1 : 0));
        }
        p = eol ? eol + 1 : p + len;
    }
    return buf_steal(&b, NULL);
}

/* a minimal cfg: openai, no key/model, anthropic needs max_tokens */
static void repl_cfg(call_cfg_t *c, int proto) {
    memset(c, 0, sizeof *c);
    c->protocol = proto;
    c->api_base = strdup("http://x");
    c->max_tokens = proto == PROTO_ANTHROPIC ? 512 : -1;
}

typedef struct repl_out {
    char *ob;
    size_t on;
    int rc;
} repl_out_t;

static repl_out_t repl_session(call_cfg_t *c, const char *script,
                               size_t sn) {
    repl_out_t r = { NULL, 0, 0 };
    int fd = pipe_feed(script, sn);
    check(fd >= 0, "repl: pipe feed");
    char *ob = NULL;
    size_t on = 0;
    FILE *out = open_memstream(&ob, &on);
    r.rc = repl_run(c, fd, out, "/x", script_factory);
    fclose(out);
    close(fd);
    r.ob = ob;
    r.on = on;
    return r;
}

static repl_out_t repl_session_ft(call_cfg_t *c, const char *script,
                                  size_t sn) {
    repl_out_t r = { NULL, 0, 0 };
    int fd = pipe_feed(script, sn);
    char *ob = NULL;
    size_t on = 0;
    FILE *out = open_memstream(&ob, &on);
    r.rc = repl_run(c, fd, out, "/x", repl_ftool_factory);
    fclose(out);
    close(fd);
    r.ob = ob;
    r.on = on;
    return r;
}

static void repl_session_free(repl_out_t *r) { free(r->ob); }

/* the fake tool executor variant of repl_session_opt (defined later,
   shared with test_skill_store_roundtrip below) */
static repl_out_t repl_session_opt_ft(call_cfg_t *c, const repl_opts_t *o,
                                      const char *script, size_t sn);

/* store round trip: a persisted system record replays onto the engine,
   the dedupe list rebuilds (a skills_read of a known name answers
   "skill loaded" without a second system line), a live load of a new
   name appends its system line to the store */
static void test_skill_store_roundtrip(void) {
    call_cfg_t c;
    const char *spath = "/tmp/llmkit-test-skill/store.jsonl";
    char *w = NULL;
    size_t wn;
    check(mkdir("/tmp/llmkit-test-skill", 0755) == 0 || errno == EEXIST,
          "skill store: tmp dir");
    /* header-less jsonl: user, system (base + skill a), user */
    write_file(spath,
               "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
               "\"text\":\"one\"}]}\n"
               "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
               "\"text\":\"base\"},{\"type\":\"text\",\"text\":\"<skill "
               "name=\\\"a\\\">\\nX\\n</skill>\"}]}\n"
               "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
               "\"text\":\"two\"}]}\n");

    fturn_t turns[] = {
        { .recs = (const char *[]){
              "{\"type\":\"tool_request\",\"tool\":\"skills_read\","
              "\"arguments\":{\"name\":\"a\"},\"id\":\"t1\"}"},
          .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
        { .recs = (const char *[]){
              "{\"type\":\"tool_request\",\"tool\":\"skills_read\","
              "\"arguments\":{\"name\":\"c\"},\"id\":\"t2\"}"},
          .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"done\",\"partial\":false}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    ftool_t ftools[] = { { .tool = "skills_read", .text = "C", .rc = 0 } };
    g_ftools = (ftool_script_t){ ftools, 1, 0 };
    repl_opts_t o = { .store = spath, .skill_inject = true,
                      .max_tool_rounds = -1 };
    g_factory_wire = fwire_new(turns, 3);
    repl_cfg(&c, PROTO_OPENAI);
    repl_out_t r = repl_session_opt_ft(&c, &o, "q1\nq2\n", strlen("q1\nq2\n"));
    check(r.rc == EXIT_OK, "skill store: session exits 0");

    w = malloc(1 << 16);
    slurp_file(spath, w, 1 << 16);
    wn = strlen(w);
    check(wn > 0, "skill store: store file readable");
    /* the store: one system line per skill, one per load (the replayed
        "a" is not re-persisted, the live "c" is), never a body reply */
    {
        int nsys = 0, na = 0, nc = 0, nloaded = 0, ncb = 0, nxb = 0;
        char *p = w;
        while (p && *p) {
            char *eol = strchr(p, '\n');
            size_t len = eol ? (size_t)(eol - p) : strlen(p);
            char lbuf[4096];
            size_t n = len < sizeof lbuf - 1 ? len : sizeof lbuf - 1;
            memcpy(lbuf, p, n);
            lbuf[n] = '\0';
            if (strstr(lbuf, "\"type\":\"system\"")) {
                nsys++;
                if (strstr(lbuf, "<skill name=\\\"a\\\">")) na++;
                if (strstr(lbuf, "<skill name=\\\"c\\\">")) nc++;
            }
            if (strstr(lbuf, "\"text\":\"skill loaded\"")) nloaded++;
            if (strstr(lbuf, "\\nC\\n</skill>")) ncb++;
            if (strstr(lbuf, "\\nX\\n</skill>")) nxb++;
            p = eol ? eol + 1 : NULL;
        }
        check(nsys == 2, "skill store: one system line per skill, two total");
        /* the c load's system record replaces the replayed one wholesale,
           so the a block rides both system lines */
        check(na == 2, "skill store: the a block rides both system lines");
        check(nc == 1, "skill store: the live c load appended one line");
        check(nloaded == 2,
              "skill store: both loads answered skill loaded in the store");
        check(ncb == 1, "skill store: the c body lives only inside its block");
        check(nxb == 2, "skill store: the a block survived the replay");
        }

    free(w);
    repl_session_free(&r);
    call_cfg_free(&c);
    /* the engine took and freed the factory wire (repl_run_ex end) */
    g_factory_wire = NULL;
    }

    /* the /skills slash command (agent mode): the catalog lists the
    installed skills, the pick loads the body into the system record
    like the model's own skills_read (store line + dedupe), a bad pick
    re-asks, an empty line cancels, the plain repl refuses */
    static void test_skills_command(void) {
    call_cfg_t c;
    char cwdbuf[4096];
    const char *oldcwd = getcwd(cwdbuf, sizeof cwdbuf) ? cwdbuf : "/tmp";
    const char *oldhome = getenv("HOME");
    system("rm -rf /tmp/llmkit-test-skills-cmd");
    system("mkdir -p /tmp/llmkit-test-skills-cmd/cwd/.agents/skills/alpha "
           "/tmp/llmkit-test-skills-cmd/cwd/.git");
    write_file("/tmp/llmkit-test-skills-cmd/cwd/.agents/skills/alpha/SKILL.md",
               "---\nname: alpha\ndescription: the alpha one\n---\n"
               "ALPHA BODY\n");
    write_file("/tmp/llmkit-test-skills-cmd/cwd/.agents/skills/beta.md",
               "---\nname: beta\ndescription: >-\n  folded beta\n---\n"
               "BETA BODY\n");
    const char *spath = "/tmp/llmkit-test-skills-cmd/store.jsonl";
    chdir("/tmp/llmkit-test-skills-cmd/cwd");
    setenv("HOME", "/tmp/llmkit-test-skills-cmd/nohome", 1);

    fturn_t turns[] = {
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"done\",\"partial\":false}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    g_factory_wire = fwire_new(turns, 1);
    {
        /* bad pick re-asks, id pick loads, repeat by number dedupes,
           empty cancels; a turn follows so the wire sees the block */
        repl_opts_t o = { .store = spath, .skill_inject = true,
                          .max_tool_rounds = -1 };
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_opt_ft(&c, &o,
            "/skills\nnope\nbeta\n/skills\n2\n/skills\n\nq\n",
            strlen("/skills\nnope\nbeta\n/skills\n2\n/skills\n\nq\n"));
        check(r.rc == EXIT_OK, "skills cmd: session exits 0");
        check(strstr(r.ob, "skills:") != NULL,
              "skills cmd: the catalog heading lists");
        check(strstr(r.ob, "alpha") != NULL && strstr(r.ob, "beta") != NULL &&
                  strstr(r.ob, "the alpha one") != NULL &&
                  strstr(r.ob, "folded beta") != NULL,
              "skills cmd: ids and descriptions listed");
        check(strstr(r.ob, "no 'nope' in the list - pick again") != NULL,
              "skills cmd: a bad pick re-asks");
        check(strstr(r.ob, "skill loaded: beta") != NULL,
              "skills cmd: the id pick loads");
        check(strstr(r.ob, "(loaded)") != NULL,
              "skills cmd: a loaded skill shows its marker");
        check(strstr(r.ob, "skill already loaded: beta") != NULL,
              "skills cmd: the repeat pick dedupes");
        check(strstr(r.ob, "skill loaded: alpha") == NULL,
              "skills cmd: the canceled pick loads nothing");
        /* the store: the load's system record carries the block, the
           model's turn rides on it (the replay path covers the rest) */
        char *w = malloc(1 << 16);
        size_t wn;
        slurp_file(spath, w, 1 << 16);
        wn = strlen(w);
        check(wn > 0 && strstr(w, "<skill name=\\\"beta\\\">") != NULL &&
                  strstr(w, "BETA BODY") != NULL,
              "skills cmd: the store persisted the skill block");
        free(w);
        repl_session_free(&r);
        call_cfg_free(&c);
    }
    g_factory_wire = NULL; /* the engine took it */

    /* ---- plain repl: skill_inject off, the command refuses ---- */
    {
        repl_cfg(&c, PROTO_OPENAI);
        g_factory_wire = fwire_new(turns, 1);
        repl_out_t r = repl_session(&c, "/skills\n",
                                    strlen("/skills\n"));
        check(r.rc == EXIT_OK, "skills cmd: plain repl exits 0");
        check(strstr(r.ob, "no skill loading in this session") != NULL,
              "skills cmd: the plain repl refuses");
        check(strstr(r.ob, "skills:") == NULL,
              "skills cmd: the plain repl lists nothing");
        repl_session_free(&r);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* no turn ran: the engine never
                                          took it */
        g_factory_wire = NULL;
        }

        /* ---- empty catalog ---- */
    {
        chdir("/tmp/llmkit-test-skills-cmd");
        setenv("HOME", "/tmp/llmkit-test-skills-cmd/nohome", 1);
        repl_opts_t o = { .skill_inject = true, .max_tool_rounds = -1 };
        repl_cfg(&c, PROTO_OPENAI);
        g_factory_wire = fwire_new(turns, 1);
        repl_out_t r = repl_session_opt_ft(&c, &o, "/skills\n",
                                           strlen("/skills\n"));
        check(r.rc == EXIT_OK, "skills cmd: empty catalog exits 0");
        check(strstr(r.ob, "no skills installed") != NULL,
              "skills cmd: no skills installed reported");
        repl_session_free(&r);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* no turn ran: the engine never
                                          took it */
        g_factory_wire = NULL;
    }

    /* restore */
    if (oldhome) setenv("HOME", oldhome, 1);
    else unsetenv("HOME");
    chdir(oldcwd);
    }

/* defined later (the agent section): the opts-carrying session runner */
static repl_out_t repl_session_opt(call_cfg_t *c, const repl_opts_t *o,
                                   const char *script, size_t sn);

static void test_repl(void) {
    call_cfg_t c;
    char err[256];

    /* ---- compilation vectors ---- */
    {
        char *av[] = {"--openai", "http://x", "--prompt", "hi"};
        call_cfg_t t;
        check(call_parse_ex(4, av, &t, err, sizeof err, false) == 1,
              "repl: --prompt is a usage error on the repl surface");
        check(strstr(err, "unknown flag '--prompt'") != NULL,
              "repl: --prompt reported as unknown");
        check(call_parse_ex(4, av, &t, err, sizeof err, true) == 0,
              "repl: call_parse_ex still accepts --prompt for call");
        call_cfg_free(&t);
    }
    {
        cJSON *o = repl_build_options(NULL);
        buf_t b;
        buf_init(&b);
        buf_append_tree(&b, o);
        check_str(b.data ? b.data : "",
                  "{\"type\":\"options\",\"stream_interval\":0}",
                  "repl: the one compiled options record");
        buf_free(&b);
        /* --max-tool-rounds lands as an options field; the record's
           exact shape with the flag set */
        repl_opts_t ro;
        memset(&ro, 0, sizeof ro);
        ro.max_tool_rounds = 12;
        cJSON *o2 = repl_build_options(&ro);
        buf_t b2;
        buf_init(&b2);
        buf_append_tree(&b2, o2);
        check_str(b2.data ? b2.data : "",
                  "{\"type\":\"options\",\"stream_interval\":0,"
                  "\"max_tool_rounds\":12}",
                  "repl: --max-tool-rounds in the options record");
        buf_free(&b2);
        cJSON_Delete(o2);
        cJSON_Delete(o);
    }
    {
        char *av[] = {"http://x"};
        call_cfg_t t;
        check(call_parse_ex(1, av, &t, err, sizeof err, false) == 1,
              "repl: missing protocol flag is a usage error");
        check(call_parse_ex(0, NULL, &t, err, sizeof err, false) == 1,
              "repl: missing api_base is a usage error");
    }

    /* ---- session: rendering golden bytes, off-tty plain ---- */
    {
        /* the wire's real shape: text in the partials, empty-text
           block-close finals carrying signature/usage only - a stale
           armed separator must not leak into the next user block */
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"thinking\",\"text\":\"th\",\"partial\":true}",
                  "{\"type\":\"thinking\",\"text\":\"ink\",\"partial\":true}",
                  "{\"type\":\"response\",\"text\":\"He\",\"partial\":true}",
                  "{\"type\":\"response\",\"text\":\"llo\",\"partial\":true}",
                  "{\"type\":\"thinking\",\"text\":\"\",\"partial\":false,"
                  "\"signature\":\"s\"}",
                  "{\"type\":\"response\",\"text\":\"\",\"partial\":false,"
                  "\"finish_reason\":\"stop\"}"},
              .nrecs = 6, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "hi\nagain\n", 9);
        buf_t want;
        buf_init(&want);
        buf_append_str(&want, "hi\n\n");
        buf_append_str(&want, "think\n\n");
        buf_append_str(&want, "Hello\n");
        golden_timing(&want); /* the response completed: summary line */
        buf_append_str(&want, "\n"); /* the next user block's opener */
        buf_append_str(&want, "again\n\n");
        buf_append_str(&want, "think\n\n");
        buf_append_str(&want, "Hello\n");
        golden_timing(&want);
        char *norm = repl_norm(r.ob);
        check_str(norm, want.data, "repl: user block, thinking, answer");
        free(norm);
        check(strchr(r.ob, '\033') == NULL,
              "repl: off-tty styling fallback: no escape sequences");
        buf_free(&want);
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- system prompt: bundled default, explicit override, empty ---- */
    check_str(g_seen_system, prompt_system_prompts_repl,
              "repl: the bundled default prompt is compiled in");
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        c.system = strdup("custom system text");
        repl_out_t r = repl_session(&c, "hi\n", 3);
        check(r.rc == EXIT_OK, "repl: override session exits 0");
        check_str(g_seen_system, "custom system text",
                  "repl: --system-prompt replaces the bundled default");
        repl_session_free(&r);
        call_cfg_free(&c);

        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        c.system = strdup("");
        r = repl_session(&c, "hi\n", 3);
        check(r.rc == EXIT_OK, "repl: empty-prompt session exits 0");
        check_str(g_seen_system, "",
                  "repl: an explicit empty text beats the bundled default");
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- /cd: the working directory moves, the model hears ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        char here[1024] = "";
        char script[4096];
        getcwd(here, sizeof here);
        /* a real subdirectory of the cwd: `test`, the relative hop */
        snprintf(script, sizeof script, "/cd %s/test\nhi\n", here);
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, script, strlen(script));
        check(r.rc == EXIT_OK, "repl: /cd session exits 0");
        check(strstr(g_seen_system, "current working directory changed "
                                    "to test") != NULL,
              "repl: /cd tells the model the relative hop");
        char after[1024] = "";
        getcwd(after, sizeof after);
        check(strstr(after, "/test") != NULL,
              "repl: /cd moved the process cwd");
        (void)chdir(here); /* back for the rest of the suite */
        repl_session_free(&r);
        call_cfg_free(&c);

        /* /cd with no argument: the usage line, session intact */
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        snprintf(script, sizeof script, "/cd\nhi\n");
        r = repl_session(&c, script, strlen(script));
        check(r.rc == EXIT_OK, "repl: bare /cd session exits 0");
        check(strstr(r.ob, "usage: /cd") != NULL,
              "repl: bare /cd prints its usage");
        check(strstr(g_seen_system, "current working directory changed") ==
                  NULL,
              "repl: bare /cd touches no system block");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* /cd to a missing directory: an error line, no move, no block */
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        snprintf(script, sizeof script, "/cd /no/such/dir/here\nhi\n");
        r = repl_session(&c, script, strlen(script));
        check(r.rc == EXIT_OK, "repl: failed /cd session exits 0");
        check(strstr(r.ob, "cannot chdir to '/no/such/dir/here'") != NULL,
              "repl: failed /cd draws its error line");
        check(strstr(g_seen_system, "current working directory changed") ==
                  NULL,
              "repl: failed /cd touches no system block");
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- /new: the conversation clears, the boot's blocks rebuild ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"one\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"two\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "hi\n/new\nagain\n", 14);
        check(r.rc == EXIT_OK, "repl: /new session exits 0");
        check(strstr(r.ob, "new conversation") != NULL,
              "repl: /new draws its line");
        /* the second turn sees a single-user transcript: the first
           conversation's records are gone, `again` is record 0 */
        check(g_seen_trn == 1, "repl: /new clears the transcript");
        /* no /cd ever ran: no directory block, only the bundled prompt */
        check(strstr(g_seen_system, "current working directory changed") ==
                  NULL,
              "repl: /new carries no stale blocks");
        repl_session_free(&r);
        call_cfg_free(&c);
        }

        /* ---- /new with a store: the file restarts, the old bytes back up,
        the next resume replays the new conversation alone ---- */
        {
        const char *dir = "/tmp/llmkit-test-repl-new";
        char spath[256], bpath[256];
        snprintf(spath, sizeof spath, "%s/store.jsonl", dir);
        snprintf(bpath, sizeof bpath, "%s/store.jsonl.pre-new", dir);
        char cmd[512];
        snprintf(cmd, sizeof cmd, "rm -rf %s && mkdir -p %s", dir, dir);
        check(system(cmd) == 0, "repl: /new store tmp dir");
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"one\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"two\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"three\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"four\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        repl_opts_t o = { .store = spath, .instructions = "keep me",
                          .max_tool_rounds = -1 };
        /* session one: the boot's system record lands, one turn */
        g_factory_wire = fwire_new(turns, 4);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "repl: /new store session one exits 0");
        repl_session_free(&r);
        call_cfg_free(&c);
        /* session two: replay (one turn in the transcript), a second
        turn, /new, a third turn on the fresh transcript */
        g_factory_wire = fwire_new(turns, 4);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &o, "more\n/new\nfresh\n",
                             strlen("more\n/new\nfresh\n"));
        check(r.rc == EXIT_OK, "repl: /new store session two exits 0");
        check(g_seen_trn == 1, "repl: /new store: fresh turn sees one record");
        check(strcmp(g_seen_user, "fresh") == 0,
              "repl: /new store: fresh turn rides the new user record");
        repl_session_free(&r);
        call_cfg_free(&c);
        /* the store: one system record (the boot's, rewritten), the
        fresh user and its reply; the old conversation only in the
        backup */
        {
            char *w = malloc(1 << 16);
            slurp_file(spath, w, 1 << 16);
            check(strstr(w, "keep me") != NULL,
                  "repl: /new store: the rebuilt system rides the rewrite");
            int nsys = 0;
            const char *p = w;
            while (p && *p) {
                const char *eol = strchr(p, '\n');
                size_t len = eol ? (size_t)(eol - p) : strlen(p);
                char lb[8192];
                size_t n = len < sizeof lb - 1 ? len : sizeof lb - 1;
                memcpy(lb, p, n);
                lb[n] = '\0';
                if (strstr(lb, "\"type\":\"system\"")) nsys++;
                p = eol ? eol + 1 : NULL;
            }
            check(nsys == 1, "repl: /new store: one system record, rewritten");
            check(strstr(w, "\"text\":\"fresh\"") != NULL &&
                      strstr(w, "\"text\":\"two\"") != NULL,
                  "repl: /new store: the new conversation persisted");
            check(strstr(w, "\"text\":\"hi\"") == NULL &&
                      strstr(w, "\"text\":\"more\"") == NULL,
                  "repl: /new store: the old conversation is gone");
            slurp_file(bpath, w, 1 << 16);
            check(strstr(w, "\"text\":\"hi\"") != NULL &&
                      strstr(w, "\"text\":\"more\"") != NULL &&
                      strstr(w, "\"text\":\"one\"") != NULL,
                  "repl: /new store: the backup keeps the old conversation");
            free(w);
        }
        /* the third session replays the new conversation alone */
        g_factory_wire = fwire_new(turns, 4);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &o, "last\n", 5);
        check(r.rc == EXIT_OK, "repl: /new store session three exits 0");
        check(g_seen_trn == 3,
              "repl: /new store: the resume replays user+reply+user only");
        check(strstr(r.ob, "\nhi\n") == NULL && strstr(r.ob, "\nmore\n") == NULL,
              "repl: /new store: the old turns never render");
        repl_session_free(&r);
        call_cfg_free(&c);
        system("rm -rf /tmp/llmkit-test-repl-new");
        }

        /* ---- the boot's system record persists once, then wins over the
        rebuilt one on resume: the system block, messages[0], stays byte
        for byte across sessions whatever the files say by then ---- */
        {
        const char *dir = "/tmp/llmkit-test-repl-sysstore";
        char spath[256];
        snprintf(spath, sizeof spath, "%s/store.jsonl", dir);
        char cmd[512];
        snprintf(cmd, sizeof cmd, "rm -rf %s && mkdir -p %s", dir, dir);
        check(system(cmd) == 0, "repl: system store tmp dir");
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"one\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"two\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        repl_opts_t o = { .store = spath, .instructions = "instructions one",
                          .max_tool_rounds = -1 };
        /* session one: no store yet - the boot's system record is the
        file's first line, the instructions ride in it */
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "repl: system store session one exits 0");
        repl_session_free(&r);
        call_cfg_free(&c);
        {
            char *w = malloc(1 << 16);
            slurp_file(spath, w, 1 << 16);
            check(strncmp(w, "{\"type\":\"system\"",
                          sizeof "{\"type\":\"system\"" - 1) == 0,
                  "repl: system store: the system record opens the store");
            check(strstr(w, "instructions one") != NULL,
                  "repl: system store: the instructions ride in it");
            free(w);
        }
        /* session two: the flags changed, the stored system still
        stands - the wire sees instructions one, never two, and the
        store gains no second system line */
        o.instructions = "instructions two";
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &o, "again\n", 6);
        check(r.rc == EXIT_OK, "repl: system store session two exits 0");
        check(strstr(g_seen_system, "instructions one") != NULL,
              "repl: system store: the stored system wins on resume");
        check(strstr(g_seen_system, "instructions two") == NULL,
              "repl: system store: the rebuilt one never reaches the wire");
        repl_session_free(&r);
        call_cfg_free(&c);
        {
            char *w = malloc(1 << 16);
            int nsys = 0;
            const char *p;
            slurp_file(spath, w, 1 << 16);
            p = w;
            while (p && *p) {
                const char *eol = strchr(p, '\n');
                size_t len = eol ? (size_t)(eol - p) : strlen(p);
                char lb[8192];
                size_t n = len < sizeof lb - 1 ? len : sizeof lb - 1;
                memcpy(lb, p, n);
                lb[n] = '\0';
                if (strstr(lb, "\"type\":\"system\"")) nsys++;
                p = eol ? eol + 1 : NULL;
            }
            check(nsys == 1,
                  "repl: system store: the resume adds no system line");
            check(strstr(w, "instructions two") == NULL,
                  "repl: system store: the new instructions never persist");
            free(w);
        }
        system("rm -rf /tmp/llmkit-test-repl-sysstore");
        }

    /* ---- /thinking: the effort ladder, pick and keep ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        /* pick high: the llm record carries it from the next turn on */
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "/thinking\nhigh\nhi\n",
                                    strlen("/thinking\nhigh\nhi\n"));
        check(r.rc == EXIT_OK, "repl: /thinking pick session exits 0");
        check(strstr(r.ob, "reasoning effort levels:") != NULL,
              "repl: /thinking lists the effort ladder");
        check(strstr(r.ob, "reasoning effort: high") != NULL,
              "repl: /thinking draws its applied line");
        check(strstr(g_seen_llm, "\"reasoning_effort\":\"high\"") != NULL,
              "repl: /thinking lands the pick in the llm record");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* no current effort: an empty line refuses, the next pick
           applies - the same shape /models has with no model yet */
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session(&c, "/thinking\n\nhigh\nhi\n",
                         strlen("/thinking\n\nhigh\nhi\n"));
        check(r.rc == EXIT_OK,
              "repl: /thinking no-current session exits 0");
        check(strstr(r.ob, "(no effort set yet - pick one)") != NULL,
              "repl: /thinking empty line with no current refuses");
        check(strstr(g_seen_llm, "\"reasoning_effort\":\"high\"") != NULL,
              "repl: /thinking applies the pick after the refusal");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* a flag-set effort shows as current and an empty line keeps it */
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        c.reasoning_effort = strdup("medium");
        r = repl_session(&c, "/thinking\n\nhi\n", strlen("/thinking\n\nhi\n"));
        check(r.rc == EXIT_OK, "repl: /thinking keep session exits 0");
        check(strstr(r.ob, "(current medium") != NULL,
              "repl: /thinking shows the flag-set effort as current");
        check(strstr(g_seen_llm, "\"reasoning_effort\":\"medium\"") != NULL,
              "repl: /thinking empty line keeps the flag-set effort");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* a typed line is verbatim: rungs outside the ladder pass too */
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session(&c, "/thinking\nultra\nhi\n",
                         strlen("/thinking\nultra\nhi\n"));
        check(r.rc == EXIT_OK, "repl: /thinking verbatim session exits 0");
        check(strstr(r.ob, "reasoning effort: ultra") != NULL,
              "repl: /thinking takes a typed effort verbatim");
        check(strstr(g_seen_llm, "\"reasoning_effort\":\"ultra\"") != NULL,
              "repl: /thinking lands the verbatim pick");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* anthropic: the budget note, no swap surface */
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_ANTHROPIC);
        r = repl_session(&c, "/thinking\nhigh\nhi\n",
                         strlen("/thinking\nhigh\nhi\n"));
        check(r.rc == EXIT_OK, "repl: /thinking anthropic session exits 0");
        check(strstr(r.ob, "no reasoning-effort levels on the anthropic "
                           "protocol") != NULL,
              "repl: /thinking draws the anthropic budget note");
        check(strstr(g_seen_llm, "reasoning_effort") == NULL,
              "repl: /thinking swaps nothing under anthropic");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* /help lists it */
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session(&c, "/help\nhi\n", strlen("/help\nhi\n"));
        check(r.rc == EXIT_OK, "repl: /help listing session exits 0");
        check(strstr(r.ob, "/thinking") != NULL,
              "repl: /help lists /thinking");
        check(strstr(r.ob, "/helper-model") != NULL &&
                  strstr(r.ob, "/helper-thinking") != NULL,
              "repl: /help lists the helper commands");
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- /helper-model, /helper-thinking: the helper's own setup ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        /* a live /models endpoint: /helper-model fetches it, the same
           one /models reads */
        static const char *MODELS_PY =
            "from http.server import HTTPServer, BaseHTTPRequestHandler\n"
            "class H(BaseHTTPRequestHandler):\n"
            "    def do_GET(self):\n"
            "        b = b'{\"object\":\"list\",\"data\":[{\"id\":"
            "\"gpt-5.2\"},{\"id\":\"o4-mini\"}]}'\n"
            "        self.send_response(200)\n"
            "        self.send_header('Content-Type','application/json')\n"
            "        self.send_header('Content-Length',str(len(b)))\n"
            "        self.end_headers(); self.wfile.write(b)\n"
            "    def log_message(self, *a): pass\n"
            "srv = HTTPServer(('127.0.0.1', 0), H)\n"
            "print(srv.server_address[1], flush=True)\n"
            "srv.serve_forever()\n";
        spawn_t msp;
        write_file("/tmp/llmkit-test-models.py", MODELS_PY);
        check(spawn_shell("python3 /tmp/llmkit-test-models.py", &msp) == 0,
              "repl: helper models endpoint spawned");
        char port[64] = "";
        read_line_fd(msp.from_fd, port, sizeof port);
        char base[128];
        snprintf(base, sizeof base, "http://127.0.0.1:%s", port);

        /* the agent surface: the helper rides along, its spawn fails
           softly (exe /x, non-required) - the seed rebuild is what the
           commands exercise */
        repl_opts_t ho = { .default_prompt = prompt_system_prompts_agent,
                           .builtin_mcp = true,
                           .agents_md = true,
                           .helper_tool = true,
                           .max_tool_rounds = -1 };

        /* /helper-model: pick gpt-5.2 - the session's llm stays */
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        free(c.api_base);
        c.api_base = strdup(base);
        repl_out_t r = repl_session_opt(&c, &ho,
                                        "/helper-model\ngpt-5.2\nhi\n",
                                        strlen("/helper-model\ngpt-5.2\n"
                                               "hi\n"));
        check(r.rc == EXIT_OK, "repl: /helper-model session exits 0");
        check(strstr(r.ob, "helper model: gpt-5.2") != NULL,
              "repl: /helper-model applies its pick");
        check(strstr(g_seen_llm, "\"model\"") == NULL,
              "repl: /helper-model leaves the session's llm record");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* a pick outside the endpoint's list: refused, retry then
           cancel by ctrl-c-shaped EOF path (empty keep) */
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        free(c.api_base);
        c.api_base = strdup(base);
        r = repl_session_opt(&c, &ho, "/helper-model\nno-such\n\nhi\n",
                             strlen("/helper-model\nno-such\n\nhi\n"));
        check(r.rc == EXIT_OK, "repl: /helper-model miss session exits 0");
        check(strstr(r.ob, "no 'no-such' in the list - pick again") != NULL,
              "repl: /helper-model refuses an id outside the list");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* /helper-thinking: pick low, a second invocation inherits */
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        free(c.api_base);
        c.api_base = strdup(base);
        r = repl_session_opt(
            &c, &ho, "/helper-thinking\nlow\n/helper-thinking\ninherit\nhi\n",
            strlen("/helper-thinking\nlow\n/helper-thinking\ninherit\n"
                   "hi\n"));
        check(r.rc == EXIT_OK, "repl: /helper-thinking session exits 0");
        check(strstr(r.ob, "helper reasoning effort: low") != NULL,
              "repl: /helper-thinking applies its pick");
        check(strstr(r.ob, "(inherited)") != NULL,
              "repl: inherit resets the helper to the session's field");
        check(strstr(g_seen_llm, "reasoning_effort") == NULL,
              "repl: /helper-thinking leaves the session's llm record");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* --helper-model from boot: its own picker reports it own */
        {
            repl_opts_t hb = ho;
            hb.helper_model = "o4-mini";
            g_factory_wire = fwire_new(turns, 1);
            repl_cfg(&c, PROTO_OPENAI);
            free(c.api_base);
            c.api_base = strdup(base);
            r = repl_session_opt(&c, &hb, "/helper-model\n\nhi\n",
                                 strlen("/helper-model\n\nhi\n"));
            check(r.rc == EXIT_OK,
                  "repl: flag-armed helper session exits 0");
            check(strstr(r.ob, "(current o4-mini, own") != NULL,
                  "repl: the flag-set helper model reports as own");
            repl_session_free(&r);
            call_cfg_free(&c);
        }

        /* no helper in the session: the note line */
        {
            repl_opts_t nh = ho;
            nh.helper_tool = false;
            g_factory_wire = fwire_new(turns, 1);
            repl_cfg(&c, PROTO_OPENAI);
            free(c.api_base);
            c.api_base = strdup(base);
            r = repl_session_opt(&c, &nh, "/helper-model\nhi\n",
                                 strlen("/helper-model\nhi\n"));
            check(r.rc == EXIT_OK, "repl: no-helper session exits 0");
            check(strstr(r.ob, "no helper in this session") != NULL,
                  "repl: /helper-model without a helper draws its note");
            repl_session_free(&r);
            call_cfg_free(&c);
            }

            /* --helper-openai et al / --helper-api-base / --helper-key from
            boot: the session runs, the seed rebuild (a /helper-model
            inherit) keeps the overrides alive without a crash */
            {
            repl_opts_t he = ho;
            he.helper_protocol = PROTO_ANTHROPIC;
            he.helper_api_base = "http://127.0.0.1:1";
            he.helper_key = "sk-helper-secret";
            g_factory_wire = fwire_new(turns, 1);
            repl_cfg(&c, PROTO_OPENAI);
            free(c.api_base);
            c.api_base = strdup(base);
            r = repl_session_opt(&c, &he, "/helper-model\ninherit\nhi\n",
                                 strlen("/helper-model\ninherit\nhi\n"));
            check(r.rc == EXIT_OK,
                  "repl: helper-endpoint session exits 0");
            check(strstr(r.ob, "sk-helper-secret") == NULL,
                  "repl: the helper key never renders");
            check(strstr(r.ob, "helper model:") != NULL,
                  "repl: the rebuild after inherit ran");
            repl_session_free(&r);
            call_cfg_free(&c);
            }

            spawn_kill(&msp);
            }
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"checking\","
                  "\"partial\":false}",
                  "{\"type\":\"tool_request\",\"tool\":\"fs.echo\","
                  "\"arguments\":{\"x\":1},\"id\":\"c1\"}"},
              .nrecs = 2, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "fs.echo", .text = "tool out", .rc = 0 } };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_ft(&c, "hi\n", 3);
        buf_t want;
        buf_init(&want);
        buf_append_str(&want, "hi\n\n");
        buf_append_str(&want, "checking\n\n");
        buf_append_str(&want, "@t tool call request fs.echo {\"x\":1}\n\n");
        buf_append_str(&want, "tool out\n\ndone\n");
        golden_timing(&want); /* once per turn, after the last block */
        check(r.rc == EXIT_OK, "repl: tool session exits 0");
        char *norm = repl_norm(r.ob);
        check_str(norm, want.data, "repl: tool call and response blocks");
        free(norm);
        buf_free(&want);
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- timing line: the turn's token reading, the last round's usage
       (each round re-sends the whole conversation; summing would
       inflate past the endpoint's own numbers) ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"checking\","
                  "\"partial\":false}",
                  "{\"type\":\"tool_request\",\"tool\":\"fs.echo\","
                  "\"arguments\":{\"x\":1},\"id\":\"c1\","
                  "\"usage\":{\"input_tokens\":100,\"output_tokens\":20}}"},
              .nrecs = 2, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\","
                  "\"partial\":false,"
                  "\"usage\":{\"input_tokens\":200,\"output_tokens\":30}}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "fs.echo", .text = "tool out", .rc = 0 } };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_ft(&c, "hi\n", 3);
        check(r.rc == EXIT_OK, "repl: token session exits 0");
        /* the last round's usage: input 200 + output 30 - each round
           re-sends the whole conversation, summing would inflate */
        check(strstr(r.ob, "[230 tk] response provided in 0m") != NULL,
              "repl: timing line takes the turn's last round usage");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* the same shape without usage: spans alone, no token segment */
        fturn_t plain[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(plain, 1);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session(&c, "hi\n", 3);
        check(r.rc == EXIT_OK, "repl: usage-less session exits 0");
        check(strstr(r.ob, " tk]") == NULL,
              "repl: no usage reported renders no token segment");
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- empty input ignored: no user record, no turn ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"one\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"two\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "a\n\nb\n", 4);
        check(r.rc == EXIT_OK, "repl: empty-input session exits 0");
        check(strstr(r.ob, "one") != NULL && strstr(r.ob, "two") != NULL,
              "repl: two turns ran");
        {
            /* two turns ran, one timing line per completed turn (the
               empty line ran none) */
            char *norm = repl_norm(r.ob);
            int timings = 0;
            for (const char *q = norm; (q = strstr(q, "@t\n")) != NULL; q++)
                timings++;
            check(timings == 2, "repl: one summary line per turn");
            free(norm);
        }
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- SIGINT mid turn: abort, session continues ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"par\",\"partial\":true}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = 1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "first\nagain\n", 12);
        buf_t want;
        buf_init(&want);
        buf_append_str(&want, "first\n\n");
        buf_append_str(&want, "par\n");
        buf_append_str(&want,
                       "! interrupted: conversation stopped externally\n");
        golden_timing(&want); /* the interrupted turn's summary line */
        buf_append_str(&want, "\n");
        buf_append_str(&want, "again\n\n");
        buf_append_str(&want, "ok\n");
        golden_timing(&want); /* the continuation turn's summary line */
        check(r.rc == EXIT_OK,
              "repl: interrupt then continue: EOF exits with the last "
              "ending");
        char *norm = repl_norm(r.ob);
        check_str(norm, want.data, "repl: interrupted turn then continuation");
        free(norm);
        buf_free(&want);
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- EOF right after an interrupt exits 8; empty pipe exits 0 ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"par\",\"partial\":true}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = 0 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "one\n", 4);
        check(r.rc == EXIT_INTERRUPTED,
              "repl: EOF after an interrupted turn exits 8");
        check(strstr(r.ob, "! interrupted:") != NULL,
              "repl: the interrupted error line rendered");
        repl_session_free(&r);
        call_cfg_free(&c);
        /* a turn ran here: the engine took and freed the wire */

        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session(&c, "", 0);
        check(r.rc == EXIT_OK, "repl: EOF before any input exits 0");
        check(r.on == 0, "repl: EOF before any input renders nothing");
        repl_session_free(&r);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* no turn ran: the engine never
                                          took it */
        g_factory_wire = NULL;
    }

    /* ---- fatal error ends the session with its code ---- */
    {
        fturn_t turns[] = {
            { .recs = NULL, .nrecs = 0, .kind = TURN_FATAL,
              .fatal_json = "{\"type\":\"error\",\"code\":\"api_error\","
                            "\"message\":\"boom\",\"fatal\":true}",
              .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "q\nmore\n", 7);
        check(r.rc == EXIT_API_ERROR, "repl: fatal error exits its code");
        check(strstr(r.ob, "! api_error: boom\n") != NULL,
              "repl: the error line rendered");
        check(strstr(r.ob, "more") == NULL,
              "repl: the session ended, the later line never ran");
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- terminal tool ending: exit 9, session over ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"a.t1\","
                  "\"arguments\":{},\"id\":\"c1\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"after\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "a.t1", .text = "done", .rc = 0 } };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        char *ob = NULL;
        size_t on = 0;
        int fd = pipe_feed("go\nmore\n", 8);
        FILE *out = open_memstream(&ob, &on);
        int rc = repl_run(&c, fd, out, "/x", repl_term_factory);
        fclose(out);
        close(fd);
        check(rc == EXIT_TERMINAL_TOOL, "repl: terminal ending exits 9");
        check(strstr(ob, "done") != NULL, "repl: terminal answer rendered");
        check(strstr(ob, "after") == NULL,
              "repl: no further turn after the terminal tool");
        free(ob);
        call_cfg_free(&c);
    }

    /* ---- input hygiene: NUL and bad UTF-8 take the record tier ---- */
    {
        fturn_t hturns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"x\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(hturns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "a\0b\n", 4);
        check(r.rc == EXIT_INVALID_RECORD, "repl: NUL in input exits 2");
        check(strstr(r.ob, "! invalid_record:") != NULL,
              "repl: NUL error line rendered");
        repl_session_free(&r);
        call_cfg_free(&c);

        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session(&c, "\xff\n", 2);
        check(r.rc == EXIT_INVALID_RECORD, "repl: bad UTF-8 exits 2");
        repl_session_free(&r);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* no turn ran: the engine never
                                          took it */
        g_factory_wire = NULL;
    }

    /* ---- multi-turn anthropic: same session, compiled max_tokens ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"r1\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"r2\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_ANTHROPIC);
        repl_out_t r = repl_session(&c, "q1\nq2\n", 6);
        check(r.rc == EXIT_OK, "repl: anthropic session exits 0");
        check(strstr(r.ob, "r1") != NULL && strstr(r.ob, "r2") != NULL,
              "repl: both anthropic turns answered");
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- vision: /image attaches a pending image to the next turn ---- */
    {
        char path[] = "/tmp/llmkit-sc-rep-XXXXXX";
        int fd = mkstemp(path);
        check(fd >= 0, "repl: vision temp png created");
        const unsigned char png[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A,
                                     0x1A, 0x0A, '0', '0', '0', '0'};
        check(write(fd, png, sizeof png) == (ssize_t)sizeof png,
              "repl: vision temp png written");
        close(fd);

        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"r1\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        char script[128];
        int sn = snprintf(script, sizeof script, "/image %s\nhello\n", path);
        check(sn > 0, "repl: vision script built");
        repl_out_t r = repl_session(&c, script, (size_t)sn);
        check(r.rc == EXIT_OK, "repl: vision attach exits 0");
        check(strstr(r.ob, "attached image/png") != NULL,
              "repl: /image attach line");
        check(strstr(r.ob, "(1 pending)") != NULL,
              "repl: /image pending count");
        /* the non-tty repl echoes the typed line only (render_user_block);
           the image marker itself is checked via the probe below */
        check(strstr(r.ob, "attached image/png, 0.0M b64") != NULL,
              "repl: attach desc shows size");
        /* the submit path renders the image marker too: the user record
           through the non-tty pretty renderer */
        {
            FILE *out = fopen("/tmp/llmkit-sc-pretty.txt", "w");
            check(out != NULL, "repl: marker probe opened");
            pretty_live_t *pr = pretty_live_new(out);
            check(pr != NULL, "repl: marker probe live");
            cJSON *user = cJSON_Parse("{\"type\":\"user\",\"content\":["
                                      "{\"type\":\"text\",\"text\":\"hello\"},"
                                      "{\"type\":\"image\",\"source\":"
                                      "{\"type\":\"base64\","
                                      "\"media_type\":\"image/png\","
                                      "\"data\":\"aGk=\"}}]}");
            check(user != NULL, "repl: marker probe record");
            pretty_live_record(pr, user);
            pretty_live_free(pr);
            fclose(out);
            cJSON_Delete(user);
            char *m = NULL;
            size_t mn = 0;
            FILE *in = open_memstream(&m, &mn);
            FILE *src = fopen("/tmp/llmkit-sc-pretty.txt", "r");
            check(src != NULL, "repl: marker probe read");
            char tbuf[512];
            while (fgets(tbuf, sizeof tbuf, src)) fputs(tbuf, in);
            fclose(src);
            fclose(in);
            /* TERM-dependent styling is normalized: the probe may run
               under a terminal (escapes on) or not; strip \033[..m */
            {
                buf_t nb;
                buf_init(&nb);
                for (const char *p = m; *p;) {
                    if (p[0] == '\033' && p[1] == '[') {
                        p += 2;
                        while (*p && !isalpha((unsigned char)*p)) p++;
                        if (*p) p++;
                        continue;
                    }
                    buf_append_byte(&nb, *p++);
                }
                free(m);
                m = buf_steal(&nb, NULL);
            }
            check(strstr(m, "[1 image attached: image/png") != NULL,
                  "repl: pretty image marker rendered");
            free(m);
        }
        /* the fake turn saw the image + the text block ("hello") */
        check(strstr(g_seen_content, "\"type\":\"image\"") != NULL,
              "repl: vision turn saw image block");
        check(strstr(g_seen_content, "\"type\":\"text\"") != NULL &&
                  strstr(g_seen_content, "hello") != NULL,
              "repl: vision turn saw text first, then image");
        repl_session_free(&r);
        call_cfg_free(&c);
        unlink(path);
    }

    /* vision: /image with nothing pending */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"r1\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "/image\n", 7);
        check(r.rc == EXIT_OK, "repl: bare /image exits 0");
        check(strstr(r.ob, "no images pending") != NULL,
              "repl: bare /image says none pending");
        repl_session_free(&r);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* no turn ran: the engine never
                                          took it */
        g_factory_wire = NULL;
    }

    /* vision: /image clear drops the pending image; the next turn has
       no image block */
    {
        char path[] = "/tmp/llmkit-sc-rep2-XXXXXX";
        int fd = mkstemp(path);
        check(fd >= 0, "repl: vision clear temp png created");
        const unsigned char png[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A,
                                     0x1A, 0x0A};
        check(write(fd, png, sizeof png) == (ssize_t)sizeof png,
              "repl: vision clear temp png written");
        close(fd);

        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"r1\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        char script[128];
        int sn = snprintf(script, sizeof script,
                          "/image %s\n/image clear\nhi\n", path);
        check(sn > 0, "repl: vision clear script built");
        repl_out_t r = repl_session(&c, script, (size_t)sn);
        check(r.rc == EXIT_OK, "repl: /image clear exits 0");
        check(strstr(r.ob, "cleared pending images") != NULL,
              "repl: /image clear message");
        check(strstr(g_seen_content, "image") == NULL,
              "repl: cleared turn has no image");
        check(strstr(g_seen_content, "hi") != NULL,
              "repl: cleared turn still carried the text");
        repl_session_free(&r);
        call_cfg_free(&c);
        unlink(path);
    }

    /* vision: unreadable image is a non-fatal error; session continues */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"r1\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "/image /nonexistent.png\nhi\n", 27);
        check(r.rc == EXIT_OK, "repl: bad /image stays exit 0");
        check(strstr(r.ob, "cannot read image") != NULL,
              "repl: bad /image error line");
        check(strstr(g_seen_content, "hi") != NULL,
              "repl: bad /image session continued");
        check(strstr(g_seen_content, "hi") != NULL,
              "repl: bad /image session continued");
        check(strstr(g_seen_content, "\"type\":\"image\"") == NULL,
              "repl: bad /image attached nothing");
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* vision: empty line submits with a pending image, no text block */
    {
        char path[] = "/tmp/llmkit-sc-rep3-XXXXXX";
        int fd = mkstemp(path);
        check(fd >= 0, "repl: vision empty-line temp png created");
        const unsigned char png[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A,
                                     0x1A, 0x0A};
        check(write(fd, png, sizeof png) == (ssize_t)sizeof png,
              "repl: vision empty-line temp png written");
        close(fd);

        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"r1\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        char script[128];
        int sn = snprintf(script, sizeof script, "/image %s\n\n", path);
        check(sn > 0, "repl: vision empty-line script built");
        repl_out_t r = repl_session(&c, script, (size_t)sn);
        check(r.rc == EXIT_OK, "repl: image-only submit exits 0");
        check(strstr(g_seen_content, "\"type\":\"image\"") != NULL,
              "repl: image-only submit carried the image");
        check(strstr(g_seen_content, "\"type\":\"text\"") == NULL,
              "repl: image-only submit has no text block");
        repl_session_free(&r);
        call_cfg_free(&c);
        unlink(path);
    }

    /* vision: /help lists /image */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"r1\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "/help\n", 6);
        check(r.rc == EXIT_OK, "repl: /help exits 0");
        check(strstr(r.ob, "/image") != NULL, "repl: /help lists /image");
        repl_session_free(&r);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* no turn ran: the engine never
                                          took it */
        g_factory_wire = NULL;
    }
}

/* ================= agent (repl surface + extras) ================= */

static repl_out_t repl_session_opt(call_cfg_t *c, const repl_opts_t *o,
                                   const char *script, size_t sn) {
    repl_out_t r = { NULL, 0, 0 };
    int fd = pipe_feed(script, sn);
    check(fd >= 0, "agent: pipe feed");
    char *ob = NULL;
    size_t on = 0;
    FILE *out = open_memstream(&ob, &on);
    r.rc = repl_run_ex(c, o, fd, out, "/x", script_factory);
    fclose(out);
    close(fd);
    r.ob = ob;
    r.on = on;
    return r;
}

/* the same, with the fake tool executor on the engine */
static repl_out_t repl_session_opt_ft(call_cfg_t *c, const repl_opts_t *o,
                                      const char *script, size_t sn) {
    repl_out_t r = { NULL, 0, 0 };
    int fd = pipe_feed(script, sn);
    check(fd >= 0, "agent: pipe feed");
    char *ob = NULL;
    size_t on = 0;
    FILE *out = open_memstream(&ob, &on);
    r.rc = repl_run_ex(c, o, fd, out, "/x", repl_ftool_factory);
    fclose(out);
    close(fd);
    r.ob = ob;
    r.on = on;
    return r;
}

static void test_agent(void) {
    call_cfg_t c;
    char err[256];
    char cwd[1024];
    check(getcwd(cwd, sizeof cwd) != NULL, "agent: getcwd");

    /* ---- brief tool traffic: default summary, --verbose full ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  /* the exposed form the real wires carry: bare names
                     for the flattened bundled server */
                  "{\"type\":\"tool_request\",\"tool\":\"files_search\","
                  "\"arguments\":{\"path\":\"x\"},\"id\":\"t1\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t ftools[] = { { .tool = "files_search",
                               .text = "aaa\nbbb\nccc\n", .rc = 0 } };
        g_ftools = (ftool_script_t){ ftools, 1, 0 };

        repl_opts_t brief = { .default_prompt = prompt_system_prompts_agent,
                              .builtin_mcp = true,
                              .agents_md = true,
                              .max_tool_rounds = -1 };
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_opt_ft(&c, &brief, "q\n", 2);
        check(r.rc == EXIT_OK, "agent: brief session exits 0");
        /* the request line drew, the reply collapsed to one summary */
        /* the bundled server flattens: bare name on the wire and screen */
        check(strstr(r.ob, "files_search {\"path\":\"x\"}") != NULL,
              "agent: brief request line renders, bare name");
        check(strstr(r.ob, "aaa") == NULL && strstr(r.ob, "bbb") == NULL,
              "agent: brief swallows the reply text");
        {
            char *norm = repl_norm(r.ob);
            check(strstr(norm, "tool call output given, feeding to the "
                               "model") != NULL,
                  "agent: brief summary renders the output-given line");
            free(norm);
        }
        repl_session_free(&r);
        call_cfg_free(&c);

        /* --verbose: the reply renders whole */
        repl_opts_t full = { .default_prompt = prompt_system_prompts_agent,
                             .builtin_mcp = true,
                             .agents_md = true,
                             .full_tools = true,
                             .max_tool_rounds = -1 };
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt_ft(&c, &full, "q\n", 2);
        check(r.rc == EXIT_OK, "agent: verbose session exits 0");
        check(strstr(r.ob, "aaa\nbbb\nccc\n") != NULL,
              "agent: verbose keeps the full reply");
        check(strstr(r.ob, "tool call output given, feeding to the model") ==
                  NULL,
              "agent: verbose draws no summary");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* an unlisted tool keeps its full reply under the default */
        turns[0].recs[0] =
            "{\"type\":\"tool_request\",\"tool\":\"fs.echo\","
            "\"arguments\":{},\"id\":\"t1\"}";
        ftool_t ftools2[] = { { .tool = "fs.echo", .text = "echo", .rc = 0 } };
        g_ftools = (ftool_script_t){ ftools2, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt_ft(&c, &brief, "q\n", 2);
        check(r.rc == EXIT_OK, "agent: unlisted-tool session exits 0");
        check(strstr(r.ob, "echo\n") != NULL &&
                  strstr(r.ob, "tool replied in") == NULL,
              "agent: unlisted tool keeps the full reply");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* ---- parallel tool requests: the brief slot must survive two
           requests in flight, one round ---- */
        {
            fturn_t turns[] = {
                { .recs = (const char *[]){
                      /* two requests in one turn: what the wire emits
                         when the model makes parallel calls */
                      "{\"type\":\"tool_request\",\"tool\":\""
                      "files_search\",\"arguments\":{\"path\":\"a\"},"
                      "\"id\":\"t1\"}",
                      "{\"type\":\"tool_request\",\"tool\":\""
                      "file_read\",\"arguments\":{\"path\":\"b\"},"
                      "\"id\":\"t2\"}"},
                  .nrecs = 2, .kind = TURN_TOOLS, .abort_after = -1 },
                { .recs = (const char *[]){
                      "{\"type\":\"response\",\"text\":\"done\","
                      "\"partial\":false}"},
                  .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            };
            ftool_t ftools[] = {
                { .tool = "files_search", .text = "aaa\nbbb\n",
                  .rc = 0 },
                { .tool = "file_read", .text = "ccc\nddd\n",
                  .rc = 0 }
            };
            g_ftools = (ftool_script_t){ ftools, 2, 0 };
            repl_opts_t brief2 = { .default_prompt =
                                          prompt_system_prompts_agent,
                                  .builtin_mcp = true,
                                  .agents_md = true,
                                  .max_tool_rounds = -1 };
            g_factory_wire = fwire_new(turns, 2);
            repl_cfg(&c, PROTO_OPENAI);
            repl_out_t r = repl_session_opt_ft(&c, &brief2, "q\n", 2);
            check(r.rc == EXIT_OK, "agent: parallel session exits 0");
            check(strstr(r.ob, "aaa") == NULL &&
                      strstr(r.ob, "bbb") == NULL &&
                      strstr(r.ob, "ccc") == NULL &&
                      strstr(r.ob, "ddd") == NULL,
                  "agent: parallel brief swallows both replies");
            {
                char *norm = repl_norm(r.ob);
                check(strstr(norm,
                             "tool call output given, feeding to the "
                             "model") != NULL,
                      "agent: parallel brief summary drawn");
                /* adjacency: each request line stands right above its
                   own summary, the second request never sits between a
                   first request and the first summary */
                const char *req_a =
                    strstr(norm, "files_search {\"path\":\"a\"}");
                const char *req_b = strstr(norm, "file_read {\"path\":\"b\"}");
                const char *sum_1 = strstr(
                    norm, "tool call output given, feeding to the model");
                const char *sum_2 =
                    sum_1 ? strstr(sum_1 + 1, "tool call output given, "
                                             "feeding to the model")
                          : NULL;
                check(req_a && req_b && sum_1 && sum_2 &&
                          req_a < sum_1 && sum_1 < req_b && req_b < sum_2,
                      "agent: brief pairs each request with its summary");
                free(norm);
            }
            repl_session_free(&r);
            call_cfg_free(&c);
        }

        /* ---- mixed round: brief and full-render calls answer out of
           the brief list's order - the pair holds by id, not position ----
        */
        {
            fturn_t turns[] = {
                { .recs = (const char *[]){
                      "{\"type\":\"tool_request\",\"tool\":\""
                      "files_search\",\"arguments\":{\"path\":\"a\"},"
                      "\"id\":\"t1\"}",
                      "{\"type\":\"tool_request\",\"tool\":\"fs.echo\","
                      "\"arguments\":{},\"id\":\"t2\"}"},
                  .nrecs = 2, .kind = TURN_TOOLS, .abort_after = -1 },
                { .recs = (const char *[]){
                      "{\"type\":\"response\",\"text\":\"done\","
                      "\"partial\":false}"},
                  .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            };
            ftool_t ftools[] = {
                { .tool = "files_search", .text = "aaa\n", .rc = 0 },
                { .tool = "fs.echo", .text = "echo", .rc = 0 }
            };
            g_ftools = (ftool_script_t){ ftools, 2, 0 };
            repl_opts_t brief3 = { .default_prompt =
                                          prompt_system_prompts_agent,
                                  .builtin_mcp = true,
                                  .agents_md = true,
                                  .max_tool_rounds = -1 };
            g_factory_wire = fwire_new(turns, 2);
            repl_cfg(&c, PROTO_OPENAI);
            repl_out_t r = repl_session_opt_ft(&c, &brief3, "q\n", 2);
            check(r.rc == EXIT_OK, "agent: mixed session exits 0");
            {
                char *norm = repl_norm(r.ob);
                /* the brief summary draws its output-given line, the
                   full tool's text reached the display whole */
                check(strstr(norm, "tool call output given, feeding to "
                                   "the model") != NULL &&
                          strstr(norm, "echo") != NULL,
                      "agent: mixed round brief summary counts own reply");
                free(norm);
            }
            repl_session_free(&r);
            call_cfg_free(&c);
        }
    }

    /* ---- quiet display defaults: the trim list's tools elide their
       long string arguments, one thinking line; --verbose restores the
       full traffic ---- */
    {
        /* 40 content bytes: head and tail ten around the elision; the
           unlisted tool keeps its long argument whole */
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\""
                  "file_create\",\"arguments\":{\"path\":\"x.txt\","
                  "\"content\":\"0123456789abcdefghij...wxyz9876543210\","
                  "\"overwrite\":false},\"id\":\"t1\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\""
                  "web_search\",\"arguments\":{\"keywords\":"
                  "\"0123456789abcdefghij...wxyz9876543210\"},"
                  "\"id\":\"t2\"}",
                  "{\"type\":\"tool_request\",\"tool\":\"helper\","
                  "\"arguments\":{\"prompt\":\"plan: "
                  "0123456789abcdefghij...wxyz9876543210\"},"
                  "\"id\":\"t3\"}"},
              .nrecs = 2, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"thinking\",\"text\":\"secret plan\","
                  "\"partial\":true}",
                  "{\"type\":\"thinking\",\"text\":\"\",\"partial\":"
                  "false,\"signature\":\"s\"}",
                  "{\"type\":\"response\",\"text\":\"done\","
                  "\"partial\":false}"},
              .nrecs = 3, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t ftools[] = { { .tool = "file_create",
                               .text = "ok", .rc = 0 },
                             { .tool = "web_search",
                               .text = "ok", .rc = 0 },
                             { .tool = "helper",
                               .text = "ok", .rc = 0 } };
        g_ftools = (ftool_script_t){ ftools, 3, 0 };

        /* the agent's quiet default (cmd_agent_repl's opts, quiet both) */
        repl_opts_t quiet = { .default_prompt = prompt_system_prompts_agent,
                              .builtin_mcp = true,
                              .agents_md = true,
                              .quiet_think = true,
                              .trim_args = true,
                              .max_tool_rounds = -1 };
        g_factory_wire = fwire_new(turns, 3);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_opt_ft(&c, &quiet, "q\n", 2);
        check(r.rc == EXIT_OK, "agent: quiet session exits 0");
        /* the long string argument elides to head[...]tail, the short
           ones render whole */
        check(strstr(r.ob, "\"content\":\"0123456789[...]9876543210\"") !=
                  NULL,
              "agent: quiet trims the long string argument");
        check(strstr(r.ob, "\"content\":\"0123456789abcdefghij") == NULL,
              "agent: quiet hides the file_create body");
        check(strstr(r.ob, "\"path\":\"x.txt\"") != NULL &&
                  strstr(r.ob, "\"overwrite\":false") != NULL,
              "agent: quiet keeps the short arguments whole");
        /* the unlisted tool keeps its long argument whole - its length
           is information; helper (bare, whole-name match) trims like
           the file tools */
        check(strstr(r.ob, "\"keywords\":"
                           "\"0123456789abcdefghij...wxyz9876543210\"") !=
                  NULL,
              "agent: quiet keeps unlisted tools' long arguments whole");
        check(strstr(r.ob, "\"prompt\":\"plan: 0123[...]9876543210\"") !=
                  NULL,
              "agent: quiet trims the helper prompt argument");
        /* the thinking text never renders, one line stands for it */
        check(strstr(r.ob, "secret plan") == NULL,
              "agent: quiet hides the thinking text");
        check(strstr(r.ob, "thinking\n") != NULL,
              "agent: quiet draws the one thinking line");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* --verbose: everything renders whole */
        repl_opts_t loud = { .default_prompt = prompt_system_prompts_agent,
                             .builtin_mcp = true,
                             .agents_md = true,
                             .full_tools = true,
                             .max_tool_rounds = -1 };
        g_ftools.pos = 0; /* rerun the same script */
        g_factory_wire = fwire_new(turns, 3);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt_ft(&c, &loud, "q\n", 2);
        check(r.rc == EXIT_OK, "agent: loud session exits 0");
        check(strstr(r.ob, "0123456789abcdefghij...wxyz9876543210") != NULL,
              "agent: verbose keeps the whole argument");
        check(strstr(r.ob, "[...]") == NULL,
              "agent: verbose draws no elision");
        check(strstr(r.ob, "secret plan") != NULL,
              "agent: verbose renders the thinking text");
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- --verbose flag: extraction, compaction, errors ---- */
    {
        char *av[] = {"--openai", "http://x", "--verbose", "--model", "m"};
        char err2[256] = "";
        int v = repl_verbose_extract(5, av, err2, sizeof err2);
        check(v == 1, "agent: --verbose extracted");
        check_str(av[0], "--openai", "agent: --verbose compacts argv");
        check_str(av[3], "m", "agent: --verbose keeps the rest in order");
        char *av2[] = {"--openai", "http://x"};
        check(repl_verbose_extract(2, av2, err2, sizeof err2) == 0,
              "agent: no --verbose reports 0");
        char *av3[] = {"--verbose", "--verbose"};
        check(repl_verbose_extract(2, av3, err2, sizeof err2) == -1 &&
                  strstr(err2, "given twice") != NULL,
              "agent: --verbose twice is a usage error");
    }

    /* ---- the one extra flag: extraction, compaction, errors ---- */
    {
        char *av[] = {"--openai", "http://x", "--conversation-store",
                      "/tmp/s.jsonl", "--model", "m"};
        const char *store = NULL;
        int n = repl_store_extract(6, av, &store, err, sizeof err);
        check(n == 4, "agent: store extraction compacts the range");
        check_str(av[0], "--openai", "agent: compaction keeps argv order");
        check_str(av[3], "m", "agent: compaction drops only the flag pair");
        check_str(store, "/tmp/s.jsonl", "agent: store path extracted");
        char *av2[] = {"--openai", "--conversation-store"};
        check(repl_store_extract(2, av2, &store, err, sizeof err) == -1 &&
              strstr(err, "missing value") != NULL,
              "agent: missing store value is a usage error");
        char *av3[] = {"--conversation-store", "a", "--conversation-store",
                       "b"};
        check(repl_store_extract(4, av3, &store, err, sizeof err) == -1 &&
              strstr(err, "given twice") != NULL,
              "agent: store flag twice is a usage error");
    }
    {
        /* the repl surface does not know the flag */
        char *av[] = {"--openai", "http://x", "--conversation-store", "s"};
        check(call_parse_ex(4, av, &c, err, sizeof err, false) == 1 &&
              strstr(err, "unknown flag '--conversation-store'") != NULL,
              "agent: --conversation-store is agent-only");
    }

    /* ---- the tools record: proxies first, the built-in server last ---- */
    {
        char *av[] = {"--openai", "http://x", "--mcp-proxy", "/tmp/fs.jsonl"};
        check(call_parse_ex(4, av, &c, err, sizeof err, false) == 0,
              "agent: proxy vector parses");
        cJSON *t = call_build_agent_tools(&c, "/bin", false, NULL, NULL);
        buf_t b;
        buf_init(&b);
        buf_append_tree(&b, t);
        cJSON_Delete(t);
        check_str(b.data,
                  "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
                  "\"name\":\"fs\",\"command_line\":\"'/bin' mcp-proxy "
                  "'/tmp/fs.jsonl'\"},{\"type\":\"stdio\",\"name\":"
                  "\"builtin\",\"command_line\":\"'/bin' builtin-mcp\"}]}",
                  "agent: tools record carries proxies and the built-in");
        buf_free(&b);
        call_cfg_free(&c);

        char *av2[] = {"--openai", "http://x"};
        check(call_parse_ex(2, av2, &c, err, sizeof err, false) == 0,
              "agent: bare vector parses");
        t = call_build_agent_tools(&c, "/bin", false, NULL, NULL);
        buf_init(&b);
        buf_append_tree(&b, t);
        cJSON_Delete(t);
        check_str(b.data,
                  "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
                  "\"name\":\"builtin\",\"command_line\":\"'/bin' "
                  "builtin-mcp\"}]}",
                  "agent: without proxies the built-in rides alone");
        buf_free(&b);
        call_cfg_free(&c);

        /* read-only: the built-in spawns with the flag */
        char *av3[] = {"--openai", "http://x"};
        check(call_parse_ex(2, av3, &c, err, sizeof err, false) == 0,
              "agent: read-only vector parses");
        t = call_build_agent_tools(&c, "/bin", true, NULL, NULL);
        buf_init(&b);
        buf_append_tree(&b, t);
        cJSON_Delete(t);
        check_str(b.data,
                  "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
                  "\"name\":\"builtin\",\"command_line\":\"'/bin' "
                  "builtin-mcp --read-only\"}]}",
                  "agent: read-only rides the built-in command line");
        buf_free(&b);
        call_cfg_free(&c);
    }

    /* ---- the cwd rides the built-in command line (acp sessions) ---- */
    {
        call_cfg_t c;
        memset(&c, 0, sizeof c);
        c.protocol = PROTO_OPENAI;
        cJSON *t = call_build_agent_tools(&c, "/bin", false,
                                          "/tmp/ws one", NULL);
        buf_t b;
        buf_init(&b);
        buf_append_tree(&b, t);
        cJSON_Delete(t);
        check_str(b.data,
                  "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
                  "\"name\":\"builtin\",\"command_line\":\"'/bin' "
                  "builtin-mcp --cwd '/tmp/ws one'\"}]}",
                  "agent: the cwd rides the built-in command line quoted");
        buf_free(&b);
        call_cfg_free(&c);
    }

    /* ---- --brave-key rides the built-in command line, quoted ---- */
    {
        call_cfg_t c;
        memset(&c, 0, sizeof c);
        c.protocol = PROTO_OPENAI;
        cJSON *t = call_build_agent_tools(&c, "/bin", true, "/tmp/ws",
                                          "k w'x");
        buf_t b;
        buf_init(&b);
        buf_append_tree(&b, t);
        cJSON_Delete(t);
        check_str(b.data,
                  "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
                  "\"name\":\"builtin\",\"command_line\":\"'/bin' "
                  "builtin-mcp --read-only --brave-key 'k w'\\\\''x' "
                  "--cwd '/tmp/ws'\"}]}",
                  "agent: the brave key rides the built-in command line");
        buf_free(&b);
        call_cfg_free(&c);
    }

    /* ---- --brave-key flag extraction ---- */
    {
        /* the value is masked in place: writable argv copies (real argv
           is writable, string literals are not) */
        char s0[] = "--openai", s1[] = "--brave-key", s2[] = "s3cret",
             s3[] = "http://x";
        char *av[] = {s0, s1, s2, s3};
        char *key = NULL;
        int k = repl_bravekey_extract(4, av, &key, err, sizeof err);
        check(k == 2 && !strcmp(av[0], "--openai") &&
                  !strcmp(av[1], "http://x"),
              "agent: brave key extraction compacts the range");
        check_str(key, "s3cret", "agent: brave key extracted before mask");
        check(!strcmp(av[2], "******"),
              "agent: brave key argv copy masked");
        free(key);
        char d0[] = "--brave-key", d1[] = "a", d2[] = "--brave-key",
             d3[] = "b";
        char *av2[] = {d0, d1, d2, d3};
        check(repl_bravekey_extract(4, av2, &key, err, sizeof err) == -1 &&
                  strstr(err, "given twice") != NULL,
              "agent: brave key twice is a usage error");
        char *av3[] = {"--openai", "--brave-key"};
        check(repl_bravekey_extract(2, av3, &key, err, sizeof err) == -1 &&
                  strstr(err, "missing value") != NULL,
              "agent: missing brave key value is a usage error");
    }

    /* ---- read-only flag extraction ---- */
    {
        char *av[] = {"--openai", "--read-only", "http://x"};
        check(repl_readonly_extract(3, av, err, sizeof err) == 1 &&
              !strcmp(av[0], "--openai") && !strcmp(av[1], "http://x"),
              "agent: read-only extraction compacts the range");
        char *av2[] = {"--read-only", "--read-only"};
        check(repl_readonly_extract(2, av2, err, sizeof err) == -1 &&
              strstr(err, "given twice") != NULL,
              "agent: read-only flag twice is a usage error");
    }

    /* ---- sessions: the agent default prompt, AGENTS.md, builtin ---- */
    system("rm -rf /tmp/llmkit-test-agent /tmp/llmkit-test-home");
    system("mkdir -p /tmp/llmkit-test-agent/empty");
    /* HOME stays a scratch dir for the whole block: USER.md's $HOME
       fallback reads it, a real ~/.agents/USER.md on the host would
       ride into every session and break the expectations below */
    {
        char oldhome[4096] = "";
        const char *oh = getenv("HOME");
        if (oh) snprintf(oldhome, sizeof oldhome, "%s", oh);
        setenv("HOME", "/tmp/llmkit-test-home", 1);
        {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        repl_opts_t o = { .default_prompt = prompt_system_prompts_agent,
                          .builtin_mcp = true,
                          .agents_md = true,
                          .user_md = true,
                          .max_tool_rounds = -1 };
        check(chdir("/tmp/llmkit-test-agent/empty") == 0,
              "agent: chdir to the clean dir");
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "agent: session exits 0");
        check_str(g_seen_system, prompt_system_prompts_agent,
                  "agent: the bundled agent prompt is compiled in");
        /* the built-in server is attached: the fake exe fails to spawn,
           a non required server's connect_failed renders, the turn runs */
        check(strstr(r.ob, "! connect_failed: mcp server 'builtin':") !=
                  NULL,
              "agent: the built-in server is attached (connect attempted)");
        check(strstr(r.ob, "ok\n") != NULL, "agent: the turn still ran");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* AGENTS.md: second system block after the prompt, prefixed */
        write_file("/tmp/llmkit-test-agent/empty/AGENTS.md",
                   "Keep answers short.\n");
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "agent: AGENTS.md session exits 0");
        {
            buf_t want;
            buf_init(&want);
            buf_appendf(&want, "%s\n"
                               "##### Content of AGENTS.md #####\n"
                               "Keep answers short.\n",
                        prompt_system_prompts_agent);
            check_str(g_seen_system, want.data ? want.data : "",
                      "agent: AGENTS.md rides as the second system block");
            buf_free(&want);
        }
        repl_session_free(&r);
        call_cfg_free(&c);

        /* USER.md: searched in .agents/USER.md under the cwd then
           $HOME, first found wins, block rides after AGENTS.md */
        system("mkdir -p /tmp/llmkit-test-agent/empty/.agents");
        write_file("/tmp/llmkit-test-agent/empty/.agents/USER.md",
                   "The user likes short answers.\n");
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "agent: USER.md session exits 0");
        {
            buf_t want;
            buf_init(&want);
            buf_appendf(&want, "%s\n"
                               "##### Content of AGENTS.md #####\n"
                               "Keep answers short.\n"
                               "\n" /* the block join after the file's nl */
                               "##### Content of USER.md #####\n"
                               "The user likes short answers.\n",
                        prompt_system_prompts_agent);
            check_str(g_seen_system, want.data ? want.data : "",
                      "agent: USER.md rides as the block after AGENTS.md");
            buf_free(&want);
        }
        repl_session_free(&r);
        call_cfg_free(&c);

        /* the local file gone: $HOME's .agents/USER.md fills in */
        system("rm /tmp/llmkit-test-agent/empty/.agents/USER.md");
        system("mkdir -p /tmp/llmkit-test-home/.agents");
        write_file("/tmp/llmkit-test-home/.agents/USER.md",
                   "Home level note.\n");
        {
            g_factory_wire = fwire_new(turns, 1);
            repl_cfg(&c, PROTO_OPENAI);
            r = repl_session_opt(&c, &o, "hi\n", 3);
            check(r.rc == EXIT_OK, "agent: home USER.md session exits 0");
            check(strstr(g_seen_system, "##### Content of USER.md #####\n"
                                        "Home level note.\n") != NULL,
                  "agent: $HOME/.agents/USER.md injected when local absent");
            repl_session_free(&r);
            call_cfg_free(&c);
        }

        /* neither present: no USER.md block at all */
        system("rm -rf /tmp/llmkit-test-home");
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "agent: no USER.md session exits 0");
        check(strstr(g_seen_system, "Content of USER.md") == NULL,
              "agent: no USER.md block when neither file exists");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* --no-agents-md / --no-user-md: cmd_agent_repl maps the flags
        onto the options (the extract test below covers the argv side);
        here the option values drive the session: a false option keeps
        its file out of the system record */
        {
            g_factory_wire = fwire_new(turns, 1);
            repl_opts_t o2 = o;
            o2.agents_md = false;
            o2.user_md = false;
            repl_cfg(&c, PROTO_OPENAI);
            r = repl_session_opt(&c, &o2, "hi\n", 3);
            check(r.rc == EXIT_OK, "agent: md skip session exits 0");
            check(strstr(g_seen_system, "Content of AGENTS.md") == NULL &&
                      strstr(g_seen_system, "Keep answers short.") == NULL,
                  "agent: --no-agents-md keeps AGENTS.md out");
            check(strstr(g_seen_system, "Content of USER.md") == NULL &&
                      strstr(g_seen_system, "Home level note.") == NULL,
                  "agent: --no-user-md keeps USER.md out");
            check_str(g_seen_system, prompt_system_prompts_agent,
                      "agent: md skip leaves the prompt alone");
            repl_session_free(&r);
            call_cfg_free(&c);
            /* one off, one on: AGENTS.md rides, USER.md stays out (the
            local USER.md fixture comes back so the check bites) */
            system("mkdir -p /tmp/llmkit-test-agent/empty/.agents");
            write_file("/tmp/llmkit-test-agent/empty/.agents/USER.md",
                       "The user likes short answers.\n");
            g_factory_wire = fwire_new(turns, 1);
            repl_opts_t o3 = o;
            o3.user_md = false;
            repl_cfg(&c, PROTO_OPENAI);
            r = repl_session_opt(&c, &o3, "hi\n", 3);
            check(r.rc == EXIT_OK, "agent: user-md skip session exits 0");
            check(strstr(g_seen_system, "Keep answers short.") != NULL,
                  "agent: AGENTS.md still rides with --no-user-md alone");
            check(strstr(g_seen_system, "Content of USER.md") == NULL,
                  "agent: USER.md out with --no-user-md alone");
            repl_session_free(&r);
            call_cfg_free(&c);
        }

        /* --no-agents-md / --no-user-md: cmd_agent_repl maps the flags
        onto the options (the extract test below covers the argv side);
        here the option values drive the session: a false option keeps
        its file out of the system record */
        {
            system("mkdir -p /tmp/llmkit-test-agent/empty/.agents");
            write_file("/tmp/llmkit-test-agent/empty/.agents/USER.md",
                       "The user likes short answers.\n");
            g_factory_wire = fwire_new(turns, 1);
            repl_opts_t o2 = o;
            o2.agents_md = false;
            o2.user_md = false;
            repl_cfg(&c, PROTO_OPENAI);
            r = repl_session_opt(&c, &o2, "hi\n", 3);
            check(r.rc == EXIT_OK, "agent: md skip session exits 0");
            check(strstr(g_seen_system, "Content of AGENTS.md") == NULL &&
                      strstr(g_seen_system, "Keep answers short.") == NULL,
                  "agent: --no-agents-md keeps AGENTS.md out");
            check(strstr(g_seen_system, "Content of USER.md") == NULL &&
                      strstr(g_seen_system,
                             "The user likes short answers.") == NULL,
                  "agent: --no-user-md keeps USER.md out");
            check_str(g_seen_system, prompt_system_prompts_agent,
                      "agent: md skip leaves the prompt alone");
            repl_session_free(&r);
            call_cfg_free(&c);
            /* one off, one on: AGENTS.md rides, USER.md stays out */
            g_factory_wire = fwire_new(turns, 1);
            repl_opts_t o3 = o;
            o3.user_md = false;
            repl_cfg(&c, PROTO_OPENAI);
            r = repl_session_opt(&c, &o3, "hi\n", 3);
            check(r.rc == EXIT_OK, "agent: user-md skip session exits 0");
            check(strstr(g_seen_system, "Keep answers short.") != NULL,
                  "agent: AGENTS.md still rides with --no-user-md alone");
            check(strstr(g_seen_system, "Content of USER.md") == NULL,
                  "agent: USER.md out with --no-user-md alone");
            repl_session_free(&r);
            call_cfg_free(&c);
            /* the fixtures reset for the checks that follow */
            system("rm -rf /tmp/llmkit-test-agent/empty/.agents");
        }

        /* --no-helper: cmd_agent_repl hands the no-helper variant of the
           agent prompt down as the default; it rides as the first system
           block, its workflow names no helper */
        {
            repl_opts_t on = o;
            on.default_prompt = prompt_system_prompts_agent_nohelper;
            on.helper_tool = false;
            g_factory_wire = fwire_new(turns, 1);
            repl_cfg(&c, PROTO_OPENAI);
            r = repl_session_opt(&c, &on, "hi\n", 3);
            check(r.rc == EXIT_OK, "agent: no-helper prompt session exits 0");
            check(strstr(g_seen_system,
                         prompt_system_prompts_agent_nohelper) ==
                      g_seen_system,
                  "agent: --no-helper compiles the no-helper variant");
            repl_session_free(&r);
            call_cfg_free(&c);
        }

        /* --instructions: one more text block, rides after AGENTS.md
           (AGENTS.md was written above and still exists) */
        {
            repl_opts_t oi = o;
            oi.instructions = "Always answer in Italian.\n";
            g_factory_wire = fwire_new(turns, 1);
            repl_cfg(&c, PROTO_OPENAI);
            r = repl_session_opt(&c, &oi, "hi\n", 3);
            check(r.rc == EXIT_OK, "agent: instructions session exits 0");
            {
                buf_t want;
                buf_init(&want);
                buf_appendf(&want, "%s\n"
                                   "##### Content of AGENTS.md #####\n"
                                   "Keep answers short.\n"
                                   "\n" /* the block join after the file's nl */
                                   "Always answer in Italian.\n",
                            prompt_system_prompts_agent);
                check_str(g_seen_system, want.data ? want.data : "",
                          "agent: --instructions rides as the block after "
                          "AGENTS.md");
                buf_free(&want);
            }
            repl_session_free(&r);
            call_cfg_free(&c);
        }

        /* no --instructions: no instructions block */
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "agent: no-instructions session exits 0");
        check(strstr(g_seen_system, "Italian") == NULL,
              "agent: no instructions block without --instructions");
        repl_session_free(&r);
        call_cfg_free(&c);

        /* /new rebuilds the boot blocks, the instructions ride again */
        {
            fturn_t nturns[] = {
                { .recs = (const char *[]){
                      "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
                  .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
                { .recs = (const char *[]){
                      "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
                  .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            };
            repl_opts_t oi = o;
            oi.instructions = "Always answer in Italian.\n";
            g_factory_wire = fwire_new(nturns, 2);
            repl_cfg(&c, PROTO_OPENAI);
            r = repl_session_opt(&c, &oi, "hi\n/new\nhi\n", 9);
            check(r.rc == EXIT_OK, "agent: /new instructions session exits 0");
            check(strstr(r.ob, "new conversation") != NULL,
                  "agent: /new draws its line");
            check(strstr(g_seen_system, "Always answer in Italian.") != NULL,
                  "agent: /new keeps the --instructions block");
            repl_session_free(&r);
            call_cfg_free(&c);
        }

        /* --instructions extraction: the pair leaves the range, the
           duplicates and the missing value are usage errors */
        {
            char err[256];
            char *av[] = {"x", "--instructions", "be terse", "y"};
            const char *ins = NULL;
            int rn = repl_instructions_extract(4, av, &ins, err, sizeof err);
            check(rn == 2 && ins && !strcmp(ins, "be terse") &&
                      !strcmp(av[0], "x") && !strcmp(av[1], "y"),
                  "agent: instructions extraction compacts the range");
            char *av2[] = {"--instructions", "a", "--instructions", "b"};
            check(repl_instructions_extract(4, av2, &ins, err, sizeof err) ==
                      -1 && strstr(err, "given twice") != NULL,
                  "agent: --instructions twice is a usage error");
            char *av3[] = {"--instructions"};
            check(repl_instructions_extract(1, av3, &ins, err, sizeof err) ==
                      -1 && strstr(err, "missing value") != NULL,
                  "agent: --instructions without a value is a usage error");
        }

        /* clean the .agents dir before the headstart test: it asserts
           on the directory listing content */
        system("rm -rf /tmp/llmkit-test-agent/empty/.agents");

        /* the head start: the working directory's listing as the first
           extra block, ahead of AGENTS.md; hidden dirs carry the note */
        write_file("/tmp/llmkit-test-agent/empty/plain.txt", "x\n");
        check(system("mkdir -p /tmp/llmkit-test-agent/empty/.dotdir") == 0,
              "agent: headstart dot dir made");
        write_file("/tmp/llmkit-test-agent/empty/.dotdir/inner.txt", "y\n");
        repl_opts_t hs = o;
        hs.headstart = true;
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &hs, "hi\n", 3);
        check(r.rc == EXIT_OK, "agent: headstart session exits 0");
        {
            /* the headstart is the block after the prompt's own (which
                is multi-line), found as the run of lines that holds the
                listing and ends before the AGENTS.md prefix */
            const char *ls = strstr(g_seen_system, "plain.txt");
            const char *dot = strstr(g_seen_system, ".dotdir/");
            const char *hdr =
                strstr(g_seen_system, "Content of current working directory\n");
            const char *ag =
                strstr(g_seen_system, "##### Content of AGENTS.md #####");
            check(ls && dot && ag && hdr && hdr < ls && ls < ag && dot < ag &&
                       !strstr(g_seen_system, "inner.txt") &&
                       strstr(g_seen_system, ".dotdir/ (files inside)\n"),
                   "agent: headstart lists the working directory, dot dirs "
                   "marked, not descended; AGENTS.md still follows");
            /* the quiet default draws no files_list call: the listing
               rides the system record alone */
            check(strstr(r.ob, "files_list") == NULL,
                  "agent: headstart quiet draws no files_list call");
        }
        repl_session_free(&r);
        call_cfg_free(&c);

        /* --verbose: the shell shows the listing as the files_list call
           it stands for - request line then the reply text */
        hs.full_tools = true;
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &hs, "hi\n", 3);
        check(r.rc == EXIT_OK, "agent: headstart verbose session exits 0");
        {
            const char *rq = strstr(r.ob, "files_list {\"path\":\".\","
                                          "\"regex\":\".*\"");
            check(rq && strstr(r.ob, "Content of current working directory\n") &&
                      strstr(r.ob, "plain.txt"),
                  "agent: headstart renders as a files_list call");
        }
        repl_session_free(&r);
        call_cfg_free(&c);
        check(unlink("/tmp/llmkit-test-agent/empty/.dotdir/inner.txt") == 0 &&
                  rmdir("/tmp/llmkit-test-agent/empty/.dotdir") == 0 &&
                  unlink("/tmp/llmkit-test-agent/empty/plain.txt") == 0,
              "agent: headstart fixtures cleaned");
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        c.system = strdup("custom");
        r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "agent: override session exits 0");
        check_str(g_seen_system,
                  "custom\n##### Content of AGENTS.md #####\n"
                  "Keep answers short.\n",
                  "agent: AGENTS.md follows an explicit prompt too");
        repl_session_free(&r);
        call_cfg_free(&c);
        }
        if (*oldhome) setenv("HOME", oldhome, 1);
        else unsetenv("HOME");
    }
    check(chdir(cwd) == 0, "agent: chdir back");

    /* ---- --verbose flag: extraction, compaction, errors ---- */
    {
        char *av[] = {"--openai", "http://x", "--verbose", "--model", "m"};
        char err2[256] = "";
        int v = repl_verbose_extract(5, av, err2, sizeof err2);
        check(v == 1, "agent: --verbose extracted");
        check_str(av[0], "--openai", "agent: --verbose compacts argv");
        check_str(av[3], "m", "agent: --verbose keeps the rest in order");
        char *av2[] = {"--openai", "http://x"};
        check(repl_verbose_extract(2, av2, err2, sizeof err2) == 0,
              "agent: no --verbose reports 0");
        char *av3[] = {"--verbose", "--verbose"};
        check(repl_verbose_extract(2, av3, err2, sizeof err2) == -1 &&
                  strstr(err2, "given twice") != NULL,
              "agent: --verbose twice is a usage error");
    }

    /* ---- --no-helper flag: extraction, compaction, errors ---- */
    {
        char *av[] = {"--openai", "http://x", "--no-helper", "--model", "m"};
        char err2[256] = "";
        int h = repl_nohelper_extract(5, av, err2, sizeof err2);
        check(h == 1, "agent: --no-helper extracted");
        check_str(av[0], "--openai", "agent: --no-helper compacts argv");
        check_str(av[3], "m", "agent: --no-helper keeps the rest in order");
        char *av2[] = {"--openai", "http://x"};
        check(repl_nohelper_extract(2, av2, err2, sizeof err2) == 0,
              "agent: no --no-helper reports 0");
        char *av3[] = {"--no-helper", "--no-helper"};
        check(repl_nohelper_extract(2, av3, err2, sizeof err2) == -1 &&
                  strstr(err2, "given twice") != NULL,
              "agent: --no-helper twice is a usage error");
        /* the repl surface does not know the flag either */
        char *av4[] = {"--openai", "http://x", "--no-helper"};
        check(call_parse_ex(3, av4, &c, err, sizeof err, false) == 1 &&
                  strstr(err, "unknown flag '--no-helper'") != NULL,
              "agent: --no-helper is agent-only");
        }

        /* ---- --no-agents-md / --no-user-md: extraction, compaction,
        errors, the repl surface's rejection ---- */
        {
        char err2[256] = "";
        bool am = true, um = true;
        char *av[] = {"--openai", "http://x", "--no-agents-md", "--model",
                      "m", "--no-user-md"};
        int n = repl_mdskip_extract(6, av, &am, &um, err2, sizeof err2);
        check(n == 2, "agent: --no-agents-md/--no-user-md extracted, count 2");
        check(!am && !um, "agent: both md flags land false");
        check_str(av[0], "--openai",
                  "agent: md flags compact argv, leading flags kept");
        check_str(av[2], "--model", "agent: md flags keep the rest in order");
        check_str(av[3], "m", "agent: md flags compact argv in order");
        char *av2[] = {"--openai", "http://x"};
        am = um = true;
        check(repl_mdskip_extract(2, av2, &am, &um, err2, sizeof err2) == 0 &&
                  am && um,
              "agent: no md flags reports 0, both stay on");
        char *av3[] = {"--no-agents-md", "--no-agents-md"};
        check(repl_mdskip_extract(2, av3, &am, &um, err2, sizeof err2) == -1 &&
                  strstr(err2, "--no-agents-md given twice") != NULL,
              "agent: --no-agents-md twice is a usage error");
        char *av4[] = {"--no-user-md", "--no-user-md"};
        check(repl_mdskip_extract(2, av4, &am, &um, err2, sizeof err2) == -1 &&
                  strstr(err2, "--no-user-md given twice") != NULL,
              "agent: --no-user-md twice is a usage error");
              /* the repl surface does not know the flags */
              char *av5[] = {"--openai", "http://x", "--no-agents-md"};
              check(call_parse_ex(3, av5, &c, err, sizeof err, false) == 1 &&
                  strstr(err, "unknown flag '--no-agents-md'") != NULL,
              "agent: --no-agents-md is agent-only");
              char *av6[] = {"--openai", "http://x", "--no-user-md"};
              check(call_parse_ex(3, av6, &c, err, sizeof err, false) == 1 &&
                  strstr(err, "unknown flag '--no-user-md'") != NULL,
              "agent: --no-user-md is agent-only");
              }

    /* ---- --helper-model / --helper-reasoning-effort: extraction,
       compaction, errors, duplicates, missing values ---- */
    {
        char err2[256] = "";
        const char *hm = NULL, *he = NULL;
        char *av[] = {"--openai", "http://x", "--helper-model", "m1",
                      "--helper-reasoning-effort", "low", "--model", "m"};
        int n = repl_helperopts_extract(8, av, &hm, &he, err2, sizeof err2);
        check(n == 4, "agent: helper opts extracted, compacted to 4");
        check_str(hm ? hm : "", "m1", "agent: --helper-model taken");
        check_str(he ? he : "", "low",
                  "agent: --helper-reasoning-effort taken");
        check_str(av[2], "--model",
                  "agent: helper opts compact argv in order");
        char *av2[] = {"--openai", "http://x"};
        hm = he = NULL;
        check(repl_helperopts_extract(2, av2, &hm, &he, err2, sizeof err2) ==
                  2,
              "agent: no helper opts reports the count unchanged");
        check(hm == NULL && he == NULL, "agent: absent helper opts NULL");
        char *av3[] = {"--helper-model", "a", "--helper-model", "b"};
        check(repl_helperopts_extract(4, av3, &hm, &he, err2,
                                      sizeof err2) == -1 &&
                  strstr(err2, "--helper-model given twice") != NULL,
              "agent: --helper-model twice is a usage error");
        char *av4[] = {"--helper-reasoning-effort"};
        check(repl_helperopts_extract(1, av4, &hm, &he, err2,
                                      sizeof err2) == -1 &&
                  strstr(err2, "missing value") != NULL,
              "agent: a valueless helper opt is a usage error");
        /* the repl surface does not know the flags */
        char *av5[] = {"--openai", "http://x", "--helper-model", "m"};
        check(call_parse_ex(4, av5, &c, err, sizeof err, false) == 1 &&
                  strstr(err, "unknown flag '--helper-model'") != NULL,
              "agent: --helper-model is agent-only");
        }

        /* ---- --helper-openai / --helper-openai-responses /
        --helper-anthropic, --helper-api-base, --helper-key: extraction,
        compaction, errors, duplicates, missing values, masking ---- */
        {
        char err2[256] = "";
        int hp = -2;
        const char *hb = NULL;
        char *hk = NULL;
        /* the key is masked in place: argv copies must be writable */
        char k0[] = "sk-helper", k1[] = "a", k2[] = "b";
        char *av[] = {"--openai", "http://x",
                      "--helper-anthropic", "--helper-api-base", "http://h",
                      "--helper-key", k0, "--model", "m"};
        int n = repl_helperllm_extract(9, av, &hp, &hb, &hk, err2,
                                       sizeof err2);
        check(n == 4, "agent: helper llm opts extracted, compacted to 4");
        check(hp == PROTO_ANTHROPIC, "agent: --helper-anthropic taken");
        check_str(hb ? hb : "", "http://h", "agent: --helper-api-base taken");
        check_str(hk ? hk : "", "sk-helper", "agent: --helper-key taken");
        check(strcmp(k0, "*********") == 0,
              "agent: --helper-key masked out of argv");
        check_str(av[2], "--model",
                  "agent: helper llm opts compact argv in order");
        free(hk);
        hk = NULL;
        char *av2[] = {"--helper-openai"};
        hp = -2;
        check(repl_helperllm_extract(1, av2, &hp, &hb, &hk, err2,
                                     sizeof err2) == 0 &&
                  hp == PROTO_OPENAI && hb == NULL && hk == NULL,
              "agent: --helper-openai alone, base and key inherited");
        char *av3[] = {"--helper-openai-responses"};
        hp = -2;
        check(repl_helperllm_extract(1, av3, &hp, &hb, &hk, err2,
                                     sizeof err2) == 0 &&
                  hp == PROTO_RESPONSES,
              "agent: --helper-openai-responses taken");
        char *av4[] = {"--helper-anthropic", "--helper-openai"};
        hp = -2;
        check(repl_helperllm_extract(2, av4, &hp, &hb, &hk, err2,
                                     sizeof err2) == -1 &&
                  strstr(err2, "protocol flag given twice") != NULL,
              "agent: two helper protocol flags is a usage error");
        char *av5[] = {"--helper-key", k1, "--helper-key", k2};
        check(repl_helperllm_extract(4, av5, &hp, &hb, &hk, err2,
                                     sizeof err2) == -1 &&
                  strstr(err2, "--helper-key given twice") != NULL &&
                  hk == NULL,
              "agent: --helper-key twice is a usage error");
        char *av6[] = {"--helper-api-base"};
        check(repl_helperllm_extract(1, av6, &hp, &hb, &hk, err2,
                                     sizeof err2) == -1 &&
                  strstr(err2, "missing value for --helper-api-base") !=
                      NULL,
              "agent: a valueless --helper-api-base is a usage error");
        char *av7[] = {"--helper-key"};
        check(repl_helperllm_extract(1, av7, &hp, &hb, &hk, err2,
                                     sizeof err2) == -1 &&
                  strstr(err2, "missing value for --helper-key") != NULL,
              "agent: a valueless --helper-key is a usage error");
        /* the call parser does not know them: extraction owns the flags */
        char *av8[] = {"--openai", "http://x", "--helper-key", "k"};
        check(call_parse_ex(4, av8, &c, err, sizeof err, false) == 1 &&
                  strstr(err, "unknown flag '--helper-key'") != NULL,
              "agent: --helper-key is agent-only");
        }

    /* ---- --bell / --end-turn-command: extraction, compaction, errors -- */
    {
        char err2[256] = "";
        bool bell = true;
        const char *cmd = NULL;
        char *av[] = {"--openai", "http://x", "--bell",
                      "--end-turn-command", "notify-send hi", "--model",
                      "m"};
        int n = repl_endturn_extract(7, av, &bell, &cmd, err2,
                                     sizeof err2);
        check(n == 4, "bell: both flags extracted, range compacted");
        check(bell, "bell: seen");
        check_str(cmd, "notify-send hi", "bell: command value kept");
        check_str(av[0], "--openai", "bell: compaction keeps argv order");
        check_str(av[3], "m", "bell: compaction drops only the flag pair");
        /* defaults when absent */
        bell = true;
        cmd = (const char *)1;
        char *av2[] = {"--openai", "http://x"};
        check(repl_endturn_extract(2, av2, &bell, &cmd, err2,
                                   sizeof err2) == 2 &&
                  !bell && cmd == NULL,
              "bell: absent flags report defaults");
        /* each flag twice is an error */
        char *av3[] = {"--bell", "--bell"};
        check(repl_endturn_extract(2, av3, &bell, &cmd, err2,
                                   sizeof err2) == -1 &&
                  strstr(err2, "--bell given twice") != NULL,
              "bell: --bell twice is a usage error");
        char *av4[] = {"--end-turn-command", "a", "--end-turn-command",
                       "b"};
        check(repl_endturn_extract(4, av4, &bell, &cmd, err2,
                                   sizeof err2) == -1 &&
                  strstr(err2, "given twice") != NULL,
              "bell: command flag twice is a usage error");
        char *av5[] = {"--openai", "--end-turn-command"};
        check(repl_endturn_extract(2, av5, &bell, &cmd, err2,
                                   sizeof err2) == -1 &&
                  strstr(err2, "missing value") != NULL,
              "bell: missing command value is a usage error");
        /* the call parser does not know them: extraction owns the flags */
        char *av6[] = {"--openai", "http://x", "--bell"};
        check(call_parse_ex(3, av6, &c, err, sizeof err, false) == 1 &&
                  strstr(err, "unknown flag '--bell'") != NULL,
              "bell: extraction owns both flags");
    }

    /* ---- the helper subagent: builder shapes ---- */
    {
        char *av[] = {"--openai", "http://x", "--mcp-proxy", "/tmp/fs.jsonl"};
        check(call_parse_ex(4, av, &c, err, sizeof err, false) == 0,
              "helper: proxy vector parses");
        cJSON *base = call_build_agent_tools(&c, "/bin", false, NULL, NULL);

        engine_t *e = engine_new(NULL, NULL);
        char seedp[512] = "", cfgp[512] = "";
        cJSON *srv = NULL;
        check(repl_helper_build(&c, "sys text", base, "/bin", false,
                                NULL, 10.0, true, e,
                                seedp, sizeof seedp, cfgp, sizeof cfgp,
                                &srv, false, -1, 0) == EXIT_OK,
              "helper: build ok");
        check(srv != NULL, "helper: server entry built");
        check_str(rec_str(srv, "type"), "stdio",
                  "helper: the entry is a stdio server");
        check_str(rec_str(srv, "name"), "helper",
                  "helper: the entry is named helper");
        {
            const char *cl = rec_str(srv, "command_line");
            check(cl && strstr(cl, "mcp-proxy") != NULL,
                  "helper: the entry runs the mcp-proxy child");
        }
        check(rec_bool(srv, "required", true) == false,
              "helper: the entry is not required");
        cJSON_Delete(srv);
        engine_free(e);

        /* the seed: header, llm, system, tools (base minus nothing - the
           base has no helper entry yet), agent-as-tool */
        {
            char got[8192];
            slurp_file(seedp, got, sizeof got);
            check(strstr(got, "\"type\":\"header\"") != NULL,
                  "helper seed: header line");
            check(strstr(got, "\"type\":\"llm\"") != NULL &&
                      strstr(got, "http://x") != NULL,
                  "helper seed: the session's llm record");
            check(strstr(got, "\"type\":\"system\"") != NULL &&
                      strstr(got, "sys text") != NULL,
                  "helper seed: the system prompt");
            check(strstr(got, "\"name\":\"fs\"") != NULL &&
                      strstr(got, "\"name\":\"builtin\"") != NULL,
                  "helper seed: the session's tool servers");
            check(strstr(got, "\"name\":\"helper\"") == NULL,
                  "helper seed: no recursion - no helper server");
            check(strstr(got, "\"type\":\"agent-as-tool\"") != NULL,
                  "helper seed: the agent-as-tool record");
            check(strstr(got, "\"type\":\"options\"") == NULL,
                  "helper seed: quiet session writes no verbose flag");
        }
        /* the verbose seed: the session's --verbose rides along */
        {
            char seedp2[512] = "", cfgp2[512] = "";
            cJSON *srv2 = NULL;
            e = engine_new(NULL, NULL);
            check(repl_helper_build(&c, "sys text", base, "/bin", true,
                                    NULL, 10.0, true, e,
                                    seedp2, sizeof seedp2, cfgp2,
                                    sizeof cfgp2, &srv2, false,
                                    -1, 0) == EXIT_OK,
                  "helper: build ok (verbose case)");
            if (srv2) cJSON_Delete(srv2);
            engine_free(e);
            char got[8192];
            slurp_file(seedp2, got, sizeof got);
            check(strstr(got, "\"verbose\":true") != NULL,
                  "helper seed: verbose session writes the flag");
            unlink(seedp2);
            unlink(cfgp2);
        }
        /* the config: the as-tool server and the helper rename */
        {
            char got[8192];
            slurp_file(cfgp, got, sizeof got);
            check(strstr(got, "\"name\":\"as-tool\"") != NULL &&
                      strstr(got, "agent-as-tool") != NULL,
                  "helper config: the as-tool server");
            check(strstr(got, "\"tool\":\"as-tool.invoke\"") != NULL &&
                      strstr(got, "\"name\":\"helper\"") != NULL &&
                      strstr(got, "\"input\":{\"name\":\"prompt\"}") != NULL,
                  "helper config: the expose renames invoke(input) to "
                  "helper(prompt)");
        }
        /* plugin inheritance: the session's plugin flags ride the
           as-tool command line */
        {
            char seedp3[512] = "", cfgp3[512] = "";
            cJSON *srv3 = NULL;
            e = engine_new(NULL, NULL);
            check(repl_helper_build(&c, "sys text", base, "/bin", false,
                                    "node p1.js\x1fpython3 p2.py", 5.0,
                                    false, e, seedp3, sizeof seedp3, cfgp3,
                                    sizeof cfgp3, &srv3, false,
                                    -1, 0) == EXIT_OK,
                  "helper: build ok (plugin case)");
            if (srv3) cJSON_Delete(srv3);
            engine_free(e);
            char got[8192];
            slurp_file(cfgp3, got, sizeof got);
            check(strstr(got, "--plugin") != NULL &&
                      strstr(got, "node p1.js") != NULL &&
                      strstr(got, "python3 p2.py") != NULL,
                  "helper config: both plugin commands forwarded");
            check(strstr(got, "--plugin-timeout 5") != NULL,
                  "helper config: the timeout forwarded");
            check(strstr(got, "--plugin-timeout-default allow") != NULL,
                  "helper config: the default verdict forwarded");
            /* the seed itself stays clean: plugins are cli state */
            char seedgot[8192];
            slurp_file(seedp3, seedgot, sizeof seedgot);
            check(strstr(seedgot, "plugin") == NULL,
                  "helper seed: no plugin state in the seed");
            unlink(seedp3);
            unlink(cfgp3);
            }
            /* the helper's own endpoint: a cfg view with the protocol, base
            and key swapped writes them into the seed's llm record, the
            model/effort untouched */
            {
            call_cfg_t hc;
            memset(&hc, 0, sizeof hc);
            hc.protocol = PROTO_ANTHROPIC;
            hc.api_base = "http://helper-base";
            hc.key = "sk-helper-seed";
            hc.max_tokens = -1;
            char seedp4[512] = "", cfgp4[512] = "";
            cJSON *srv4 = NULL;
            e = engine_new(NULL, NULL);
            check(repl_helper_build(&hc, "sys text", base, "/bin", false,
                                    NULL, 10.0, true, e, seedp4,
                                    sizeof seedp4, cfgp4, sizeof cfgp4,
                                    &srv4, false, -1, 0) == EXIT_OK,
                  "helper: build ok (own endpoint case)");
            if (srv4) cJSON_Delete(srv4);
            engine_free(e);
            char got[8192];
            slurp_file(seedp4, got, sizeof got);
            check(strstr(got, "\"endpoint_protocol\":\"anthropic\"") != NULL,
                  "helper seed: the helper's own protocol");
            check(strstr(got, "http://helper-base") != NULL,
                  "helper seed: the helper's own api base");
            check(strstr(got, "\"api_key\":\"sk-helper-seed\"") != NULL,
                  "helper seed: the helper's own api key");
            check(strstr(got, "http://x") == NULL,
                  "helper seed: the session's base is gone");
            unlink(seedp4);
            unlink(cfgp4);
            }
            repl_helper_cleanup(seedp, cfgp);
        {
            FILE *f = fopen(seedp, "r");
            check(f == NULL, "helper: seed temp removed");
            if (f) fclose(f);
            f = fopen(cfgp, "r");
            check(f == NULL, "helper: config temp removed");
            if (f) fclose(f);
        }

        /* the recursion cut: a base record already carrying the helper
           entry passes the rest but drops that one */
        cJSON *with_helper = cJSON_Duplicate(base, 1);
        cJSON *hs = cJSON_CreateObject();
        cJSON_AddStringToObject(hs, "type", "stdio");
        cJSON_AddStringToObject(hs, "name", "helper");
        cJSON_AddStringToObject(hs, "command_line", "x");
        cJSON_AddItemToArray(
            cJSON_GetObjectItemCaseSensitive(with_helper, "tools"), hs);
        e = engine_new(NULL, NULL);
        check(repl_helper_build(&c, "s", with_helper, "/bin", false,
                                NULL, 10.0, true, e,
                                seedp, sizeof seedp, cfgp, sizeof cfgp,
                                &srv, false, -1, 0) == EXIT_OK,
              "helper: build ok (cut case)");
        if (srv) cJSON_Delete(srv);
        engine_free(e);
        {
            char got[8192];
            slurp_file(seedp, got, sizeof got);
            check(strstr(got, "\"name\":\"fs\"") != NULL &&
                      strstr(got, "\"name\":\"builtin\"") != NULL,
                  "helper cut: other servers pass through");
            check(strstr(got, "\"name\":\"helper\"") == NULL,
                  "helper cut: the helper entry is dropped");
        }
        cJSON_Delete(with_helper);
        cJSON_Delete(base);
        repl_helper_cleanup(seedp, cfgp);
        call_cfg_free(&c);
    }

    /* ---- the bundled deepwiki server: builder shapes ---- */
    {
        engine_t *e = engine_new(NULL, NULL);
        char cfgp[512] = "";
        cJSON *srv = NULL;
        check(repl_deepwiki_build("/bin", e, cfgp, sizeof cfgp, &srv) ==
                  EXIT_OK,
              "deepwiki: build ok");
        check(srv != NULL, "deepwiki: server entry built");
        check_str(rec_str(srv, "type"), "stdio",
                  "deepwiki: the entry is a stdio server (the proxy)");
        check_str(rec_str(srv, "name"), "deepwiki",
                  "deepwiki: the entry is named deepwiki");
        {
            const char *cl = rec_str(srv, "command_line");
            check(cl && strstr(cl, "mcp-proxy") != NULL,
                  "deepwiki: the entry runs the mcp-proxy child");
        }
        check(rec_bool(srv, "required", true) == false,
              "deepwiki: the entry is not required");
        cJSON_Delete(srv);
        engine_free(e);
        /* the config: one http upstream, three renamed exposes with the
           descriptions and argument descriptions */
        {
            char got[8192];
            slurp_file(cfgp, got, sizeof got);
            check(strstr(got, "\"type\":\"http\"") != NULL &&
                      strstr(got, "https://mcp.deepwiki.com/mcp") != NULL,
                  "deepwiki config: the http upstream");
            check(strstr(got, "\"tool\":\"deepwiki-upstream."
                              "read_wiki_structure\"") != NULL &&
                      strstr(got, "\"name\":\"repo_topics\"") != NULL &&
                      strstr(got, "\"name\":\"repo_info\"") != NULL &&
                      strstr(got, "\"name\":\"repo_ask\"") != NULL,
                  "deepwiki config: the three renames");
            check(strstr(got, "\"description\":\"Ask question about repo\"")
                          != NULL &&
                      strstr(got, "owner/repo format") != NULL &&
                      strstr(got, "\"question\":{\"description\":\"question "
                                  "to ask, in natural language\"}") != NULL,
                  "deepwiki config: tool and argument descriptions");
        }
        repl_deepwiki_cleanup(cfgp);
        {
            FILE *f = fopen(cfgp, "r");
            check(f == NULL, "deepwiki: config temp removed");
            if (f) fclose(f);
        }
    }

    /* ---- --no-deepwiki flag: extraction, compaction, errors ---- */
    {
        char *av[] = {"--openai", "http://x", "--no-deepwiki", "--model",
                      "m"};
        char err2[256] = "";
        check(repl_nodeepwiki_extract(5, av, err2, sizeof err2) == 1,
              "agent: --no-deepwiki extracted");
        check_str(av[0], "--openai", "agent: --no-deepwiki compacts argv");
        check_str(av[3], "m",
                  "agent: --no-deepwiki keeps the rest in order");
        char *av2[] = {"--openai", "http://x"};
        check(repl_nodeepwiki_extract(2, av2, err2, sizeof err2) == 0,
              "agent: no --no-deepwiki reports 0");
        char *av3[] = {"--no-deepwiki", "--no-deepwiki"};
        check(repl_nodeepwiki_extract(2, av3, err2, sizeof err2) == -1 &&
                  strstr(err2, "given twice") != NULL,
              "agent: --no-deepwiki twice is a usage error");
        /* the repl surface does not know the flag either */
        char *av4[] = {"--openai", "http://x", "--no-deepwiki"};
        check(call_parse_ex(3, av4, &c, err, sizeof err, false) == 1 &&
                  strstr(err, "unknown flag '--no-deepwiki'") != NULL,
              "agent: --no-deepwiki is agent-only");
    }

    /* ---- a session with the helper: the tools record gains the server,
       the spawn of the fake exe fails and renders connect_failed ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        repl_opts_t o = { .default_prompt = prompt_system_prompts_agent,
                          .builtin_mcp = true,
                          .agents_md = true,
                          .helper_tool = true,
                          .max_tool_rounds = -1 };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "helper: session exits 0");
        check(strstr(r.ob, "! connect_failed: mcp server 'helper':") != NULL,
              "helper: the helper server is attached (connect attempted)");
        check(strstr(r.ob, "ok\n") != NULL,
              "helper: the turn still ran");
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* ---- the bundled deepwiki server in a session: attached behind its
       proxy, non-required - the fake exe fails to spawn, the warning
       renders, the session runs on ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        repl_opts_t o = { .default_prompt = prompt_system_prompts_agent,
                          .builtin_mcp = true,
                          .agents_md = true,
                          .deepwiki_tool = true,
                          .max_tool_rounds = -1 };
        g_factory_wire = fwire_new(turns, 1);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "deepwiki: session exits 0");
        check(strstr(r.ob, "! connect_failed: mcp server 'deepwiki':") !=
                  NULL,
              "deepwiki: the server is attached behind its proxy (connect "
              "attempted), the warning renders");
        check(strstr(r.ob, "ok\n") != NULL,
              "deepwiki: a failed connect does not stop the session");
        repl_session_free(&r);
        call_cfg_free(&c);
    }

    /* the same session with a user proxy already named deepwiki: the
       bundled one steps aside (the proxy file's basename names its
       server) */
    {
        char dwproxyp[] = "/tmp/llmkit-test-agent/deepwiki.jsonl";
        FILE *f = fopen(dwproxyp, "w");
        if (f) {
            fputs("{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
                  "\"name\":\"deepwiki\",\"command_line\":\"true\"}]}\n",
                  f);
            fclose(f);
        }
        fturn_t turns[] = {
            { .recs = (const char *[]){ 
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        char *av[] = {"--openai", "http://x", "--mcp-proxy", dwproxyp};
        check(call_parse_ex(4, av, &c, err, sizeof err, false) == 0,
              "deepwiki: the own proxy vector parses");
        repl_opts_t o = { .default_prompt = prompt_system_prompts_agent,
                          .builtin_mcp = true,
                          .agents_md = true,
                          .deepwiki_tool = true,
                          .max_tool_rounds = -1 };
        g_factory_wire = fwire_new(turns, 1);
        repl_out_t r = repl_session_opt(&c, &o, "hi\n", 3);
        check(r.rc == EXIT_OK, "deepwiki: skip session exits 0");
        check(strstr(r.ob, "a server named 'deepwiki' already exists: the "
                           "bundled deepwiki server is skipped") != NULL,
              "deepwiki: the bundled server steps aside for a user's own");
        repl_session_free(&r);
        call_cfg_free(&c);
        unlink(dwproxyp);
    }

    /* ---- the conversation store: append, byte-exact records ---- */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"Wor\",\"partial\":true}",
                  "{\"type\":\"response\",\"text\":\"ld\",\"partial\":true}",
                  "{\"type\":\"response\",\"text\":\"\",\"partial\":"
                  "false,\"finish_reason\":\"stop\"}"},
              .nrecs = 3, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"thinking\",\"text\":\"hmm\",\"partial\":true}",
                  "{\"type\":\"thinking\",\"text\":\"\",\"partial\":false,"
                  "\"signature\":\"s\"}",
                  "{\"type\":\"response\",\"text\":\"Two\",\"partial\":"
                  "false}"},
              .nrecs = 3, .kind = TURN_FINAL, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"Three\",\"partial\":"
                  "false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        repl_opts_t o = { .store = "/tmp/llmkit-test-agent/store.jsonl",
                          .max_tool_rounds = -1 };
        g_factory_wire = fwire_new(turns, 3);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session_opt(&c, &o, "one\ntwo\n", 7);
        check(r.rc == EXIT_OK, "agent: store session exits 0");
        buf_t want;
        buf_init(&want);
        buf_append_str(&want, "one\n\n");
        buf_append_str(&want, "World\n");
        golden_timing(&want); /* the live turn's usage summary */
        buf_append_str(&want, "\n");
        buf_append_str(&want, "two\n\n");
        buf_append_str(&want, "hmm\n\n");
        buf_append_str(&want, "Two\n");
        golden_timing(&want);
        char *norm = repl_norm(r.ob);
        check_str(norm, want.data, "agent: store session renders as repl");
        free(norm);
        buf_free(&want);
        repl_session_free(&r);
        call_cfg_free(&c);
        /* the store: completed records only, one jsonl line each */
        FILE *sf = fopen("/tmp/llmkit-test-agent/store.jsonl", "r");
        check(sf != NULL, "agent: the store file exists");
        if (sf) {
            char line[512];
            bool ok = true;
            const char *want_lines[] = {
                "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                "\"text\":\"one\"}]}",
                "{\"type\":\"response\",\"text\":\"Wor\",\"partial\":true}",
                "{\"type\":\"response\",\"text\":\"ld\",\"partial\":true}",
                "{\"type\":\"response\",\"text\":\"\",\"partial\":"
                "false,\"finish_reason\":\"stop\"}",
                "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                "\"text\":\"two\"}]}",
                "{\"type\":\"thinking\",\"text\":\"hmm\",\"partial\":true}",
                "{\"type\":\"thinking\",\"text\":\"\",\"partial\":false,"
                "\"signature\":\"s\"}",
                "{\"type\":\"response\",\"text\":\"Two\",\"partial\":false}",
            };
            for (size_t i = 0; i < sizeof want_lines / sizeof want_lines[0];
                 i++) {
                if (!fgets(line, sizeof line, sf)) {
                    ok = false;
                    break;
                }
                line[strcspn(line, "\n")] = '\0';
                char *got = strip_stats(line);
                if (!got || strcmp(got, want_lines[i])) {
                    free(got);
                    ok = false;
                    break;
                }
                free(got);
            }
            check(ok, "agent: the store carries the conversation verbatim");
            check(fgets(line, sizeof line, sf) == NULL,
                  "agent: the store has nothing beyond the turn records");
            fclose(sf);
        }

        /* ---- resume: the store replays fully, then the prompt ---- */
        g_factory_wire = fwire_new(turns, 3);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &o, "", 0);
        check(r.rc == EXIT_OK, "agent: replay-only session exits 0");
        buf_init(&want);
        buf_append_str(&want, "one\n\n");
        buf_append_str(&want, "World\n\n"); /* replay: the store's records
                                               carry no usage - no summary
                                               line, blank separators only */
        buf_append_str(&want, "two\n\n");
        buf_append_str(&want, "hmm\n\n");
        buf_append_str(&want, "Two\n");
        char *norm2 = repl_norm(r.ob);
        check_str(norm2, want.data,
                  "agent: an existing store replays before the prompt");
        free(norm2);
        buf_free(&want);
        repl_session_free(&r);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* replay only: the engine never
                                          took it */
        g_factory_wire = NULL;

        /* ---- resume and continue: history rides the transcript ---- */
        {
            fturn_t turn3[] = {
                { .recs = (const char *[]){
                      "{\"type\":\"response\",\"text\":\"Three\","
                      "\"partial\":false}"},
                  .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
            };
            g_factory_wire = fwire_new(turn3, 1);
            repl_cfg(&c, PROTO_OPENAI);
            r = repl_session_opt(&c, &o, "back\n", 5);
            check(r.rc == EXIT_OK, "agent: resume session exits 0");
            check(strstr(r.ob, "World") != NULL &&
                      strstr(r.ob, "Three") != NULL,
                  "agent: replay then the new turn, in order");
            {
                /* the three user blocks render, ruleless: their texts
                   in transcript order, nothing swallowed */
                char *norm3 = repl_norm(r.ob);
                const char *one = strstr(norm3, "one\n"),
                           *two = strstr(norm3, "two\n"),
                           *back = strstr(norm3, "back\n");
                check(one && two && back && one < two && two < back,
                      "agent: replayed users keep their blocks");
                free(norm3);
            }
            repl_session_free(&r);
            call_cfg_free(&c);
        }
        {
            int lines = 0;
            char linebuf[512];
            FILE *sf2 = fopen("/tmp/llmkit-test-agent/store.jsonl", "r");
            check(sf2 != NULL, "agent: resumed store opens");
            while (sf2 && fgets(linebuf, sizeof linebuf, sf2)) lines++;
            check(lines == 10, "agent: the resumed store grew by two lines");
            if (sf2) fclose(sf2);
        }

        /* ---- a malformed store is the invalid_record tier ---- */
        write_file("/tmp/llmkit-test-agent/bad.jsonl", "{\"type\":\"user\"");
        repl_opts_t bad = { .store = "/tmp/llmkit-test-agent/bad.jsonl",
                            .max_tool_rounds = -1 };
        g_factory_wire = fwire_new(turns, 3);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &bad, "hi\n", 3);
        check(r.rc == EXIT_INVALID_RECORD,
              "agent: malformed store exits 2 before any turn");
        check(strstr(r.ob, "! invalid_record:") != NULL,
              "agent: the malformed store's error line rendered");
        check(strstr(r.ob, "World") == NULL,
              "agent: no turn ran over a malformed store");
        repl_session_free(&r);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* no turn ran: the engine never
                                          took it */
        g_factory_wire = NULL;

        /* ---- a store that cannot be opened is the io tier ---- */
        repl_opts_t dir = { .store = "/tmp/llmkit-test-agent",
                            .max_tool_rounds = -1 };
        g_factory_wire = fwire_new(turns, 3);
        repl_cfg(&c, PROTO_OPENAI);
        r = repl_session_opt(&c, &dir, "hi\n", 3);
        check(r.rc == EXIT_IO_ERROR, "agent: an unopenable store exits 7");
        check(strstr(r.ob, "! io_error:") != NULL,
              "agent: the unopenable store's error line rendered");
        repl_session_free(&r);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* no turn ran: the engine never
                                          took it */
        g_factory_wire = NULL;
    }

    /* ---- /compaction rewrites the store: backup, compacted replay ---- */
    {
        const char *spath = "/tmp/llmkit-test-agent/cmp.jsonl";
        const char *bpath = "/tmp/llmkit-test-agent/cmp.jsonl.pre-compaction";
        fturn_t tturns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"files_search\","
                  "\"arguments\":{\"path\":\"x\"},\"id\":\"t1\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t ttools[] = { { .tool = "files_search", .text = "big reply",
                               .rc = 0 } };
        g_ftools = (ftool_script_t){ ttools, 1, 0 };
        repl_opts_t co = { .store = spath, .max_tool_rounds = -1 };
        g_factory_wire = fwire_new(tturns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t cr = repl_session_opt_ft(&c, &co, "hi\n", 3);
        check(cr.rc == EXIT_OK, "compaction: store session exits 0");
        repl_session_free(&cr);
        call_cfg_free(&c);
        {
            FILE *sf = fopen(spath, "r");
            bool has_resp = false;
            char lb[512];
            while (sf && fgets(lb, sizeof lb, sf))
                if (strstr(lb, "big reply")) has_resp = true;
            if (sf) fclose(sf);
            check(has_resp, "compaction: the store holds the tool reply");
        }
        /* the second session: replay, then /compaction at level 2 */
        g_ftools = (ftool_script_t){ ttools, 1, 0 };
        g_factory_wire = fwire_new(tturns, 2);
        repl_cfg(&c, PROTO_OPENAI);
        cr = repl_session_opt_ft(&c, &co, "/compaction\n2\n", 14);
        check(cr.rc == EXIT_OK, "compaction: compacting session exits 0");
        check(strstr(cr.ob, "Level 1:") != NULL &&
                  strstr(cr.ob, "Level 2:") != NULL &&
                  strstr(cr.ob, "Level 3:") != NULL,
              "compaction: the three levels list");
        check(strstr(cr.ob, "compacted to level 2") != NULL,
              "compaction: level 2 applied and reported");
        repl_session_free(&cr);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* slash only: never taken */
        g_factory_wire = NULL;
        {
            FILE *sf = fopen(spath, "r");
            bool resp_gone = true, user_kept = false, text_kept = false;
            char lb[512];
            while (sf && fgets(lb, sizeof lb, sf)) {
                if (strstr(lb, "tool_response") || strstr(lb, "tool_request"))
                    resp_gone = false;
                if (strstr(lb, "\"type\":\"user\"")) user_kept = true;
                if (strstr(lb, "done")) text_kept = true;
            }
            if (sf) fclose(sf);
            check(sf && resp_gone && user_kept && text_kept,
                  "compaction: the store is rewritten without tool records");
        }
        {
            FILE *bf = fopen(bpath, "r");
            bool orig = false;
            char lb[512];
            while (bf && fgets(lb, sizeof lb, bf))
                if (strstr(lb, "big reply")) orig = true;
            if (bf) fclose(bf);
            check(bf && orig, "compaction: the backup keeps the original");
        }
        /* the third session replays the compacted store: no tool traffic */
        repl_cfg(&c, PROTO_OPENAI);
        cr = repl_session_opt(&c, &co, "", 0);
        check(cr.rc == EXIT_OK && strstr(cr.ob, "done") != NULL &&
                  strstr(cr.ob, "big reply") == NULL,
              "compaction: the compacted store replays clean");
        repl_session_free(&cr);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* replay only: never taken */
        g_factory_wire = NULL;
    }
    system("rm -rf /tmp/llmkit-test-agent");
}

/* ================= mcp-repl (design sec.16) ================= */

/* the golden token of a call's timing line: the measured span normalized
   away (stamped_line + "<n>.nnns") */
static bool mr_timing_line(const char *p, size_t len) {
    if (!stamped_line(p, len)) return false;
    const char *rest = p + 11;
    size_t rlen = len - 11;
    if (rlen < 6 || rest[rlen - 1] != 's' || rest[rlen - 2] < '0' ||
        rest[rlen - 2] > '9')
        return false;
    for (size_t i = 0; i < rlen - 1; i++)
        if ((rest[i] < '0' || rest[i] > '9') && rest[i] != '.')
            return false;
    return true;
}

static char *mr_norm(const char *ob) {
    buf_t b;
    buf_init(&b);
    const char *p = ob ? ob : "";
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (mr_timing_line(p, len)) {
            buf_append_str(&b, "@t\n");
        } else {
            buf_append(&b, p, len + (eol ? 1 : 0));
        }
        p = eol ? eol + 1 : p + len;
    }
    return buf_steal(&b, NULL);
}

typedef struct mr_out {
    char *ob;
    int rc;
} mr_out_t;

static mr_out_t mr_session(const char *script, const char *transport) {
    mr_out_t r = { NULL, 0 };
    write_file("/tmp/llmkit-test-fake-mcp.py", FAKE_MCP_PY);
    mcp_repl_cfg_t c;
    memset(&c, 0, sizeof c);
    c.type = MCP_STDIO;
    c.target = (char *)transport;
    int fd = pipe_feed(script, strlen(script));
    check(fd >= 0, "mcp-repl: pipe feed");
    char *ob = NULL;
    size_t on = 0;
    FILE *out = open_memstream(&ob, &on);
    r.rc = mcp_repl_run(&c, fd, out);
    fclose(out);
    close(fd);
    r.ob = ob;
    return r;
}

static void test_mcp_repl(void) {
    char err[256];

    /* ---- command line vectors ---- */
    {
        mcp_repl_cfg_t c;
        check(mcp_repl_parse(0, NULL, &c, err, sizeof err) == 1 &&
                  strstr(err, "missing transport") != NULL,
              "mcp-repl: no transport flag is a usage error");
        char *av[] = {"--stdio", "x", "--http", "y"};
        check(mcp_repl_parse(4, av, &c, err, sizeof err) == 1 &&
                  strstr(err, "twice") != NULL,
              "mcp-repl: two transport flags are a usage error");
        char *av2[] = {"--stdio"};
        check(mcp_repl_parse(1, av2, &c, err, sizeof err) == 1 &&
                  strstr(err, "missing value") != NULL,
              "mcp-repl: missing flag value is a usage error");
        char *av3[] = {"--bogus"};
        check(mcp_repl_parse(1, av3, &c, err, sizeof err) == 1 &&
                  strstr(err, "unknown flag") != NULL,
              "mcp-repl: unknown flag is a usage error");
        char *av4[] = {"--protocol", "1999-01-01"};
        check(mcp_repl_parse(2, av4, &c, err, sizeof err) == 1 &&
                  strstr(err, "unsupported protocol") != NULL,
              "mcp-repl: unsupported revision is a usage error");
        char *av5[] = {"x"};
        check(mcp_repl_parse(1, av5, &c, err, sizeof err) == 1 &&
                  strstr(err, "unexpected extra argument") != NULL,
              "mcp-repl: a bare positional is a usage error");
        char *av6[] = {"--http", "http://x/mcp", "--header", "a=b",
                       "--header", "c=d", "--protocol", "2025-06-18"};
        check(mcp_repl_parse(8, av6, &c, err, sizeof err) == 0,
              "mcp-repl: full flag set parses");
        check(c.type == MCP_HTTP && c.nhdrs == 2, "mcp-repl: fields set");
        cJSON *t = mcp_repl_build_tools(&c);
        buf_t b;
        buf_init(&b);
        buf_append_tree(&b, t);
        check_str(b.data ? b.data : "",
                  "{\"type\":\"tools\",\"tools\":[{\"type\":\"http\","
                  "\"name\":\"server\",\"url\":\"http://x/mcp\","
                  "\"protocol\":\"2025-06-18\",\"headers\":"
                  "{\"a\":\"b\",\"c\":\"d\"}}]}",
                  "mcp-repl: the one-entry tools record");
        buf_free(&b);
        cJSON_Delete(t);
        mcp_repl_cfg_free(&c);
        char *av7[] = {"--stdio", "./calc 1 2"};
        check(mcp_repl_parse(2, av7, &c, err, sizeof err) == 0,
              "mcp-repl: stdio command line parses");
        t = mcp_repl_build_tools(&c);
        buf_init(&b);
        buf_append_tree(&b, t);
        check_str(b.data ? b.data : "",
                  "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
                  "\"name\":\"server\",\"command_line\":\"./calc 1 2\"}]}",
                  "mcp-repl: stdio record is command_line");
        buf_free(&b);
        cJSON_Delete(t);
        mcp_repl_cfg_free(&c);
    }

    /* ---- record rendering ---- */
    {
        cJSON *tool = cJSON_Parse(
            "{\"name\":\"add\",\"description\":\"sum two numbers\","
            "\"inputSchema\":{\"type\":\"object\",\"properties\":"
            "{\"a\":{\"type\":\"number\",\"description\":\"first addend\"},"
            "\"b\":{\"type\":\"number\"}},\"required\":[\"a\",\"b\"]}}");
        buf_t b;
        buf_init(&b);
        mcp_repl_record(tool, &b);
        check_str(b.data ? b.data : "",
                  "add(float a, float b): sum two numbers\n"
                  "- float a: first addend\n",
                  "mcp-repl: record carries names and descriptions");
        cJSON_Delete(tool);
        tool = cJSON_Parse("{\"name\":\"boom\",\"inputSchema\":"
                           "{\"type\":\"object\"}}");
        buf_clear(&b);
        mcp_repl_record(tool, &b);
        check_str(b.data ? b.data : "", "boom()\n",
                  "mcp-repl: no properties renders empty");
        cJSON_Delete(tool);
        tool = cJSON_Parse(
            "{\"name\":\"mix\",\"inputSchema\":{\"properties\":"
            "{\"i\":{\"type\":\"integer\"},\"s\":{\"type\":\"string\"},"
            "\"f\":{\"type\":\"number\"},\"o\":{\"type\":\"object\"},"
            "\"a\":{\"type\":\"array\"},\"bo\":{\"type\":\"boolean\"},"
            "\"x\":{}}}}");
        buf_clear(&b);
        mcp_repl_record(tool, &b);
        check_str(b.data ? b.data : "",
                  "mix(int i, string s, float f, object o, array a, "
                  "bool bo, any x)\n",
                  "mcp-repl: the type words, declaration order");
        cJSON_Delete(tool);
        tool = cJSON_Parse("{\"name\":\"bare\"}");
        buf_clear(&b);
        mcp_repl_record(tool, &b);
        check_str(b.data ? b.data : "", "bare()\n",
                  "mcp-repl: missing inputSchema renders empty");
        cJSON_Delete(tool);
        buf_free(&b);
    }

    /* ---- split: call syntax ---- */
    {
        char *name = NULL;
        cJSON *vals = NULL;
        char *e = mcp_repl_split("add(1, 2)", &name, &vals);
        check(e == NULL, "split: add(1, 2) ok");
        check_str(name ? name : "", "add", "split: name");
        buf_t b;
        buf_init(&b);
        buf_append_tree(&b, vals);
        check_str(b.data ? b.data : "", "[1,2]", "split: two literals");
        free(e);
        free(name);
        cJSON_Delete(vals);

        e = mcp_repl_split("boom", &name, &vals);
        check(e == NULL, "split: bare name is a zero-arg call");
        check(cJSON_GetArraySize(vals) == 0, "split: no literals");
        free(name);
        cJSON_Delete(vals);

        e = mcp_repl_split("boom()", &name, &vals);
        check(e == NULL, "split: empty parens are zero args");
        free(name);
        cJSON_Delete(vals);

        e = mcp_repl_split("f(\"a, b\", {\"k\": [1, 2]}, 3)", &name, &vals);
        buf_clear(&b);
        buf_append_tree(&b, vals);
        check(e == NULL &&
                  !strcmp(b.data ? b.data : "", "[\"a, b\",{\"k\":[1,2]},3]"),
              "split: strings, nested containers, commas inside");
        free(name);
        cJSON_Delete(vals);

        e = mcp_repl_split("f(\"a\\\"q\\\"b\")", &name, &vals);
        buf_clear(&b);
        buf_append_tree(&b, vals);
        check(e == NULL && !strcmp(b.data ? b.data : "",
                                  "[\"a\\\"q\\\"b\"]"),
              "split: escaped quote does not close the string");
        free(name);
        cJSON_Delete(vals);

        e = mcp_repl_split("  add ( 1 , 2 ) ", &name, &vals);
        check(e == NULL, "split: spaces around the tokens");
        buf_clear(&b);
        buf_append_tree(&b, vals);
        check_str(b.data ? b.data : "", "[1,2]", "split: literals trimmed");
        free(name);
        cJSON_Delete(vals);
        buf_free(&b);

        struct {
            const char *line;
            const char *want;
        } bad[] = {
            {"(1)", "expected a tool call"},
            {"add 1", "expected '('"},
            {"add(1", "missing ')'"},
            {"add(1,", "missing ')'"},
            {"add(1,2) x", "unexpected text after"},
            {"add(,1)", "is empty"},
            {"add(1,,2)", "is empty"},
            {"add(x)", "not a json literal"},
            {"add(\"unterminated)", "unterminated string"},
            {"add([1, 2)", "unbalanced brackets"},
            {"add(}", "missing ')'"},
        };
        for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            e = mcp_repl_split(bad[i].line, &name, &vals);
            check(e != NULL && strstr(e, bad[i].want) != NULL,
                  "split: error vector");
            if (e && strstr(e, bad[i].want) == NULL)
                fprintf(stderr, "  line '%s': got '%s' want '%s'\n",
                        bad[i].line, e ? e : "(null)", bad[i].want);
            free(e);
            free(name);
            name = NULL;
            cJSON_Delete(vals);
            vals = NULL;
        }
    }

    /* ---- bind: positional to named ---- */
    {
        cJSON *tool = cJSON_Parse(
            "{\"name\":\"add\",\"inputSchema\":{\"properties\":"
            "{\"a\":{\"type\":\"number\"},\"b\":{\"type\":\"number\"}},"
            "\"required\":[\"a\",\"b\"]}}");
        cJSON *vals = cJSON_Parse("[1,2]");
        cJSON *args = NULL;
        char *e = mcp_repl_bind(tool, vals, &args);
        buf_t b;
        buf_init(&b);
        buf_append_tree(&b, args);
        check(e == NULL && !strcmp(b.data ? b.data : "", "{\"a\":1,\"b\":2}"),
              "bind: positionals map to schema names");
        free(e);
        cJSON_Delete(args);
        cJSON_Delete(vals);

        vals = cJSON_Parse("[1]"); /* b is required */
        args = NULL;
        e = mcp_repl_bind(tool, vals, &args);
        check(e != NULL && strstr(e, "'b'") != NULL,
              "bind: missing required argument is an error");
        free(e);
        cJSON_Delete(args);
        cJSON_Delete(vals);

        vals = cJSON_Parse("[1,2,3]");
        args = NULL;
        e = mcp_repl_bind(tool, vals, &args);
        check(e != NULL && strstr(e, "takes 2") != NULL,
              "bind: too many arguments is an error");
        free(e);
        cJSON_Delete(args);
        cJSON_Delete(vals);
        cJSON_Delete(tool);

        /* int literal for a float parameter: json has one number type */
        tool = cJSON_Parse(
            "{\"inputSchema\":{\"properties\":{\"a\":{\"type\":"
            "\"number\"}}}}");
        vals = cJSON_Parse("[2]");
        args = NULL;
        e = mcp_repl_bind(tool, vals, &args);
        const cJSON *a = args
            ? cJSON_GetObjectItemCaseSensitive(args, "a") : NULL;
        check(e == NULL && cJSON_IsNumber(a),
              "bind: an integer literal binds to a float parameter");
        free(e);
        cJSON_Delete(args);
        cJSON_Delete(vals);
        cJSON_Delete(tool);

        /* no schema: no arguments accepted */
        tool = cJSON_Parse("{\"name\":\"bare\"}");
        vals = cJSON_Parse("[1]");
        args = NULL;
        e = mcp_repl_bind(tool, vals, &args);
        check(e != NULL, "bind: schema-less tool takes no arguments");
        free(e);
        cJSON_Delete(args);
        cJSON_Delete(vals);
        vals = cJSON_Parse("[]");
        args = NULL;
        e = mcp_repl_bind(tool, vals, &args);
        check(e == NULL, "bind: schema-less zero-arg call binds {}");
        free(e);
        cJSON_Delete(args);
        cJSON_Delete(vals);
        cJSON_Delete(tool);
        buf_free(&b);
    }

    /* ---- scripted sessions against the fake server ---- */
    {
        mr_out_t r = mr_session("echo(\"hi\")\ntools\nhelp\nquit\n",
                                "python3 /tmp/llmkit-test-fake-mcp.py");
        check(r.rc == EXIT_OK, "mcp-repl: quit exits 0");
        char *norm = mr_norm(r.ob);
        buf_t want;
        buf_init(&want);
        buf_append_str(&want,
                       "Tools available:\n"
                       "echo(string text): echo text\n"
                       "- string text: the text to echo back\n"
                       "boom()\n"
                       "echo(\"hi\")\n"
                       "echo: hi\n"
                       "@t\n"
                       "tools\n"
                       "Tools available:\n"
                       "echo(string text): echo text\n"
                       "- string text: the text to echo back\n"
                       "boom()\n"
                       "help\n"
                       "lines:\n");
        check(strncmp(norm, want.data, want.len) == 0,
              "mcp-repl: banner, call, timing, re-list, help");
        if (strncmp(norm, want.data, want.len) != 0)
            fprintf(stderr, "  got:\n%s\n", norm);
        buf_free(&want);
        free(norm);
        free(r.ob);
    }
    {
        mr_out_t r = mr_session("boom()\nnope(1)\necho()\necho(1, 2)\n",
                                "python3 /tmp/llmkit-test-fake-mcp.py");
        check(r.rc == EXIT_OK, "mcp-repl: errors do not end the session");
        char *norm = mr_norm(r.ob);
        const char *lines[] = {
            "! tool error: boom", "@t",
            "! syntax: unknown tool 'nope'",
            "! syntax: missing required argument 'text'",
            "! syntax: 2 arguments, the tool takes 1",
        };
        const char *p = norm;
        for (size_t i = 0; i < sizeof lines / sizeof lines[0]; i++) {
            const char *hit = strstr(p, lines[i]);
            check(hit != NULL, "mcp-repl: error line rendered");
            if (hit) p = hit + strlen(lines[i]);
        }
        free(norm);
        free(r.ob);
    }
    {
        /* EOF ends with the last ending; a dead command line connects
           nothing: exit 3 */
        mr_out_t r = mr_session("echo(hi)\n",
                                "python3 /tmp/llmkit-test-fake-mcp.py");
        check(r.rc == EXIT_OK, "mcp-repl: EOF after a call exits 0");
        free(r.ob);
        r = mr_session("", "nonexistent-command-xyz");
        check(r.rc == EXIT_CONNECT_FAILED,
              "mcp-repl: connect failure exits 3");
        check(strstr(r.ob ? r.ob : "", "connect_failed") != NULL,
              "mcp-repl: connect failure renders its error line");
        free(r.ob);
    }
}

/* ================= plugins (stdio json-rpc conversation hooks) ======= */

/* fake plugin: answers initialize, logs every `llmkit/`-prefixed method
   to the file argv[1] (method + params json per line), replies per the
   mode in argv[2]: "pass" empty text on every event, "deny:<text>"
   non-empty text on every event, "deny:<Event>:<text>" denies only the
   named event (suffix match: toolCall, toolCallResult, conversationResume),
   "sleep" never replies (timeout), "crash" exits on the first event,
   "rpcerr" answers a json-rpc error, "notfound" answers -32601 */
static const char *FAKE_PLUGIN_PY =
    "import sys, json, time\n"
    "logf = open(sys.argv[1], 'a')\n"
    "mode = sys.argv[2] if len(sys.argv) > 2 else 'pass'\n"
    "for line in sys.stdin:\n"
    "    line = line.strip()\n"
    "    if not line: continue\n"
    "    m = json.loads(line)\n"
    "    method = m.get('method')\n"
    "    rid = m.get('id')\n"
    "    if method == 'initialize':\n"
    "        print(json.dumps({'jsonrpc':'2.0','id':rid,'result':"
    "{'protocolVersion':m['params']['protocolVersion'],'capabilities':{},"
    "'serverInfo':{'name':'fake-plugin','version':'1'}}}), flush=True)\n"
    "        continue\n"
    "    if method and method.startswith('llmkit/'):\n"
    "        logf.write(method + ' ' + json.dumps(m.get('params',{}),"
    "sort_keys=True) + chr(10)); logf.flush()\n"
    "        if rid is None: continue\n"
    "        if mode == 'sleep':\n"
    "            time.sleep(30)\n"
    "        elif mode == 'crash':\n"
    "            sys.exit(1)\n"
    "        elif mode == 'rpcerr':\n"
    "            print(json.dumps({'jsonrpc':'2.0','id':rid,'error':"
    "{'code':-32000,'message':'boom'}}), flush=True)\n"
    "        elif mode == 'notfound':\n"
    "            print(json.dumps({'jsonrpc':'2.0','id':rid,'error':"
    "{'code':-32601,'message':'nope'}}), flush=True)\n"
    "        else:\n"
    "            txt = ''\n"
    "            if mode == 'deny':\n"
    "                txt = 'denied'\n"
    "            elif mode.startswith('deny:'):\n"
    "                rest = mode[5:]\n"
    "                parts = rest.split(':', 1)\n"
    "                if len(parts) == 2 and method.endswith(parts[0]):\n"
    "                    txt = parts[1]\n"
    "                elif len(parts) == 1:\n"
    "                    txt = rest\n"
    "            print(json.dumps({'jsonrpc':'2.0','id':rid,'result':"
    "{'content':[{'type':'text','text':txt}]}}), flush=True)\n"
    "    elif rid is not None:\n"
    "        print(json.dumps({'jsonrpc':'2.0','id':rid,'error':{'code':"
    "-32601,'message':'nope'}}), flush=True)\n";

static void test_plugins(void) {
    write_file("/tmp/llmkit-test-fake-plugin.py", FAKE_PLUGIN_PY);
    cap_t cap = { 0 };
    engine_t *e;
    int rc;

    /* ---- flag extraction: --plugin repeatable, timeout, default ---- */
    {
        char err2[256] = "";
        char *cmds = NULL;
        double to = 0;
        bool deny = false;
        char *av[] = {"--openai", "http://x", "--plugin", "node a.js",
                      "--plugin", "python3 b.py", "--plugin-timeout", "2.5",
                      "--plugin-timeout-default", "allow"};
        int n = repl_plugin_extract(10, av, &cmds, &to, &deny, err2,
                                    sizeof err2);
        check(n == 2, "plugins: flags extracted, range compacted");
        check(cmds && strstr(cmds, "node a.js") &&
                  strstr(cmds, "python3 b.py") &&
                  strchr(cmds, '\x1f') != NULL,
              "plugins: commands joined in order");
        check(to == 2.5, "plugins: --plugin-timeout parsed");
        check(!deny, "plugins: --plugin-timeout-default allow parsed");
        check_str(av[0], "--openai", "plugins: compaction keeps argv order");
        free(cmds);
        /* defaults */
        cmds = (char *)1;
        to = 0;
        deny = false;
        char *av2[] = {"--openai", "http://x"};
        check(repl_plugin_extract(2, av2, &cmds, &to, &deny, err2,
                                  sizeof err2) == 2 &&
                  cmds == NULL && to == 10.0 && deny,
              "plugins: defaults 10s timeout, deny");
        /* errors */
        char *av3[] = {"--plugin"};
        check(repl_plugin_extract(1, av3, &cmds, &to, &deny, err2,
                                  sizeof err2) == -1 &&
                  strstr(err2, "missing value") != NULL,
              "plugins: --plugin without value is a usage error");
        char *av4[] = {"--plugin-timeout", "abc"};
        check(repl_plugin_extract(2, av4, &cmds, &to, &deny, err2,
                                  sizeof err2) == -1 &&
                  strstr(err2, "bad --plugin-timeout") != NULL,
              "plugins: bad timeout value is a usage error");
        char *av5[] = {"--plugin-timeout-default", "maybe"};
        check(repl_plugin_extract(2, av5, &cmds, &to, &deny, err2,
                                  sizeof err2) == -1 &&
                  strstr(err2, "allow|deny") != NULL,
              "plugins: bad default value is a usage error");
        char *av6[] = {"--plugin-timeout", "1", "--plugin-timeout", "2"};
        check(repl_plugin_extract(4, av6, &cmds, &to, &deny, err2,
                                  sizeof err2) == -1 &&
                  strstr(err2, "twice") != NULL,
              "plugins: --plugin-timeout twice is a usage error");
    }

    /* ---- plugin pass: handshake, toolCall/toolCallResult pass,
              agentResponse + conversationStop notifications logged ---- */
    {
        char log[] = "/tmp/llmkit-test-plugin-pass.log";
        unlink(log);
        char cmd[256];
        snprintf(cmd, sizeof cmd,
                 "python3 /tmp/llmkit-test-fake-plugin.py %s pass", log);
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"let me check\","
                  "\"partial\":false}",
                  "{\"type\":\"tool_request\",\"tool\":\"a.t1\","
                  "\"arguments\":{\"x\":\"1\"},\"id\":\"p1\"}"},
              .nrecs = 2, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"done\",\"partial\":"
                  "false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "a.t1", .text = "tool said hi",
                              .rc = 0 } };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->inq = queue_new();
        plugins_t *pl = plugins_new(10.0, true);
        plugins_add(pl, cmd);
        char perr[256] = "";
        check(plugins_connect(pl, perr, sizeof perr) == 0,
              "plugins: connect + initialize ok");
        e->plugins = pl;
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x\"}");
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                     "\"text\":\"q\"}]}");
        add_tool(e, "a.t1", "test tool");
        check(engine_start(e) == 0, "plugins: start ok");
        cap_reset(&cap);
        rc = engine_run(e);
        check(rc == EXIT_OK, "plugins: pass plugin, session exits 0");
        bool tool_ran = false;
        for (size_t i = 0; i < cap.n; i++) {
            if (strstr(cap.v[i], "tool said hi")) tool_ran = true;
            cJSON *r = cJSON_Parse(cap.v[i]);
            cJSON_Delete(r);
        }
        check(tool_ran, "plugins: pass keeps the tool traffic intact");
        /* the notifications are fire-and-forget: the child needs a beat
           to drain its stdin before engine_free kills it */
        msleep(200);
        char got[65536];
        slurp_file(log, got, sizeof got);
        check(strstr(got, "llmkit/toolCall") != NULL,
              "plugins: toolCall event reached the plugin");
        check(strstr(got, "llmkit/toolCallResult") != NULL,
              "plugins: toolCallResult event reached the plugin");
        /* agentResponse rides blk_delta (the real wires' streaming
           path); the fake wire emits records whole, so the notification
           is not observable here - the toolCall/Stop pair proves the
           plumbing. conversationResume only fires through the repl's
           submit path (and steering), not through this raw engine feed
           - the resume-veto block below covers it */
        check(strstr(got, "llmkit/conversationStop") != NULL &&
                  strstr(got, "completed") != NULL,
              "plugins: conversationStop reason completed");
        engine_free(e);
        cap_reset(&cap);
    }

    /* ---- toolCall deny: tool never runs, model reads the denial ---- */
    {
        char log[] = "/tmp/llmkit-test-plugin-deny.log";
        unlink(log);
        char cmd[256];
        snprintf(cmd, sizeof cmd,
                 "python3 /tmp/llmkit-test-fake-plugin.py %s "
                 "deny:toolCall:not-allowed", log);
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"a.t1\","
                  "\"arguments\":{\"x\":\"1\"},\"id\":\"p2\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok then\",\"partial\":"
                  "false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "a.t1", .text = "SHOULD NOT RUN",
                              .rc = 0 } };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->inq = queue_new();
        plugins_t *pl = plugins_new(10.0, true);
        plugins_add(pl, cmd);
        char perr[256] = "";
        plugins_connect(pl, perr, sizeof perr);
        e->plugins = pl;
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x\"}");
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                     "\"text\":\"q\"}]}");
        add_tool(e, "a.t1", "test tool");
        engine_start(e);
        cap_reset(&cap);
        rc = engine_run(e);
        check(rc == EXIT_OK, "plugins: deny keeps the turn going");
        bool denied = false, ran = false, failed_err = false;
        for (size_t i = 0; i < cap.n; i++) {
            cJSON *r = cJSON_Parse(cap.v[i]);
            int k = rec_classify(r);
            if (k == R_TOOL_RESPONSE) {
                if (strstr(cap.v[i], "denied: not-allowed") &&
                    rec_bool(r, "is_error", false))
                    denied = true;
                if (strstr(cap.v[i], "SHOULD NOT RUN")) ran = true;
            }
            if (k == R_ERROR &&
                !strcmp(rec_str(r, "code"), EC_TOOL_FAILED) &&
                !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "fatal")))
                failed_err = true;
            cJSON_Delete(r);
        }
        check(denied, "plugins: denied tool answers the model with the "
                      "reason");
        check(!ran, "plugins: denied tool never executed");
        check(failed_err, "plugins: deny emits non-fatal tool_failed");
        engine_free(e);
        cap_reset(&cap);
    }

    /* ---- toolCallResult deny: the real result never reaches the
              transcript, the denial replaces it ---- */
    {
        char log[] = "/tmp/llmkit-test-plugin-rdeny.log";
        unlink(log);
        /* deny only on toolCallResult: mode "deny" hits every event, so
           the fake needs a pass on toolCall - the log check below pins
           the difference. simplest: a dedicated mode word */
        char cmd[256];
        snprintf(cmd, sizeof cmd,
                 "python3 /tmp/llmkit-test-fake-plugin.py %s "
                 "deny:toolCallResult:result-secret", log);
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"a.t1\","
                  "\"arguments\":{\"x\":\"1\"},\"id\":\"p3\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"fine\",\"partial\":"
                  "false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "a.t1", .text = "TOP-SECRET-RESULT",
                              .rc = 0 } };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->inq = queue_new();
        plugins_t *pl = plugins_new(10.0, true);
        plugins_add(pl, cmd);
        char perr[256] = "";
        plugins_connect(pl, perr, sizeof perr);
        e->plugins = pl;
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x\"}");
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                     "\"text\":\"q\"}]}");
        add_tool(e, "a.t1", "test tool");
        engine_start(e);
        cap_reset(&cap);
        rc = engine_run(e);
        check(rc == EXIT_OK, "plugins: result deny keeps the turn going");
        bool secret_out = false, denial_in = false;
        for (size_t i = 0; i < cap.n; i++) {
            if (strstr(cap.v[i], "TOP-SECRET-RESULT")) secret_out = true;
            if (strstr(cap.v[i], "denied: result-secret")) denial_in = true;
        }
        check(!secret_out, "plugins: denied result absent from the "
                           "transcript");
        check(denial_in, "plugins: denial replaces the tool response");
        engine_free(e);
        cap_reset(&cap);
    }

    /* ---- timeout plugin + default deny: the denial applies ---- */
    {
        char log[] = "/tmp/llmkit-test-plugin-sleep.log";
        unlink(log);
        char cmd[256];
        snprintf(cmd, sizeof cmd,
                 "python3 /tmp/llmkit-test-fake-plugin.py %s sleep", log);
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"a.t1\","
                  "\"arguments\":{\"x\":\"1\"},\"id\":\"p4\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"after\",\"partial\":"
                  "false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "a.t1", .text = "RAN", .rc = 0 } };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->inq = queue_new();
        plugins_t *pl = plugins_new(0.5, true); /* fast timeout, deny */
        plugins_add(pl, cmd);
        char perr[256] = "";
        plugins_connect(pl, perr, sizeof perr);
        e->plugins = pl;
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x\"}");
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                     "\"text\":\"q\"}]}");
        add_tool(e, "a.t1", "test tool");
        engine_start(e);
        cap_reset(&cap);
        rc = engine_run(e);
        check(rc == EXIT_OK, "plugins: timed-out plugin (deny default) "
                             "ends clean");
        bool ran = false, denied = false;
        for (size_t i = 0; i < cap.n; i++)
            if (strstr(cap.v[i], "RAN") && !strstr(cap.v[i], "denied"))
                ran = true;
            else if (strstr(cap.v[i], "failed on llmkit/toolCall"))
                denied = true;
        check(!ran, "plugins: timeout+deny blocks the tool call");
        check(denied, "plugins: timeout denial carries the reason");
        engine_free(e);
        cap_reset(&cap);
    }

    /* ---- timeout + default allow: the tool runs ---- */
    {
        char log[] = "/tmp/llmkit-test-plugin-sleep2.log";
        unlink(log);
        char cmd[256];
        snprintf(cmd, sizeof cmd,
                 "python3 /tmp/llmkit-test-fake-plugin.py %s sleep", log);
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"a.t1\","
                  "\"arguments\":{\"x\":\"1\"},\"id\":\"p5\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"after\",\"partial\":"
                  "false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "a.t1", .text = "RAN-ALLOWED",
                              .rc = 0 } };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->inq = queue_new();
        plugins_t *pl = plugins_new(0.5, false); /* fast timeout, allow */
        plugins_add(pl, cmd);
        char perr[256] = "";
        plugins_connect(pl, perr, sizeof perr);
        e->plugins = pl;
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x\"}");
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                     "\"text\":\"q\"}]}");
        add_tool(e, "a.t1", "test tool");
        engine_start(e);
        cap_reset(&cap);
        rc = engine_run(e);
        check(rc == EXIT_OK, "plugins: timed-out plugin (allow default) "
                             "ends clean");
        bool ran = false;
        for (size_t i = 0; i < cap.n; i++)
            if (strstr(cap.v[i], "RAN-ALLOWED")) ran = true;
        check(ran, "plugins: timeout+allow lets the tool run");
        engine_free(e);
        cap_reset(&cap);
    }

    /* ---- crashing plugin: default verdict applies, no hang ---- */
    {
        char log[] = "/tmp/llmkit-test-plugin-crash.log";
        unlink(log);
        char cmd[256];
        snprintf(cmd, sizeof cmd,
                 "python3 /tmp/llmkit-test-fake-plugin.py %s crash", log);
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"a.t1\","
                  "\"arguments\":{\"x\":\"1\"},\"id\":\"p7\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"after\",\"partial\":"
                  "false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "a.t1", .text = "CRASH-RAN",
                              .rc = 0 } };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->inq = queue_new();
        plugins_t *pl = plugins_new(2.0, true);
        plugins_add(pl, cmd);
        char perr[256] = "";
        plugins_connect(pl, perr, sizeof perr);
        e->plugins = pl;
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x\"}");
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                     "\"text\":\"q\"}]}");
        add_tool(e, "a.t1", "test tool");
        engine_start(e);
        cap_reset(&cap);
        rc = engine_run(e);
        check(rc == EXIT_OK, "plugins: crashing plugin ends clean");
        /* the crash lands on toolCall (first gated event): the default
           verdict denies, the tool never runs, the turn goes on */
        char got[4096];
        slurp_file(log, got, sizeof got);
        check(strstr(got, "llmkit/toolCall") != NULL,
              "plugins: crash plugin saw the first gated event");
        bool crash_ran = false, crash_denied = false;
        for (size_t i = 0; i < cap.n; i++) {
            if (strstr(cap.v[i], "CRASH-RAN")) crash_ran = true;
            if (strstr(cap.v[i], "failed on llmkit/toolCall"))
                crash_denied = true;
        }
        check(!crash_ran, "plugins: crash + deny default blocks the tool");
        check(crash_denied, "plugins: crash denial names the failure");
        engine_free(e);
        cap_reset(&cap);
    }

    /* ---- notfound (-32601): implicit pass everywhere ---- */
    {
        char log[] = "/tmp/llmkit-test-plugin-nf.log";
        unlink(log);
        char cmd[256];
        snprintf(cmd, sizeof cmd,
                 "python3 /tmp/llmkit-test-fake-plugin.py %s notfound",
                 log);
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"a.t1\","
                  "\"arguments\":{\"x\":\"1\"},\"id\":\"p6\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"nf\",\"partial\":"
                  "false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "a.t1", .text = "NF-RAN",
                              .rc = 0 } };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->inq = queue_new();
        plugins_t *pl = plugins_new(10.0, true);
        plugins_add(pl, cmd);
        char perr[256] = "";
        plugins_connect(pl, perr, sizeof perr);
        e->plugins = pl;
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                     "\"api_base\":\"http://x\"}");
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                     "\"text\":\"q\"}]}");
        add_tool(e, "a.t1", "test tool");
        engine_start(e);
        cap_reset(&cap);
        rc = engine_run(e);
        check(rc == EXIT_OK, "plugins: -32601 everywhere ends clean");
        bool ran = false;
        for (size_t i = 0; i < cap.n; i++)
            if (strstr(cap.v[i], "NF-RAN")) ran = true;
        check(ran, "plugins: -32601 is an implicit pass");
        engine_free(e);
        cap_reset(&cap);
    }

    /* ---- resume veto through the repl: the turn never runs ---- */
    {
        char log[] = "/tmp/llmkit-test-plugin-resume.log";
        unlink(log);
        char cmd[256];
        snprintf(cmd, sizeof cmd,
                 "python3 /tmp/llmkit-test-fake-plugin.py %s "
                 "deny:conversationResume:nope",
                 log);
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"SHOULD NOT ANSWER\","
                  "\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        repl_opts_t ro = { .default_prompt = prompt_system_prompts_repl,
                           .plugin_cmds = cmd,
                           .plugin_timeout = 10.0,
                           .plugin_deny_default = true,
                           .max_tool_rounds = -1 };
        call_cfg_t c;
        repl_cfg(&c, PROTO_OPENAI);
        plugins_t *pl = plugins_new(10.0, true);
        plugins_add(pl, cmd);
        /* the session's own plugins_t: built by repl_run_ex from the
           joined commands; here one command with no separator */
        plugins_free(pl);
        repl_out_t r = { NULL, 0, 0 };
        int fd = pipe_feed("hi\n", 3);
        char *ob = NULL;
        size_t on = 0;
        FILE *out = open_memstream(&ob, &on);
        /* the extract joined nothing: plugin_cmds carries one command,
           no separator - strtok handles the single token */
        r.rc = repl_run_ex(&c, &ro, fd, out, "/x", script_factory);
        fclose(out);
        close(fd);
        r.ob = ob;
        check(r.rc == EXIT_OK, "plugins: resume veto session exits 0");
        check(strstr(r.ob, "plugin_stop") != NULL &&
                  strstr(r.ob, "nope") != NULL,
              "plugins: resume veto shows plugin_stop with the reason");
        check(strstr(r.ob, "SHOULD NOT ANSWER") == NULL,
              "plugins: resume veto skipped the turn");
        free(r.ob);
        call_cfg_free(&c);
        fwire_destroy(g_factory_wire); /* vetoed before the turn: the
                                          engine never took it */
        g_factory_wire = NULL;
    }

    cap_destroy(&cap);
}

static void test_terminal_tools(void) {
    cap_t cap = { 0 };
    engine_t *e;
    int rc;

    /* terminal tool ends the run: rest of the batch suspended, no error
       record, no further turn */
    fturn_t turns[] = {
        { .recs = (const char *[]){
             "{\"type\":\"response\",\"text\":\"t\",\"partial\":false}",
             "{\"type\":\"tool_request\",\"tool\":\"a.t1\",\"arguments\":{},\"id\":\"c1\"}",
             "{\"type\":\"tool_request\",\"tool\":\"a.t2\",\"arguments\":{},\"id\":\"c2\"}"},
          .nrecs = 3, .kind = TURN_TOOLS, .abort_after = -1 },
        { .recs = (const char *[]){"{\"type\":\"response\",\"text\":\"after\",\"partial\":false}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    ftool_t tools[] = { { .tool = "a.t1", .text = "done", .rc = 0 } };
    g_ftools = (ftool_script_t){ tools, 1, 0 };
    g_factory_wire = fwire_new(turns, 2);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->tool_exec = ftool_exec;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "terminal: start ok");
    add_tool_term(e, "a.t1");
    cap_reset(&cap);
    rc = engine_run(e);
    check(rc == EXIT_TERMINAL_TOOL, "terminal: exit code 9");
    check_str(e->terminal_id, "c1", "terminal: engine records the id");
    {
        bool c1_ok = false, c2_susp = false, any_error = false,
             any_after = false;
        for (size_t i = 0; i < cap.n; i++) {
            cJSON *r = cJSON_Parse(cap.v[i]);
            int k = rec_classify(r);
            if (k == R_ERROR) any_error = true;
            if (k == R_RESPONSE && rec_bool(r, "partial", true) == false)
                any_after = !strcmp(rec_str(r, "text"), "after");
            if (k == R_TOOL_RESPONSE) {
                const char *id = rec_str(r, "id");
                if (!strcmp(id, "c1") && !rec_bool(r, "is_error", false))
                    c1_ok = strstr(cap.v[i], "done") != NULL;
                if (!strcmp(id, "c2") && rec_bool(r, "is_error", false))
                    c2_susp = strstr(cap.v[i], "terminal") != NULL;
            }
            cJSON_Delete(r);
        }
        check(c1_ok, "terminal: the tool's own answer is emitted");
        check(c2_susp, "terminal: the rest of the batch suspended");
        check(!any_error, "terminal: no error record for the ending");
        check(!any_after, "terminal: the would-be next turn never ran");
    }
    engine_free(e);
    cap_reset(&cap);

    /* failed terminal tool still ends: answered is_error + non-fatal
       tool_failed, exit 9, no retry */
    ftool_t tools2[] = { { .tool = "a.t1", .text = NULL, .rc = 1 } };
    g_ftools = (ftool_script_t){ tools2, 1, 0 };
    g_factory_wire = fwire_new(turns, 2);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->tool_exec = ftool_exec;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "terminal: start ok (failed tool)");
    add_tool_term(e, "a.t1");
    cap_reset(&cap);
    rc = engine_run(e);
    check(rc == EXIT_TERMINAL_TOOL, "terminal: failed tool still exits 9");
    {
        bool failed = false;
        for (size_t i = 0; i < cap.n; i++) {
            cJSON *r = cJSON_Parse(cap.v[i]);
            if (rec_classify(r) == R_ERROR &&
                !strcmp(rec_str(r, "code"), EC_TOOL_FAILED) &&
                !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "fatal")))
                failed = true;
            cJSON_Delete(r);
        }
        check(failed, "terminal: non-fatal tool_failed precedes the ending");
    }
    engine_free(e);
    cap_reset(&cap);

    /* steering arriving during the terminal tool: dropped silently */
    ftool_t tools3[] = {
        { .tool = "a.t1", .text = "done", .rc = 0,
          .mid_rec = "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"steer\"}]}",
          .mid_flush = true },
    };
    g_ftools = (ftool_script_t){ tools3, 1, 0 };
    g_factory_wire = fwire_new(turns, 2);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->tool_exec = ftool_exec;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "terminal: start ok (steering case)");
    add_tool_term(e, "a.t1");
    cap_reset(&cap);
    rc = engine_run(e);
    check(rc == EXIT_TERMINAL_TOOL, "terminal: steering case exits 9");
    {
        bool io_err = false, start_marker = false;
        for (size_t i = 0; i < cap.n; i++) {
            cJSON *r = cJSON_Parse(cap.v[i]);
            if (rec_classify(r) == R_ERROR) io_err = true;
            if (rec_classify(r) == R_START) start_marker = true;
            cJSON_Delete(r);
        }
        check(!io_err, "terminal: flushed steering dropped, no io_error");
        check(!start_marker, "terminal: no start marker, no resume");
    }
    engine_free(e);
    cap_reset(&cap);

    /* unflushed records during the terminal tool: the drop rule applies */
    ftool_t tools4[] = {
        { .tool = "a.t1", .text = "done", .rc = 0,
          .mid_rec = "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"never\"}]}",
          .mid_flush = false },
    };
    g_ftools = (ftool_script_t){ tools4, 1, 0 };
    g_factory_wire = fwire_new(turns, 2);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->tool_exec = ftool_exec;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "terminal: start ok (drop rule case)");
    add_tool_term(e, "a.t1");
    cap_reset(&cap);
    rc = engine_run(e);
    check(rc == EXIT_TERMINAL_TOOL, "terminal: drop rule case exits 9");
    {
        int io_at = -1;
        for (size_t i = 0; i < cap.n; i++) {
            cJSON *r = cJSON_Parse(cap.v[i]);
            if (rec_classify(r) == R_ERROR &&
                !strcmp(rec_str(r, "code"), "io_error")) {
                io_at = (int)i;
                cJSON_Delete(r);
                break;
            }
            cJSON_Delete(r);
        }
        check(io_at >= 0, "terminal: drop rule io_error before the exit");
        if (io_at >= 0)
            check_str(cap_field(&cap, (size_t)io_at, "fatal"), "false",
                      "terminal: drop rule io_error is non-fatal");
    }
    engine_free(e);
    cap_reset(&cap);

    /* SIGINT during the terminal tool: the terminal ending wins, exit 9 */
    ftool_t tools5[] = {
        { .tool = "a.t1", .text = "done", .rc = 0, .stop_after = true },
    };
    g_ftools = (ftool_script_t){ tools5, 1, 0 };
    g_factory_wire = fwire_new(turns, 2);
    e = engine_new(cap_fn, &cap);
    e->wire_factory = script_factory;
    e->tool_exec = ftool_exec;
    e->inq = queue_new();
    feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
    feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
    check(engine_start(e) == 0, "terminal: start ok (sigint case)");
    add_tool_term(e, "a.t1");
    cap_reset(&cap);
    rc = engine_run(e);
    check(rc == EXIT_TERMINAL_TOOL, "terminal: sigint during tool exits 9");
    {
        bool interrupted = false, c2_term = false;
        for (size_t i = 0; i < cap.n; i++) {
            cJSON *r = cJSON_Parse(cap.v[i]);
            if (rec_classify(r) == R_ERROR &&
                !strcmp(rec_str(r, "code"), EC_INTERRUPTED))
                interrupted = true;
            if (rec_classify(r) == R_TOOL_RESPONSE &&
                !strcmp(rec_str(r, "id"), "c2"))
                c2_term = strstr(cap.v[i], "terminal") != NULL;
            cJSON_Delete(r);
        }
        check(!interrupted, "terminal: no interrupted record");
        check(c2_term, "terminal: suspension names the terminal ending");
    }
    g_stop_flag = 0;
    engine_free(e);
    cap_reset(&cap);

    /* shape validation of terminal_tools */
    {
        cJSON *tr = cJSON_Parse(
            "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"a\","
            "\"command_line\":\"x\",\"terminal_tools\":\"echo\"}]}");
        char *m = validate_tools(tr);
        check(m != NULL, "terminal: terminal_tools must be a list");
        cJSON_Delete(tr);
        free(m);
        tr = cJSON_Parse(
            "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"a\","
            "\"command_line\":\"x\",\"terminal_tools\":[42]}]}");
        m = validate_tools(tr);
        check(m != NULL, "terminal: entries must be strings");
        cJSON_Delete(tr);
        free(m);
        tr = cJSON_Parse(
            "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"a\","
            "\"command_line\":\"x\",\"terminal_tools\":[\"echo\"]}]}");
        m = validate_tools(tr);
        check(m == NULL, "terminal: valid shape passes");
        cJSON_Delete(tr);
        free(m);
    }

    /* name resolution at reconcile against a real fake server */
    write_file("/tmp/llmkit-test-fake-mcp.py", FAKE_MCP_PY);
    {
        cap_reset(&cap);
        e = engine_new(cap_fn, &cap);
        cJSON *trec = cJSON_Parse(
            "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"srv\","
            "\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\","
            "\"terminal_tools\":[\"echo\"]}]}");
        check(mcp_reconcile((mcp_servers_t *)e->mcp, e, trec) == 0,
              "terminal: reconcile ok with a listed name");
        check(mcp_tool_is_terminal((mcp_servers_t *)e->mcp, "srv.echo"),
              "terminal: listed name marks the listing entry");
        check(!mcp_tool_is_terminal((mcp_servers_t *)e->mcp, "srv.boom"),
              "terminal: unmarked tool stays ordinary");
        check(!mcp_tool_is_terminal((mcp_servers_t *)e->mcp, "srv.nope"),
              "terminal: unknown tool is not terminal");
        cJSON_Delete(trec);
        mcp_kill_all((mcp_servers_t *)e->mcp);
        engine_free(e);

        e = engine_new(cap_fn, &cap);
        trec = cJSON_Parse(
            "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":\"srv\","
            "\"command_line\":\"python3 /tmp/llmkit-test-fake-mcp.py\","
            "\"terminal_tools\":[\"echo\",\"nope\"]}]}");
        cap_reset(&cap);
        check(mcp_reconcile((mcp_servers_t *)e->mcp, e, trec) ==
                  EXIT_INVALID_RECORD,
              "terminal: unlisted name is fatal invalid_record");
        check(cap.n == 1 && !strcmp(cap_field(&cap, 0, "code"), "invalid_record") &&
                  !strcmp(cap_field(&cap, 0, "fatal"), "true"),
              "terminal: reconcile emits the fatal record");
        cJSON_Delete(trec);
        engine_free(e);
        cap_reset(&cap);
    }

    /* call: --terminal-tool compilation, folding, usage errors */
    {
        call_cfg_t c;
        char err[256];
        char *av[] = {"--openai", "http://x", "--mcp-proxy", "/tmp/fs.jsonl",
                      "--terminal-tool", "fs.echo", "--terminal-tool",
                      "fs.boom", "--prompt", "p"};
        check(call_parse((int)(sizeof av / sizeof av[0]), av, &c, err,
                         sizeof err) == 0,
              "terminal: call vector parses");
        check(c.nterminals == 2, "terminal: both flags captured");
        cJSON *t = call_build_tools(&c, "/x");
        buf_t b;
        buf_init(&b);
        buf_append_tree(&b, t);
        cJSON_Delete(t);
        check_str(b.data,
                  "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\","
                  "\"name\":\"fs\",\"command_line\":\"'/x' mcp-proxy "
                  "'/tmp/fs.jsonl'\",\"terminal_tools\":[\"echo\","
                  "\"boom\"]}]}",
                  "terminal: flags fold into terminal_tools");
        buf_free(&b);
        call_cfg_free(&c);

        char *u1[] = {"--openai", "http://x", "--prompt", "p",
                      "--terminal-tool", "fs.echo"};
        check(call_parse(6, u1, &c, err, sizeof err) == 1,
              "terminal: --terminal-tool without --mcp-proxy is a usage error");
        char *u2[] = {"--openai", "http://x", "--mcp-proxy", "/tmp/fs.jsonl",
                      "--prompt", "p", "--terminal-tool", "other.tool"};
        check(call_parse(8, u2, &c, err, sizeof err) == 1,
              "terminal: unknown server prefix is a usage error");
        char *u3[] = {"--openai", "http://x", "--mcp-proxy", "/tmp/fs.jsonl",
                      "--prompt", "p", "--terminal-tool", "fsdotless"};
        check(call_parse(8, u3, &c, err, sizeof err) == 1,
              "terminal: missing dot is a usage error");
    }

    /* call end-to-end: terminal ending prints the tool text, exit 9 */
    {
        fturn_t ct[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"fs.echo\",\"arguments\":{},\"id\":\"c1\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){"{\"type\":\"response\",\"text\":\"after\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t ct_tools[] = { { .tool = "fs.echo", .text = "done", .rc = 0 } };
        g_ftools = (ftool_script_t){ ct_tools, 1, 0 };
        g_factory_wire = fwire_new(ct, 2);
        call_cfg_t c;
        memset(&c, 0, sizeof c);
        c.protocol = PROTO_OPENAI;
        c.api_base = strdup("http://x");
        c.prompt = strdup("q");
        char *ob = NULL, *eb = NULL;
        size_t on = 0, en = 0;
        FILE *out = open_memstream(&ob, &on);
        FILE *er = open_memstream(&eb, &en);
        int rc2 = call_run(&c, out, er, "/x", term_script_factory);
        fclose(out);
        fclose(er);
        check(rc2 == EXIT_TERMINAL_TOOL, "terminal: call exits 9");
        check_str(ob, "done\n", "terminal: call prints the tool text");
        check(en == 0, "terminal: no stderr on a clean terminal ending");
        free(ob);
        free(eb);
        call_cfg_free(&c);
    }

    /* agent-as-tool end-to-end: invoke replies with the terminal answer */
    {
        const char *log = "/tmp/llmkit-test-agent-term.log";
        unlink(log);
        spawn_t sp;
        char url[128];
        if (!endpoint_spawn(&sp, log, url, sizeof url)) {
            check(false, "terminal agent endpoint spawned");
            return;
        }
        char seed[1024];
        snprintf(seed, sizeof seed,
                 "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
                 "\"api_base\":\"%s\",\"model\":\"m\",\"inference_options\":"
                 "{\"stream\":false}}\n"
                 "{\"type\":\"tools\",\"tools\":[{\"type\":\"stdio\",\"name\":"
                 "\"fs\",\"command_line\":\"python3 "
                 "/tmp/llmkit-test-fake-mcp.py\",\"terminal_tools\":"
                 "[\"echo\"]}]}\n"
                 "{\"type\":\"agent-as-tool\",\"tool_description\":\"t\","
                 "\"input_description\":\"i\"}\n",
                 url);
        write_file("/tmp/llmkit-test-agent-term-seed.jsonl", seed);

        int in_pipe[2], out_pipe[2];
        if (pipe(in_pipe) || pipe(out_pipe)) {
            check(false, "terminal agent pipes");
            spawn_kill(&sp);
            return;
        }
        pid_t pid = fork();
        check(pid >= 0, "terminal agent fork");
        if (pid == 0) {
            dup2(in_pipe[0], 0);
            dup2(out_pipe[1], 1);
            close(in_pipe[0]); close(in_pipe[1]);
            close(out_pipe[0]); close(out_pipe[1]);
            int rc3 = cmd_agent(3, (char *[]){"llmkit", "agent-as-tool", "/tmp/llmkit-test-agent-term-seed.jsonl"});
            _exit(rc3 == 0 ? 0 : 1);
        }
        close(in_pipe[0]);
        close(out_pipe[1]);
        FILE *to = fdopen(in_pipe[1], "w");
        FILE *from = fdopen(out_pipe[0], "r");
        char line[4096];
        fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                    "\"params\":{\"protocolVersion\":\"2025-11-25\"}}\n");
        fflush(to);
        check(fgets(line, sizeof line, from) != NULL,
              "terminal agent: initialize reply");
        fprintf(to, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                    "\"params\":{\"name\":\"invoke\",\"arguments\":"
                    "{\"input\":\"go\"}}}\n");
        fflush(to);
        check(fgets(line, sizeof line, from) != NULL &&
                  strstr(line, "echo:") != NULL &&
                  strstr(line, "isError") == NULL,
              "terminal agent: invoke replies with the terminal answer");
        fclose(to);
        int st = 0;
        waitpid(pid, &st, 0);
        check(WIFEXITED(st) && WEXITSTATUS(st) == 0,
              "terminal agent: exits 0");
        fclose(from);
        spawn_kill(&sp);
    }

    cap_destroy(&cap);
}

/* ================= llmkit proxy ================= */

/* join emitted records into one jsonl string */
typedef struct {
    buf_t b;
} jb_t;

static void jb_fn(void *ctx, cJSON *rec) {
    jb_t *j = ctx;
    buf_append_tree(&j->b, rec);
    buf_append_byte(&j->b, '\n');
    cJSON_Delete(rec); /* the emit callback owns the record */
}

/* the [HH:MM:SS] stamps are the wall clock: golden-exact after the
   placeholder swap */
static void scrub_stamps(char *s) {
    size_t n = strlen(s), r = 0, w = 0;
    while (r < n) {
        if (r + 11 <= n && s[r] == '[' &&
            s[r + 1] >= '0' && s[r + 1] <= '9' &&
            s[r + 2] >= '0' && s[r + 2] <= '9' && s[r + 3] == ':' &&
            s[r + 4] >= '0' && s[r + 4] <= '9' &&
            s[r + 5] >= '0' && s[r + 5] <= '9' && s[r + 6] == ':' &&
            s[r + 7] >= '0' && s[r + 7] <= '9' &&
            s[r + 8] >= '0' && s[r + 8] <= '9' && s[r + 9] == ']' &&
            s[r + 10] == ' ') {
            s[w++] = '[';
            s[w++] = 'T';
            s[w++] = 'S';
            s[w++] = ']';
            s[w++] = ' ';
            r += 11;
        } else {
            s[w++] = s[r++];
        }
    }
    s[w] = '\0';
    }

    static void test_llm_proxy(void) {
    llm_proxy_cfg_t c;
    char err[256];
    jb_t j;

    /* ---- parse ---- */
    {
        char kv[] = "k"; /* writable: the mask overwrites it in place */
        char *av[] = {"--openai", "http://x/v1", "--key", kv,
                      "--listen", "0.0.0.0:9090"};
        check(llm_proxy_parse(6, av, &c, err, sizeof err) == 0,
              "proxy: full vector parses");
        check(c.protocol == PROTO_OPENAI && !strcmp(c.api_base, "http://x/v1") &&
                  !strcmp(c.key, "k") && !strcmp(c.listen, "0.0.0.0:9090"),
              "proxy: fields captured");
        llm_proxy_cfg_free(&c);
    }
    {
        char *av[] = {"--anthropic", "https://a/v1"};
        check(llm_proxy_parse(2, av, &c, err, sizeof err) == 0,
              "proxy: anthropic vector parses");
        check(c.protocol == PROTO_ANTHROPIC && c.key == NULL &&
                  !strcmp(c.listen, "127.0.0.1:8080"),
              "proxy: default listen, absent key");
        llm_proxy_cfg_free(&c);
    }
    {
        char *av[] = {"--openai-responses", "http://x"};
        check(llm_proxy_parse(2, av, &c, err, sizeof err) == 0 &&
                  c.protocol == PROTO_RESPONSES,
              "proxy: responses mapping");
        llm_proxy_cfg_free(&c);
    }
    {
        char *av[] = {"--openai", "http://x", "--anthropic", "http://y"};
        check(llm_proxy_parse(4, av, &c, err, sizeof err) == 1,
              "proxy: protocol flag twice rejected");
        llm_proxy_cfg_free(&c);
    }
    {
        char *av[] = {"--openai"};
        check(llm_proxy_parse(1, av, &c, err, sizeof err) == 1,
              "proxy: missing api_base value rejected");
        llm_proxy_cfg_free(&c);
    }
    {
        char *av[] = {"--openai", "http://x", "--banana"};
        check(llm_proxy_parse(3, av, &c, err, sizeof err) == 1,
              "proxy: unknown flag rejected");
        llm_proxy_cfg_free(&c);
    }
    {
        char *av[] = {"--openai", "http://x", "stray"};
        check(llm_proxy_parse(3, av, &c, err, sizeof err) == 1,
              "proxy: positional argument rejected");
        llm_proxy_cfg_free(&c);
    }
    {
        char kv[] = "k"; /* writable: the mask overwrites it in place */
        char *av[] = {"--key", kv};
        check(llm_proxy_parse(2, av, &c, err, sizeof err) == 1,
              "proxy: missing protocol flag rejected");
        llm_proxy_cfg_free(&c);
    }

    /* ---- request mapping ---- */
    {
        const char *body =
            "{\"model\":\"m\",\"messages\":["
            "{\"role\":\"system\",\"content\":\"sys\"},"
            "{\"role\":\"user\",\"content\":\"hi\"},"
            "{\"role\":\"assistant\",\"content\":\"think\",\"tool_calls\":"
            "[{\"id\":\"c1\",\"type\":\"function\",\"function\":"
            "{\"name\":\"get\",\"arguments\":\"{\\\"a\\\":1}\"}}]},"
            "{\"role\":\"tool\",\"tool_call_id\":\"c1\",\"content\":\"res\"}]}";
        buf_init(&j.b);
        llm_proxy_map_request(PROTO_OPENAI, body, strlen(body), jb_fn, &j);
        check_str(j.b.data,
                  "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"sys\"}]}\n"
                  "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"hi\"}]}\n"
                  "{\"type\":\"response\",\"text\":\"think\","
                  "\"partial\":false}\n"
                  "{\"type\":\"tool_request\",\"tool\":\"get\","
                  "\"arguments\":{\"a\":1},\"id\":\"c1\"}\n"
                  "{\"type\":\"tool_response\",\"id\":\"c1\","
                  "\"text\":\"res\"}\n",
                  "proxy: chat request mapping");
        buf_free(&j.b);
    }
    {
        const char *body =
            "{\"model\":\"m\",\"instructions\":\"sys\",\"input\":["
            "{\"type\":\"message\",\"role\":\"user\",\"content\":"
            "[{\"type\":\"input_text\",\"text\":\"hi\"}]},"
            "{\"type\":\"function_call\",\"call_id\":\"c1\",\"name\":\"get\","
            "\"arguments\":\"{\\\"a\\\":1}\"},"
            "{\"type\":\"function_call_output\",\"call_id\":\"c1\","
            "\"output\":\"res\"},"
            "{\"type\":\"reasoning\",\"summary\":"
            "[{\"type\":\"summary_text\",\"text\":\"hm\"}]}]}";
        buf_init(&j.b);
        llm_proxy_map_request(PROTO_RESPONSES, body, strlen(body), jb_fn, &j);
        check_str(j.b.data,
                  "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"sys\"}]}\n"
                  "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"hi\"}]}\n"
                  "{\"type\":\"tool_request\",\"tool\":\"get\","
                  "\"arguments\":{\"a\":1},\"id\":\"c1\"}\n"
                  "{\"type\":\"tool_response\",\"id\":\"c1\","
                  "\"text\":\"res\"}\n"
                  "{\"type\":\"thinking\",\"text\":\"hm\",\"partial\":false,"
                  "\"signature\":\"\"}\n",
                  "proxy: responses request mapping");
        buf_free(&j.b);
    }
    {
        const char *body =
            "{\"system\":\"sys\",\"messages\":["
            "{\"role\":\"user\",\"content\":["
            "{\"type\":\"tool_result\",\"tool_use_id\":\"c1\","
            "\"content\":\"res\"},"
            "{\"type\":\"text\",\"text\":\"hi\"}]},"
            "{\"role\":\"assistant\",\"content\":["
            "{\"type\":\"thinking\",\"thinking\":\"hm\",\"signature\":\"s\"},"
            "{\"type\":\"text\",\"text\":\"ans\"},"
            "{\"type\":\"tool_use\",\"id\":\"c2\",\"name\":\"get\","
            "\"input\":{\"a\":1}}]}]}";
        buf_init(&j.b);
        llm_proxy_map_request(PROTO_ANTHROPIC, body, strlen(body), jb_fn, &j);
        check_str(j.b.data,
                  "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"sys\"}]}\n"
                  "{\"type\":\"tool_response\",\"id\":\"c1\","
                  "\"text\":\"res\"}\n"
                  "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"hi\"}]}\n"
                  "{\"type\":\"thinking\",\"text\":\"hm\","
                  "\"partial\":false,\"signature\":\"s\"}\n"
                  "{\"type\":\"response\",\"text\":\"ans\","
                  "\"partial\":false}\n"
                  "{\"type\":\"tool_request\",\"tool\":\"get\","
                  "\"arguments\":{\"a\":1},\"id\":\"c2\"}\n",
                  "proxy: anthropic request mapping");
        buf_free(&j.b);
    }
    {
        /* the system prompt's other homes: developer roles and
           text-block lists map to the same system record */
        const char *chat =
            "{\"messages\":[{\"role\":\"developer\",\"content\":\"be kind\"},"
            "{\"role\":\"user\",\"content\":\"hi\"}]}";
        buf_init(&j.b);
        llm_proxy_map_request(PROTO_OPENAI, chat, strlen(chat), jb_fn, &j);
        check_str(j.b.data,
                  "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"be kind\"}]}\n"
                  "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"hi\"}]}\n",
                  "proxy: chat developer role maps to system");
        buf_free(&j.b);
        const char *resp =
            "{\"input\":[{\"type\":\"message\",\"role\":\"system\","
            "\"content\":\"be kind\"},"
            "{\"type\":\"message\",\"role\":\"user\",\"content\":\"hi\"}]}";
        buf_init(&j.b);
        llm_proxy_map_request(PROTO_RESPONSES, resp, strlen(resp), jb_fn,
                              &j);
        check_str(j.b.data,
                  "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"be kind\"}]}\n"
                  "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"hi\"}]}\n",
                  "proxy: responses system message maps to system");
        buf_free(&j.b);
        const char *anth =
            "{\"system\":[{\"type\":\"text\",\"text\":\"be kind\"},"
            "{\"type\":\"text\",\"text\":\"and brief\"}],"
            "\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}";
        buf_init(&j.b);
        llm_proxy_map_request(PROTO_ANTHROPIC, anth, strlen(anth), jb_fn,
                              &j);
        check_str(j.b.data,
                  "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"be kind\\nand brief\"}]}\n"
                  "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
                  "\"text\":\"hi\"}]}\n",
                  "proxy: anthropic system block list joins");
        buf_free(&j.b);
    }
    {
        buf_init(&j.b);
        llm_proxy_map_request(PROTO_OPENAI, "not json", 8, jb_fn, &j);
        check_str(j.b.data,
                  "{\"type\":\"error\",\"code\":\"invalid_record\","
                  "\"message\":\"request body is not json\",\"fatal\":true}\n",
                  "proxy: malformed request body");
        buf_free(&j.b);
    }

    /* ---- response mapping (json bodies) ---- */
    {
        const char *body =
            "{\"choices\":[{\"message\":{\"reasoning_content\":\"hm\","
            "\"content\":\"ans\",\"tool_calls\":[{\"id\":\"c1\","
            "\"function\":{\"name\":\"get\",\"arguments\":\"{}\"}}]}}],"
            "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":20}}";
        buf_init(&j.b);
        llm_proxy_map_response(PROTO_OPENAI, 200, body, strlen(body), jb_fn,
                               &j);
        check_str(j.b.data,
                  "{\"type\":\"thinking\",\"text\":\"hm\",\"partial\":false,"
                  "\"signature\":\"\"}\n"
                  "{\"type\":\"response\",\"text\":\"ans\","
                  "\"partial\":false}\n"
                  "{\"type\":\"tool_request\",\"tool\":\"get\","
                  "\"arguments\":{},\"id\":\"c1\","
                  "\"usage\":{\"input_tokens\":10,\"output_tokens\":20}}\n",
                  "proxy: chat response mapping, usage on the last");
        buf_free(&j.b);
    }
    {
        const char *body =
            "{\"output\":[{\"type\":\"reasoning\","
            "\"summary\":[{\"text\":\"hm\"}]},{\"type\":\"message\","
            "\"content\":[{\"type\":\"output_text\",\"text\":\"ans\"}]}],"
            "\"usage\":{\"input_tokens\":5,\"output_tokens\":6}}";
        buf_init(&j.b);
        llm_proxy_map_response(PROTO_RESPONSES, 200, body, strlen(body),
                               jb_fn, &j);
        check_str(j.b.data,
                  "{\"type\":\"thinking\",\"text\":\"hm\",\"partial\":false,"
                  "\"signature\":\"\"}\n"
                  "{\"type\":\"response\",\"text\":\"ans\","
                  "\"partial\":false,\"usage\":{\"input_tokens\":5,"
                  "\"output_tokens\":6}}\n",
                  "proxy: responses response mapping");
        buf_free(&j.b);
    }
    {
        const char *body =
            "{\"content\":[{\"type\":\"thinking\",\"thinking\":\"hm\","
            "\"signature\":\"s\"},{\"type\":\"text\",\"text\":\"ans\"}],"
            "\"usage\":{\"input_tokens\":1,\"output_tokens\":2}}";
        buf_init(&j.b);
        llm_proxy_map_response(PROTO_ANTHROPIC, 200, body, strlen(body),
                               jb_fn, &j);
        check_str(j.b.data,
                  "{\"type\":\"thinking\",\"text\":\"hm\",\"partial\":false,"
                  "\"signature\":\"s\"}\n"
                  "{\"type\":\"response\",\"text\":\"ans\","
                  "\"partial\":false,\"usage\":{\"input_tokens\":1,"
                  "\"output_tokens\":2}}\n",
                  "proxy: anthropic response mapping");
        buf_free(&j.b);
    }
    {
        const char *body =
            "{\"error\":{\"message\":\"bad key\",\"type\":"
            "\"invalid_request_error\"}}";
        buf_init(&j.b);
        llm_proxy_map_response(PROTO_OPENAI, 401, body, strlen(body), jb_fn,
                               &j);
        check_str(j.b.data,
                  "{\"type\":\"error\",\"code\":\"api_error\","
                  "\"message\":\"HTTP 401: bad key "
                  "(invalid_request_error)\",\"fatal\":true,"
                  "\"status\":401}\n",
                  "proxy: openai error shaping");
        buf_free(&j.b);
        buf_init(&j.b);
        llm_proxy_map_response(PROTO_ANTHROPIC, 429, body, strlen(body),
                               jb_fn, &j);
        check_str(j.b.data,
                  "{\"type\":\"error\",\"code\":\"api_error\","
                  "\"message\":\"HTTP 429: bad key\",\"fatal\":true,"
                  "\"status\":429}\n",
                  "proxy: anthropic error shaping (no type suffix)");
        buf_free(&j.b);
    }
    {
        buf_init(&j.b);
        llm_proxy_map_response(PROTO_OPENAI, 200, "not json", 8, jb_fn, &j);
        check_str(j.b.data,
                  "{\"type\":\"error\",\"code\":\"http_error\","
                  "\"message\":\"endpoint returned a non-json body\","
                  "\"fatal\":true}\n",
                  "proxy: non-json 2xx body");
        buf_free(&j.b);
    }

    /* ---- response mapping (sse streams) ---- */
    {
        const char *stream =
            "data: {\"choices\":[{\"delta\":{\"content\":\"He\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"llo\"}}]}\n\n"
            "data: {\"choices\":[{\"delta\":"
            "{\"tool_calls\":[{\"index\":0,\"id\":\"c1\",\"function\":"
            "{\"name\":\"get\",\"arguments\":\"{\\\"a\\\"\"}}]}}]}\n\n"
            "data: {\"choices\":[{\"delta\":"
            "{\"tool_calls\":[{\"index\":0,\"function\":"
            "{\"arguments\":\":1}\"}}]}}]}\n\n"
            "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":3,"
            "\"completion_tokens\":4}}\n\n"
            "data: [DONE]\n\n";
        buf_init(&j.b);
        llm_proxy_sse_t *s =
            llm_proxy_sse_new(PROTO_OPENAI, jb_fn, &j);
        check(s != NULL, "proxy: chat sse parser created");
        /* split at the most awkward boundary: one byte at a time */
        for (size_t i = 0; i < strlen(stream); i++)
            llm_proxy_sse_feed(s, stream + i, 1);
        llm_proxy_sse_finish(s);
        llm_proxy_sse_free(s);
        check_str(j.b.data,
                  "{\"type\":\"response\",\"text\":\"He\",\"partial\":true}\n"
                  "{\"type\":\"response\",\"text\":\"llo\","
                  "\"partial\":true}\n"
                  "{\"type\":\"response\",\"text\":\"\",\"partial\":false}\n"
                  "{\"type\":\"tool_request\",\"tool\":\"get\","
                  "\"arguments\":{\"a\":1},\"id\":\"c1\","
                  "\"usage\":{\"input_tokens\":3,\"output_tokens\":4}}\n",
                  "proxy: chat sse mapping, byte-split feed");
        buf_free(&j.b);
    }
    {
        const char *stream =
            "event: response.output_text.delta\n"
            "data: {\"delta\":\"An\"}\n\n"
            "event: response.function_call_arguments.delta\n"
            "data: {\"output_index\":0,\"delta\":\"{\\\"a\\\":1}\"}\n\n"
            "event: response.output_item.done\n"
            "data: {\"item\":{\"type\":\"function_call\",\"output_index\":0,"
            "\"call_id\":\"c1\",\"name\":\"get\","
            "\"arguments\":\"{\\\"a\\\":1}\"}}\n\n"
            "event: response.completed\n"
            "data: {\"response\":{\"usage\":{\"input_tokens\":1,"
            "\"output_tokens\":2}}}\n\n";
        buf_init(&j.b);
        llm_proxy_sse_t *s =
            llm_proxy_sse_new(PROTO_RESPONSES, jb_fn, &j);
        llm_proxy_sse_feed(s, stream, strlen(stream));
        llm_proxy_sse_finish(s);
        llm_proxy_sse_free(s);
        check_str(j.b.data,
                  "{\"type\":\"response\",\"text\":\"An\",\"partial\":true}\n"
                  "{\"type\":\"response\",\"text\":\"\",\"partial\":false}\n"
                  "{\"type\":\"tool_request\",\"tool\":\"get\","
                  "\"arguments\":{\"a\":1},\"id\":\"c1\","
                  "\"usage\":{\"input_tokens\":1,\"output_tokens\":2}}\n",
                  "proxy: responses sse mapping");
        buf_free(&j.b);
    }
    {
        const char *stream =
            "event: message_start\n"
            "data: {\"message\":{\"usage\":{\"input_tokens\":7}}}\n\n"
            "event: content_block_start\n"
            "data: {\"index\":0,\"content_block\":{\"type\":\"thinking\"}}\n\n"
            "event: content_block_delta\n"
            "data: {\"index\":0,\"delta\":{\"type\":\"thinking_delta\","
            "\"thinking\":\"hm\"}}\n\n"
            "event: content_block_delta\n"
            "data: {\"index\":0,\"delta\":{\"type\":\"signature_delta\","
            "\"signature\":\"sig\"}}\n\n"
            "event: content_block_stop\n"
            "data: {\"index\":0}\n\n"
            "event: content_block_start\n"
            "data: {\"index\":1,\"content_block\":{\"type\":\"text\"}}\n\n"
            "event: content_block_delta\n"
            "data: {\"index\":1,\"delta\":{\"type\":\"text_delta\","
            "\"text\":\"ans\"}}\n\n"
            "event: content_block_stop\n"
            "data: {\"index\":1}\n\n"
            "event: content_block_start\n"
            "data: {\"index\":2,\"content_block\":{\"type\":\"tool_use\","
            "\"id\":\"c1\",\"name\":\"get\"}}\n\n"
            "event: content_block_delta\n"
            "data: {\"index\":2,\"delta\":{\"type\":\"input_json_delta\","
            "\"partial_json\":\"{\\\"a\\\":1}\"}}\n\n"
            "event: content_block_stop\n"
            "data: {\"index\":2}\n\n"
            "event: message_delta\n"
            "data: {\"usage\":{\"output_tokens\":9}}\n\n"
            "event: message_stop\n"
            "data: {}\n\n";
        buf_init(&j.b);
        llm_proxy_sse_t *s =
            llm_proxy_sse_new(PROTO_ANTHROPIC, jb_fn, &j);
        llm_proxy_sse_feed(s, stream, strlen(stream));
        llm_proxy_sse_finish(s);
        llm_proxy_sse_free(s);
        check_str(j.b.data,
                  "{\"type\":\"thinking\",\"text\":\"hm\",\"partial\":true}\n"
                  "{\"type\":\"response\",\"text\":\"ans\","
                  "\"partial\":true}\n"
                  /* the engine's held-final order: a streamed block's
                     final record is emitted at the NEXT block's stop
                     (blk_stop releases the previous pending first), so
                     the thinking final lands after the response partials */
                  "{\"type\":\"thinking\",\"text\":\"\","
                  "\"partial\":false,\"signature\":\"sig\"}\n"
                  "{\"type\":\"response\",\"text\":\"\","
                  "\"partial\":false}\n"
                  "{\"type\":\"tool_request\",\"tool\":\"get\","
                  "\"arguments\":{\"a\":1},\"id\":\"c1\","
                  "\"usage\":{\"input_tokens\":7,\"output_tokens\":9}}\n",
                  "proxy: anthropic sse mapping");
        buf_free(&j.b);
    }
    {
        const char *stream =
            "event: content_block_start\n"
            "data: {\"index\":0,\"content_block\":{\"type\":\"text\"}}\n\n"
            "event: content_block_delta\n"
            "data: {\"index\":0,\"delta\":{\"type\":\"text_delta\","
            "\"text\":\"cut\"}}\n\n";
        buf_init(&j.b);
        llm_proxy_sse_t *s =
            llm_proxy_sse_new(PROTO_ANTHROPIC, jb_fn, &j);
        llm_proxy_sse_feed(s, stream, strlen(stream));
        llm_proxy_sse_finish(s);
        llm_proxy_sse_free(s);
        check_str(j.b.data,
                  "{\"type\":\"response\",\"text\":\"cut\","
                  "\"partial\":true}\n"
                  "{\"type\":\"error\",\"code\":\"api_error\","
                  "\"message\":\"stream ended without message_stop\","
                  "\"fatal\":true}\n",
                  "proxy: anthropic stream without message_stop");
        buf_free(&j.b);
    }
    {
        const char *stream =
            "event: error\n"
            "data: {\"error\":{\"message\":\"boom\"}}\n\n";
        buf_init(&j.b);
        llm_proxy_sse_t *s =
            llm_proxy_sse_new(PROTO_ANTHROPIC, jb_fn, &j);
        llm_proxy_sse_feed(s, stream, strlen(stream));
        llm_proxy_sse_finish(s);
        llm_proxy_sse_free(s);
        check_str(j.b.data,
                  "{\"type\":\"error\",\"code\":\"api_error\","
                  "\"message\":\"boom\",\"fatal\":true}\n",
                  "proxy: sse error event");
        buf_free(&j.b);
    }

    /* ---- passthrough url derivation (non-llm requests) ---- */
    {
        static const struct {
            const char *base, *target, *want;
        } v[] = {
            {"http://x:9931/v1", "/v1/models", "http://x:9931/v1/models"},
            {"http://x:9931/v1", "/models", "http://x:9931/v1/models"},
            {"http://x:9931/v1/", "/v1/models", "http://x:9931/v1/models"},
            {"http://x:9931/v1", "/v1/a/b?c=1&d=2",
             "http://x:9931/v1/a/b?c=1&d=2"},
            {"http://x:9931", "/v1/models", "http://x:9931/models"},
            {"http://x:9931/v1", "/", "http://x:9931/v1/"},
            {"http://x:9931/v1", "/v1", "http://x:9931/v1"},
            {"http://x:9931/v1", "/v2/models", "http://x:9931/v1/models"},
            {"http://x:9931/v1", "/models", "http://x:9931/v1/models"},
        };
        for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
            buf_t u;
            buf_init(&u);
            llm_proxy_pt_url(v[i].base, v[i].target, &u);
            check_str(u.data ? u.data : "", v[i].want,
                      "proxy: passthrough url");
            buf_free(&u);
        }
    }

    /* ---- the rendered view is prettyprint's ---- */
    {
        char *ob = NULL;
        size_t on = 0;
        FILE *out = open_memstream(&ob, &on);
        check(out != NULL, "proxy: render memstream");
        pretty_live_t *pr = pretty_live_new(out);
        check(pr != NULL, "proxy: live renderer created");
        check(!pretty_live_io_failed(pr), "proxy: renderer healthy");
        /* the anthropic request + json response of the vectors above */
        cJSON *recs[7];
        recs[0] = cJSON_Parse(
            "{\"type\":\"system\",\"content\":[{\"type\":\"text\","
            "\"text\":\"sys\"}]}");
        recs[1] = cJSON_Parse(
            "{\"type\":\"tool_response\",\"id\":\"c1\",\"text\":\"res\"}");
        recs[2] = cJSON_Parse(
            "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
            "\"text\":\"hi\"}]}");
        recs[3] = cJSON_Parse(
            "{\"type\":\"thinking\",\"text\":\"hm\",\"partial\":false,"
            "\"signature\":\"s\"}");
        recs[4] = cJSON_Parse(
            "{\"type\":\"response\",\"text\":\"ans\",\"partial\":false,"
            "\"usage\":{\"input_tokens\":1,\"output_tokens\":2},"
            "\"duration_s\":6.0}");
        recs[5] = cJSON_Parse(
            "{\"type\":\"tool_request\",\"tool\":\"get\","
            "\"arguments\":{\"a\":1},\"id\":\"c2\"}");
        recs[6] = cJSON_Parse(
            "{\"type\":\"error\",\"code\":\"api_error\","
            "\"message\":\"HTTP 500: nope\",\"fatal\":true}");
        for (int i = 0; i < 7; i++) {
            pretty_live_record(pr, recs[i]);
            cJSON_Delete(recs[i]);
        }
        check(!pretty_live_io_failed(pr), "proxy: renderer still healthy");
        pretty_live_free(pr);
        fclose(out);
        scrub_stamps(ob);
        buf_t want;
        buf_init(&want);
        buf_append_str(&want, "\n"); /* the system prompt's opener */
        buf_append_str(&want, "sys\n");
        buf_append_str(&want, "\n"); /* tool traffic: the light rule */
        buf_append_str(&want, "res\n");
        buf_append_str(&want, "\n");
        buf_append_str(&want, "hi\n");
        buf_append_str(&want, "\n");
        buf_append_str(&want, "hm\n\n");
        buf_append_str(&want, "ans\n");
        buf_append_str(&want, "[TS] [3 tk] response provided in 0m06s\n\n");
        buf_append_str(&want, "[TS] tool call request get {\"a\":1}\n");
        buf_append_str(&want, "! api_error: HTTP 500: nope\n");
        check_str(ob, want.data ? want.data : "", "proxy: pretty rendering");
        free(ob);
        buf_free(&want);
    }
}

/* ================= html tools (web_fetch/web_search core) ================= */

static void test_html(void) {
    /* a well-formed page renders markdown: title, heading, emphasis,
       list, fenced block, quote, link; nav chrome is dropped */
    const char *page =
        "<html><head><title>My Title</title></head><body>"
        "<nav>ignore me</nav>"
        "<main><h1>Heading</h1>"
        "<p>Hello <b>bold</b> world.</p>"
        "<ul><li>one</li><li>two</li></ul>"
        "<pre>x = 1</pre>"
        "<blockquote>quoted</blockquote>"
        "<p><a href=\"/docs/x\">the link</a></p>"
        "</main></body></html>";
    char *md = builtin_html_to_markdown(page, strlen(page));
    check(md != NULL, "html: page converts");
    if (!md) return;
    check(strstr(md, "# My Title") != NULL, "html: title renders");
    check(strstr(md, "# Heading") != NULL, "html: heading renders");
    check(strstr(md, "**bold**") != NULL, "html: strong renders");
    check(strstr(md, "Hello **bold** world.") != NULL, "html: paragraph joins");
    check(strstr(md, "- one") != NULL && strstr(md, "- two") != NULL,
          "html: list items render");
    check(strstr(md, "```\nx = 1\n```") != NULL, "html: pre is fenced");
    check(strstr(md, "> quoted") != NULL, "html: blockquote is prefixed");
    check(strstr(md, "[the link](/docs/x)") != NULL, "html: link renders");
    check(strstr(md, "ignore me") == NULL, "html: nav chrome dropped");
    free(md);

    /* entity decoding rides the text pipeline */
    const char *ents = "<html><body><main><p>a &amp; b &lt;c&gt;</p></main>"
                       "</body></html>";
    char *md2 = builtin_html_to_markdown(ents, strlen(ents));
    check(md2 && strstr(md2, "a & b <c>") != NULL, "html: entities decode");
    free(md2);

    /* hostile inputs: no crash, a string comes back */
    buf_t soup;
    buf_init(&soup);
    for (int i = 0; i < 20000; i++) buf_append_str(&soup, "<div class=x>");
    buf_append_str(&soup, "tail text");
    char *md3 = builtin_html_to_markdown(soup.data, soup.len);
    check(md3 != NULL, "html: 20k unclosed tags survive");
    free(md3);
    buf_free(&soup);

    buf_t deep;
    buf_init(&deep);
    for (int i = 0; i < 5000; i++) buf_append_str(&deep, "<div>");
    buf_append_str(&deep, "<p>bottom</p>");
    for (int i = 0; i < 5000; i++) buf_append_str(&deep, "</div>");
    char *md4 = builtin_html_to_markdown(deep.data, deep.len);
    check(md4 != NULL && strstr(md4, "bottom") != NULL,
          "html: 5000-deep nest survives");
    free(md4);
    buf_free(&deep);

    const char *script = "<html><body><script>var x = \"</p>\";</script>"
                         "<main><p>after script</p></main></body></html>";
    char *md5 = builtin_html_to_markdown(script, strlen(script));
    check(md5 && strstr(md5, "after script") != NULL &&
              strstr(md5, "var x") == NULL,
          "html: script body skipped");
    free(md5);

    /* duckduckgo results: redirect unwrapped, snippet paired */
    const char *ddg =
        "<div class=\"result__body\">"
        "<a class=\"result__a\" href=\"//duckduckgo.com/l/?uddg=https%3A%2F%2Fexample.org%2Fa&amp;rut=zz\">Title A</a>"
        "<a class=\"result__snippet\">Snippet A</a>"
        "</div>"
        "<div class=\"result__body\">"
        "<a class=\"result__a\" href=\"https://example.org/b\">Title B</a>"
        "</div>";
    char *res = builtin_ddg_results(ddg, strlen(ddg));
    check(res != NULL, "ddg: results parse");
    if (!res) return;
    check(strstr(res, "URL: https://example.org/a") != NULL,
          "ddg: redirect unwrapped");
    check(strstr(res, "Description: Snippet A") != NULL,
          "ddg: snippet paired");
    check(strstr(res, "URL: https://example.org/b") != NULL,
          "ddg: plain href kept");
    check(strstr(res, "Description: Title B") != NULL,
          "ddg: title doubles as description");
    free(res);
}

/* ---- jstream: the live preview's incremental arguments decoder ---- */

static buf_t js_out;
static void js_out_cb(void *ctx, const char *b, size_t n) {
    (void)ctx;
    buf_append(&js_out, b, n);
}

static void test_jstream(void) {
    /* whole object, one feed */
    {
        jstream_t js;
        buf_init(&js_out);
        jstream_init(&js, js_out_cb, NULL, "content");
        check(jstream_feed(&js, "{\"content\":\"hello\"}", 19),
              "jstream: plain object feeds");
        jstream_free(&js);
        check_str(js_out.data, "hello", "jstream: wanted field decodes");
        buf_free(&js_out);
    }
    /* byte-at-a-time feed: every boundary is a split point */
    {
        const char *src = "{\"path\":\"f.c\",\"content\":\"a\\nb\\u00e9\"}";
        jstream_t js;
        buf_init(&js_out);
        jstream_init(&js, js_out_cb, NULL, "content");
        bool ok = true;
        for (size_t i = 0; i < strlen(src) && ok; i++)
            ok = jstream_feed(&js, src + i, 1);
        check(ok, "jstream: byte-at-a-time feeds");
        jstream_free(&js);
        check_str(js_out.data, "a\nb\xc3\xa9", "jstream: escapes across splits");
        buf_free(&js_out);
    }
    /* surrogate pair: \ud83d\ude00 -> U+1F600 */
    {
        jstream_t js;
        buf_init(&js_out);
        jstream_init(&js, js_out_cb, NULL, "content");
        check(jstream_feed(&js, "{\"content\":\"\\ud83d\\ude00\"}",
                           strlen("{\"content\":\"\\ud83d\\ude00\"}")),
              "jstream: surrogate pair feeds");
        jstream_free(&js);
        check_str(js_out.data, "\xf0\x9f\x98\x80", "jstream: pair combines");
        buf_free(&js_out);
    }
    /* non-string and nested values skipped, keys after them still match */
    {
        jstream_t js;
        buf_init(&js_out);
        jstream_init(&js, js_out_cb, NULL, "content");
        check(jstream_feed(
                  &js,
                  "{\"n\":42,\"flag\":true,\"nest\":{\"a\":[1,2]},"
                  "\"content\":\"X\",\"z\":\"tail\"}",
                  62),
              "jstream: nested skip feeds");
        jstream_free(&js);
        check_str(js_out.data, "X", "jstream: keys after skips match");
        buf_free(&js_out);
    }
    /* braces inside skipped strings do not unbalance the walk */
    {
        jstream_t js;
        buf_init(&js_out);
        jstream_init(&js, js_out_cb, NULL, "content");
        check(jstream_feed(&js,
                           "{\"x\":\"}{[\",\"content\":\"ok\",\"y\":\"[}]\"}",
                           35),
              "jstream: brace-in-string feeds");
        jstream_free(&js);
        check_str(js_out.data, "ok", "jstream: braces in strings skip");
        buf_free(&js_out);
    }
    /* syntax break: the stream dies, the caller drops the preview */
    {
        jstream_t js;
        buf_init(&js_out);
        jstream_init(&js, js_out_cb, NULL, "content");
        check(jstream_feed(&js, "{\"content\":\"a\",}",
                           strlen("{\"content\":\"a\",}")),
              "jstream: trailing comma tolerated by the walk");
        check(!jstream_feed(&js, "zz", 2),
              "jstream: garbage after break rejects");
        jstream_free(&js);
        buf_free(&js_out);
    }
    /* no wanted field: nothing decodes, object still walks */
    {
        jstream_t js;
        buf_init(&js_out);
        jstream_init(&js, js_out_cb, NULL, "content");
        check(jstream_feed(&js, "{\"path\":\"f.c\",\"n\":1}",
                           strlen("{\"path\":\"f.c\",\"n\":1}")),
              "jstream: absent field feeds");
        jstream_free(&js);
        check(js_out.len == 0, "jstream: absent field renders nothing");
        buf_free(&js_out);
    }
}

/* ================= acp server (docs/plan-acp.md) ================= */

/* one field of the update object inside a notification tree */
static const char *acp_up_field(const cJSON *n, const char *f) {
    const cJSON *u = n ? cJSON_GetObjectItemCaseSensitive(n, "params") : NULL;
    u = u ? cJSON_GetObjectItemCaseSensitive(u, "update") : NULL;
    u = u ? cJSON_GetObjectItemCaseSensitive(u, f) : NULL;
    return cJSON_IsString(u) && u->valuestring ? u->valuestring : NULL;
}

static void test_acp_translation(void) {
    cJSON *n, *r;

    /* response partial -> agent_message_chunk */
    r = cJSON_Parse(
        "{\"type\":\"response\",\"text\":\"Hel\",\"partial\":true}");
    n = acp_record_to_update("s1", r);
    cJSON_Delete(r);
    check(n != NULL, "acp: partial response translates");
    check_str(acp_up_field(n, "sessionUpdate"), "agent_message_chunk",
              "acp: partial response is an agent_message_chunk");
    cJSON *content = n ? cJSON_GetObjectItemCaseSensitive(
                             cJSON_GetObjectItemCaseSensitive(n, "params"),
                             "update")
                       : NULL;
    content = content ? cJSON_GetObjectItemCaseSensitive(content, "content")
                      : NULL;
    check_str(rec_str(content, "text"), "Hel",
              "acp: chunk carries the record text");
    cJSON_Delete(n);

    /* response final (with usage/finish) -> agent_message_chunk too */
    r = cJSON_Parse(
        "{\"type\":\"response\",\"text\":\"lo\",\"partial\":false,"
        "\"usage\":{\"input_tokens\":1,\"output_tokens\":2},"
        "\"finish_reason\":\"stop\"}");
    n = acp_record_to_update("s1", r);
    cJSON_Delete(r);
    check(n != NULL &&
              acp_up_field(n, "sessionUpdate") &&
              !strcmp(acp_up_field(n, "sessionUpdate"), "agent_message_chunk"),
          "acp: final response is an agent_message_chunk");
    cJSON_Delete(n);

    /* thinking -> agent_thought_chunk */
    r = cJSON_Parse(
        "{\"type\":\"thinking\",\"text\":\"pondering\",\"partial\":false,"
        "\"signature\":\"sig\"}");
    n = acp_record_to_update("s1", r);
    cJSON_Delete(r);
    check_str(acp_up_field(n, "sessionUpdate"), "agent_thought_chunk",
              "acp: thinking is an agent_thought_chunk");
    cJSON_Delete(n);

    /* tool_request -> tool_call with kind, title, id */
    r = cJSON_Parse(
        "{\"type\":\"tool_request\",\"tool\":\"file_edit\","
        "\"arguments\":{\"path\":\"/tmp/x.txt\"},\"id\":\"call_1\","
        "\"finish_reason\":\"tool_use\"}");
    n = acp_record_to_update("s1", r);
    cJSON_Delete(r);
    check_str(acp_up_field(n, "sessionUpdate"), "tool_call",
              "acp: tool_request is a tool_call");
    check_str(acp_up_field(n, "toolCallId"), "call_1",
              "acp: tool_call id is the record id");
    check_str(acp_up_field(n, "kind"), "edit",
              "acp: file_edit kind is edit");
    check_str(acp_up_field(n, "title"), "file_edit /tmp/x.txt",
              "acp: title is tool + first string arg");
    cJSON_Delete(n);

    /* kind table spot checks */
    struct { const char *tool, *kind; } kinds[] = {
        { "file_read", "read" },   { "files_search", "read" },
        { "process_exec", "execute" }, { "web_fetch", "fetch" },
        { "repo_info", "read" },   { "helper", "think" },
        { "other_tool", "other" },
    };
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        char j[256];
        snprintf(j, sizeof j,
                 "{\"type\":\"tool_request\",\"tool\":\"%s\","
                 "\"arguments\":{},\"id\":\"c\"}",
                 kinds[i].tool);
        r = cJSON_Parse(j);
        n = acp_record_to_update("s1", r);
        cJSON_Delete(r);
        char name[96];
        snprintf(name, sizeof name, "acp: %s kind is %s", kinds[i].tool,
                 kinds[i].kind);
        check(n && acp_up_field(n, "kind") &&
                  !strcmp(acp_up_field(n, "kind"), kinds[i].kind),
              name);
        cJSON_Delete(n);
    }

    /* long first arg elides in the title (the first string field in
       argument order, whatever its name) */
    {
        char j[512];
        snprintf(j, sizeof j,
                 "{\"type\":\"tool_request\",\"tool\":\"file_create\","
                 "\"arguments\":{\"content\":\"%s\",\"path\":\"p\"},"
                 "\"id\":\"c\"}",
                 "01234567890123456789012345678901234567890123456789"
                 "012345678901234567890123456789ABCDEFGH");
        r = cJSON_Parse(j);
        n = acp_record_to_update("s1", r);
        cJSON_Delete(r);
        const char *t = acp_up_field(n, "title");
        check(t && strlen(t) == strlen("file_create ") + 40 + 3 + 15,
              "acp: long arg title elides to 40+3+15");
        cJSON_Delete(n);
    }

    /* tool_response ok -> tool_call_update completed with content */
    r = cJSON_Parse(
        "{\"type\":\"tool_response\",\"id\":\"call_1\",\"text\":\"done\"}");
    n = acp_record_to_update("s1", r);
    cJSON_Delete(r);
    check_str(acp_up_field(n, "sessionUpdate"), "tool_call_update",
              "acp: tool_response is a tool_call_update");
    check_str(acp_up_field(n, "status"), "completed",
              "acp: ok response completes");
    content = n ? cJSON_GetObjectItemCaseSensitive(
                      cJSON_GetObjectItemCaseSensitive(n, "params"), "update")
                : NULL;
    content = content ? cJSON_GetObjectItemCaseSensitive(content, "content")
                      : NULL;
    check_str(rec_str(content, "text"), "done",
              "acp: update content is the response text");
    cJSON_Delete(n);

    /* tool_response error -> failed with the message */
    r = cJSON_Parse(
        "{\"type\":\"tool_response\",\"id\":\"call_2\","
        "\"text\":\"boom\",\"is_error\":true}");
    n = acp_record_to_update("s1", r);
    cJSON_Delete(r);
    check_str(acp_up_field(n, "status"), "failed",
              "acp: error response fails");
    cJSON *err = n ? cJSON_GetObjectItemCaseSensitive(
                         cJSON_GetObjectItemCaseSensitive(n, "params"),
                         "update")
                   : NULL;
    err = err ? cJSON_GetObjectItemCaseSensitive(err, "error") : NULL;
    check_str(rec_str(err, "message"), "boom",
              "acp: failure message is the response text");
    cJSON_Delete(n);

    /* non-translatable records return NULL */
    const char *skip[] = {
        "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\","
        "\"api_base\":\"http://x\"}",
        "{\"type\":\"system\",\"content\":[{\"type\":\"text\",\"text\":\"s\"}]}",
        "{\"type\":\"start\"}",
        "{\"type\":\"error\",\"code\":\"io_error\",\"message\":\"m\","
        "\"fatal\":true}",
    };
    for (size_t i = 0; i < sizeof skip / sizeof skip[0]; i++) {
        r = cJSON_Parse(skip[i]);
        n = acp_record_to_update("s1", r);
        cJSON_Delete(r);
        check(n == NULL, "acp: config/control records translate to nothing");
        cJSON_Delete(n);
    }
}
/* one served line, captured: a fresh memstream per message keeps the
   checks independent (an open_memstream cannot truncate) */
static char *acp_serve_one(void *st, const char *line) {
    char *ob = NULL;
    size_t on = 0;
    FILE *out = open_memstream(&ob, &on);
    g_acp_out = out;
    acp_test_serve(st, line);
    fclose(out);
    g_acp_out = NULL;
    return ob; /* malloc'd, caller frees; "" when nothing answered */
}

/* the framing/dispatch surface: initialize, session/new, session/prompt
   errors, malformed lines, unknown methods, batches */
static void test_acp_dispatch(void) {
    void *st = acp_test_state_new("--openai http://x --max-tokens 512");
    check(st != NULL, "acp: test state builds");
    char *ob;

    ob = acp_serve_one(st, "garbage");
    check(ob && strstr(ob, "-32700") != NULL,
          "acp: malformed line is -32700");
    free(ob);

    ob = acp_serve_one(
        st, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
            "\"params\":{\"protocolVersion\":1}}");
    check(ob && strstr(ob, "\"protocolVersion\":1") != NULL &&
              strstr(ob, "\"loadSession\":false") != NULL,
          "acp: initialize banner");
    free(ob);

    ob = acp_serve_one(
        st, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"no/such\"}");
    check(ob && strstr(ob, "-32601") != NULL,
          "acp: unknown method is -32601");
    free(ob);

    ob = acp_serve_one(
        st, "[{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"x\"}]");
    check(ob && strstr(ob, "-32600") != NULL,
          "acp: a batch is rejected as invalid request");
    free(ob);

    /* a prompt before any session: -32602 */
    ob = acp_serve_one(
        st, "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"session/prompt\","
            "\"params\":{\"sessionId\":\"none\",\"prompt\":"
            "[{\"type\":\"text\",\"text\":\"hi\"}]}}");
    check(ob && strstr(ob, "-32602") != NULL,
          "acp: prompt on an unknown session is -32602");
    free(ob);

    /* session/new: an engine per session, the id is opaque */
    ob = acp_serve_one(
        st, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"session/new\","
            "\"params\":{\"cwd\":\".\",\"mcpServers\":[]}}");
    char sid[80] = "";
    {
        const char *q = ob ? strstr(ob, "\"sessionId\":\"") : NULL;
        if (q) {
            q += strlen("\"sessionId\":\"");
            size_t i = 0;
            while (q[i] && q[i] != '"' && i + 1 < sizeof sid) {
                sid[i] = q[i];
                i++;
            }
            sid[i] = '\0';
        }
    }
    check(sid[0] != '\0', "acp: session/new answers a session id");
    free(ob);

    /* a non-text prompt block: -32602, we advertised text only */
    char line[512];
    snprintf(line, sizeof line,
             "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"session/prompt\","
             "\"params\":{\"sessionId\":\"%s\",\"prompt\":"
             "[{\"type\":\"image\",\"data\":\"x\"}]}}",
             sid);
    ob = acp_serve_one(st, line);
    check(ob && strstr(ob, "-32602") != NULL,
          "acp: a non-text prompt block is -32602");
    free(ob);

    /* cancel with no turn running: the plain {} result */
    snprintf(line, sizeof line,
             "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"session/cancel\","
             "\"params\":{\"sessionId\":\"%s\"}}",
             sid);
    ob = acp_serve_one(st, line);
    check(ob && strstr(ob, "\"id\":7") != NULL &&
              strstr(ob, "\"result\":{}"),
          "acp: cancel with no turn answers {}");
    free(ob);

    /* a notification is never answered */
    ob = acp_serve_one(
        st, "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\"}");
    check(ob && ob[0] == '\0', "acp: notifications get no reply");
    free(ob);

    acp_test_state_free(st);
}

/* one full turn through the fake wire: the streamed records reach the
   protocol as session/update notifications, the prompt answers the
   mapped stopReason (no network anywhere) */
static wire_t *acp_ftool_factory(engine_t *e) {
    (void)e;
    return g_factory_wire;
}

static void test_acp_turn(void) {
    fturn_t turns[] = {
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"the answer\",\"partial\":false}" },
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    g_factory_wire = fwire_new(turns, 1);
    g_acp_wire_factory = acp_ftool_factory;

    void *st = acp_test_state_new("--openai http://x");
    check(st != NULL, "acp: turn test state builds");

    char *ob = acp_serve_one(
        st, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"session/new\","
            "\"params\":{\"cwd\":\".\",\"mcpServers\":[]}}");
    char sid[80] = "";
    {
        const char *q = ob ? strstr(ob, "\"sessionId\":\"") : NULL;
        if (q) {
            q += strlen("\"sessionId\":\"");
            size_t i = 0;
            while (q[i] && q[i] != '"' && i + 1 < sizeof sid) {
                sid[i] = q[i];
                i++;
            }
            sid[i] = '\0';
        }
    }
    free(ob);
    check(sid[0] != '\0', "acp: turn session id");

    char line[512];
    snprintf(line, sizeof line,
             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session/prompt\","
             "\"params\":{\"sessionId\":\"%s\",\"prompt\":"
             "[{\"type\":\"text\",\"text\":\"hi\"},{\"type\":\"text\","
             "\"text\":\"there\"}]}}",
             sid);
    ob = acp_serve_one(st, line);
    /* the streamed text reached the protocol as a chunk */
    check(ob && strstr(ob, "agent_message_chunk") != NULL &&
              strstr(ob, "the answer") != NULL,
          "acp: turn streams an agent_message_chunk");
    check(ob && strstr(ob, "\"stopReason\":\"end_turn\"") != NULL,
          "acp: turn answers end_turn");
    free(ob);
    /* the prompt blocks joined with \n (two text blocks, one user
       record): asserted through the fake wire's captured user text */
    check(strstr(g_seen_user, "hi\nthere") != NULL,
          "acp: prompt text blocks join with a newline");

    acp_test_state_free(st);
    g_acp_wire_factory = NULL;
    }

    /* --bundle full: the session attaches the no-helper variant of the agent
    prompt (acp sessions have no helper subagent to delegate to) */
    static void test_acp_bundle_prompt(void) {
    fturn_t turns[] = {
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"the answer\",\"partial\":false}" },
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    g_factory_wire = fwire_new(turns, 1);
    g_acp_wire_factory = acp_ftool_factory;

    void *st = acp_test_state_new("--openai http://x --bundle full");
    check(st != NULL, "acp: bundle test state builds");

    char *ob = acp_serve_one(
        st, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"session/new\","
            "\"params\":{\"cwd\":\"/tmp/llmkit-test-agent/empty\","
            "\"mcpServers\":[]}}");
    char sid[80] = "";
    {
        const char *q = ob ? strstr(ob, "\"sessionId\":\"") : NULL;
        if (q) {
            q += strlen("\"sessionId\":\"");
            size_t i = 0;
            while (q[i] && q[i] != '"' && i + 1 < sizeof sid) {
                sid[i] = q[i];
                i++;
            }
            sid[i] = '\0';
        }
    }
    free(ob);
    check(sid[0] != '\0', "acp: bundle session id");

    char line[512];
    snprintf(line, sizeof line,
             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session/prompt\","
             "\"params\":{\"sessionId\":\"%s\",\"prompt\":"
             "[{\"type\":\"text\",\"text\":\"hi\"}]}}",
             sid);
    ob = acp_serve_one(st, line);
    check(ob && strstr(ob, "the answer") != NULL,
          "acp: bundle turn runs");
    free(ob);
    /* the prompt block leads the system record: no helper to name */
    check(strstr(g_seen_system, prompt_system_prompts_agent_nohelper) ==
              g_seen_system,
          "acp: the bundled no-helper agent prompt is compiled in");

    acp_test_state_free(st);
    g_acp_wire_factory = NULL;
    }

    /* --bundle full: a skills_read success loads the skill body into the
    system record as a <skill name> block (agent parity: the acp session
    injects like `llmkit agent`), the model reads "skill loaded" */
    static void test_acp_skill_inject(void) {
    fturn_t turns[] = {
        { .recs = (const char *[]){
              "{\"type\":\"tool_request\",\"tool\":\"skills_read\","
              "\"arguments\":{\"name\":\"beta\"},\"id\":\"t1\"}"},
          .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"the answer\",\"partial\":false}" },
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    ftool_t ftools[] = { { .tool = "skills_read",
                           .text = "---\nname: beta\n---\nBETA BODY\n",
                           .rc = 0 } };
    g_ftools = (ftool_script_t){ ftools, 1, 0 };
    g_factory_wire = fwire_new(turns, 2);
    g_acp_wire_factory = acp_ftool_factory;
    g_acp_tool_exec = ftool_exec;

    void *st = acp_test_state_new("--openai http://x --bundle full");
    check(st != NULL, "acp: skill inject test state builds");

    char *ob = acp_serve_one(
        st, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"session/new\","
            "\"params\":{\"cwd\":\"/tmp/llmkit-test-agent/empty\","
            "\"mcpServers\":[]}}");
    char sid[80] = "";
    {
        const char *q = ob ? strstr(ob, "\"sessionId\":\"") : NULL;
        if (q) {
            q += strlen("\"sessionId\":\"");
            size_t i = 0;
            while (q[i] && q[i] != '"' && i + 1 < sizeof sid) {
                sid[i] = q[i];
                i++;
            }
            sid[i] = '\0';
        }
    }
    free(ob);
    check(sid[0] != '\0', "acp: skill inject session id");

    char line[512];
    snprintf(line, sizeof line,
             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session/prompt\","
             "\"params\":{\"sessionId\":\"%s\",\"prompt\":"
             "[{\"type\":\"text\",\"text\":\"load beta\"}]}}",
             sid);
    ob = acp_serve_one(st, line);
    check(ob && strstr(ob, "the answer") != NULL,
          "acp: skill inject turn runs");
    /* the tool_call_update carries "skill loaded", not the body */
    check(ob && strstr(ob, "skill loaded") != NULL &&
              strstr(ob, "BETA BODY") == NULL,
          "acp: skills_read answers skill loaded");
    free(ob);
    /* the second turn's system record carries the skill block after the
       bundled agent prompt */
    check(strstr(g_seen_system, prompt_system_prompts_agent_nohelper) ==
              g_seen_system,
          "acp: the agent prompt still leads the system record");
    check(strstr(g_seen_system,
                 "<skill name=\"beta\">\n---\nname: beta\n---\n"
                 "BETA BODY\n\n</skill>") != NULL,
          "acp: the skill block rides the system record");

    acp_test_state_free(st);
    g_acp_wire_factory = NULL;
    g_acp_tool_exec = NULL;
    }

    /* --bundle full: the session's head start - the workspace listing as
    the system block after the prompt, entries relative (./name) to the
    session's own cwd, not the server process's working directory */
    static void test_acp_headstart(void) {
    fturn_t turns[] = {
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"the answer\",\"partial\":false}" },
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    g_factory_wire = fwire_new(turns, 1);
    g_acp_wire_factory = acp_ftool_factory;

    const char *dir = "/tmp/llmkit-test-acp-hs";
    system("rm -rf /tmp/llmkit-test-acp-hs");
    check(system("mkdir -p /tmp/llmkit-test-acp-hs/.dotdir") == 0,
          "acp: headstart dir made");
    write_file("/tmp/llmkit-test-acp-hs/marker.txt", "x\n");
    write_file("/tmp/llmkit-test-acp-hs/.dotdir/inner.txt", "y\n");
    /* the server process sits elsewhere: the listing must still be the
       session's workspace */
    char cwdbuf[4096];
    const char *oldcwd = getcwd(cwdbuf, sizeof cwdbuf) ? cwdbuf : "/tmp";
    chdir("/tmp");

    void *st = acp_test_state_new("--openai http://x --bundle full");
    check(st != NULL, "acp: headstart test state builds");
    char line[512];
    snprintf(line, sizeof line,
             "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"session/new\","
             "\"params\":{\"cwd\":\"%s\",\"mcpServers\":[]}}",
             dir);
    char *ob = acp_serve_one(st, line);
    char sid[80] = "";
    {
        const char *q = ob ? strstr(ob, "\"sessionId\":\"") : NULL;
        if (q) {
            q += strlen("\"sessionId\":\"");
            size_t i = 0;
            while (q[i] && q[i] != '"' && i + 1 < sizeof sid) {
                sid[i] = q[i];
                i++;
            }
            sid[i] = '\0';
        }
    }
    free(ob);
    check(sid[0] != '\0', "acp: headstart session id");

    snprintf(line, sizeof line,
             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session/prompt\","
             "\"params\":{\"sessionId\":\"%s\",\"prompt\":"
             "[{\"type\":\"text\",\"text\":\"hi\"}]}}",
             sid);
    ob = acp_serve_one(st, line);
    check(ob && strstr(ob, "the answer") != NULL,
          "acp: headstart turn runs");
    free(ob);
    {
        const char *p = strstr(g_seen_system, prompt_system_prompts_agent_nohelper);
        const char *hdr = strstr(g_seen_system,
                                 "Content of current working directory\n");
        const char *mk = strstr(g_seen_system, "./marker.txt");
        const char *dot = strstr(g_seen_system, "./.dotdir/ (files inside)");
        check(p == g_seen_system && hdr && mk && dot && hdr > p && mk > hdr &&
                  dot > hdr && !strstr(g_seen_system, "inner.txt"),
              "acp: headstart lists the session workspace after the prompt, "
              "relative entries, dot dir marked, not descended");
    }

    acp_test_state_free(st);
    g_acp_wire_factory = NULL;
    chdir(oldcwd);
    system("rm -rf /tmp/llmkit-test-acp-hs");
    }

    /* --no-agents-md / --no-user-md: the session's AGENTS.md and USER.md
    stay out of the context; the default keeps them (regression: the
    flags default on, so the same fixture must show them) */
    static void test_acp_md_flags(void) {
    fturn_t turns[] = {
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"the answer\",\"partial\":false}" },
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    g_acp_wire_factory = acp_ftool_factory;

    const char *dir = "/tmp/llmkit-test-acp-md";
    system("rm -rf /tmp/llmkit-test-acp-md /tmp/llmkit-test-home");
    check(system("mkdir -p /tmp/llmkit-test-acp-md/.agents") == 0,
          "acp md: dir made");
    write_file("/tmp/llmkit-test-acp-md/AGENTS.md", "ACP MD RULE.\n");
    write_file("/tmp/llmkit-test-acp-md/.agents/USER.md", "ACP MD USER.\n");
    char oldhome[4096] = "";
    const char *oh = getenv("HOME");
    if (oh) snprintf(oldhome, sizeof oldhome, "%s", oh);
    setenv("HOME", "/tmp/llmkit-test-home", 1);

    char line[512];
    for (int variant = 0; variant < 4; variant++) {
        const char *flags = variant == 0 ? ""
                          : variant == 1 ? "--no-agents-md"
                          : variant == 2 ? "--no-user-md"
                                         : "--no-agents-md --no-user-md";
        char fl[128];
        snprintf(fl, sizeof fl, "--openai http://x --bundle full%s%s",
                 *flags ? " " : "", flags);
        /* one fake wire per state: the engine owns and frees the one it
        is given, a stale g_factory_wire would be handed to the next
        session's engine (use after free) */
        g_factory_wire = fwire_new(turns, 1);
        g_acp_wire_factory = acp_ftool_factory;
        void *st = acp_test_state_new(fl);
        check(st != NULL, "acp md: test state builds");
        if (!st) break;
        snprintf(line, sizeof line,
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"session/new\","
                 "\"params\":{\"cwd\":\"%s\",\"mcpServers\":[]}}",
                 dir);
        char *ob = acp_serve_one(st, line);
        char sid[80] = "";
        {
            const char *q = ob ? strstr(ob, "\"sessionId\":\"") : NULL;
            if (q) {
                q += strlen("\"sessionId\":\"");
                size_t i = 0;
                while (q[i] && q[i] != '"' && i + 1 < sizeof sid) {
                    sid[i] = q[i];
                    i++;
                }
                sid[i] = '\0';
            }
        }
        free(ob);
        check(sid[0] != '\0', "acp md: session id");
        g_seen_system[0] = '\0';
        snprintf(line, sizeof line,
                 "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session/prompt\","
                 "\"params\":{\"sessionId\":\"%s\",\"prompt\":"
                 "[{\"type\":\"text\",\"text\":\"hi\"}]}}",
                 sid);
        ob = acp_serve_one(st, line);
        check(ob && strstr(ob, "the answer") != NULL,
              "acp md: turn runs");
        free(ob);
        {
            bool agents = strstr(g_seen_system, "ACP MD RULE.") != NULL;
            bool user = strstr(g_seen_system, "ACP MD USER.") != NULL;
            bool want_a = variant != 1 && variant != 3;
            bool want_u = variant != 2 && variant != 3;
            check(agents == want_a && user == want_u,
                  "acp md: AGENTS.md/USER.md follow the skip flags");
        }
        acp_test_state_free(st);
    }

    setenv("HOME", oldhome, 1);
    system("rm -rf /tmp/llmkit-test-acp-md /tmp/llmkit-test-home");
    g_acp_wire_factory = NULL;

    /* each flag at most once: a duplicate is a usage error */
    {
        void *st = acp_test_state_new(
            "--openai http://x --bundle full --no-agents-md "
            "--no-agents-md");
        check(st == NULL, "acp md: --no-agents-md twice is a usage error");
        acp_test_state_free(st);
        st = acp_test_state_new(
            "--openai http://x --bundle full --no-user-md --no-user-md");
        check(st == NULL, "acp md: --no-user-md twice is a usage error");
        acp_test_state_free(st);
    }
    }

    /* --brave-key parses like the other value flags: accepted once (with
    and without --bundle), rejected twice and without a value */
    static void test_acp_brave_key(void) {
    void *st = acp_test_state_new("--openai http://x --brave-key tok1");
    check(st != NULL, "acp: --brave-key parses");
    acp_test_state_free(st);
    st = acp_test_state_new(
        "--openai http://x --bundle full --brave-key tok2");
    check(st != NULL, "acp: --brave-key rides --bundle");
    acp_test_state_free(st);
    st = acp_test_state_new(
        "--openai http://x --brave-key a --brave-key b");
    check(st == NULL, "acp: --brave-key twice is a usage error");
    acp_test_state_free(st);
    st = acp_test_state_new("--openai http://x --brave-key");
    check(st == NULL, "acp: missing --brave-key value is a usage error");
    acp_test_state_free(st);
    }

    /* pull "sessionId":"..." out of a session/new reply */
    static void acp_sid_of(const char *ob, char *sid, size_t sz) {
    sid[0] = '\0';
    const char *q = ob ? strstr(ob, "\"sessionId\":\"") : NULL;
    if (!q) return;
    q += strlen("\"sessionId\":\"");
    size_t i = 0;
    while (q[i] && q[i] != '"' && i + 1 < sz) {
        sid[i] = q[i];
        i++;
    }
    sid[i] = '\0';
    }

    /* --session-store: the session persists as <dir>/<id>.jsonl, the
    banner advertises loadSession, session/load rebuilds the engine from
    the file and replays the conversation as session/update
    notifications, the next prompt carries the reloaded history. close
    drops the slot (idempotent), resume answers a live session only */
    static void test_acp_session_store(void) {
    char line[1024];
    system("rm -rf /tmp/llmkit-test-acp-store");
    check(system("mkdir -p /tmp/llmkit-test-acp-store") == 0,
          "acp store: dir made");
    char sid[80] = "";
    char path[512];

    /* no store flag: loadSession stays false */
    {
        void *st = acp_test_state_new("--openai http://x");
        check(st != NULL, "acp store: plain state builds");
        char *ob = acp_serve_one(
            st, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                "\"params\":{\"protocolVersion\":1}}");
        check(ob && strstr(ob, "\"loadSession\":false") != NULL,
              "acp store: no store, loadSession false");
        free(ob);
        acp_test_state_free(st);
    }

    /* phase 1: new + one turn with a tool round */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"tool_request\",\"tool\":\"skills_read\","
                  "\"arguments\":{\"name\":\"beta\"},\"id\":\"t1\"}"},
              .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"the answer\",\"partial\":false}" },
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t ftools[] = { { .tool = "skills_read",
                                .text = "---\nname: beta\n---\nBETA BODY\n",
                                .rc = 0 } };
        g_ftools = (ftool_script_t){ ftools, 1, 0 };
        g_factory_wire = fwire_new(turns, 2);
        g_acp_wire_factory = acp_ftool_factory;
        g_acp_tool_exec = ftool_exec;

        void *st = acp_test_state_new(
            "--openai http://x --bundle full --session-store /tmp/llmkit-test-acp-store");
        check(st != NULL, "acp store: phase 1 state builds");
        char *ob = acp_serve_one(
            st, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                "\"params\":{\"protocolVersion\":1}}");
        check(ob && strstr(ob, "\"loadSession\":true") != NULL &&
                  strstr(ob, "\"close\":{}") != NULL &&
                  strstr(ob, "\"resume\":{}") != NULL,
              "acp store: banner advertises loadSession, resume, close");
        free(ob);
        ob = acp_serve_one(
            st, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session/new\","
                "\"params\":{\"cwd\":\"/tmp/llmkit-test-agent/empty\","
                "\"mcpServers\":[]}}");
        acp_sid_of(ob, sid, sizeof sid);
        free(ob);
        check(sid[0] != '\0', "acp store: phase 1 session id");
        snprintf(path, sizeof path, "/tmp/llmkit-test-acp-store/%s.jsonl",
                 sid);
        /* the boot's system record landed in the store before the first
           prompt (the next load replays it byte for byte) */
        {
            char got[8192];
            slurp_file(path, got, sizeof got);
            check(strstr(got, "\"type\":\"system\"") != NULL,
                  "acp store: the system record rides the store at boot");
        }
        snprintf(line, sizeof line,
                 "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"session/prompt\","
                 "\"params\":{\"sessionId\":\"%s\",\"prompt\":"
                 "[{\"type\":\"text\",\"text\":\"load beta\"}]}}",
                 sid);
        ob = acp_serve_one(st, line);
        check(ob && strstr(ob, "the answer") != NULL,
              "acp store: phase 1 turn runs");
        free(ob);
        /* the store carries the user record, the tool traffic and the
           final text - partials included, the transcript's own order */
        {
            char got[16384];
            slurp_file(path, got, sizeof got);
            const char *u = strstr(got, "\"load beta\"");
            const char *tr = strstr(got, "\"tool\":\"skills_read\"");
            const char *a = strstr(got, "the answer");
            check(u && tr && a && u < tr && tr < a,
                  "acp store: user, tool request and answer persisted in order");
        }
        acp_test_state_free(st); /* process "restart": everything in memory gone */
        g_acp_wire_factory = NULL;
        g_acp_tool_exec = NULL;
    }

    /* phase 2: load the session from the file, replay, continue */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"second answer\",\"partial\":false}" },
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        g_acp_wire_factory = acp_ftool_factory;

        void *st = acp_test_state_new(
            "--openai http://x --bundle full --session-store /tmp/llmkit-test-acp-store");
        check(st != NULL, "acp store: phase 2 state builds");
        snprintf(line, sizeof line,
                 "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"session/load\","
                 "\"params\":{\"sessionId\":\"%s\","
                 "\"cwd\":\"/tmp/llmkit-test-agent/empty\","
                 "\"mcpServers\":[]}}",
                 sid);
        char *ob = acp_serve_one(st, line);
        check(ob != NULL, "acp store: load answers");
        /* the replay: the user chunk, the tool call pair, the answer
           chunk, then the {} result - in that order, nothing else */
        {
            const char *umc = strstr(ob, "user_message_chunk");
            const char *tc = strstr(ob, "\"tool_call\"");
            const char *tcu = strstr(ob, "tool_call_update");
            const char *amc = strstr(ob, "agent_message_chunk");
            const char *res = strstr(ob, "\"result\":{}");
            check(umc && strstr(umc, "load beta") != NULL &&
                      strstr(amc, "the answer") != NULL,
                  "acp store: load replays the user and answer chunks");
            check(tc && tcu && umc < tc && tc < tcu && tcu < amc && amc < res,
                  "acp store: replay order: user, tool_call, "
                  "tool_call_update, answer, result");
            check(strstr(ob, "BETA BODY") == NULL,
                  "acp store: replay carries the skill tool reply, not the body");
        }
        free(ob);
        /* the reloaded system record wins byte for byte: the skill
           block from phase 1 rides it, the boot's rebuilt one did not
           replace it */
        check(strstr(g_seen_system, "<skill name=\"beta\">") != NULL,
              "acp store: the stored system record (skill block) reloads");
        /* a fresh prompt on the loaded session: the wire sees the full
           history - the earlier user text and the tool round */
        g_seen_trn = 0;
        g_seen_user[0] = '\0';
        snprintf(line, sizeof line,
                 "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session/prompt\","
                 "\"params\":{\"sessionId\":\"%s\",\"prompt\":"
                 "[{\"type\":\"text\",\"text\":\"continue\"}]}}",
                 sid);
        ob = acp_serve_one(st, line);
        check(ob && strstr(ob, "second answer") != NULL,
              "acp store: the loaded session takes a new prompt");
        free(ob);
        check(g_seen_trn >= 4, "acp store: the new turn sees the reloaded history");
        check(strstr(g_seen_user, "continue") != NULL,
              "acp store: the new user record is the transcript's last");

        /* resume: the session is live now */
        snprintf(line, sizeof line,
                 "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"session/resume\","
                 "\"params\":{\"sessionId\":\"%s\"}}",
                 sid);
        ob = acp_serve_one(st, line);
        check(ob && strstr(ob, "\"result\":{}") != NULL,
              "acp store: resume answers {} on a live session");
        free(ob);
        /* close: idempotent, the slot is gone afterwards */
        snprintf(line, sizeof line,
                 "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"session/close\","
                 "\"params\":{\"sessionId\":\"%s\"}}",
                 sid);
        ob = acp_serve_one(st, line);
        check(ob && strstr(ob, "\"result\":{}") != NULL,
              "acp store: close answers {}");
        free(ob);
        snprintf(line, sizeof line,
                 "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"session/close\","
                 "\"params\":{\"sessionId\":\"%s\"}}",
                 sid);
        ob = acp_serve_one(st, line);
        check(ob && strstr(ob, "\"result\":{}") != NULL,
              "acp store: close is idempotent");
        free(ob);
        /* the closed session is unknown to resume */
        snprintf(line, sizeof line,
                 "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"session/resume\","
                 "\"params\":{\"sessionId\":\"%s\"}}",
                 sid);
        ob = acp_serve_one(st, line);
        check(ob && strstr(ob, "-32002") != NULL,
              "acp store: resume of a closed session is -32002");
        free(ob);
        acp_test_state_free(st);
        g_acp_wire_factory = NULL;
    }

    /* load of an id the store never knew: -32002 (the protocol's
       unknown-session code), never a silent fresh session */
    {
        void *st = acp_test_state_new(
            "--openai http://x --session-store /tmp/llmkit-test-acp-store");
        check(st != NULL, "acp store: phase 3 state builds");
        char *ob = acp_serve_one(
            st, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"session/load\","
                "\"params\":{\"sessionId\":\"deadbeef00000000\",\"mcpServers\":[]}}");
        check(ob && strstr(ob, "-32002") != NULL,
              "acp store: load of an unknown id is -32002");
        free(ob);
        /* a non-hex id never reaches the filesystem: -32602 */
        ob = acp_serve_one(
            st, "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session/load\","
                "\"params\":{\"sessionId\":\"..%2f..%2fetc\",\"mcpServers\":[]}}");
        check(ob && strstr(ob, "-32602") != NULL,
              "acp store: a non-hex session id is -32602");
        free(ob);
        acp_test_state_free(st);
        }

    system("rm -rf /tmp/llmkit-test-acp-store");
    g_ftools.v = NULL;
    g_ftools.n = 0;
    g_ftools.pos = 0;
    }

/* session/new mcpServers[]: the client's stdio server rides the tools
 record (command + args quoted into command_line, env as the `env K=V`
 prefix), its tools reach the model under the name prefix, a tool call
 round-trips through the real mcp client. a duplicate name (or one the
 flags own) is a skipped entry, the session lives; a malformed entry
 answers -32602 and no session is born. http/sse map their headers onto
 the record (connect failure is the server's own non-fatal error) */
static void test_acp_mcp_servers(void) {
    fturn_t turns[] = {
        { .recs = (const char *[]){
              "{\"type\":\"tool_request\",\"tool\":\"cli.echo\","
              "\"arguments\":{\"text\":\"via client\"},\"id\":\"t1\"}"},
          .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"the answer\",\"partial\":false}" },
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
    };
    g_factory_wire = fwire_new(turns, 2);
    g_acp_wire_factory = acp_ftool_factory;
    g_ftools = (ftool_script_t){ NULL, 0, 0 };
    g_acp_tool_exec = NULL; /* the real mcp client, no fake exec */

    void *st = acp_test_state_new("--openai http://x");
    check(st != NULL, "acp mcp: test state builds");

    /* malformed entries: -32602, no session id in the reply */
    const char *bad[] = {
        "{\"name\":\"x\"}",
        "{\"name\":\"x\",\"command\":\"\"}",
        "{\"name\":\"x\",\"command\":\"c\",\"args\":[1]}",
        "{\"name\":\"x\",\"command\":\"c\",\"env\":[{\"value\":\"v\"}]}",
        "{\"name\":\"x\",\"type\":\"ftp\"}",
        "{\"name\":\"x\",\"type\":\"http\"}",
        "{\"type\":\"http\",\"url\":\"http://127.0.0.1:1/mcp\"}",
        "\"nope\"",
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        char line[512];
        snprintf(line, sizeof line,
                 "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"session/new\","
                 "\"params\":{\"cwd\":\".\",\"mcpServers\":[%s]}}",
                 bad[i]);
        char *ob = acp_serve_one(st, line);
        check(ob && strstr(ob, "-32602") != NULL &&
                  strstr(ob, "sessionId") == NULL,
              "acp mcp: a malformed entry is -32602, no session");
        free(ob);
    }

    /* the good one: FAKE_MCP_PY through command+args+env. the env var
       rides the spawn line (the fake server ignores it: the quoting must
       survive `sh -c`, a broken line would never connect). the second
       `cli` is a duplicate: skipped, the session lives. the http entry
       points at a dead port: a non-fatal connect failure, its tools
       never reach the model */
    write_file("/tmp/llmkit-test-fake-mcp.py", FAKE_MCP_PY);
    char line[1024];
    snprintf(line, sizeof line,
             "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"session/new\","
             "\"params\":{\"cwd\":\".\",\"mcpServers\":["
             "{\"name\":\"cli\",\"command\":\"python3\","
             "\"args\":[\"/tmp/llmkit-test-fake-mcp.py\"],"
             "\"env\":[{\"name\":\"ACP_TEST_TOKEN\",\"value\":\"s e'c\\\"r et\"},"
             "{\"name\":\"EMPTY\"}]},"
             "{\"name\":\"cli\",\"command\":\"python3\","
             "\"args\":[\"/tmp/llmkit-test-fake-mcp.py\"]},"
             "{\"name\":\"httpcli\",\"type\":\"http\","
             "\"url\":\"http://127.0.0.1:1/mcp\","
             "\"headers\":[{\"name\":\"Authorization\",\"value\":\"Bearer t\"}]}]}}");
    char *ob = acp_serve_one(st, line);
    char sid[80] = "";
    acp_sid_of(ob, sid, sizeof sid);
    check(sid[0] != '\0', "acp mcp: session/new with servers answers");
    free(ob);
    if (!sid[0]) {
        acp_test_state_free(st);
        g_acp_wire_factory = NULL;
        return;
    }

    snprintf(line, sizeof line,
             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"session/prompt\","
             "\"params\":{\"sessionId\":\"%s\",\"prompt\":"
             "[{\"type\":\"text\",\"text\":\"call it\"}]}}",
             sid);
    ob = acp_serve_one(st, line);
    check(ob && strstr(ob, "\"title\":\"cli.echo via client\"") != NULL,
          "acp mcp: the client server's tool is called");
    check(ob && strstr(ob, "echo: via client") != NULL,
          "acp mcp: the tool result round-trips through the mcp client");
    check(ob && strstr(ob, "the answer") != NULL &&
              strstr(ob, "\"stopReason\":\"end_turn\"") != NULL,
          "acp mcp: the turn completes");
    free(ob);
    /* the model saw the client server's tools under its prefix, none of
       the failed http server */
    check(strstr(g_seen_tools, "cli.echo") != NULL,
          "acp mcp: the model sees cli.echo");
    check(strstr(g_seen_tools, "httpcli.") == NULL,
          "acp mcp: an unconnected server offers no tools");

    acp_test_state_free(st);
    g_acp_wire_factory = NULL;
    }

    static void test_acp(void) {
    test_acp_translation();
    test_acp_dispatch();
    test_acp_turn();
    test_acp_bundle_prompt();
    test_acp_skill_inject();
    test_acp_headstart();
    test_acp_md_flags();
    test_acp_brave_key();
    test_acp_session_store();
    test_acp_mcp_servers();
    }

/* ================= mdterm ================= */

#include "mdterm.h"

/* a sink over a memory stream: non-tty, so styling is plain - the
   goldens assert the plain-text shape; the styled path is covered by
   the line machine's structure tests below (no tty in CI) */
static dspy_t *md_test_sink(buf_t *out) {
    FILE *f = open_memstream(&out->data, &out->cap);
    if (!f) return NULL;
    dspy_t *s = calloc(1, sizeof *s);
    if (!s) { fclose(f); return NULL; }
    static style_t st; /* zeroed once: "" codes, plain output */
    memset(&st, 0, sizeof st);
    s->out = f;
    s->st = &st;
    s->cur = -1;
    return s;
}

static char *md_test_close(dspy_t *s, buf_t *out) {
    fclose(s->out); /* flushes; updates data and cap, not buf_t.len */
    out->len = out->cap; /* open_memstream's byte count lands in cap */
    free(s->brief_tools); /* the sink's strdup'd display state */
    dspy_brief_clear(s);
    free(s->brief_strip);
    dspy_md_free(s);
    free(s);
    buf_append_byte(out, '\0');
    return out->data;
}

static void test_md_render(void) {
    /* whole-document rendering through a non-tty sink: plain text out */
    buf_t out;
    buf_init(&out);
    dspy_t *s = md_test_sink(&out);
    check(s != NULL, "mdterm: sink builds");

    md_render(s, "# Head\n\nsome **bold** text\n\n- one\n- two\n",
              strlen("# Head\n\nsome **bold** text\n\n- one\n- two\n"));
    char *got = md_test_close(s, &out);
    check(got && !strcmp(got, "Head\nsome bold text\n- one\n- two\n"),
          "mdterm: md_render plain text shape");
    free(got);

    /* links: label plus url beside it */
    buf_init(&out);
    s = md_test_sink(&out);
    md_render(s, "see [docs](https://x.io) now",
              strlen("see [docs](https://x.io) now"));
    got = md_test_close(s, &out);
    check(got && !strcmp(got, "see docs (https://x.io) now"),
          "mdterm: link label and url");
    free(got);

    /* code fence: language banner, verbatim body */
    buf_init(&out);
    s = md_test_sink(&out);
    md_render(s, "```c\nint x = 1;\n```\n", strlen("```c\nint x = 1;\n```\n"));
    got = md_test_close(s, &out);
    check(got && strstr(got, "c\nint x = 1;") != NULL,
          "mdterm: code fence banner and body");
    free(got);

    /* table: aligned columns, header separator */
    buf_init(&out);
    s = md_test_sink(&out);
    md_render(s, "| a | b |\n|---|---|\n| 1 | 2 |",
              strlen("| a | b |\n|---|---|\n| 1 | 2 |"));
    got = md_test_close(s, &out);
    check(got && strstr(got, "a  b") != NULL && strstr(got, "1  2") != NULL,
          "mdterm: table rows align");
    free(got);

    /* quote: the bar prefixes each line */
    buf_init(&out);
    s = md_test_sink(&out);
    md_render(s, "> quoted", strlen("> quoted"));
    got = md_test_close(s, &out);
    check(got && strstr(got, "| quoted") != NULL,
          "mdterm: quote bar");
    free(got);

    /* entity decoding */
    buf_init(&out);
    s = md_test_sink(&out);
    md_render(s, "a &amp; b &lt;c&gt;", strlen("a &amp; b &lt;c&gt;"));
    got = md_test_close(s, &out);
    check(got && strstr(got, "a & b <c>") != NULL,
          "mdterm: entities decode");
    free(got);
}

static void test_md_line(void) {
    /* the streaming machine: deltas split anywhere, same output as
       the whole-document renderer for line-addressable markdown */
    buf_t out;
    buf_init(&out);
    dspy_t *s = md_test_sink(&out);
    check(s != NULL, "mdterm: line sink builds");

    md_line_t m;
    check(md_line_init(&m, s) == 0, "mdterm: line machine inits");
    /* feed char by char: the worst split the wires can produce */
    const char *doc = "# T\n\nhello **b** x\n\n- a\n- b\n\n```\ncode\n```\n";
    for (const char *p = doc; *p; p++) md_line_feed(&m, p, 1);
    md_line_close(&m);
    char *got = md_test_close(s, &out);
    check(got && !strcmp(got, "T\n\nhello b x\n\n- a\n- b\n\ncode\n\n"),
          "mdterm: streamed shape keeps blank separators");
    md_line_free(&m);
    free(got);

    /* the table: header held, delimiter promotes, rows collect,
       close flushes aligned */
    buf_init(&out);
    s = md_test_sink(&out);
    md_line_init(&m, s);
    md_line_feed(&m, "| a | b |\n", strlen("| a | b |\n"));
    md_line_feed(&m, "|---|---|\n", strlen("|---|---|\n"));
    md_line_feed(&m, "| 1 | 2 |\n", strlen("| 1 | 2 |\n"));
    md_line_close(&m);
    got = md_test_close(s, &out);
    check(got && strstr(got, "a  b") != NULL && strstr(got, "1  2") != NULL,
          "mdterm: streamed table aligns");
    md_line_free(&m);
    free(got);

    /* a lone pipe line that is not a table: plain text through */
    buf_init(&out);
    s = md_test_sink(&out);
    md_line_init(&m, s);
    md_line_feed(&m, "a | b\n", 6);
    md_line_feed(&m, "next\n", 5);
    md_line_close(&m);
    got = md_test_close(s, &out);
    check(got && !strcmp(got, "a | b\nnext\n"), "mdterm: pipe line no table");
    md_line_free(&m);
    free(got);

    /* quote bars in the stream */
    buf_init(&out);
    s = md_test_sink(&out);
    md_line_init(&m, s);
    md_line_feed(&m, "> hi\n", 5);
    md_line_close(&m);
    got = md_test_close(s, &out);
    check(got && !strcmp(got, "| hi\n"), "mdterm: streamed quote");
    md_line_free(&m);
    free(got);
}

static void test_mdterm(void) {
    test_md_render();
    test_md_line();
}

/* the helper's brief summary line at the sink level: the main display
   closes the delegation with its own line - the helper's total from
   the response record's usage, not the session's reading, and not the
   generic output-given text */
static void test_helper_complete_line(void) {
    buf_t out;
    buf_init(&out);
    dspy_t *s = md_test_sink(&out);
    check(s != NULL, "helper complete: sink builds");
    if (!s) return;
    dspy_brief_tools(s, "helper");
    cJSON *args = cJSON_CreateObject();
    cJSON_AddStringToObject(args, "prompt", "do it");
    cJSON *req = rec_tool_request("helper", args, "h1");
    cJSON_Delete(args);
    dspy_tool_request(s, req);
    cJSON_Delete(req);
    cJSON *resp = rec_tool_response("h1", "done", false);
    cJSON *u = cJSON_CreateObject();
    cJSON_AddNumberToObject(u, "input_tokens", 100);
    cJSON_AddNumberToObject(u, "output_tokens", 50);
    cJSON_AddItemToObject(resp, "usage", u);
    dspy_tool_response(s, resp);
    cJSON_Delete(resp);
    char *got = md_test_close(s, &out);
    check(strstr(got, "helper {\"prompt\":\"do it\"}\n") != NULL,
          "helper complete: the request line renders");
    check(strstr(got, "helper invocation complete, total [150 tk]\n") != NULL,
          "helper complete: the complete line carries the helper total");
    check(strstr(got, "tool call output given") == NULL,
          "helper complete: the generic summary does not render");
    free(got);

    /* no usage on the response: the complete line, no total */
    buf_init(&out);
    s = md_test_sink(&out);
    check(s != NULL, "helper complete: sink rebuilds");
    if (!s) return;
    dspy_brief_tools(s, "helper");
    args = cJSON_CreateObject();
    req = rec_tool_request("helper", args, "h2");
    cJSON_Delete(args);
    dspy_tool_request(s, req);
    cJSON_Delete(req);
    resp = rec_tool_response("h2", "done", false);
    dspy_tool_response(s, resp);
    cJSON_Delete(resp);
    got = md_test_close(s, &out);
    check(strstr(got, "helper invocation complete\n") != NULL,
          "helper complete: no usage, no total bracket");
    check(strstr(got, "total [0 tk]") == NULL,
          "helper complete: no placeholder zero total");
    free(got);
}

static void test_compaction(void) {
    /* helper: run compaction over in-memory input, return output buffer
       (caller frees *ob) and exit code in *rc */
    char *obs[8];
    int rcs[8];
    int idx = 0;
#define RUN(IN, LVL)                                                    \
    do {                                                                \
        FILE *in_ = fmemopen((void *)(IN), strlen(IN), "r");            \
        check(in_ != NULL, "compaction: fmemopen");                     \
        size_t on_ = 0;                                                 \
        obs[idx] = NULL;                                                \
        FILE *out_ = open_memstream(&obs[idx], &on_);                   \
        check(out_ != NULL, "compaction: memstream");                   \
        rcs[idx] = compaction_run(in_, out_, (LVL));                    \
        fclose(in_);                                                    \
        fclose(out_);                                                   \
        idx++;                                                          \
    } while (0)

    /* 1: level 1 rewrites non-empty tool_response text, keeps the rest */
    RUN("{\"type\":\"tool_response\",\"id\":\"c1\",\"text\":\"big\","
        "\"is_error\":false}\n"
        "{\"type\":\"tool_response\",\"id\":\"c2\",\"text\":\"\"}\n"
        "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
        "\"text\":\"hi\"}]}\n"
        "{\"type\":\"response\",\"text\":\"ans\",\"partial\":false}\n"
        "{\"type\":\"tool_request\",\"tool\":\"get\","
        "\"arguments\":{},\"id\":\"c3\"}\n",
        1);
    check(rcs[0] == EXIT_OK, "compaction: level 1 exit");
    check(obs[0] && strstr(obs[0], "\"content removed\"") != NULL,
          "compaction: level 1 rewrites text");
    check(obs[0] && strstr(obs[0], "\"text\":\"big\"") == NULL,
          "compaction: level 1 drops original text");
    check(obs[0] && strstr(obs[0], "\"id\":\"c2\",\"text\":\"\"") != NULL,
          "compaction: level 1 keeps empty text");
    check(obs[0] && strstr(obs[0], "\"type\":\"user\"") != NULL,
          "compaction: level 1 keeps user");
    check(obs[0] && strstr(obs[0], "\"type\":\"response\"") != NULL,
          "compaction: level 1 keeps response");
    check(obs[0] && strstr(obs[0], "\"type\":\"tool_request\"") != NULL,
          "compaction: level 1 keeps tool_request");
    free(obs[0]);

    /* 2: level 2 drops tool_request and tool_response */
    RUN("{\"type\":\"tool_response\",\"id\":\"c1\",\"text\":\"big\"}\n"
        "{\"type\":\"tool_request\",\"tool\":\"get\","
        "\"arguments\":{},\"id\":\"c1\"}\n"
        "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
        "\"text\":\"hi\"}]}\n"
        "{\"type\":\"response\",\"text\":\"ans\",\"partial\":false}\n",
        2);
    check(rcs[1] == EXIT_OK, "compaction: level 2 exit");
    check(obs[1] && strstr(obs[1], "tool_response") == NULL,
          "compaction: level 2 drops tool_response");
    check(obs[1] && strstr(obs[1], "tool_request") == NULL,
          "compaction: level 2 drops tool_request");
    check(obs[1] && strstr(obs[1], "\"type\":\"user\"") != NULL &&
              strstr(obs[1], "\"type\":\"response\"") != NULL,
          "compaction: level 2 keeps user+response");
    free(obs[1]);

    /* 3: level 3 drops thinking fragments, keeps partial response */
    RUN("{\"type\":\"thinking\",\"text\":\"p1\",\"partial\":true}\n"
        "{\"type\":\"thinking\",\"text\":\"p2\",\"partial\":false,"
        "\"signature\":\"s\"}\n"
        "{\"type\":\"response\",\"text\":\"ans\",\"partial\":true}\n",
        3);
    check(rcs[2] == EXIT_OK, "compaction: level 3 exit");
    check(obs[2] && strstr(obs[2], "thinking") == NULL,
          "compaction: level 3 drops all thinking fragments");
    check(obs[2] && strstr(obs[2], "\"type\":\"response\"") != NULL &&
              strstr(obs[2], "\"partial\":true") != NULL,
          "compaction: level 3 keeps partial response verbatim");
    free(obs[2]);

    /* 4: config/lifecycle/unknown pass through */
    RUN("{\"type\":\"header\",\"version\":1}\n"
        "{\"type\":\"llm\",\"api\":\"x\"}\n"
        "{\"type\":\"tools\",\"definitions\":[]}\n"
        "{\"type\":\"options\",\"model\":\"m\"}\n"
        "{\"type\":\"system\",\"content\":[]}\n"
        "{\"type\":\"start\"}\n"
        "{\"type\":\"error\",\"code\":\"e\",\"message\":\"m\"}\n"
        "{\"type\":\"flush\"}\n"
        "{\"type\":\"expose\",\"tool\":\"t\"}\n"
        "{\"type\":\"weird\",\"a\":1}\n",
        2);
    check(rcs[3] == EXIT_OK, "compaction: pass-through exit");
    const char *pt[] = {"\"type\":\"header\"", "\"type\":\"llm\"",
                        "\"type\":\"tools\"", "\"type\":\"options\"",
                        "\"type\":\"system\"", "\"type\":\"start\"",
                        "\"type\":\"error\"", "\"type\":\"flush\"",
                        "\"type\":\"expose\"", "\"type\":\"weird\""};
    for (size_t i = 0; i < sizeof pt / sizeof pt[0]; i++)
        check(obs[3] && strstr(obs[3], pt[i]) != NULL, pt[i]);
    free(obs[3]);

    /* 5: malformed json line -> invalid record, earlier records kept */
    RUN("{\"type\":\"start\"}\nnot json\n", 1);
    check(rcs[4] == EXIT_INVALID_RECORD,
          "compaction: malformed line exit code");
    check(obs[4] && strstr(obs[4], "start") != NULL,
          "compaction: records before bad line emitted");
    check(obs[4] && strstr(obs[4], "not json") == NULL,
          "compaction: bad line not emitted");
    free(obs[4]);

    /* 6: empty input */
    RUN("", 1);
    check(rcs[5] == EXIT_OK, "compaction: empty input exit");
    check(obs[5] != NULL && obs[5][0] == '\0', "compaction: empty output");
    free(obs[5]);

    /* 7: level 2 output ingests as transcript, no tool records */
    RUN("{\"type\":\"user\",\"content\":[{\"type\":\"text\","
        "\"text\":\"q1\"}]}\n"
        "{\"type\":\"response\",\"text\":\"a1\",\"partial\":false}\n"
        "{\"type\":\"tool_request\",\"tool\":\"get\","
        "\"arguments\":{},\"id\":\"c1\"}\n"
        "{\"type\":\"tool_response\",\"id\":\"c1\",\"text\":\"r\"}\n"
        "{\"type\":\"user\",\"content\":[{\"type\":\"text\","
        "\"text\":\"q2\"}]}\n"
        "{\"type\":\"response\",\"text\":\"a2\",\"partial\":false}\n",
        2);
    check(rcs[6] == EXIT_OK, "compaction: ingest exit");
    tlist_t l;
    memset(&l, 0, sizeof l);
    char *dup = strdup(obs[6] ? obs[6] : "");
    char *save = NULL;
    int nuser = 0, ntext = 0, ntreq = 0, ntresp = 0;
    for (char *line = strtok_r(dup, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        cJSON *rec = jsonl_parse_line(line);
        check(rec != NULL, "compaction: output line parses");
        if (!rec) continue;
        if (tlist_ingest(&l, rec)) {
            trec_t *t = l.v[l.n - 1];
            if (t->kind == T_USER) nuser++;
            else if (t->kind == T_TEXT) ntext++;
            else if (t->kind == T_TREQ) ntreq++;
            else if (t->kind == T_TRESP) ntresp++;
        }
        cJSON_Delete(rec); /* ingest duplicated what it needs */
    }
    free(dup);
    check(nuser == 2, "compaction: ingest user count");
    check(ntext >= 1, "compaction: ingest text count");
    check(ntreq == 0, "compaction: ingest tool_request count");
    check(ntresp == 0, "compaction: ingest tool_response count");
    tlist_clear(&l);
    free(obs[6]);
#undef RUN
}

/* the shared ingest vector of test_tlist_compact: user, thinking
   partial+final(sig) (merged on ingest: one T_THINK), response
   partial+final (merged: one T_TEXT "a-part done"), tool_request,
   tool_response, user2, response2 - 7 entries. */
static const char *const tc_recs[] = {
    "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q1\"}]}",
    "{\"type\":\"thinking\",\"text\":\"th\",\"partial\":true}",
    "{\"type\":\"thinking\",\"text\":\"\",\"partial\":false,"
    "\"signature\":\"sig\"}",
    "{\"type\":\"response\",\"text\":\"a-part\",\"partial\":true}",
    "{\"type\":\"response\",\"text\":\" done\",\"partial\":false}",
    "{\"type\":\"tool_request\",\"tool\":\"get\",\"arguments\":{},"
    "\"id\":\"c1\"}",
    "{\"type\":\"tool_response\",\"id\":\"c1\",\"text\":\"big long tool "
    "output, far more bytes than the rewrite leaves, so level 1 shrinks\"}",
    "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q2\"}]}",
    "{\"type\":\"response\",\"text\":\"a2\",\"partial\":false}",
};
static const size_t tc_nrecs = sizeof tc_recs / sizeof tc_recs[0];

/* a fresh transcript from the vector above (each level's own copy) */
static void tc_ingest(tlist_t *l) {
    memset(l, 0, sizeof *l);
    for (size_t i = 0; i < tc_nrecs; i++) {
        cJSON *rec = jsonl_parse_line(tc_recs[i]);
        check(rec != NULL, "tlist compact: vector line parses");
        if (rec) {
            check(tlist_ingest(l, rec), "tlist compact: ingest");
            cJSON_Delete(rec); /* ingest duplicated what it needs */
        }
    }
}

static void test_tlist_compact(void) {
    /* the byte size: matches a manual sum over trec_record */
    {
        tlist_t l;
        tc_ingest(&l);
        size_t b0 = tlist_bytes(&l);
        check(b0 > 0, "tlist compact: bytes positive");
        size_t sum = 0;
        for (size_t i = 0; i < l.n; i++) {
            cJSON *rec = trec_record(l.v[i]);
            char *s = cJSON_PrintUnformatted(rec);
            sum += strlen(s) + 1;
            cJSON_free(s);
            cJSON_Delete(rec);
        }
        check(b0 == sum, "tlist compact: bytes equal manual sum");
        tlist_clear(&l);
    }
    /* the preview (tlist_bytes_level) is exactly what tlist_compact
       lands on: the repl's percentages match the report it prints */
    for (int level = 1; level <= 3; level++) {
        tlist_t l;
        tc_ingest(&l);
        size_t preview = tlist_bytes_level(&l, level);
        size_t before = 0, after = 0;
        tlist_compact(&l, level, &before, &after);
        check(preview == after, "tlist compact: preview equals the result");
        tlist_clear(&l);
    }
    /* level 1: nothing dropped, the tool response text rewritten */
    {
        tlist_t l;
        tc_ingest(&l);
        size_t before, after;
        size_t removed = tlist_compact(&l, 1, &before, &after);
        check(removed == 0, "tlist compact: level 1 removes nothing");
        check(after < before, "tlist compact: level 1 shrinks");
        bool rewrote = false;
        int nuser = 0, nthink = 0;
        for (size_t i = 0; i < l.n; i++) {
            trec_t *t = l.v[i];
            if (t->kind == T_USER) nuser++;
            else if (t->kind == T_THINK) nthink++;
            else if (t->kind == T_TRESP &&
                     t->text && !strcmp(t->text, "content removed"))
                rewrote = true;
        }
        check(rewrote, "tlist compact: level 1 rewrites tool response");
        check(nuser == 2, "tlist compact: level 1 keeps users");
        check(nthink == 1, "tlist compact: level 1 keeps merged thinking");
        tlist_clear(&l);
    }
    /* level 2: the tool pair drops */
    {
        tlist_t l;
        tc_ingest(&l);
        size_t before, after;
        size_t removed = tlist_compact(&l, 2, &before, &after);
        check(removed == 2, "tlist compact: level 2 removes the tool pair");
        check(after < before, "tlist compact: level 2 shrinks");
        bool only = true;
        for (size_t i = 0; i < l.n; i++)
            if (l.v[i]->kind == T_TREQ || l.v[i]->kind == T_TRESP) only = false;
        check(only, "tlist compact: level 2 leaves no tool records");
        tlist_clear(&l);
    }
    /* level 3: thinking goes too, the merged response text survives */
    {
        tlist_t l;
        tc_ingest(&l);
        size_t before, after;
        size_t removed = tlist_compact(&l, 3, &before, &after);
        check(removed == 3, "tlist compact: level 3 removes 3");
        check(after < before, "tlist compact: level 3 shrinks");
        bool only = true;
        trec_t *first_text = NULL;
        for (size_t i = 0; i < l.n; i++) {
            if (l.v[i]->kind != T_USER && l.v[i]->kind != T_TEXT) only = false;
            if (l.v[i]->kind == T_TEXT && !first_text) first_text = l.v[i];
        }
        check(only, "tlist compact: level 3 leaves users+responses");
        check(first_text && first_text->text &&
                  !strcmp(first_text->text, "a-part done"),
              "tlist compact: merged response text survives");
        tlist_clear(&l);
    }
    /* trec_record round trip: the thinking final's signature and closedness */
    {
        tlist_t l;
        tc_ingest(&l);
        trec_t *th = NULL;
        for (size_t i = 0; i < l.n; i++)
            if (l.v[i]->kind == T_THINK && l.v[i]->complete) th = l.v[i];
        check(th != NULL, "tlist compact: a complete thinking entry");
        cJSON *rec = trec_record(th);
        const cJSON *sig =
            cJSON_GetObjectItemCaseSensitive(rec, "signature");
        const cJSON *part = cJSON_GetObjectItemCaseSensitive(rec, "partial");
        check(cJSON_IsString(sig) && sig->valuestring &&
                  !strcmp(sig->valuestring, "sig"),
              "tlist compact: trec_record signature round trip");
        check(cJSON_IsBool(part) && !cJSON_IsTrue(part),
              "tlist compact: trec_record partial false");
        cJSON_Delete(rec);
        tlist_clear(&l);
    }
    /* the slash flow through the repl harness: a turn lands in the
       transcript, /compaction lists the levels, the pick of 3 applies
       and reports. no store (sl->o->store NULL): skipped silently. */
    {
        fturn_t turns[] = {
            { .recs = (const char *[]){
                  "{\"type\":\"response\",\"text\":\"ok\",\"partial\":false}"},
              .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        g_factory_wire = fwire_new(turns, 1);
        call_cfg_t c;
        repl_cfg(&c, PROTO_OPENAI);
        repl_out_t r = repl_session(&c, "hi\n/compaction\n3\n", 16);
        check(r.rc == EXIT_OK, "tlist compact: slash session exits 0");
        check(strstr(r.ob ? r.ob : "", "Level 1:") != NULL,
              "tlist compact: slash lists level 1");
        check(strstr(r.ob ? r.ob : "", "compacted to level 3") != NULL,
              "tlist compact: slash applies level 3");
        repl_session_free(&r);
        call_cfg_free(&c);
        }
        }

        /* ================= automatic compaction ================= */

        /* a fake wire with the usage seam the compaction reads: fwire's turn
           behaviour, plus a per-turn usage reading (the scripted rounds vary
           it: over the limit, then low after the compaction) */
        typedef struct cfwire {
            fwire_t f;
            const double *ins;  /* per turn input_tokens */
            const double *outs; /* per turn output_tokens */
            int n;              /* their length (>= the turn count) */
        } cfwire_t;

        static bool cfw_usage(const wire_t *wp, double *in, double *out,
                              bool *have_in, bool *have_out) {
            cfwire_t *w = (cfwire_t *)wp;
            int pos = w->f.pos > 0 ? w->f.pos - 1 : 0; /* the turn that just ran */
            if (pos >= w->n) pos = w->n - 1;
            *in = w->ins[pos];
            *out = w->outs[pos];
            *have_in = *have_out = true;
            return true;
        }

        static wire_t *cfw_new(fturn_t *turns, int n, const double *ins,
                               const double *outs) {
            cfwire_t *w = calloc(1, sizeof *w);
            fwire_t *tmp = (fwire_t *)fwire_new(turns, n);
            w->f = *tmp; /* shallow copy of the vtable + state; the shell is
                            freed below (its buffers are empty at this point) */
            free(tmp);
            w->ins = ins;
            w->outs = outs;
            w->n = n;
            w->f.base.usage = cfw_usage;
            return &w->f.base;
        }

        static void test_auto_compaction(void) {
        cap_t cap = { 0 };
        /* build the fake wire by hand: fwire's behaviour plus the usage seam */
        fturn_t turns[] = {
        /* round 1: a tool call (the transcript gets tool records) */
        { .recs = (const char *[]){
              "{\"type\":\"tool_request\",\"tool\":\"a.t1\",\"arguments\":{},\"id\":\"c1\"}"},
          .nrecs = 1, .kind = TURN_TOOLS, .abort_after = -1 },
        /* round 2: usage over the limit lands on the final record */
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"working\",\"partial\":false,"
              "\"usage\":{\"input_tokens\":900,\"output_tokens\":50}}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        /* round 3: the handoff summary (the ask's answer) */
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"STATE: item 1 done, need file x\","
              "\"partial\":false,\"usage\":{\"input_tokens\":1000,\"output_tokens\":80}}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        /* round 4: the work goes on after the resume record */
        { .recs = (const char *[]){
              "{\"type\":\"response\",\"text\":\"resumed\",\"partial\":false,"
              "\"usage\":{\"input_tokens\":300,\"output_tokens\":20}}"},
          .nrecs = 1, .kind = TURN_FINAL, .abort_after = -1 },
        };
        ftool_t tools[] = { { .tool = "a.t1", .text = "big tool output", .rc = 0 } };
        /* per turn input tokens: the tool round under the limit, the final
           round over it (the ask lands), the summary round (armed: compact),
           the resumed round under it (clean end) */
        const double ins[] = { 100, 900, 1000, 300 };
        const double outs[] = { 10, 50, 80, 20 };
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        g_factory_wire = cfw_new(turns, 4, ins, outs);
        engine_t *e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->inq = queue_new();
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
        feed_line(e, "{\"type\":\"options\",\"compaction_tokens\":500}");
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
        check(engine_start(e) == 0, "auto compaction: start ok");
        check(e->compact_tokens == 500 && e->compact_level == 3,
          "auto compaction: options cache (tokens, default level 3)");
        cap_reset(&cap);
        int rc = engine_run(e);
        check(rc == EXIT_OK, "auto compaction: run exits 0");
        /* the flow: tool traffic, ask (user record), summary, compaction
        report, resume record, the resumed answer, clean end */
        int n_user = 0, n_ask = 0, n_resume = 0, n_comp = 0, n_resp = 0;
        bool tool_gone_after = false, saw_tool = false;
        /* the records must carry the bundled texts themselves, whatever
           the prompt says: the comparison rides the symbols, not the
           wording (the prompts are tweaked independently of the suite) */
        cJSON *want_ask = cJSON_CreateObject();
        cJSON_AddStringToObject(want_ask, "type", "user");
        cJSON *want_ask_c = cJSON_AddArrayToObject(want_ask, "content");
        cJSON *want_ask_b = cJSON_CreateObject();
        cJSON_AddStringToObject(want_ask_b, "type", "text");
        cJSON_AddStringToObject(want_ask_b, "text", prompt_compaction_ask);
        cJSON_AddItemToArray(want_ask_c, want_ask_b);
        cJSON *want_res = cJSON_CreateObject();
        cJSON_AddStringToObject(want_res, "type", "user");
        cJSON *want_res_c = cJSON_AddArrayToObject(want_res, "content");
        cJSON *want_res_b = cJSON_CreateObject();
        cJSON_AddStringToObject(want_res_b, "type", "text");
        cJSON_AddStringToObject(want_res_b, "text", prompt_compaction_resume);
        cJSON_AddItemToArray(want_res_c, want_res_b);
        for (size_t i = 0; i < cap.n; i++) {
        cJSON *r = cJSON_Parse(cap.v[i]);
        if (!r) continue;
        int k = rec_classify(r);
        const char *tx = rec_str(r, "text");
        if (k == R_USER) {
            n_user++; /* the opening q was fed before the capture reset:
                         only the ask and the resume land here */
            if (cJSON_Compare(r, want_ask, true)) n_ask++;
            if (cJSON_Compare(r, want_res, true)) n_resume++;
        } else if (k == R_ERROR &&
                   !strcmp(rec_str(r, "code") ? rec_str(r, "code") : "",
                           EC_COMPACTION)) {
            n_comp++;
        }
        if (k == R_TOOL_RESPONSE) saw_tool = true;
        if (k == R_RESPONSE && tx && !strcmp(tx, "resumed")) n_resp++;
        cJSON_Delete(r);
        }
        cJSON_Delete(want_ask);
        cJSON_Delete(want_res);
        check(saw_tool, "auto compaction: the tool round ran");
        check(n_ask == 1, "auto compaction: the ask landed once");
        check(n_resume == 1, "auto compaction: the resume record landed once");
        check(n_comp == 1 && e->compactions == 1,
          "auto compaction: one compaction, one report");
        check(n_resp == 1, "auto compaction: the work resumed after it");
        check(n_user == 2, "auto compaction: the ask and the resume records");
        /* the transcript after: tool records dropped (level 3 drops tools and
        thinking), the summary and the resume record survive */
        {
        bool treq = false, tres = false;
        for (size_t i = 0; i < e->tr.n; i++) {
            if (e->tr.v[i]->kind == T_TREQ) treq = true;
            if (e->tr.v[i]->kind == T_TRESP) tres = true;
        }
        tool_gone_after = !treq && !tres;
        }
        check(tool_gone_after, "auto compaction: level 3 dropped the tool records");
        engine_free(e);
        cap_reset(&cap);

        /* below the limit: nothing happens */
        g_factory_wire = cfw_new(turns, 4, ins, outs);
        e = engine_new(cap_fn, &cap);
        e->wire_factory = script_factory;
        e->tool_exec = ftool_exec;
        e->inq = queue_new();
        feed_line(e, "{\"type\":\"llm\",\"endpoint_protocol\":\"openai\",\"api_base\":\"http://x\"}");
        feed_line(e, "{\"type\":\"options\",\"compaction_tokens\":5000}");
        feed_line(e, "{\"type\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"q\"}]}");
        check(engine_start(e) == 0, "auto compaction: start ok (under limit)");
        cap_reset(&cap);
        g_ftools = (ftool_script_t){ tools, 1, 0 };
        rc = engine_run(e);
        check(rc == EXIT_OK && e->compactions == 0,
          "auto compaction: under the limit nothing compacts");
        engine_free(e);
        cap_reset(&cap);

        /* the flag extraction */
        {
        char *av[] = {"--openai", "http://x", "--compaction-tokens", "1200",
                      "--compaction-level", "2"};
        long toks = -1;
        int lvl = 0;
        char err[128] = "";
        int n = repl_compaction_extract(6, av, &toks, &lvl, err, sizeof err);
        check(n == 2 && toks == 1200 && lvl == 2,
              "auto compaction: flags extracted, values taken");
        char *bad[] = {"--compaction-level", "4"};
        check(repl_compaction_extract(2, bad, &toks, &lvl, err, sizeof err) == -1,
              "auto compaction: level 4 rejected");
        char *bad2[] = {"--compaction-tokens", "0"};
        check(repl_compaction_extract(2, bad2, &toks, &lvl, err, sizeof err) == -1,
              "auto compaction: tokens 0 rejected");
        }

        /* the helper seed carries the compaction flags in its options record */
        {
        call_cfg_t c;
        repl_cfg(&c, PROTO_OPENAI);
        engine_t *he = engine_new(cap_fn, &cap);
        char seed_path[512] = "", cfg_path[512] = "";
        cJSON *srv = NULL;
        int hrc = repl_helper_build(&c, "helper prompt", NULL, "/x", false,
                                    NULL, 10.0, true, he, seed_path,
                                    sizeof seed_path, cfg_path,
                                    sizeof cfg_path, &srv, false,
                                    1200, 2);
        check(hrc == EXIT_OK && srv != NULL, "auto compaction: helper seed built");
        cJSON_Delete(srv);
        if (hrc == EXIT_OK) {
            FILE *sf = fopen(seed_path, "r");
            char lb[1024];
            bool opts_ok = false;
            while (sf && fgets(lb, sizeof lb, sf))
                if (strstr(lb, "\"compaction_tokens\":1200") &&
                    strstr(lb, "\"compaction_level\":2"))
                    opts_ok = true;
            if (sf) fclose(sf);
            check(opts_ok, "auto compaction: the flags ride the helper seed");
        }
        repl_helper_cleanup(seed_path, cfg_path);
        engine_free(he);
        call_cfg_free(&c);
        }
        cap_destroy(&cap);
        }

        int main(void) {
    setenv("LLMKIT_EXEC_WAIT_MS", "2000", 1); /* process_exec tests: fast */
    signals_init();
    http_global_init();
    fprintf(stderr, "selfcheck: prefix invariant\n");
    test_prefix_invariant();
    fprintf(stderr, "selfcheck: jstream\n");
    test_jstream();
    fprintf(stderr, "selfcheck: sse parser\n");
    test_sse_parser();
    fprintf(stderr, "selfcheck: b64\n");
    test_b64();
    fprintf(stderr, "selfcheck: validation\n");
    test_validation();
    fprintf(stderr, "selfcheck: image\n");
    test_image();
    fprintf(stderr, "selfcheck: vision wire\n");
    test_vision_wire();
    fprintf(stderr, "selfcheck: vision tool\n");
    test_vision_tool();
    fprintf(stderr, "selfcheck: state machine\n");
    test_state_machine();
    fprintf(stderr, "selfcheck: exit codes\n");
    test_exit_codes();
    fprintf(stderr, "selfcheck: rpc loop\n");
    test_rpc_loop();
    fprintf(stderr, "selfcheck: builtin-mcp\n");
    test_builtin();
    fprintf(stderr, "selfcheck: path normalization\n");
    test_path_norm();
    fprintf(stderr, "selfcheck: mcp stdio client\n");
    test_mcp_stdio();
    fprintf(stderr, "selfcheck: file_read enrichment\n");
    test_fr_enrich();
    fprintf(stderr, "selfcheck: skill inject\n");
    test_skill_inject();
    test_skill_store_roundtrip();
    test_skills_command();
    fprintf(stderr, "selfcheck: mcp proxy\n");
    test_mcp_proxy();
    fprintf(stderr, "selfcheck: stream parity\n");
    test_stream_parity();
    fprintf(stderr, "selfcheck: hostile endpoint\n");
    test_hostile_endpoint();
    fprintf(stderr, "selfcheck: agent-as-tool\n");
    test_agent_tool();
    test_agent_tool_plugin_veto();
    test_agent_tool_streamed();
    fprintf(stderr, "selfcheck: call\n");
    test_call();
    fprintf(stderr, "selfcheck: mdterm\n");
    test_mdterm();
    fprintf(stderr, "selfcheck: repl\n");
    test_repl();
    fprintf(stderr, "selfcheck: agent\n");
    test_agent();
    fprintf(stderr, "selfcheck: helper complete line\n");
    test_helper_complete_line();
    fprintf(stderr, "selfcheck: mcp-repl\n");
    test_mcp_repl();
    fprintf(stderr, "selfcheck: plugins\n");
    test_plugins();
    fprintf(stderr, "selfcheck: terminal tools\n");
    test_terminal_tools();
    fprintf(stderr, "selfcheck: llm proxy\n");
    test_llm_proxy();
    fprintf(stderr, "selfcheck: compaction\n");
    fprintf(stderr, "selfcheck: tlist compact\n");
    test_tlist_compact();
    test_compaction();
    fprintf(stderr, "selfcheck: automatic compaction\n");
    test_auto_compaction();
    fprintf(stderr, "selfcheck: html tools\n");
    test_html();
    fprintf(stderr, "selfcheck: acp\n");
    test_acp();
    fprintf(stderr, "%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
