/* jsonl.c - input pipeline, validation, record builders, transcript (design sec.3). */
#include "llmkit.h"

#include <stdlib.h>
#include <string.h>

int exit_code_of(const char *code) {
    if (!code) return EXIT_OUT_OF_CHANNEL;
    if (!strcmp(code, EC_INVALID_RECORD)) return EXIT_INVALID_RECORD;
    if (!strcmp(code, EC_CONNECT_FAILED)) return EXIT_CONNECT_FAILED;
    if (!strcmp(code, EC_HTTP_ERROR)) return EXIT_HTTP_ERROR;
    if (!strcmp(code, EC_API_ERROR)) return EXIT_API_ERROR;
    if (!strcmp(code, EC_MAX_ROUNDS)) return EXIT_MAX_TOOL_ROUNDS;
    if (!strcmp(code, EC_IO_ERROR)) return EXIT_IO_ERROR;
    if (!strcmp(code, EC_INTERRUPTED)) return EXIT_INTERRUPTED;
    return EXIT_OUT_OF_CHANNEL;
}

int protocol_of(const char *s) {
    if (!s) return -1;
    if (!strcmp(s, "openai")) return PROTO_OPENAI;
    if (!strcmp(s, "openai_responses")) return PROTO_RESPONSES;
    if (!strcmp(s, "anthropic")) return PROTO_ANTHROPIC;
    return -1;
}

/* ---- classification ---- */

static const struct { const char *name; int kind; } rec_names[] = {
    {"header", R_HEADER},         {"llm", R_LLM},
    {"tools", R_TOOLS},           {"options", R_OPTIONS},
    {"system", R_SYSTEM},         {"user", R_USER},
    {"flush", R_FLUSH},           {"start", R_START},
    {"error", R_ERROR},           {"thinking", R_THINKING},
    {"response", R_RESPONSE},     {"tool_request", R_TOOL_REQUEST},
    {"tool_response", R_TOOL_RESPONSE},
    {"agent-as-tool", R_AGENT},   {"expose", R_EXPOSE},
    {"hide", R_HIDE},
};

int rec_classify(const cJSON *tree) {
    if (!cJSON_IsObject(tree)) return R_UNKNOWN;
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(tree, "type");
    if (!cJSON_IsString(t) || !t->valuestring) return R_UNKNOWN;
    for (size_t i = 0; i < sizeof rec_names / sizeof rec_names[0]; i++)
        if (!strcmp(t->valuestring, rec_names[i].name)) return rec_names[i].kind;
    return R_UNKNOWN;
}

const char *rec_str(const cJSON *t, const char *field) {
    const cJSON *f = cJSON_GetObjectItemCaseSensitive(t, field);
    if (cJSON_IsString(f) && f->valuestring) return f->valuestring;
    return NULL;
}

bool rec_bool(const cJSON *t, const char *field, bool dflt) {
    const cJSON *f = cJSON_GetObjectItemCaseSensitive(t, field);
    if (cJSON_IsBool(f)) return cJSON_IsTrue(f);
    return dflt;
}

double rec_num(const cJSON *t, const char *field, double dflt) {
    const cJSON *f = cJSON_GetObjectItemCaseSensitive(t, field);
    if (cJSON_IsNumber(f)) return f->valuedouble;
    return dflt;
}

/* ---- validators: return malloc'd reason or NULL ---- */

static char *vmsg(const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *m = malloc((size_t)n + 1);
    if (!m) {
        perror("llmkit: malloc");
        exit(EXIT_OUT_OF_CHANNEL);
    }
    vsnprintf(m, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    return m;
}

static char *validate_inference(const cJSON *t); /* below */

/* header objects travel verbatim into http request lines: CR/LF in a
   name or value would inject additional headers */
static char *validate_headers(const cJSON *h) {
    for (const cJSON *it = h->child; it; it = it->next) {
        if (!it->string) continue;
        if (strchr(it->string, '\r') || strchr(it->string, '\n'))
            return vmsg("header name must not contain CR or LF");
        if (!cJSON_IsString(it))
            return vmsg("header '%s' must have a string value", it->string);
        if (strchr(it->valuestring, '\r') || strchr(it->valuestring, '\n'))
            return vmsg("header '%s' value must not contain CR or LF",
                        it->string);
    }
    return NULL;
}

char *validate_llm(const cJSON *t) {
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(t, "endpoint_protocol");
    if (!cJSON_IsString(p) || !p->valuestring)
        return vmsg("llm record missing endpoint_protocol");
    if (protocol_of(p->valuestring) < 0)
        return vmsg("unknown endpoint_protocol '%s'", p->valuestring);
    const cJSON *b = cJSON_GetObjectItemCaseSensitive(t, "api_base");
    if (!cJSON_IsString(b) || !b->valuestring || !b->valuestring[0])
        return vmsg("llm record missing api_base");
    const cJSON *k = cJSON_GetObjectItemCaseSensitive(t, "api_key");
    if (cJSON_IsString(k) && k->valuestring &&
        (strchr(k->valuestring, '\r') || strchr(k->valuestring, '\n')))
        return vmsg("api_key must not contain CR or LF");
    const cJSON *h = cJSON_GetObjectItemCaseSensitive(t, "headers");
    if (h && !cJSON_IsObject(h)) return vmsg("llm headers must be an object");
    if (h) {
        char *m = validate_headers(h);
        if (m) return m;
    }
    const cJSON *io = cJSON_GetObjectItemCaseSensitive(t, "inference_options");
    if (io) {
        char *m = validate_inference(io);
        if (m) return m;
    }
    return NULL;
}

typedef struct {
    const char *name;
    bool is_num; /* false: boolean */
} opt_def_t;

static const opt_def_t option_types[] = {
    { "max_tool_rounds", true },   { "tool_call_timeout", true },
    { "stream_interval", true },   { "llm_connect_timeout", true },
    { "llm_read_timeout", true },  { "retain_context", false },
    { "verbose", false },
    { "compaction_tokens", true }, { "compaction_level", true },
};

static const char *const known_inference[] = {
    "temperature", "top_p", "max_tokens", "stop", "top_k", "thinking_budget",
    "reasoning_effort", "presence_penalty", "frequency_penalty", "seed",
    "stream", NULL,
};

static char *validate_inference(const cJSON *t) {
    if (!cJSON_IsObject(t)) return vmsg("inference_options must be an object");
    for (const cJSON *f = t->child; f; f = f->next) {
        bool known = false;
        for (int i = 0; known_inference[i]; i++)
            if (!strcmp(f->string, known_inference[i])) { known = true; break; }
        if (!known) return vmsg("unknown inference option '%s'", f->string);
    }
    const cJSON *stop = cJSON_GetObjectItemCaseSensitive(t, "stop");
    if (stop && !cJSON_IsArray(stop) && !cJSON_IsString(stop))
        return vmsg("stop must be a string or an array of strings");
    if (cJSON_IsArray(stop))
        for (const cJSON *s = stop->child; s; s = s->next)
            if (!cJSON_IsString(s))
                return vmsg("stop entries must be strings");
    return NULL;
}

char *validate_options(const cJSON *t) {
    if (!cJSON_IsObject(t)) return vmsg("options record must be an object");
    for (const cJSON *f = t->child; f; f = f->next) {
        if (f->string && !strcmp(f->string, "type")) continue; /* envelope */
        const opt_def_t *d = NULL;
        for (size_t i = 0; i < sizeof option_types / sizeof option_types[0];
             i++)
            if (!strcmp(f->string, option_types[i].name)) {
                d = &option_types[i];
                break;
            }
        if (!d) return vmsg("unknown option '%s'", f->string);
        if (d->is_num ? !cJSON_IsNumber(f) : !cJSON_IsBool(f))
            return vmsg("%s must be a %s", d->name,
                        d->is_num ? "number" : "boolean");
    }
    return NULL;
}

static bool b64_alphabet_ok(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=')
            continue;
        return false;
    }
    return true;
}

static bool valid_http_url(const char *u) {
    if (!u || !*u) return false;
    size_t n = strlen(u);
    const char *scheme;
    size_t sl;
    if (!strncmp(u, "https://", 8)) { scheme = "https"; sl = 8; }
    else if (!strncmp(u, "http://", 7)) { scheme = "http"; sl = 7; }
    else return false;
    (void)scheme;
    const char *host = u + sl;
    size_t hl = n - sl;
    if (hl == 0) return false;
    const char *slash = strchr(host, '/');
    if (slash) hl = (size_t)(slash - host);
    if (hl == 0) return false;
    return true;
}

char *validate_content(const cJSON *content) {
    if (!cJSON_IsArray(content)) return vmsg("content must be a list of blocks");
    int n = 0;
    for (const cJSON *b = content->child; b; b = b->next) {
        n++;
        if (!cJSON_IsObject(b)) return vmsg("content block must be an object");
        const cJSON *ty = cJSON_GetObjectItemCaseSensitive(b, "type");
        if (!cJSON_IsString(ty)) return vmsg("content block missing type");
        if (!strcmp(ty->valuestring, "text")) {
            const cJSON *tx = cJSON_GetObjectItemCaseSensitive(b, "text");
            if (!cJSON_IsString(tx)) return vmsg("text block missing text field");
            continue;
        }
        if (!strcmp(ty->valuestring, "image")) {
            const cJSON *src = cJSON_GetObjectItemCaseSensitive(b, "source");
            if (!cJSON_IsObject(src)) return vmsg("image block missing source");
            const cJSON *st = cJSON_GetObjectItemCaseSensitive(src, "type");
            if (!cJSON_IsString(st)) return vmsg("image source missing type");
            if (!strcmp(st->valuestring, "base64")) {
                const cJSON *mt = cJSON_GetObjectItemCaseSensitive(src, "media_type");
                if (!cJSON_IsString(mt)) return vmsg("image source missing media_type");
                const char *m = mt->valuestring;
                bool ok = !strcmp(m, "image/png") || !strcmp(m, "image/jpeg") ||
                          !strcmp(m, "image/gif") || !strcmp(m, "image/webp");
                if (!ok) return vmsg("unsupported image media_type '%s'", m);
                const cJSON *dt = cJSON_GetObjectItemCaseSensitive(src, "data");
                if (!cJSON_IsString(dt) || !dt->valuestring || !dt->valuestring[0])
                    return vmsg("image source missing data");
                const char *d = dt->valuestring;
                size_t dl = strlen(d);
                if (dl % 4 != 0) return vmsg("image data length not a multiple of 4");
                if (!b64_alphabet_ok(d, dl)) return vmsg("image data not base64");
                if ((unsigned long long)dl * 3 / 4 > (unsigned long long)LLMKIT_IMAGE_MAX)
                    return vmsg("image exceeds 5 MiB limit");
                continue;
            }
            if (!strcmp(st->valuestring, "url")) {
                const cJSON *u = cJSON_GetObjectItemCaseSensitive(src, "url");
                if (!cJSON_IsString(u) || !valid_http_url(u->valuestring))
                    return vmsg("image source url must be http(s)");
                continue;
            }
            return vmsg("unknown image source type '%s'", st->valuestring);
        }
        return vmsg("unknown content block type '%s'", ty->valuestring);
    }
    if (n == 0) return vmsg("content must have at least one block");
    return NULL;
}

char *validate_tools(const cJSON *t) {
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(t, "tools");
    if (!cJSON_IsArray(list)) return vmsg("tools record missing tools list");
    for (const cJSON *s = list->child; s; s = s->next) {
        if (!cJSON_IsObject(s)) return vmsg("server entry must be an object");
        const char *ty = rec_str(s, "type");
        if (!ty) return vmsg("server entry missing type");
        int kind;
        if (!strcmp(ty, "stdio")) kind = MCP_STDIO;
        else if (!strcmp(ty, "http")) kind = MCP_HTTP;
        else if (!strcmp(ty, "sse")) kind = MCP_SSE;
        else return vmsg("unknown server type '%s'", ty);
        if (!rec_str(s, "name")) return vmsg("server entry missing name");
        if (kind == MCP_STDIO && !rec_str(s, "command_line"))
            return vmsg("stdio server missing command_line");
        if (kind != MCP_STDIO && !rec_str(s, "url"))
            return vmsg("http/sse server missing url");
        const char *pr = rec_str(s, "protocol");
        if (pr) {
            bool ok = !strcmp(pr, "2024-11-05") || !strcmp(pr, "2025-03-26") ||
                      !strcmp(pr, "2025-06-18") || !strcmp(pr, "2025-11-25") ||
                      !strcmp(pr, "2026-07-28");
            if (!ok) return vmsg("unsupported mcp protocol '%s'", pr);
        }
        const cJSON *rq = cJSON_GetObjectItemCaseSensitive(s, "required");
        if (rq && !cJSON_IsBool(rq)) return vmsg("required must be a boolean");
        const cJSON *tt =
            cJSON_GetObjectItemCaseSensitive(s, "terminal_tools");
        if (tt && !cJSON_IsArray(tt))
            return vmsg("terminal_tools must be a list of tool names");
        if (tt)
            for (const cJSON *e = tt->child; e; e = e->next)
                if (!cJSON_IsString(e))
                    return vmsg("terminal_tools entries must be strings");
        const cJSON *h = cJSON_GetObjectItemCaseSensitive(s, "headers");
        if (h && !cJSON_IsObject(h)) return vmsg("server headers must be an object");
        if (h) {
            char *m = validate_headers(h);
            if (m) return m;
        }
    }
    /* duplicate server names are fatal */
    for (const cJSON *a = list->child; a; a = a->next) {
        const char *an = rec_str(a, "name");
        for (const cJSON *b = a->next; b; b = b->next) {
            const char *bn = rec_str(b, "name");
            if (!strcmp(an, bn))
                return vmsg("duplicate server name '%s'", an);
        }
    }
    return NULL;
}

/* ---- byte-level pusher ---- */

void jsonl_pusher_init(jsonl_pusher_t *p, jsonl_line_fn fn, void *ctx) {
    memset(p, 0, sizeof *p);
    p->on_line = fn;
    p->ctx = ctx;
    buf_init(&p->hold);
}

void jsonl_pusher_free(jsonl_pusher_t *p) { buf_free(&p->hold); }

cJSON *jsonl_parse_line(const char *line) {
    /* a leading BOM is not stripped (requirements: it makes the line
       malformed json) - cJSON would skip it, so reject it here */
    static const unsigned char bom[3] = { 0xef, 0xbb, 0xbf };
    if (!strncmp(line, (const char *)bom, 3)) return NULL;
    /* require_null_terminated: trailing garbage on the line is malformed.
       The length must include the terminating NUL - cJSON rejects a buffer
       that ends exactly at the value with no byte left to test for '\0'. */
    cJSON *t = cJSON_ParseWithLengthOpts(line, strlen(line) + 1, NULL, 1);
    if (!t) return NULL;
    if (!cJSON_IsObject(t)) { cJSON_Delete(t); return NULL; }
    return t;
}

int jsonl_feed(jsonl_pusher_t *p, const char *bytes, size_t n) {
    /* byte rule 1: drop every 0x0d byte (covers \r\n and raw CR) */
    for (size_t i = 0; i < n; i++)
        if (bytes[i] != '\x0d') buf_append_byte(&p->hold, bytes[i]);

    /* strict utf-8. a sequence cut off by the feed boundary is
       incomplete, not malformed - its tail arrives with the next feed,
       so only the prefix up to that sequence's lead byte must be exact
       and the tail is checked in prefix mode. utf8_eof later
       re-validates the whole buffer strictly. */
    size_t tail = p->hold.len;
    while (tail > 0 && p->hold.len - tail < 4 &&
           ((uint8_t)p->hold.data[tail - 1] & 0xC0) == 0x80)
        tail--;
    /* the split lead byte itself belongs to the tail (prefix region) */
    if (tail > 0 && p->hold.len - tail < 4 &&
        ((uint8_t)p->hold.data[tail - 1] & 0xC0) == 0xC0)
        tail--;
    if (!utf8_valid((const uint8_t *)p->hold.data, tail) ||
        !utf8_valid_prefix((const uint8_t *)p->hold.data + tail,
                           p->hold.len - tail)) {
        buf_free(&p->hold);
        p->hold.len = 0;
        return -1;
    }

    size_t start = 0;
    for (size_t i = 0; i < p->hold.len; i++) {
        if (p->hold.data[i] == '\n') {
            size_t ln = i - start;
            char *line = malloc(ln + 1);
            if (!line) {
                perror("llmkit: malloc");
                exit(EXIT_OUT_OF_CHANNEL);
            }
            memcpy(line, p->hold.data + start, ln);
            line[ln] = '\0';
            if (memchr(line, '\0', ln)) { /* embedded NUL: malformed */
                free(line);
                buf_free(&p->hold);
                p->hold.len = 0;
                return -1;
            }
            p->on_line(p->ctx, line);
            start = i + 1;
        }
    }
    if (start > 0) {
        size_t keep = p->hold.len - start;
        memmove(p->hold.data, p->hold.data + start, keep);
        p->hold.len = keep;
    }
    return 0;
}

int jsonl_eof(jsonl_pusher_t *p) {
    if (p->done) return 0;
    p->done = true;
    if (!p->hold.len) return 0;
    if (!utf8_valid((const uint8_t *)p->hold.data, p->hold.len)) return -1;
    if (memchr(p->hold.data, '\0', p->hold.len)) return -1;
    char *line = buf_steal(&p->hold, NULL);
    p->on_line(p->ctx, line);
    return 0;
}

/* feed a whole stream through the byte pipeline; false on a byte-rule
   violation (invalid utf-8 or a NUL byte) */
bool jsonl_read_stream(FILE *in, jsonl_line_fn on_line, void *ctx) {
    jsonl_pusher_t p;
    jsonl_pusher_init(&p, on_line, ctx);
    char bbuf[8192];
    size_t n;
    bool ok = true;
    while ((n = fread(bbuf, 1, sizeof bbuf, in)) > 0)
        if (jsonl_feed(&p, bbuf, n) != 0) {
            ok = false;
            break;
        }
    if (ok && jsonl_eof(&p) != 0) ok = false;
    jsonl_pusher_free(&p);
    return ok;
}

bool jsonl_read_file(const char *path, jsonl_line_fn on_line, void *ctx) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = jsonl_read_stream(f, on_line, ctx);
    fclose(f);
    return ok;
}

/* ---- output record builders (fixed field order) ---- */

cJSON *rec_error(const char *code, const char *message, bool fatal) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", "error");
    cJSON_AddStringToObject(r, "code", code);
    cJSON_AddStringToObject(r, "message", message);
    cJSON_AddBoolToObject(r, "fatal", fatal);
    return r;
}

cJSON *rec_start(void) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", "start");
    return r;
}

cJSON *rec_text(const char *type, const char *text, bool partial) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", type);
    cJSON_AddStringToObject(r, "text", text ? text : "");
    cJSON_AddBoolToObject(r, "partial", partial);
    return r;
}

cJSON *rec_thinking_final(const char *text, const char *signature) {
    cJSON *r = rec_text("thinking", text, false);
    cJSON_AddStringToObject(r, "signature", signature ? signature : "");
    return r;
}

cJSON *rec_tool_request(const char *tool, const cJSON *arguments, const char *id) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", "tool_request");
    cJSON_AddStringToObject(r, "tool", tool);
    cJSON_AddItemToObject(r, "arguments",
                          arguments ? cJSON_Duplicate(arguments, 1)
                                    : cJSON_CreateObject());
    cJSON_AddStringToObject(r, "id", id);
    return r;
}

cJSON *rec_tool_response(const char *id, const char *text, bool is_error) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "type", "tool_response");
    cJSON_AddStringToObject(r, "id", id);
    cJSON_AddStringToObject(r, "text", text ? text : "");
    if (is_error) cJSON_AddBoolToObject(r, "is_error", true);
    return r;
}

void rec_attach_usage(cJSON *rec, double in, double out) {
    cJSON *u = cJSON_CreateObject();
    cJSON_AddNumberToObject(u, "input_tokens", in);
    cJSON_AddNumberToObject(u, "output_tokens", out);
    cJSON_AddItemToObject(rec, "usage", u);
}

void rec_attach_finish(cJSON *rec, const char *finish) {
    cJSON_AddStringToObject(rec, "finish_reason", finish);
}

/* ---- transcript ---- */

void trec_free(trec_t *r) {
    if (!r) return;
    cJSON_Delete(r->tree);
    free(r->text);
    free(r->signature);
    free(r->tool);
    free(r->id);
    cJSON_Delete(r->args);
    free(r);
}

void tlist_clear(tlist_t *l) {
    for (size_t i = 0; i < l->n; i++) trec_free(l->v[i]);
    free(l->v);
    l->v = NULL;
    l->cap = 0;
    l->n = 0;
}

static trec_t *tlist_push(tlist_t *l, uint8_t kind) {
    trec_t *r = calloc(1, sizeof *r);
    r->kind = kind;
    ptr_push((void ***)&l->v, &l->n, &l->cap, r);
    return r;
}

/* open block tail of a given kind, or NULL */
static trec_t *tlist_open_block(tlist_t *l, uint8_t kind) {
    if (!l->n) return NULL;
    trec_t *t = l->v[l->n - 1];
    if ((t->kind == T_THINK || t->kind == T_TEXT) && t->kind == kind &&
        !t->complete)
        return t;
    return NULL;
}

static bool ingest_textlike(tlist_t *l, uint8_t kind, const cJSON *tree,
                            const char *text, bool partial, const char *signature) {
    trec_t *t = tlist_open_block(l, kind);
    if (!t) {
        t = tlist_push(l, kind);
        t->text = strdup("");
    }
    if (text) {
        size_t ol = strlen(t->text), nl = strlen(text);
        t->text = realloc(t->text, ol + nl + 1);
        memcpy(t->text + ol, text, nl);
        t->text[ol + nl] = '\0';
    }
    if (!partial) {
        t->complete = true;
        if (kind == T_THINK) {
            free(t->signature);
            t->signature = strdup(signature ? signature : "");
        }
    }
    (void)tree;
    return true;
}

/* tlist_ingest duplicates what the transcript needs; the caller keeps
   ownership of record. false when the record is not a transcript record. */
bool tlist_ingest(tlist_t *l, cJSON *record) {
    int k = rec_classify(record);
    switch (k) {
    case R_USER: {
        trec_t *t = tlist_push(l, T_USER);
        t->tree = cJSON_Duplicate(record, 1);
        t->complete = true;
        return true;
    }
    case R_THINKING:
        return ingest_textlike(l, T_THINK, record, rec_str(record, "text"),
                               rec_bool(record, "partial", true),
                               rec_str(record, "signature"));
    case R_RESPONSE:
        return ingest_textlike(l, T_TEXT, record, rec_str(record, "text"),
                               rec_bool(record, "partial", true), NULL);
    case R_TOOL_REQUEST: {
        trec_t *t = tlist_push(l, T_TREQ);
        t->tree = cJSON_Duplicate(record, 1);
        t->tool = strdup(rec_str(record, "tool") ? rec_str(record, "tool") : "");
        t->id = strdup(rec_str(record, "id") ? rec_str(record, "id") : "");
        const cJSON *a = cJSON_GetObjectItemCaseSensitive(record, "arguments");
        t->args = cJSON_IsObject(a) ? cJSON_Duplicate(a, 1)
                                    : cJSON_CreateObject();
        t->complete = true;
        return true;
    }
    case R_TOOL_RESPONSE: {
        trec_t *t = tlist_push(l, T_TRESP);
        t->tree = cJSON_Duplicate(record, 1);
        t->id = strdup(rec_str(record, "id") ? rec_str(record, "id") : "");
        t->text = strdup(rec_str(record, "text") ? rec_str(record, "text") : "");
        t->is_error = rec_bool(record, "is_error", false);
        t->complete = true;
        return true;
    }
    default:
        return false;
    }
}

/* the rebuilt record of a transcript entry: a fresh tree the caller
   deletes - the shape store_persist writes, the shape the sizes count */
cJSON *trec_record(const trec_t *t) {
    switch (t->kind) {
    case T_USER:
        return cJSON_Duplicate(t->tree, 1);
    case T_TREQ:
        return rec_tool_request(t->tool, t->args, t->id);
    case T_TRESP:
        return rec_tool_response(t->id, t->text, t->is_error);
    case T_THINK:
        return t->complete ? rec_thinking_final(t->text, t->signature)
                           : rec_text("thinking", t->text, true);
    default: /* T_TEXT */
        return rec_text("response", t->text, !t->complete);
    }
}

/* one transcript entry's serialized size: the record plus its newline */
static size_t trec_bytes(const trec_t *t) {
    cJSON *rec = trec_record(t);
    char *s = rec ? cJSON_PrintUnformatted(rec) : NULL;
    size_t n = s ? strlen(s) + 1 : 0;
    cJSON_free(s);
    cJSON_Delete(rec);
    return n;
}

/* transcript sizes in bytes: the sum of cJSON_PrintUnformatted over the
   transcript's records (T_THINK/T_TEXT rebuilt from their fields through
   the record builders, the same shape store_persist writes) */
size_t tlist_bytes(const tlist_t *l) {
    size_t n = 0;
    for (size_t i = 0; i < l->n; i++) n += trec_bytes(l->v[i]);
    return n;
}

/* does this entry die at `level`? tool records at 2, thinking at 3; the
   one predicate tlist_compact, tlist_bytes_level and the repl's llm_mark
   recount all ask */
bool trec_drops(const trec_t *t, int level) {
    if (level >= 2 && (t->kind == T_TREQ || t->kind == T_TRESP)) return true;
    return level >= 3 && t->kind == T_THINK;
}

/* the size compaction at `level` leaves on the list as it stands: the
   survivors' records with the level's rewrite applied to a copy. both
   the preview the repl shows before the pick and tlist_compact's
   after-size come from here - one arithmetic, no merge, no mutation */
size_t tlist_bytes_level(const tlist_t *l, int level) {
    size_t n = 0;
    for (size_t i = 0; i < l->n; i++) {
        const trec_t *t = l->v[i];
        if (trec_drops(t, level)) continue;
        if (level == 1 && t->kind == T_TRESP && t->text && t->text[0]) {
            cJSON *rec =
                rec_tool_response(t->id, "content removed", t->is_error);
            char *s = rec ? cJSON_PrintUnformatted(rec) : NULL;
            n += s ? strlen(s) + 1 : 0;
            cJSON_free(s);
            cJSON_Delete(rec);
            continue;
        }
        n += trec_bytes(t);
    }
    return n;
}

/* compact the transcript in place with the `compaction` levels: 1 rewrite
   non-empty tool response text to "content removed", 2 also drop tool
   requests and responses, 3 also drop thinking. user and response records
   are never touched. levels mirror compaction_record in pretty.c: change
   both. returns the number of records removed; before/after (either
   may be NULL) receive the byte sizes. */
size_t tlist_compact(tlist_t *l, int level, size_t *before, size_t *after) {
    if (before) *before = tlist_bytes(l);
    if (after) *after = tlist_bytes_level(l, level);
    size_t n_before = l->n, k = 0;
    for (size_t i = 0; i < l->n; i++) {
        trec_t *t = l->v[i];
        if (trec_drops(t, level)) {
            trec_free(t);
            continue;
        }
        if (level == 1 && t->kind == T_TRESP && t->text && t->text[0]) {
            free(t->text);
            t->text = strdup("content removed");
            if (t->tree) {
                cJSON *x = cJSON_GetObjectItemCaseSensitive(t->tree, "text");
                if (cJSON_IsString(x))
                    cJSON_SetValuestring(x, "content removed");
            }
        }
        l->v[k++] = t;
    }
    l->n = k; /* no realloc down: the capacity keeps */
    return n_before - k;
}

/* ---- grouping ---- */

void group_begin(group_iter_t *g, const tlist_t *l) {
    memset(g, 0, sizeof *g);
    g->l = l;
}

int group_next(group_iter_t *g) {
    const tlist_t *l = g->l;
    if (g->i >= l->n) return G_DONE;
    size_t i = g->i;
    if (l->v[i]->kind == T_USER) {
        g->user = l->v[i];
        g->start = i;
        g->stop = i + 1;
        g->i = i + 1;
        return G_USER;
    }
    /* assistant run */
    size_t end = i;
    while (end < l->n && l->v[end]->kind != T_USER &&
           l->v[end]->kind != T_TRESP)
        end++;
    size_t rend = end;
    while (rend < l->n && l->v[rend]->kind == T_TRESP) rend++;
    g->begin = i;
    g->end = end;
    g->rbegin = end;
    g->rend = rend;
    g->start = i;
    g->stop = rend;
    g->i = rend;
    /* complete: a tool turn (answered) or a run whose last block closed */
    bool has_req = false;
    for (size_t k = i; k < end; k++)
        if (l->v[k]->kind == T_TREQ) has_req = true;
    if (has_req) g->complete = (rend > end);
    else {
        g->complete = false;
        if (end > i) {
            const trec_t *last = l->v[end - 1];
            if ((last->kind == T_TEXT || last->kind == T_THINK) && last->complete)
                g->complete = true;
        }
    }
    return G_ASSIST;
}

bool user_text_join(const trec_t *u, buf_t *out) {
    const cJSON *content =
        cJSON_GetObjectItemCaseSensitive(u->tree, "content");
    if (!cJSON_IsArray(content)) return false;
    bool any = false;
    for (const cJSON *b = content->child; b; b = b->next) {
        const cJSON *tx = cJSON_GetObjectItemCaseSensitive(b, "text");
        if (!cJSON_IsString(tx)) continue;
        if (any) buf_append_byte(out, '\n');
        buf_append_str(out, tx->valuestring);
        any = true;
    }
    return any;
}

void group_text_join(const group_iter_t *g, buf_t *out) {
    for (size_t i = g->begin; i < g->end; i++) {
        const trec_t *r = g->l->v[i];
        if (r->kind != T_TEXT) continue;
        if (out->len) buf_append_byte(out, '\n');
        buf_append_str(out, r->text);
    }
}

void append_msg_sep(buf_t *b) {
    if (b->len > 1) buf_append_byte(b, ','); /* "[" alone takes no comma */
}

/* ---- stdout sink ---- */

void jsonl_stdout_sink(void *ctx, cJSON *rec) {
    (void)ctx;
    char *p = cJSON_PrintUnformatted(rec);
    if (!p) return;
    fwrite(p, 1, strlen(p), stdout);
    fputc('\n', stdout);
    fflush(stdout);
    if (ferror(stdout)) {
        /* out of channel: exit without emitting records */
        cJSON_free(p);
        cJSON_Delete(rec);
        exit(EXIT_OUT_OF_CHANNEL);
    }
    cJSON_free(p);
    cJSON_Delete(rec);
}
