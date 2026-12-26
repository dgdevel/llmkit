/* engine.c - streaming block emitter, conversation engine, runner command
   (design sec.2, sec.3, sec.4, sec.8). */
#include "llmkit.h"
#include "prompts.gen.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- conversation plugin hooks (plugins.c; NULL plugins = no-op) ---- */

static bool plugins_live(const engine_t *e) {
    return e && e->plugins && plugins_any(e->plugins);
}

/* conversationResume: every user record entering the transcript asks
   the plugins first. 0 = go on, 1 = stop (msg holds the user-facing
   reason). source: "start" (fresh boot), "new" (after /new), "steer"
   (mid-turn steering) */
int engine_plugin_resume(engine_t *e, const char *source,
                         const cJSON *record, buf_t *msg) {
    if (!plugins_live(e)) return 0;
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "source", source);
    cJSON_AddBoolToObject(params, "resumed", e->ever_flushed);
    cJSON_AddItemToObject(params, "record", cJSON_Duplicate(record, 1));
    return plugins_request(e->plugins, "llmkit/conversationResume", params,
                           msg);
}

/* ================= blkemit ================= */

void blk_init(blkemit_t *b) {
    memset(b, 0, sizeof *b);
    buf_init(&b->text);
}

void blk_free(blkemit_t *b) {
    buf_free(&b->text);
    cJSON_Delete(b->pending_final);
    memset(b, 0, sizeof *b);
    buf_init(&b->text);
}

void blk_begin_turn(blkemit_t *b, engine_t *e) {
    b->e = e;
    b->have_open = false;
    b->open_kind = -1;
    buf_clear(&b->text);
    cJSON_Delete(b->pending_final);
    b->pending_final = NULL;
    b->interval = e ? e->stream_interval : 1.0;
    b->next_flush = mono_now() + (b->interval > 0 ? b->interval : 0);
}

void blk_emit_pending(blkemit_t *b) {
    if (b->pending_final) {
        engine_emit_record(b->e, b->pending_final);
        b->pending_final = NULL;
    }
}

cJSON *blk_take_pending(blkemit_t *b) {
    cJSON *p = b->pending_final;
    b->pending_final = NULL;
    return p;
}

static const char *blk_type_name(int kind) {
    return kind == 1 ? "thinking" : "response";
}

/* close the open block; the final record is held (the previous held final
   is emitted first, preserving order). A thinking block
   always carries its signature field here - empty when the endpoint does
   not use one (requirements sec.8) - so streamed and non-streamed turns
   produce identical final records. */
void blk_stop(blkemit_t *b) {
    if (!b->have_open) return;
    blk_emit_pending(b);
    cJSON *rec;
    if (b->open_kind == 1) {
        rec = rec_thinking_final(b->text.data ? b->text.data : "", "");
    } else {
        rec = rec_text(blk_type_name(b->open_kind),
                       b->text.data ? b->text.data : "", false);
        /* the completed response block, reported to the plugins (display
           tier: a notification, thinking blocks stay private) */
        if (plugins_live(b->e) && b->text.data && b->text.len) {
            cJSON *params = cJSON_CreateObject();
            cJSON_AddStringToObject(params, "text", b->text.data);
            plugins_notify(b->e->plugins, "llmkit/agentResponse", params);
        }
    }
    b->pending_final = rec;
    b->have_open = false;
    buf_clear(&b->text);
}

void blk_stop_thinking(blkemit_t *b, const char *signature) {
    if (!b->have_open || b->open_kind != 1) {
        /* a thinking block stop with no open block: nothing streamed */
        return;
    }
    blk_emit_pending(b);
    cJSON *rec = rec_thinking_final(b->text.data ? b->text.data : "",
                                    signature ? signature : "");
    b->pending_final = rec;
    b->have_open = false;
    buf_clear(&b->text);
}

void blk_delta(blkemit_t *b, int kind, const char *text, size_t n) {
    if (!b->have_open || b->open_kind != kind) {
        blk_stop(b);
        b->have_open = true;
        b->open_kind = kind;
        buf_clear(&b->text);
    }
    if (n) buf_append(&b->text, text, n);
    if (!b->streaming || !b->text.len) return;
    double now = mono_now();
    if (b->interval <= 0 || now >= b->next_flush) {
        engine_emit_record(
            b->e, rec_text(blk_type_name(kind), b->text.data, true));
        buf_clear(&b->text);
        b->next_flush = now + (b->interval > 0 ? b->interval : 0);
    }
}

/* external stop: pending final becomes a trailing partial, buffered text is
   flushed as the last partial; nothing keeps a signature or final flag */
void blk_abort(blkemit_t *b) {
    if (b->pending_final) {
        cJSON *r = b->pending_final;
        b->pending_final = NULL;
        cJSON_ReplaceItemInObjectCaseSensitive(r, "partial",
                                               cJSON_CreateBool(true));
        cJSON_DeleteItemFromObject(r, "signature");
        cJSON_DeleteItemFromObject(r, "usage");
        cJSON_DeleteItemFromObject(r, "finish_reason");
        engine_emit_record(b->e, r);
    }
    if (b->have_open && b->text.len) {
        engine_emit_record(
            b->e, rec_text(blk_type_name(b->open_kind), b->text.data, true));
        buf_clear(&b->text);
    }
    b->have_open = false;
}

/* ================= engine basics ================= */

engine_t *engine_new(emit_fn emit, void *ctx) {
    engine_t *e = calloc(1, sizeof *e);
    e->emit = emit;
    e->emit_ctx = ctx;
    e->mcp = (struct mcp_servers *)mcp_servers_new();
    e->tools = (struct tool_listing *)&e->mcp->listing;
    e->stream_interval = 1.0;
    e->tool_call_timeout = -1;
    e->llm_connect_timeout = 5;
    e->llm_read_timeout = 1200;
    e->max_tool_rounds = -1;
    e->compact_tokens = -1;
    e->compact_level = 3;
    return e;
}

void engine_free(engine_t *e) {
    if (!e) return;
    cJSON_Delete(e->llm);
    cJSON_Delete(e->options);
    cJSON_Delete(e->system);
    cJSON_Delete(e->tools_cfg);
    tlist_clear(&e->tr);
    mcp_servers_free((mcp_servers_t *)e->mcp);
    if (e->wire) e->wire->destroy(e->wire);
    for (size_t i = 0; i < e->npending; i++) cJSON_Delete(e->pending[i]);
    free(e->pending);
    free(e->terminal_id);
    for (size_t i = 0; i < e->nfr_seen; i++) free(e->fr_seen[i]);
    free(e->fr_seen);
    for (size_t i = 0; i < e->nfr_analyzed; i++) free(e->fr_analyzed[i]);
    free(e->fr_analyzed);
    for (size_t i = 0; i < e->nskill_loaded; i++) free(e->skill_loaded[i]);
    free(e->skill_loaded);
    cJSON_Delete(e->vision_pending_user);
    plugins_free(e->plugins);
    if (e->inq && !e->inq_shared)
        queue_free(e->inq); /* shared: the stdin reader may still push;
                               leaking at exit beats freeing under it
                               (ponytail: a self-pipe wake needs a real
                               caller - only the runner shares, and it is
                               about to _exit) */
    free(e);
}

void engine_emit_record(engine_t *e, cJSON *rec) {
    if (!rec) return;
    tlist_ingest(&e->tr, rec); /* transcript records only; others ignored */
    e->emit(e->emit_ctx, rec); /* sink consumes the record */
}

void engine_set_vision(engine_t *e, bool on) {
    if (!e || e->vision_tool == on) return;
    e->vision_tool = on;
    ((mcp_servers_t *)e->mcp)->vision = on;
    /* rebuild the listing so the entry appears/disappears now (reconcile
       rebuilds it on every tools-record change too) */
    mcp_listing_rebuild((mcp_servers_t *)e->mcp);
}

void engine_tool_preview(engine_t *e, const char *tool, const char *id,
                         const char *args, size_t n, bool done) {
    if (!e || !e->tool_preview || !args || !n) return;
    e->tool_preview(e->tool_preview_ctx, tool, id, args, n, done);
}

static void engine_emit_error(engine_t *e, const char *code, const char *msg,
                              bool fatal) {
    e->emit(e->emit_ctx, rec_error(code, msg, fatal));
}

void engine_rebuild_options_cache(engine_t *e) {
    e->max_tool_rounds = -1;
    e->tool_call_timeout = -1;
    e->stream_interval = 1.0;
    e->llm_connect_timeout = 5;
    e->llm_read_timeout = 1200;
    e->compact_tokens = -1;
    e->compact_level = 3;
    if (!e->options) return;
    static const struct {
        const char *name;
        size_t off; /* engine_t member, double or long */
        bool is_long;
    } NUM_OPTS[] = {
        { "max_tool_rounds", offsetof(engine_t, max_tool_rounds), true },
        { "tool_call_timeout", offsetof(engine_t, tool_call_timeout), false },
        { "stream_interval", offsetof(engine_t, stream_interval), false },
        { "llm_connect_timeout", offsetof(engine_t, llm_connect_timeout),
          false },
        { "llm_read_timeout", offsetof(engine_t, llm_read_timeout), false },
        { "compaction_tokens", offsetof(engine_t, compact_tokens), true },
        { "compaction_level", offsetof(engine_t, compact_level), true },
    };
    for (size_t i = 0; i < sizeof NUM_OPTS / sizeof NUM_OPTS[0]; i++) {
        const cJSON *f =
            cJSON_GetObjectItemCaseSensitive(e->options, NUM_OPTS[i].name);
        if (!cJSON_IsNumber(f)) continue;
        char *m = (char *)e + NUM_OPTS[i].off;
        if (NUM_OPTS[i].is_long) *(long *)m = (long)f->valuedouble;
        else *(double *)m = f->valuedouble;
    }
    /* the level outside 1-3 (or absent) means the default */
    if (e->compact_level < 1 || e->compact_level > 3) e->compact_level = 3;
    }

void engine_apply_config_record(engine_t *e, cJSON *tree) {
    switch (rec_classify(tree)) {
    case R_LLM:
        cJSON_Delete(e->llm);
        e->llm = cJSON_Duplicate(tree, 1);
        e->protocol = protocol_of(rec_str(tree, "endpoint_protocol"));
        e->llm_mark = e->tr.n;
        e->cfg_epoch++;
        break;
    case R_OPTIONS: {
        if (!e->options) e->options = cJSON_CreateObject();
        for (cJSON *f = tree->child; f; f = f->next) {
            if (f->string && !strcmp(f->string, "type")) continue;
            cJSON_DeleteItemFromObject(e->options, f->string);
            cJSON_AddItemToObject(e->options, f->string,
                                  cJSON_Duplicate(f, 1));
        }
        engine_rebuild_options_cache(e);
        break;
    }
    case R_SYSTEM:
        cJSON_Delete(e->system);
        e->system = cJSON_Duplicate(tree, 1);
        e->cfg_epoch++;
        break;
    case R_TOOLS:
        cJSON_Delete(e->tools_cfg);
        e->tools_cfg = cJSON_Duplicate(tree, 1);
        break;
    default:
        break;
    }
}

/* ================= record validation (shared by both input paths) ======== */

static char *validate_any_record(cJSON *tree) {
    int k = rec_classify(tree);
    switch (k) {
    case R_LLM: return validate_llm(tree);
    case R_TOOLS: return validate_tools(tree);
    case R_OPTIONS: return validate_options(tree);
    case R_SYSTEM:
    case R_USER: {
        const cJSON *c = cJSON_GetObjectItemCaseSensitive(tree, "content");
        return validate_content(c);
    }
    case R_THINKING:
    case R_RESPONSE:
        if (!rec_str(tree, "text")) return strdup("missing text field");
        return NULL;
    case R_TOOL_REQUEST: {
        if (!rec_str(tree, "tool")) return strdup("missing tool field");
        if (!rec_str(tree, "id")) return strdup("missing id field");
        const cJSON *a = cJSON_GetObjectItemCaseSensitive(tree, "arguments");
        if (a && !cJSON_IsObject(a)) return strdup("arguments must be an object");
        return NULL;
    }
    case R_TOOL_RESPONSE: {
        if (!rec_str(tree, "id")) return strdup("missing id field");
        if (!rec_str(tree, "text")) return strdup("missing text field");
        return NULL;
    }
    default:
        return NULL;
    }
}

static void emit_invalid(engine_t *e, const char *msg) {
    engine_emit_error(e, EC_INVALID_RECORD, msg, true);
}

/* ================= reading-state input dispatch ================= */

int engine_input_record(engine_t *e, cJSON *tree) {
    int k = rec_classify(tree);
    bool first = !e->first_record_seen;
    e->first_record_seen = true;
    switch (k) {
    case R_HEADER:
        if (first) {
            double v = rec_num(tree, "version", -1);
            if (v != 1) {
                emit_invalid(e, "unsupported header version");
                cJSON_Delete(tree);
                return 2;
            }
        }
        cJSON_Delete(tree);
        return 0;
    case R_START:
    case R_ERROR:
        cJSON_Delete(tree);
        return 0;
    case R_FLUSH: {
        cJSON_Delete(tree);
        bool first_flush = !e->ever_flushed;
        if (first_flush || e->records_since_flush > 0) {
            e->ever_flushed = true;
            return 1; /* start now */
        }
        engine_emit_error(
            e, EC_INVALID_RECORD,
            "bare flush: no new records since the previous one", false);
        return 0;
    }
    default: {
        if (k == R_UNKNOWN || k == R_AGENT || k == R_EXPOSE || k == R_HIDE) {
            emit_invalid(e, "unknown record type");
            cJSON_Delete(tree);
            return 2;
        }
        char *msg = validate_any_record(tree);
        if (msg) {
            emit_invalid(e, msg);
            free(msg);
            cJSON_Delete(tree);
            return 2;
        }
        if (k == R_LLM || k == R_TOOLS || k == R_OPTIONS || k == R_SYSTEM)
            engine_apply_config_record(e, tree);
        else
            tlist_ingest(&e->tr, tree);
        e->records_since_flush++;
        cJSON_Delete(tree);
        return 0;
    }
    }
}

/* ================= running-state drain + steering ================= */

static void pending_push(engine_t *e, cJSON *tree) {
    ptr_push((void ***)&e->pending, &e->npending, &e->cappending, tree);
}

typedef struct qmsg {
    int kind; /* Q_REC, Q_EOF, Q_IOERR, Q_BADLINE */
    cJSON *tree;
    char *msg;
} qmsg_t;
enum { Q_REC = 0, Q_EOF, Q_IOERR, Q_BADLINE };

static qmsg_t *qmsg_new(int kind, cJSON *tree, char *msg) {
    qmsg_t *m = calloc(1, sizeof *m);
    m->kind = kind;
    m->tree = tree;
    m->msg = msg;
    return m;
}

void engine_drain_input(engine_t *e) {
    if (!e->inq) return;
    for (;;) {
        qmsg_t *m = queue_try_pop(e->inq);
        if (!m) break;
        switch (m->kind) {
        case Q_EOF:
            e->stdin_eof = true;
            break;
        case Q_IOERR:
            e->stdin_ioerr = true;
            break;
        case Q_BADLINE:
            emit_invalid(e, m->msg ? m->msg : "malformed input");
            free(m->msg);
            e->fatal_code = EXIT_INVALID_RECORD;
            break;
        default: {
            cJSON *tree = m->tree;
            int k = rec_classify(tree);
            if (k == R_FLUSH) {
                cJSON_Delete(tree);
                if (e->records_since_flush > 0) e->flush_seen = true;
                else
                    engine_emit_error(
                        e, EC_INVALID_RECORD,
                        "bare flush: no new records since the previous one",
                        false);
            } else if (k == R_START || k == R_ERROR || k == R_HEADER) {
                cJSON_Delete(tree);
            } else {
                char *msg = validate_any_record(tree);
                if (msg) {
                    emit_invalid(e, msg);
                    free(msg);
                    cJSON_Delete(tree);
                    e->fatal_code = EXIT_INVALID_RECORD;
                } else {
                    pending_push(e, tree);
                    e->records_since_flush++;
                }
            }
            break;
        }
        }
        free(m);
        if (e->fatal_code || e->stdin_ioerr) {
            /* drain the rest silently: the process is stopping */
            while ((m = queue_try_pop(e->inq))) {
                cJSON_Delete(m->tree);
                free(m->msg);
                free(m);
            }
            break;
        }
    }
}

static bool steering_ready(engine_t *e) {
    return e->npending > 0 && (e->flush_seen || e->stdin_eof);
}

static int apply_steering(engine_t *e) {
    bool marker = e->flush_seen;
    e->flush_seen = false;
    e->records_since_flush = 0;
    if (marker) e->emit(e->emit_ctx, rec_start());
    for (size_t i = 0; i < e->npending; i++) {
        cJSON *tree = e->pending[i];
        int k = rec_classify(tree);
        if (k == R_TOOLS) {
            cJSON_Delete(e->tools_cfg);
            e->tools_cfg = cJSON_Duplicate(tree, 1);
            int rc = mcp_reconcile((mcp_servers_t *)e->mcp, e, e->tools_cfg);
            if (rc) {
                cJSON_Delete(tree);
                e->npending = 0;
                return rc;
            }
        } else if (k == R_LLM || k == R_OPTIONS || k == R_SYSTEM) {
            engine_apply_config_record(e, tree);
        } else {
            /* a steering user record meets the plugins' resume gate: a
               veto drops the record (and the whole steering batch) */
            if (k == R_USER && plugins_live(e)) {
                buf_t why;
                buf_init(&why);
                int v = engine_plugin_resume(e, "steer", tree, &why);
                if (v) {
                    char msg[512];
                    snprintf(msg, sizeof msg, "%.436s",
                             why.data && why.len
                                 ? why.data
                                 : "steering stopped by a plugin");
                    engine_emit_error(e, EC_PLUGIN_STOP, msg, false);
                    buf_free(&why);
                    cJSON_Delete(tree);
                    for (size_t j = i + 1; j < e->npending; j++)
                        cJSON_Delete(e->pending[j]);
                    e->npending = 0;
                    return 0;
                }
                buf_free(&why);
            }
            tlist_ingest(&e->tr, tree);
        }
        cJSON_Delete(tree);
    }
    e->npending = 0;
    return 0;
}

/* ================= start + turn loop ================= */

int engine_validate_start(engine_t *e) {
    if (!e->llm) {
        engine_emit_error(e, EC_INVALID_RECORD,
                          "missing llm record at conversation start", true);
        return EXIT_INVALID_RECORD;
    }
    bool any_user = false;
    for (size_t i = 0; i < e->tr.n; i++)
        if (e->tr.v[i]->kind == T_USER) any_user = true;
    if (!any_user) {
        engine_emit_error(e, EC_INVALID_RECORD,
                          "no user record in the transcript", true);
        return EXIT_INVALID_RECORD;
    }
    return 0;
}

int engine_start(engine_t *e) {
    int rc = engine_validate_start(e);
    if (rc) return rc;
    if (e->tools_cfg) {
        rc = mcp_reconcile((mcp_servers_t *)e->mcp, e, e->tools_cfg);
        if (rc) return rc;
    }
    e->running = true;
    return 0;
}

static wire_t *ensure_wire(engine_t *e) {
    if (e->wire && e->wire_proto == e->protocol) return e->wire;
    if (e->wire) {
        e->wire->destroy(e->wire);
        e->wire = NULL;
    }
    e->wire = e->wire_factory ? e->wire_factory(e) : wire_factory_default(e);
    e->wire_proto = e->protocol;
    return e->wire;
}

wire_t *wire_factory_default(engine_t *e) {
    switch (e->protocol) {
    case PROTO_RESPONSES: return wire_openai_new(PROTO_RESPONSES);
    case PROTO_ANTHROPIC: return wire_anthropic_new();
    default: return wire_openai_new(PROTO_OPENAI);
    }
}

const cJSON *wire_io_get(engine_t *e, const char *field) {
    const cJSON *io =
        cJSON_GetObjectItemCaseSensitive(e->llm, "inference_options");
    if (!io) return NULL;
    const cJSON *f = cJSON_GetObjectItemCaseSensitive(io, field);
    return cJSON_IsNull(f) ? NULL : f;
}

/* the completed wire turn's token usage as an {"input_tokens":...,
   "output_tokens":...} tree, NULL when the endpoint reported none */
static cJSON *wire_usage_tree(const wire_t *w) {
    double vin = 0, vout = 0;
    bool in = false, out = false;
    if (!w || !w->usage || !w->usage(w, &vin, &vout, &in, &out)) return NULL;
    cJSON *u = cJSON_CreateObject();
    cJSON_AddNumberToObject(u, "input_tokens", vin);
    cJSON_AddNumberToObject(u, "output_tokens", vout);
    return u;
}

void append_tool_json(buf_t *b, const tool_entry_t *t, const char *schema_field,
                      bool nested, bool flat_type, const char *tail) {
    if (nested)
        buf_append_str(b, "{\"type\":\"function\",\"function\":{\"name\":");
    else if (flat_type)
        /* responses api: flat, but the union discriminator is required */
        buf_append_str(b, "{\"type\":\"function\",\"name\":");
    else
        buf_append_str(b, "{\"name\":");
    buf_append_jstr(b, t->exposed_name);
    const cJSON *desc = cJSON_GetObjectItemCaseSensitive(t->tool, "description");
    if (cJSON_IsString(desc) && desc->valuestring) {
        buf_append_str(b, ",\"description\":");
        buf_append_jstr(b, desc->valuestring);
    }
    const cJSON *sch = cJSON_GetObjectItemCaseSensitive(t->tool, "inputSchema");
    if (sch) {
        buf_appendf(b, ",\"%s\":", schema_field);
        buf_append_tree(b, sch);
    }
    if (tail) buf_append_str(b, tail);
    buf_append_str(b, nested ? "}}" : "}");
}

int wire_http_verdict(int rc, http_req_t *req, blkemit_t *be, bool failed,
                      const char *fail_msg, bool with_type, turn_out_t *out) {
    if (rc == -1) {
        blk_abort(be);
        if (g_stop_flag) return TURN_ABORTED;
        out->error_rec = http_transport_error(req);
        return TURN_FATAL;
    }
    if (rc == 1) {
        out->error_rec = http_status_error(req, with_type);
        return TURN_FATAL;
    }
    if (failed) {
        out->error_rec = rec_error(EC_API_ERROR, fail_msg, true);
        return TURN_FATAL;
    }
    return 0;
}

static void synth_tool_response(engine_t *e, trec_t *r, const char *msg);

/* the engine-owned load_image (the --vision flag): the image block lands
   in the transcript as the next user record; the tool's own answer is a
   short text line. err/is_error carry a bad invocation */
static int vision_load_image(engine_t *e, cJSON *args, buf_t *text_out,
                             bool *is_error, char *err, size_t errsz) {
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(args, "path");
    if (!cJSON_IsString(p) || !p->valuestring[0]) {
        snprintf(err, errsz, "load_image: missing 'path' argument");
        buf_append_str(text_out, err);
        *is_error = true;
        return 0;
    }
    char lerr[512] = "";
    cJSON *blk = image_block_from_path(p->valuestring, lerr, sizeof lerr);
    if (!blk) {
        buf_append_str(text_out, lerr);
        *is_error = true;
        return 0;
    }
    /* the image rides its own user record after this tool_response */
    cJSON *user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "type", "user");
    cJSON *content = cJSON_AddArrayToObject(user, "content");
    cJSON_AddItemToArray(content, blk);
    char *desc = image_block_desc(blk);
    buf_append_str(text_out, "image attached: ");
    buf_append_str(text_out, desc ? desc : "image");
    free(desc);
    e->vision_pending_user = user; /* emitted right after the response */
    return 0;
}

/* ---- the agent's file_read enrichment ---- */

/* files with this many lines or more get the outline prefix on their
   first read; smaller ones are quoted whole anyway */
#define FR_ENRICH_MIN_LINES 100

/* tiny strdup-set used by the fr_seen/fr_analyzed path and the skill
   dedupe list: plain strcmp membership + grow-on-push */
static bool strset_in(char **set, size_t n, const char *s) {
    for (size_t i = 0; i < n; i++)
        if (!strcmp(set[i], s)) return true;
    return false;
}

static void strset_add(char ***set, size_t *n, size_t *cap, const char *s) {
    if (strset_in(*set, *n, s)) return;
    if (*n == *cap) {
        size_t nc = *cap ? *cap * 2 : 8;
        char **v = realloc(*set, nc * sizeof(char *));
        if (!v) return; /* state loss only: the worst case is a second
                           enrichment or a missed one */
        *set = v;
        *cap = nc;
    }
    char *d = strdup(s);
    if (!d) return;
    (*set)[(*n)++] = d;
}

/* rebuild the skill dedupe list from the system record's <skill name="...">
   blocks (a replayed store carries the blocks but not the list) */
void engine_skill_loaded_rebuild(engine_t *e) {
    for (size_t i = 0; i < e->nskill_loaded; i++) free(e->skill_loaded[i]);
    e->nskill_loaded = 0;
    const cJSON *content =
        e->system
            ? cJSON_GetObjectItemCaseSensitive(e->system, "content") : NULL;
    if (!cJSON_IsArray(content)) return;
    for (const cJSON *blk = content->child; blk; blk = blk->next) {
        if (strcmp(rec_str(blk, "type") ? rec_str(blk, "type") : "",
                   "text") != 0)
            continue;
        const char *text = rec_str(blk, "text");
        if (!text) continue;
        const char *p = text;
        for (;;) {
            p = strstr(p, "<skill name=\"");
            if (!p) break;
            p += strlen("<skill name=\"");
            const char *q = strchr(p, '"');
            if (!q || q == p) break;
            char name[256];
            size_t n = (size_t)(q - p);
            if (n >= sizeof name) n = sizeof name - 1;
            memcpy(name, p, n);
            name[n] = 0;
            strset_add(&e->skill_loaded, &e->nskill_loaded,
                       &e->capskill_loaded, name);
            p = q + 1;
        }
    }
}

/* the first file_read of a path the model never analyzed, on a file
   over the line threshold, is prefixed with its file_analyze output
   and a blank line. the path is marked seen either way, so the model's
   second read is a plain one. builtin server only: a user server's
   same-named tool is not the bundled schema */
static void fr_enrich(engine_t *e, trec_t *r, buf_t *text) {
    if (!r->tool || !r->args) return;
    mcp_servers_t *m = (mcp_servers_t *)e->mcp;
    bool read = !strcmp(r->tool, "file_read");
    bool analyze = !strcmp(r->tool, "file_analyze");
    if (!read && !analyze) return;
    if (!mcp_tool_of_server(m, r->tool, "builtin")) return;
    const char *path =
        rec_str(r->args, "path");
    if (!path || !*path) return;
    if (analyze) {
        strset_add(&e->fr_analyzed, &e->nfr_analyzed, &e->cfr_analyzed, path);
        return;
    }
    if (strset_in(e->fr_seen, e->nfr_seen, path)) return;
    strset_add(&e->fr_seen, &e->nfr_seen, &e->cfr_seen, path);
    if (strset_in(e->fr_analyzed, e->nfr_analyzed, path)) return;
    if (!text || !text->data) return;
    /* line count of the whole file (a cheap scan: newline bytes) */
    FILE *f = fopen(path, "rb");
    if (!f) return;
    unsigned long long nlines = 0;
    int c, last = '\n';
    while ((c = fgetc(f)) != EOF) {
        if (c == '\n') nlines++;
        last = c;
    }
    fclose(f);
    if (last != '\n' && last != EOF) nlines++;
    if (nlines < FR_ENRICH_MIN_LINES) return;
    /* the outline: the bundled file_analyze, in-process */
    buf_t ja;
    buf_init(&ja);
    buf_append_str(&ja, "{\"path\":");
    cJSON *pstr = cJSON_CreateString(path);
    char *pjs = pstr ? cJSON_PrintUnformatted(pstr) : NULL;
    cJSON_Delete(pstr);
    if (!pjs) {
        buf_free(&ja);
        return;
    }
    buf_append_str(&ja, pjs);
    cJSON_free(pjs);
    buf_append_byte(&ja, '}');
    char *outline = builtin_tool_call_text("file_analyze", ja.data);
    buf_free(&ja);
    if (!outline) return; /* unsupported type: no prefix, plain read */
    buf_t nb;
    buf_init(&nb);
    buf_append_str(&nb, outline);
    free(outline);
    buf_append_byte(&nb, '\n');
    if (nb.data && nb.len && nb.data[nb.len - 1] != '\n')
        buf_append_byte(&nb, '\n');
    buf_append(&nb, text->data, text->len);
    buf_free(text);
    *text = nb;
    }

    /* agent mode: a skill body is appended to the system record as
    a `<skill name="...">` block - the load path both the skills_read
    intercept (below) and the user's /skills command (repl.c) ride.
    name is the lookup key of the dedupe list; body the raw skill text.
    returns 0 loaded, 1 already loaded, -1 validation failure - the
    caller then falls back to the plain response */
    int engine_skill_load(engine_t *e, const char *name, const char *body) {
    if (!name || !*name) name = "skill";
    if (strset_in(e->skill_loaded, e->nskill_loaded, name)) return 1;
    buf_t b;
    buf_init(&b);
    buf_append_str(&b, "<skill name=\"");
    buf_append_str(&b, name);
    buf_append_str(&b, "\">\n");
    buf_append_str(&b, body);
    buf_append_byte(&b, '\n');
    buf_append_str(&b, "</skill>");
    if (!b.data) { buf_free(&b); return -1; }

    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "type", "system");
    cJSON *content = cJSON_AddArrayToObject(sys, "content");
    const cJSON *cur =
        e->system
            ? cJSON_GetObjectItemCaseSensitive(e->system, "content") : NULL;
    if (cJSON_IsArray(cur))
        for (const cJSON *blk = cur->child; blk; blk = blk->next)
            cJSON_AddItemToArray(content, cJSON_Duplicate((cJSON *)blk, 1));
    cJSON *nblk = cJSON_CreateObject();
    cJSON_AddStringToObject(nblk, "type", "text");
    cJSON_AddStringToObject(nblk, "text", b.data);
    cJSON_AddItemToArray(content, nblk);
    buf_free(&b);

    char *m = validate_content(content);
    if (m) {
        free(m);
        cJSON_Delete(sys);
        return -1;
    }
    engine_apply_config_record(e, sys); /* replaces e->system, cfg_epoch++ */
    /* the sink (and thus the store) must see the new system record:
        engine_apply_config_record emits nothing on its own */
    engine_emit_record(e, cJSON_Duplicate(sys, 1));
    cJSON_Delete(sys);
    strset_add(&e->skill_loaded, &e->nskill_loaded, &e->capskill_loaded,
               name);
    return 0;
    }

    bool engine_skill_loaded(const engine_t *e, const char *name) {
    return name && strset_in(e->skill_loaded, e->nskill_loaded, name);
    }

static void run_tool(engine_t *e, trec_t *r) {
    buf_t text;
    buf_init(&text);
    bool is_err = false;
    char err[512] = "";
    e->usage = (mcp_usage_t){0};
    int rc = 0;
    /* the plugins' gate on the tool call itself: a non-empty verdict
       denies it - the tool never runs, the model reads the reason */
    if (plugins_live(e)) {
        buf_t why;
        buf_init(&why);
        cJSON *params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "id", r->id ? r->id : "");
        cJSON_AddStringToObject(params, "name", r->tool ? r->tool : "");
        cJSON_AddItemToObject(params, "arguments",
                              r->args ? cJSON_Duplicate(r->args, 1)
                                      : cJSON_CreateObject());
        int v = plugins_request(e->plugins, "llmkit/toolCall", params, &why);
        if (v) {
            char msg[512];
            snprintf(msg, sizeof msg, "tool %.200s denied: %.256s",
                     r->tool ? r->tool : "?",
                     why.data ? why.data : "denied by a plugin");
            synth_tool_response(e, r, msg);
            engine_emit_error(e, EC_TOOL_FAILED, msg, false);
            buf_free(&why);
            buf_free(&text);
            return;
        }
        buf_free(&why);
    }
    if (e->vision_tool && r->tool && !strcmp(r->tool, "load_image")) {
        rc = vision_load_image(e, r->args, &text, &is_err, err, sizeof err);
    } else if (e->tool_exec) {
        rc = e->tool_exec(e, r->tool, r->args, &text, &is_err, err,
                          sizeof err);
    } else {
        rc = mcp_call((mcp_servers_t *)e->mcp, r->tool, r->args, &text, &is_err,
                      err, sizeof err, e->tool_call_timeout, &e->usage);
    }
    if (rc == 2) {
        engine_emit_record(e, rec_tool_response(
                                  r->id,
                                  text.len ? text.data
                                           : (err[0] ? err : "tool timed out"),
                                  true));
        engine_emit_error(e, EC_TOOL_TIMEOUT, err[0] ? err : "tool timed out",
                          false);
    } else if (rc == 1) {
        engine_emit_record(
            e, rec_tool_response(r->id,
                                 text.len ? text.data
                                          : (err[0] ? err : "tool failed"),
                                 true));
        engine_emit_error(e, EC_TOOL_FAILED, err[0] ? err : "tool failed",
                          false);
    } else {
        /* the agent's file_read enrichment: the first read of a file
           the model never analyzed, when the file is big, is prefixed
           with its file_analyze outline (builtin server only) */
        if (!is_err) fr_enrich(e, r, &text);
        /* the plugins' gate on the tool result before it reaches the
           transcript (and the model): a non-empty verdict discards the
           real result, the model reads the denial instead */
        const char *result_text = text.data ? text.data : "";
        if (plugins_live(e) && !is_err) {
            buf_t why;
            buf_init(&why);
            cJSON *params = cJSON_CreateObject();
            cJSON_AddStringToObject(params, "id", r->id ? r->id : "");
            cJSON_AddStringToObject(params, "name", r->tool ? r->tool : "");
            cJSON_AddItemToObject(params, "arguments",
                                  r->args ? cJSON_Duplicate(r->args, 1)
                                          : cJSON_CreateObject());
            size_t rlen = strlen(result_text);
            bool trunc = rlen > PLUGIN_RESULT_CAP;
            cJSON_AddStringToObject(params, "result",
                                    trunc ? "" : result_text);
            if (trunc) {
                buf_t head;
                buf_init(&head);
                buf_append(&head, result_text, PLUGIN_RESULT_CAP);
                buf_append_byte(&head, '\0');
                cJSON_ReplaceItemInObjectCaseSensitive(
                    params, "result", cJSON_CreateString(head.data));
                buf_free(&head);
            }
            cJSON_AddBoolToObject(params, "isError", false);
            cJSON_AddBoolToObject(params, "truncated", trunc);
            int v = plugins_request(e->plugins, "llmkit/toolCallResult",
                                    params, &why);
            if (v) {
                char msg[512];
                snprintf(msg, sizeof msg, "tool %.200s denied: %.256s",
                         r->tool ? r->tool : "?",
                         why.data ? why.data : "denied by a plugin");
                cJSON *denied = rec_tool_response(r->id, msg, true);
                if (e->usage.have)
                    rec_attach_usage(denied, e->usage.in, e->usage.out);
                engine_emit_record(e, denied);
                engine_emit_error(e, EC_TOOL_FAILED, msg, false);
                free(why.data);
                goto tool_result_done;
            }
            free(why.data);
            }
            /* agent mode: skills_read success - the body goes into the
            system record as a skill block, the model just reads
            "skill loaded" (dedupe by name: no second block) */
            if (e->skill_inject && !is_err && r->tool &&
                !strcmp(r->tool, "skills_read") && result_text[0]) {
            const char *name = rec_str(r->args, "name");
            if (engine_skill_load(e, name, result_text) >= 0) {
                cJSON *rec =
                    rec_tool_response(r->id, "skill loaded", false);
                if (e->usage.have)
                    rec_attach_usage(rec, e->usage.in, e->usage.out);
                engine_emit_record(e, rec);
                goto tool_result_done;
            }
            /* validation failed: fall through to the plain body */
            }
            cJSON *rec =
            rec_tool_response(r->id, result_text, is_err);
        /* helper-reported usage rides the ok-branch record (design) */
        if (e->usage.have) rec_attach_usage(rec, e->usage.in, e->usage.out);
        engine_emit_record(e, rec);
        if (is_err)
            engine_emit_error(e, EC_TOOL_FAILED,
                              text.data ? text.data : "tool failed", false);
    }
tool_result_done: /* early deny path above lands here (vision below) */
    /* load_image: the image block follows the tool_response as its own
       user record (transcript + sink; the wire groups it as G_USER) */
    if (e->vision_pending_user) {
        cJSON *u = e->vision_pending_user;
        e->vision_pending_user = NULL;
        char *m = validate_content(
            cJSON_GetObjectItemCaseSensitive(u, "content"));
        if (m) {
            engine_emit_error(e, EC_INVALID_RECORD, m, true);
            free(m);
            e->fatal_code = EXIT_INVALID_RECORD;
            cJSON_Delete(u);
        } else {
            engine_emit_record(e, u);
        }
    }
    buf_free(&text);
}

static void synth_tool_response(engine_t *e, trec_t *r, const char *msg) {
    engine_emit_record(e, rec_tool_response(r->id, msg, true));
}

/* repl owns a session that continues after engine_run endings: the mcp
   children are not killed mid-session, engine_free tears them down once
   (design sec.8/12) */
static void engine_mcp_shutdown(engine_t *e) {
    if (e->keep_mcp) return;
    mcp_kill_all((mcp_servers_t *)e->mcp);
}

/* the drop rule's report: records that never received a flush */
static void report_dropped(engine_t *e, size_t n) {
    if (!n) return;
    char msg[128];
    snprintf(msg, sizeof msg,
             "%zu record(s) received without a flush were dropped", n);
    engine_emit_error(e, EC_IO_ERROR, msg, false);
}

static void pending_clear(engine_t *e) {
    for (size_t i = 0; i < e->npending; i++) cJSON_Delete(e->pending[i]);
    e->npending = 0;
}

/* the verdict every post-turn drain shares: 0 = proceed, else the exit
   code (already emitted, mcp already shut down) */
static int engine_drain_status(engine_t *e) {
    if (e->fatal_code) {
        engine_mcp_shutdown(e);
        return e->fatal_code;
    }
    if (e->stdin_ioerr) {
        engine_emit_error(e, EC_IO_ERROR, "stdin read failed", true);
        engine_mcp_shutdown(e);
        return EXIT_IO_ERROR;
    }
    return 0;
}

int engine_stop_orderly(engine_t *e) {
    report_dropped(e, e->npending);
    pending_clear(e);
    engine_emit_error(e, EC_INTERRUPTED, "conversation stopped externally",
                      true);
    engine_mcp_shutdown(e);
    return EXIT_INTERRUPTED;
}

int engine_pre_start_stop(engine_t *e) {
    report_dropped(e, e->records_since_flush);
    engine_mcp_shutdown(e);
    return EXIT_INTERRUPTED;
}

/* ================= llm call retry (agent, sec.12) ================= */

/* the fibonacci schedule without its initial numbers: attempt k waits
   2,3,5,8,13,21,34,... seconds. Unbounded by design - the growing delay
   is the only limit; SIGINT ends any wait */
static double fib_delay_sec(long attempt) {
    double a = 2, b = 3;
    for (long i = 1; i < attempt; i++) {
        double next = a + b;
        a = b;
        b = next;
    }
    return a;
}

/* a wait SIGINT can end: false when the user stopped the session before
   the delay elapsed */
static bool wait_stop_aware(double seconds) {
    double deadline = mono_now() + seconds;
    while (!g_stop_flag) {
        double left = deadline - mono_now();
        if (left <= 0) return true;
        int ms = left < 0.2 ? (int)(left * 1000.0) : 200;
        msleep(ms < 1 ? 1 : ms);
    }
    return false;
}

/* retryability of a failed llm round, judged from its error record.
   Transport failures and streams that died mid-response carry no HTTP
   status - always worth another attempt. A status decides the rest:
   408, 429 and the 5xx family yes, every other 4xx no (the request
   itself is wrong and would fail again). A 429's Retry-After rides the
   record as seconds when the endpoint sent the delta-seconds form; the
   caller waits at least that long. */
static bool llm_error_retryable(const cJSON *rec, double *retry_after) {
    *retry_after = 0;
    if (!rec) return false;
    const cJSON *st = cJSON_GetObjectItemCaseSensitive(rec, "status");
    if (cJSON_IsNumber(st)) {
        long s = (long)st->valuedouble;
        if (s != 408 && s != 429 && s < 500) return false;
        const cJSON *ra =
            cJSON_GetObjectItemCaseSensitive(rec, "retry_after");
        if (cJSON_IsNumber(ra) && ra->valuedouble >= 0)
            *retry_after = ra->valuedouble;
        return true;
    }
    const char *code = rec_str(rec, "code");
    return code && (!strcmp(code, EC_CONNECT_FAILED) ||
                    !strcmp(code, EC_HTTP_ERROR) ||
                    !strcmp(code, EC_API_ERROR));
}

/* the conversationStop event: fires at every engine_run ending, the
   same moments --end-turn-command observes. reason mirrors the exit
   code families */
static const char *plugin_stop_reason(int rc) {
    switch (rc) {
    case EXIT_OK: return "completed";
    case EXIT_INTERRUPTED: return "interrupted";
    case EXIT_MAX_TOOL_ROUNDS: return "max_rounds";
    case EXIT_TERMINAL_TOOL: return "terminal";
    default: return "error";
    }
}

static void plugin_conversation_stop(engine_t *e, int rc) {
    if (!plugins_live(e)) return;
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "reason", plugin_stop_reason(rc));
    cJSON_AddNumberToObject(params, "exit_code", rc);
    plugins_notify(e->plugins, "llmkit/conversationStop", params);
}

/* ================= automatic compaction ================= */

/* the token reading of the round that just ended: the wire's last usage
   (input_tokens = the conversation's size as the endpoint counts it) */
static double last_input_tokens(const wire_t *w) {
    double vin = 0, vout = 0;
    bool in = false, out = false;
    if (!w || !w->usage || !w->usage(w, &vin, &vout, &in, &out)) return -1;
    return in ? vin : -1;
}

/* one text-block user record through the transcript and the sink: the
   compaction ask and the resume record ride this (a mid-conversation
   message to the model - a system record would replace the whole
   prompt, a user record is the channel steering uses too) */
static void emit_user_text(engine_t *e, const char *text) {
    cJSON *user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "type", "user");
    cJSON *content = cJSON_AddArrayToObject(user, "content");
    cJSON *blk = cJSON_CreateObject();
    cJSON_AddStringToObject(blk, "type", "text");
    cJSON_AddStringToObject(blk, "text", text);
    cJSON_AddItemToArray(content, blk);
    engine_emit_record(e, user);
}

/* the compaction itself: the transcript compacts in place, the llm mark
   recounts as the survivors of the records it covered, both wires
   rebuild their serialized history (cfg_epoch), the sink's file mirror
   rewrites through the callback */
static void compaction_apply(engine_t *e) {
    int level = e->compact_level;
    size_t mark_old = e->llm_mark, mark_new = 0;
    for (size_t i = 0; i < mark_old && i < e->tr.n; i++)
        if (!trec_drops(e->tr.v[i], level)) mark_new++;
    size_t before, after;
    size_t removed = tlist_compact(&e->tr, level, &before, &after);
    e->llm_mark = mark_new;
    e->cfg_epoch++;
    e->compactions++;
    e->compact_armed = false;
    char msg[160];
    snprintf(msg, sizeof msg,
             "automatic compaction: level %d, %zu records removed, "
             "%zu -> %zu bytes",
             level, removed, before, after);
    engine_emit_error(e, EC_COMPACTION, msg, false);
    if (e->on_compacted) e->on_compacted(e->on_compacted_ctx, e);
}

/* the post-round check: the limit is armed, the reading is known and
   over it, and the conversation carries something worth compacting (a
   tool round already landed - nothing to shrink on a fresh chat) */
static bool compaction_due(const engine_t *e) {
    if (e->compact_tokens <= 0 || e->compact_armed) return false;
    bool any_tool = false;
    for (size_t i = 0; i < e->tr.n; i++)
        if (e->tr.v[i]->kind == T_TREQ || e->tr.v[i]->kind == T_TRESP) {
            any_tool = true;
            break;
        }
    if (!any_tool) return false;
    double tin = last_input_tokens(e->wire);
    return tin >= 0 && tin >= (double)e->compact_tokens;
}

static int engine_run_inner(engine_t *e);

int engine_run(engine_t *e) {
    int rc = engine_run_inner(e);
    plugin_conversation_stop(e, rc);
    return rc;
}

static int engine_run_inner(engine_t *e) {
    long turns = 0;
    long retries = 0; /* consecutive retried llm calls; reset on success */
    for (;;) {
        if (g_stop_flag) {
            /* records received before the stop still get the drop rule */
            engine_drain_input(e);
            return engine_stop_orderly(e);
        }
        if (e->max_tool_rounds >= 0 && turns >= e->max_tool_rounds) {
            engine_emit_error(e, EC_MAX_ROUNDS,
                              "max_tool_rounds exceeded: the turn that would "
                              "exceed the limit is not started",
                              true);
            return EXIT_MAX_TOOL_ROUNDS;
        }
        wire_t *w = ensure_wire(e);
        turn_out_t out;
        size_t tr_before = e->tr.n;
        double t0 = mono_now();
        int kind = w->turn(w, e, &out);
        double turn_s = mono_now() - t0;
        if (out.final_rec) {
            char ts[32];
            stamp_now(ts, sizeof ts);
            cJSON_AddStringToObject(out.final_rec, "timestamp", ts);
            cJSON_AddNumberToObject(out.final_rec, "duration_s", turn_s);
            if (e->wire) {
                /* the wire may have attached usage itself (the stream's
                   final record): a second key would duplicate it */
                if (!cJSON_GetObjectItemCaseSensitive(out.final_rec, "usage")) {
                    cJSON *ut = wire_usage_tree(e->wire);
                    if (ut) cJSON_AddItemToObject(out.final_rec, "usage", ut);
                }
            }
        }
        if (kind == TURN_FATAL) {
            const char *code = rec_str(out.error_rec, "code");
            int rc = exit_code_of(code);
            double ra = 0;
            if (e->llm_retry && llm_error_retryable(out.error_rec, &ra)) {
                retries++;
                double delay = fib_delay_sec(retries);
                if (ra > delay) delay = ra; /* the endpoint's own floor */
                /* shown, not fatal: the round is about to be retried */
                char msg[896];
                const char *m = rec_str(out.error_rec, "message");
                snprintf(msg, sizeof msg,
                         "%s%sretry %ld: next attempt in %.0fs",
                         m ? m : "", (m && *m) ? " - " : "", retries, delay);
                cJSON_ReplaceItemInObjectCaseSensitive(
                    out.error_rec, "message", cJSON_CreateString(msg));
                cJSON_ReplaceItemInObjectCaseSensitive(
                    out.error_rec, "fatal", cJSON_CreateBool(false));
                engine_emit_record(e, out.error_rec);
                /* the retry resends the round's whole input: drop what the
                   failed attempt streamed into the transcript (it stays on
                   the display and in the store - cosmetic only) */
                tlist_truncate(&e->tr, tr_before);
                if (!wait_stop_aware(delay)) {
                    engine_drain_input(e); /* drop rule for pre-stop records */
                    return engine_stop_orderly(e);
                }
                continue;
            }
            e->emit(e->emit_ctx, out.error_rec);
            engine_mcp_shutdown(e);
            return rc;
        }
        if (kind == TURN_ABORTED) {
            engine_drain_input(e); /* drop rule for pre-stop records */
            return engine_stop_orderly(e);
        }
        turns++;
        retries = 0; /* the call went through: the schedule starts over */

        if (kind == TURN_TOOLS) {
            bool susp_int = false, susp_steer = false, term = false;
            for (size_t i = tr_before; i < e->tr.n; i++) {
                trec_t *r = e->tr.v[i];
                if (r->kind != T_TREQ) continue;
                if (term) {
                    /* the terminal ending supersedes every other
                       suspension: the conversation was already ending */
                    synth_tool_response(
                        e, r, "a terminal tool ended the conversation");
                    continue;
                }
                if (susp_int) {
                    synth_tool_response(e, r, "conversation interrupted");
                    continue;
                }
                if (susp_steer) {
                    synth_tool_response(e, r,
                                        "the user steered the conversation");
                    continue;
                }
                engine_drain_input(e);
                int drc = engine_drain_status(e);
                if (drc) return drc;
                if (g_stop_flag) {
                    susp_int = true;
                    synth_tool_response(e, r, "conversation interrupted");
                    continue;
                }
                if (e->npending && e->flush_seen) {
                    susp_steer = true;
                    synth_tool_response(e, r,
                                        "the user steered the conversation");
                    continue;
                }
                run_tool(e, r);
                if (mcp_tool_is_terminal((mcp_servers_t *)e->mcp, r->tool)) {
                    term = true;
                    free(e->terminal_id);
                    e->terminal_id = strdup(r->id);
                }
            }
            engine_drain_input(e);
            int drc = engine_drain_status(e);
            if (drc) return drc;
            if (term) {
                /* terminal ending (design sec.4): requested, not an error -
                   no error record for it, and it outranks a simultaneous
                   external stop. Steering not yet applied is dropped;
                   records without a flush get the drop rule. */
                if (e->npending && !e->flush_seen && !e->stdin_eof)
                    report_dropped(e, e->npending);
                pending_clear(e);
                engine_mcp_shutdown(e);
                return EXIT_TERMINAL_TOOL;
            }
            if (g_stop_flag) return engine_stop_orderly(e);
            if (steering_ready(e)) {
                int rc = apply_steering(e);
                if (rc) {
                    engine_mcp_shutdown(e);
                    return rc;
                }
            }
            /* the handoff: the ask landed and the model's tool calls it
               may have made first are answered - this completed batch
               closes the turn that ends it. the compaction runs now, the
               resume record restarts the work on the next round */
            if (e->compact_armed && e->compact_tokens > 0) {
                compaction_apply(e);
                emit_user_text(e, prompt_compaction_resume);
            } else if (compaction_due(e)) {
                emit_user_text(e, prompt_compaction_ask);
                e->compact_armed = true;
            }
            continue; /* next turn */
        }

        /* TURN_FINAL */
        engine_drain_input(e);
        int drc = engine_drain_status(e);
        if (drc) {
            engine_emit_record(e, out.final_rec);
            return drc;
        }
        if (g_stop_flag) {
            engine_emit_record(e, out.final_rec);
            return engine_stop_orderly(e);
        }
        if (steering_ready(e)) {
            engine_emit_record(e, out.final_rec);
            int rc = apply_steering(e);
            if (rc) {
                engine_mcp_shutdown(e);
                return rc;
            }
            continue;
        }
        /* the handoff closed by a final response: the summary stands as
           the turn's answer, the compaction runs now and the resume
           record restarts the work (the conversation goes on: the turn
           does not end here). the stop flag outranks it - a Ctrl-C during
           the summary ends the turn with the compaction still pending */
        if (e->compact_armed && e->compact_tokens > 0 && !g_stop_flag &&
            !e->npending) {
            engine_emit_record(e, out.final_rec);
            compaction_apply(e);
            emit_user_text(e, prompt_compaction_resume);
            continue;
        }
        if (e->npending) {
            /* drop rule: records that never received a flush (stdin open) */
            report_dropped(e, e->npending);
            engine_emit_record(e, out.final_rec);
            engine_mcp_shutdown(e);
            return EXIT_OK;
        }
        /* the budget check on a plain final turn: the ask lands now, the
           next turn's answer is the handoff */
        if (compaction_due(e)) {
            engine_emit_record(e, out.final_rec);
            emit_user_text(e, prompt_compaction_ask);
            e->compact_armed = true;
            continue;
        }
        engine_emit_record(e, out.final_rec);
        engine_mcp_shutdown(e);
        return EXIT_OK;
        }
        }

/* ================= stdin reader thread ================= */

static void reader_on_line(void *ctx, char *line) {
    engine_t *e = ctx;
    cJSON *t = jsonl_parse_line(line);
    free(line);
    if (t) queue_push(e->inq, qmsg_new(Q_REC, t, NULL));
    else
        queue_push(e->inq,
                   qmsg_new(Q_BADLINE, NULL, strdup("malformed json line")));
}

void *stdin_reader_thread(void *arg) {
    engine_t *e = arg;
    jsonl_pusher_t p;
    jsonl_pusher_init(&p, reader_on_line, e);
    char bbuf[8192];
    for (;;) {
        ssize_t n = read(STDIN_FILENO, bbuf, sizeof bbuf);
        if (n < 0) {
            if (errno == EINTR) {
                if (g_stop_flag) break; /* records after the stop are not read */
                continue;
            }
            queue_push(e->inq, qmsg_new(Q_IOERR, NULL, NULL));
            break;
        }
        if (n == 0) {
            if (jsonl_eof(&p) != 0)
                queue_push(e->inq, qmsg_new(
                                       Q_BADLINE, NULL,
                                       strdup("invalid utf-8 or NUL byte in input")));
            queue_push(e->inq, qmsg_new(Q_EOF, NULL, NULL));
            break;
        }
        if (g_stop_flag) break; /* discard: the stop is already committed */
        if (jsonl_feed(&p, bbuf, (size_t)n) != 0) {
            queue_push(e->inq,
                       qmsg_new(Q_BADLINE, NULL,
                                strdup("invalid utf-8 or NUL byte in input")));
            break;
        }
    }
    jsonl_pusher_free(&p);
    return NULL;
}

/* ================= test hooks ================= */

void engine_test_push_record(engine_t *e, cJSON *tree) {
    if (!e->inq) e->inq = queue_new();
    queue_push(e->inq, qmsg_new(Q_REC, tree, NULL));
}

void engine_test_push_eof(engine_t *e) {
    if (!e->inq) e->inq = queue_new();
    queue_push(e->inq, qmsg_new(Q_EOF, NULL, NULL));
}

/* ================= runner command ================= */

static int runner_attempt_start(engine_t *e, bool via_flush) {
    int rc = engine_start(e);
    if (rc) return rc;
    e->records_since_flush = 0;
    if (via_flush) e->emit(e->emit_ctx, rec_start());
    return 0;
}

int cmd_runner(int argc, char **argv) {
    signals_init();
    /* --vision: the engine-owned load_image tool rides the listing */
    bool vision = false;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--vision")) vision = true;
        else {
            fprintf(stderr, "usage: llmkit runner [--vision] < records.jsonl\n");
            return EXIT_OUT_OF_CHANNEL;
        }
    }
    engine_t *e = engine_new(jsonl_stdout_sink, NULL);
    if (vision) engine_set_vision(e, true);
    e->emit(e->emit_ctx, cJSON_Parse("{\"type\":\"header\",\"version\":1}"));
    e->inq = queue_new();
    e->inq_shared = true;
    thread_start_detached(stdin_reader_thread, e);

    int code = 0;
    bool started = false;
    while (!started) {
        /* interruptible wait: a SIGINT before the start must reach the
           pre-start stop path, and the condvar wait does not wake on a
           signal - poll with a short timeout and watch the flag */
        qmsg_t *m = NULL;
        while (!m && !g_stop_flag && !queue_closed(e->inq))
            m = queue_pop_timeout(e->inq, 0.2);
        if (!m) break; /* stop flag, or queue closed and empty */
        int kind = m->kind;
        cJSON *tree = m->tree;
        char *msg = m->msg;
        free(m);
        if (g_stop_flag) {
            cJSON_Delete(tree);
            free(msg);
            code = engine_pre_start_stop(e);
            goto done;
        }
        switch (kind) {
        case Q_EOF: {
            int src = runner_attempt_start(e, false);
            if (src) {
                code = src;
                goto done;
            }
            started = true;
            break;
        }
        case Q_IOERR:
            engine_emit_error(e, EC_IO_ERROR, "stdin read failed", true);
            code = EXIT_IO_ERROR;
            goto done;
        case Q_BADLINE:
            emit_invalid(e, msg ? msg : "malformed input");
            free(msg);
            code = EXIT_INVALID_RECORD;
            goto done;
        default: {
            int r = engine_input_record(e, tree); /* consumes tree */
            if (r == 1) {
                int src = runner_attempt_start(e, true);
                if (src) {
                    code = src;
                    goto done;
                }
                started = true;
            } else if (r == 2) {
                code = EXIT_INVALID_RECORD;
                goto done;
            }
            break;
        }
        }
    }
    if (g_stop_flag && !started) {
        code = engine_pre_start_stop(e);
        goto done;
    }
    if (started) code = engine_run(e);
done:
    mcp_kill_all((mcp_servers_t *)e->mcp);
    engine_free(e);
    return code;
}
