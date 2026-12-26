/* pretty.c - llmkit prettyprint: the transcript viewer - the repl's
   display (design sec.12) applied to a recorded conversation instead of
   a live one. One jsonl in - the file argument, else stdin - and out
   comes the whole exchange with the repl's shapes: the heavy rule
   opening each user block, light rules opening system, thinking,
   response and tool blocks, system prompts and thinking italic, user
   lines and tool traffic bold,
   errors as `!` lines. The live-only parts have no record counterpart:
   there is no prompt (the input is the file) and no timing line (a
   transcript carries no clocks) - a response block whose closing
   record reports the turn's token usage closes with a usage line
   instead, the file's own turn totals. The remaining config and
   control records render nothing, exactly the records a live session
   never showed.
   Input hygiene is the runner's byte pipeline; a violation or a
   malformed line is its fatal invalid_record, exit 2. */
#include "llmkit.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ================= display framing ================= */
/* the typography probe and the framing state machine shared with the
   repl's live sink (design sec.12): one look per process */

void style_probe(style_t *st, FILE *out) {
    memset(st, 0, sizeof *st);
    int fd = fileno(out);
    if (fd < 0 || !isatty(fd)) return;
#ifdef _WIN32
    /* SGR escapes render only where the VT output mode was armed
       (platform_init, win10+); windows consoles have no TERM contract */
    if (!tty_vt_enabled(fd)) return;
#else
    const char *term = getenv("TERM");
    if (!term || !*term || !strcmp(term, "dumb")) return;
#endif
    /* SGR escapes: universal in every terminal TERM admits here */
    snprintf(st->bold, sizeof st->bold, "\033[1m");
    snprintf(st->italic, sizeof st->italic, "\033[3m");
    snprintf(st->reset, sizeof st->reset, "\033[0m");
}

void dspy_write(dspy_t *s, const char *t, size_t n) {
    if (!n) return;
    if (fwrite(t, 1, n, s->out) != n || fflush(s->out) != 0) s->io_fail = true;
    s->wrote = true;
    s->last_nl = t[n - 1] == '\n';
}

void dspy_write_str(dspy_t *s, const char *t) { dspy_write(s, t, strlen(t)); }

void dspy_ensure_nl(dspy_t *s) {
    if (s->wrote && !s->last_nl) dspy_write_str(s, "\n");
}

void dspy_rule(dspy_t *s, char glyph) {
    dspy_ensure_nl(s);
    int w = tty_cols(s->out);
    if (w <= 0) w = 80;
    char line[512];
    if (w > (int)sizeof line - 2) w = (int)sizeof line - 2;
    void dspy_rule(dspy_t *s, char glyph) {
        dspy_ensure_nl(s);
        int w = tty_cols(s->out);
        if (w <= 0) w = 80;
        char line[512];
        if (w > (int)sizeof line - 2) w = (int)sizeof line - 2;
        /* plain glyph row: no wall-clock stamp leads the rule (the elapsed
           clock owns the status lines, a rule carries no reading of its own) */
        memset(line, glyph, (size_t)w);
        line[w] = '\n';
        dspy_write(s, line, (size_t)w + 1);
    }
    line[w] = '\n';
    dspy_write(s, line, (size_t)w + 1);
}

/* the block's light separator, drawn lazily: a block whose text stays
   empty renders nothing, separator included (requirements sec.12).
   the ruleless shape: one blank line between blocks, no glyph line */
void dspy_sep_flush(dspy_t *s) {
    if (!s->sep_pending) return;
    dspy_ensure_nl(s);
    dspy_write_str(s, "\n");
    s->sep_pending = false;
}

void dspy_styled(dspy_t *s, const char *on, const char *text) {
    if (!text || !*text) return;
    dspy_sep_flush(s);
    if (*on) dspy_write_str(s, on);
    dspy_write_str(s, text);
    if (*on) dspy_write_str(s, s->st->reset);
}

/* ================= markdown rendering (mdterm.c) ================= */

#include "mdterm.h"

void dspy_md_feed(dspy_t *s, const char *text) {
    if (!text || !*text) return;
    if (!s->md) {
        s->md = malloc(sizeof *s->md);
        if (!s->md) { /* oom: plain passthrough beats a dead session */
            dspy_write_str(s, text);
            return;
        }
        if (md_line_init(s->md, s) != 0) {
            free(s->md);
            s->md = NULL;
            dspy_write_str(s, text);
            return;
        }
    }
    dspy_sep_flush(s);
    md_line_feed(s->md, text, strlen(text));
}

void dspy_md_close(dspy_t *s) {
    if (!s->md) return;
    md_line_close(s->md);
}

void dspy_md_free(dspy_t *s) {
    if (!s->md) return;
    md_line_close(s->md); /* an aborted turn's tail is not lost */
    md_line_free(s->md);
    free(s->md);
    s->md = NULL;
}

void dspy_error_line(dspy_t *s, const char *code, const char *msg) {
    dspy_md_close(s); /* pending streamed text draws before the error */
    dspy_ensure_nl(s);
    s->cur = -1; /* an error line closes any open block */
    dspy_write_str(s, "! ");
    dspy_write_str(s, code ? code : "error");
    dspy_write_str(s, ": ");
    dspy_write_str(s, msg ? msg : "");
    dspy_write_str(s, "\n");
}

/* ---- brief tool rendering: the trimmed argument rendering the agent
   display uses lives in buf.c (buf_append_tree_trim) ---- */

/* one in-flight brief tool call: armed at its request, consumed at its
   response */
typedef struct dspy_brief_q {
    char *tool;
    char *id; /* the request's id: responses pair by it, never by order
                 alone - a round can mix brief and full-render calls */
    size_t bytes, lines;
    buf_t line; /* the held request line: prints with the summary so a
                   batch reads call-then-answer, not all calls stacked
                   above all answers */
    struct dspy_brief_q *next;
} dspy_brief_q_t;

/* the tool name is on the collapsed list; records name tools by their
   exposed form <server>.<name> (mcp.c), so the match takes the name
   after the last dot - a dotless name matches whole */
static bool dspy_brief_match(const dspy_t *s, const char *tool) {
    if (!s->brief_tools || !tool) return false;
    const char *dot = strrchr(tool, '.');
    if (dot && dot[1]) tool = dot + 1;
    size_t tl = strlen(tool);
    const char *p = s->brief_tools;
    while (p && *p) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *q = strchr(p, ' ');
        size_t nl = q ? (size_t)(q - p) : strlen(p);
        if (nl == tl && !memcmp(p, tool, tl)) return true;
        p = q;
    }
    return false;
}

/* the tool name is on the trim list; entries name tools whole
   (helper) or bare, matching the exposed name after its last
   dot (builtin.file_create) */
static bool dspy_trim_match(const char *tool) {
    if (!tool) return false;
    for (int pass = 0; pass < 2; pass++) {
        const char *name = tool;
        if (pass) {
            const char *dot = strrchr(tool, '.');
            if (!dot || !dot[1]) break;
            name = dot + 1;
        }
        size_t tl = strlen(name);
        const char *p = DSPY_TRIM_TOOLS;
        while (p && *p) {
            while (*p == ' ') p++;
            if (!*p) break;
            const char *q = strchr(p, ' ');
            size_t nl = q ? (size_t)(q - p) : strlen(p);
            if (nl == tl && !memcmp(p, name, tl)) return true;
            p = q;
        }
    }
    return false;
}

/* the status-line prefix of a tool traffic line: the configured
   stamp (the live sink's elapsed span + cumulative tokens, or a
   replay's wall clock), then the caller's text */
static void dspy_line_stamp(dspy_t *s, buf_t *b) {
    char pre[96];
    if (s->line_stamp) {
        s->line_stamp(s->line_stamp_ctx, pre, sizeof pre);
        buf_append_str(b, pre);
        return;
    }
    stamp_now(pre, sizeof pre);
    buf_append_str(b, pre);
}

/* the tool traffic arms both record dispatchers share: the tool name
   with its arguments tree, and the response text, bold */
void dspy_tool_request(dspy_t *s, const cJSON *rec) {
    dspy_md_close(s); /* streamed text ends where the tools begin */
    s->cur = -1;
    const char *tool = rec_str(rec, "tool");
    const char *full = tool; /* pre-strip: the trim list names the
                                exposed form, prefix included */
    if (tool && s->brief_strip) { /* agent display: name only; the strip
                                     list is space-separated prefixes, the
                                     first match strips its own dot */
        const char *p = s->brief_strip;
        while (p && *p) {
            while (*p == ' ') p++;
            if (!*p) break;
            const char *q = strchr(p, ' ');
            size_t pl = q ? (size_t)(q - p) : strlen(p);
            if (!strncmp(tool, p, pl) && tool[pl] == '.' && tool[pl + 1]) {
                tool += pl + 1;
                break;
            }
            p = q;
        }
    }
    buf_t line;
    buf_init(&line);
    dspy_line_stamp(s, &line);
    buf_append_str(&line, "tool call request ");
    if (tool) buf_append_str(&line, tool);
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(rec, "arguments");
    if (cJSON_IsObject(args)) {
        if (line.len) buf_append_byte(&line, ' ');
        /* the agent's quiet display trims the long string arguments -
           the trim list names the tools whose big strings are noise
           (file bodies, the helper's prompt); everything else renders
           whole, long or not */
        if (s->trim_args && dspy_trim_match(full))
            buf_append_tree_trim(&line, args);
        else buf_append_tree(&line, args);
    }
    if (line.len) s->sep_pending = true; /* empty renders nothing */
    /* the brief path holds the request line back: it prints with the
       summary, so a batch reads call-then-answer, not every call
       stacked above every answer */
    if (dspy_brief_match(s, tool) && line.len) {
        dspy_brief_q_t *b = calloc(1, sizeof *b);
        const char *id = rec_str(rec, "id"); /* NULL tolerates, as strdup */
        if (b) {
            b->tool = strdup(tool);
            b->id = id ? strdup(id) : NULL;
            b->line = line; /* ownership moves into the queue entry */
            b->next = NULL;
            if (s->brief_tail) s->brief_tail->next = b;
            else s->brief_head = b;
            s->brief_tail = b;
            s->brief_n++;
            s->sep_pending = false; /* the rule draws at the held line's
                                       print, not now */
            return;
        }
    }
    dspy_styled(s, s->st->bold, line.data ? line.data : "");
    dspy_ensure_nl(s);
    buf_free(&line);
}

/* a stamped prefix without its trailing "[N tk] " bracket: the helper's
   complete line reports the helper's own total, the stamp's reading
   (the session's) must not stand next to it */
static void stamp_bare(char *dst, size_t cap, const char *stamp) {
    snprintf(dst, cap, "%s", stamp);
    size_t n = strlen(dst);
    /* back over " tk] " then the digits then "[" */
    if (n >= 5 && !strcmp(dst + n - 5, " tk] ")) {
        size_t i = n - 5;
        while (i > 0 && dst[i - 1] >= '0' && dst[i - 1] <= '9') i--;
        if (i > 0 && dst[i - 1] == '[') dst[i - 1] = '\0';
    }
}

void dspy_tool_response(dspy_t *s, const cJSON *rec) {
    /* the paired entry is this response's call: responses carry the
       request id, the pair holds by it (the engine answers the requests
       of one round in order - tools run sequentially - but a round can
       mix brief and full-render calls, order alone is not the pair) */
    const char *id = rec_str(rec, "id");
    dspy_brief_q_t *b = s->brief_head;
    while (b && id && b->id && strcmp(b->id, id)) b = b->next;
    if (b) { /* the brief summary: held request line, then one line,
                no reply text */
        char ts[32] = "", line[128];
        if (s->line_stamp)
            s->line_stamp(s->line_stamp_ctx, ts, sizeof ts);
        else
            stamp_now(ts, sizeof ts);
        /* the stamp's token bracket reads the session's own usage: the
           helper's complete line carries the helper's total instead */
        int n;
        if (b->tool && !strcmp(b->tool, "helper")) {
            const cJSON *u =
                cJSON_GetObjectItemCaseSensitive(rec, "usage");
            if (cJSON_IsObject(u)) {
                char bare[32];
                stamp_bare(bare, sizeof bare, ts);
                n = snprintf(line, sizeof line,
                             "%shelper invocation complete, total [%d tk]\n",
                             bare,
                             (int)(rec_num(u, "input_tokens", 0.0) +
                                   rec_num(u, "output_tokens", 0.0)));
            } else {
                char bare[32];
                stamp_bare(bare, sizeof bare, ts);
                n = snprintf(line, sizeof line,
                             "%shelper invocation complete\n", bare);
            }
        } else {
            n = snprintf(line, sizeof line,
                         "%stool call output given, feeding to the model\n",
                         ts);
        }
        dspy_sep_flush(s); /* the held line's separator, drawn now */
        dspy_styled(s, s->st->bold, b->line.data ? b->line.data : "");
        dspy_ensure_nl(s);
        if (n > 0)
            dspy_write(s, line,
                       (size_t)n >= sizeof line ? sizeof line - 1 : (size_t)n);
        /* unlink from the middle of the list if need be */
        dspy_brief_q_t **pp = &s->brief_head;
        while (*pp && *pp != b) pp = &(*pp)->next;
        if (*pp) *pp = b->next;
        if (s->brief_tail == b) {
            /* b was the last entry: tail steps back to its predecessor,
               or to NULL on an emptied queue */
            dspy_brief_q_t *t = s->brief_head;
            while (t && t->next) t = t->next;
            s->brief_tail = t;
        }
        s->brief_n--;
        free(b->tool);
        free(b->id);
        buf_free(&b->line);
        free(b);
        return;
    }
    const char *tx = rec_str(rec, "text");
    if (tx && *tx) s->sep_pending = true; /* empty renders nothing */
    s->cur = -1;
    dspy_styled(s, s->st->bold, tx);
    dspy_ensure_nl(s);
}

/* counts the reply's lines and bytes into the open brief state; call it
   before dspy_tool_response for every response record of the call */
void dspy_brief_count(dspy_t *s, const cJSON *rec) {
    const char *id = rec_str(rec, "id");
    dspy_brief_q_t *b = s->brief_head;
    while (b && id && b->id && strcmp(b->id, id)) b = b->next;
    if (!b) return;
    const char *tx = rec_str(rec, "text");
    size_t n = tx ? strlen(tx) : 0;
    b->bytes += n;
    if (!n) return;
    for (const char *p = tx; *p; p++)
        if (*p == '\n') b->lines++;
    if (tx[n - 1] != '\n')
        b->lines++; /* the last, unterminated line */
}

/* ---- brief tool rendering (llmkit agent's default for listed tools) ----
   dspy_brief_tools arms the list; from then on a request of a listed
   tool renders its request line but swallows the reply into one summary:
   `tool replied in XX s, YY lines, ZZ bytes` at the response record. The
   request keeps its rule and separator so the block boundaries (and any
   thinking/response traffic between calls) stay where they were. */

void dspy_brief_clear(dspy_t *s) {
    while (s->brief_head) {
        dspy_brief_q_t *b = s->brief_head;
        s->brief_head = b->next;
        free(b->tool);
        free(b->id);
        buf_free(&b->line);
        free(b);
    }
    s->brief_tail = NULL;
    s->brief_n = 0;
}

/* print the request lines still held by unanswered brief calls: the
   store's last word (a session cut mid-batch must not lose them) */
void dspy_brief_flush(dspy_t *s) {
    dspy_brief_q_t *b = s->brief_head;
    if (!b) return;
    bool any = false;
    while (b) {
        if (b->line.len) any = true;
        b = b->next;
    }
    if (!any) return;
    dspy_sep_flush(s);
    for (b = s->brief_head; b; b = b->next) {
        if (!b->line.len) continue;
        dspy_styled(s, s->st->bold, b->line.data);
        dspy_ensure_nl(s);
    }
    dspy_brief_clear(s);
}

void dspy_brief_tools(dspy_t *s, const char *names) {
    free(s->brief_tools);
    s->brief_tools = names && *names ? strdup(names) : NULL;
    dspy_brief_clear(s);
}

void dspy_brief_strip(dspy_t *s, const char *prefix) {
    free(s->brief_strip);
    s->brief_strip = prefix && *prefix ? strdup(prefix) : NULL;
}

/* the turn-closing usage line - the file's counterpart of the repl's
   timing line, stamped like one: the token totals of the turn as its
   final response record reports them, in the summary shape
   `[HH:MM:SS] [1234 tk] response provided in 0m06s` (the span from
   the record's duration_s; the replay's stamp is the wall clock - the
   records carry no session start). No usage on the closing record (a
   turn that ended any other way) renders nothing, timing's rule */
static void render_usage(dspy_t *s, const cJSON *rec) {
    const cJSON *u = cJSON_GetObjectItemCaseSensitive(rec, "usage");
    if (!cJSON_IsObject(u)) return;
    char ts[32] = "", line[128];
    double dur = rec_num(rec, "duration_s", 0.0);
    if (dur < 0) dur = 0;
    int isec = (int)(dur + 0.5), m = isec / 60;
    isec -= m * 60;
    stamp_now(ts, sizeof ts);
    int n = snprintf(line, sizeof line,
                     "%s[%d tk] response provided in %dm%02ds\n", ts,
                     (int)(rec_num(u, "input_tokens", 0.0) +
                           rec_num(u, "output_tokens", 0.0)),
                     m, isec);
    if (n <= 0) return;
    dspy_ensure_nl(s);
    dspy_write(s, line, (size_t)n >= sizeof line ? sizeof line - 1 : (size_t)n);
}

/* the record's content text blocks joined with \n - the
   caller-authored shape user and system records share */
void dspy_content_text(const cJSON *rec, buf_t *out) {
    const cJSON *content =
        cJSON_GetObjectItemCaseSensitive(rec, "content");
    bool any = false;
    for (const cJSON *b = content ? content->child : NULL; b; b = b->next) {
        const cJSON *tx = cJSON_GetObjectItemCaseSensitive(b, "text");
        if (!cJSON_IsString(tx) || !tx->valuestring) continue;
        if (any) buf_append_byte(out, '\n');
        buf_append_str(out, tx->valuestring);
        any = true;
    }
}

/* the user block: the heavy rule and the bold text of the content's
   text blocks joined with \n - what the repl's non-tty loop renders for
   a submitted line */
static void render_user_record(dspy_t *s, const cJSON *rec) {
    /* ruleless shape: the user block separates like any other - the
       replay opens with a blank line, not the old heavy rule */
    dspy_ensure_nl(s);
    if (s->wrote) dspy_write_str(s, "\n");
    s->cur = -1;
    buf_t text;
    buf_init(&text);
    dspy_content_text(rec, &text);
    dspy_styled(s, s->st->bold, text.data ? text.data : "");
    dspy_ensure_nl(s);
    buf_free(&text);
    /* image blocks render as one dim marker line: the count and the
       first block's description (the base64 itself never prints) */
    const cJSON *content =
        cJSON_GetObjectItemCaseSensitive(rec, "content");
    size_t nimg = 0;
    const cJSON *first = NULL;
    for (const cJSON *b = content ? content->child : NULL; b; b = b->next) {
        const cJSON *ty = cJSON_GetObjectItemCaseSensitive(b, "type");
        if (!cJSON_IsString(ty) || strcmp(ty->valuestring, "image")) continue;
        if (!first) first = b;
        nimg++;
    }
    if (nimg) {
        char *desc = image_block_desc(first);
        char line[256];
        snprintf(line, sizeof line, "[%zu image%s attached: %s]\n", nimg,
                 nimg == 1 ? "" : "s", desc ? desc : "image");
        free(desc);
        dspy_styled(s, s->st->italic, line);
    }
}

/* one parsed record, the repl sink's dispatch (design sec.12):
   transcript records render, config and control records never did */
static void pretty_record(dspy_t *s, const cJSON *rec) {
    int k = rec_classify(rec);
    if (k == R_USER) {
        render_user_record(s, rec);
    } else if (k == R_SYSTEM) {
        /* the instructions block: a light rule and italic text, the
           caller's words where thinking carries the model's */
        buf_t text;
        buf_init(&text);
        dspy_content_text(rec, &text);
        if (text.len) s->sep_pending = true; /* empty renders nothing */
        s->cur = -1;
        dspy_styled(s, s->st->italic, text.data);
        dspy_ensure_nl(s);
        buf_free(&text);
    } else if (k == R_THINKING || k == R_RESPONSE) {
        const char *tx = rec_str(rec, "text");
        /* arm the separator only when something will render: the wire's
           block-close records carry empty text (signature, usage) and
           must not open a block that never draws */
        if (tx && *tx && s->cur != k) {
            s->sep_pending = true;
            s->cur = k;
        }
        if (k == R_THINKING) {
            /* reasoning: the italic block shape, kept whole - markdown
               styling inside thinking text would fight the dim frame
               sessions draw around it */
            dspy_styled(s, s->st->italic, tx);
        } else {
            dspy_md_feed(s, tx);
        }
        if (!rec_bool(rec, "partial", false)) {
            if (k == R_RESPONSE) {
                dspy_md_close(s);
                render_usage(s, rec);
            }
            dspy_ensure_nl(s); /* per-block trailing newline, call's rule */
            s->cur = -1;
        }
    } else if (k == R_TOOL_REQUEST) {
        dspy_tool_request(s, rec);
    } else if (k == R_TOOL_RESPONSE) {
        dspy_tool_response(s, rec);
    } else if (k == R_ERROR) {
        dspy_error_line(s, rec_str(rec, "code"), rec_str(rec, "message"));
    }
    /* everything else - ll, tools, options, header, flush, start,
       agent-as-tool - renders nothing */
}

/* ================= live renderer ================= */
/* the same sink pretty_run frames, but fed record by record by a caller
   watching a live wire (llmkit proxy) instead of reading a file. Renders
   exactly what prettyprint renders - that is the point. */

struct pretty_live {
    dspy_t s;
    style_t st; /* owned: the sink keeps a pointer into this */
};

pretty_live_t *pretty_live_new(FILE *out) {
    pretty_live_t *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    style_probe(&l->st, out);
    l->s.out = out;
    l->s.st = &l->st;
    l->s.cur = -1;
    return l;
}

void pretty_live_record(pretty_live_t *l, cJSON *rec) {
    pretty_record(&l->s, rec);
}

bool pretty_live_io_failed(const pretty_live_t *l) { return l->s.io_fail; }

void pretty_live_free(pretty_live_t *l) {
    dspy_md_free(&l->s);
    free(l->s.brief_tools);
    free(l->s.brief_strip);
    dspy_brief_clear(&l->s);
    free(l);
}

/* a store replay's last record must not leave held brief request lines
   undrawn (the file counterpart lives in pretty_run) */
void pretty_live_flush(pretty_live_t *l) { dspy_brief_flush(&l->s); }

/* ================= input ================= */

typedef struct pretty_ctx {
    dspy_t *s;
    int rc; /* EXIT_INVALID_RECORD once a line failed, else EXIT_OK */
} pretty_ctx_t;

static void pretty_line(void *ctx, char *line /*malloc'd*/) {
    pretty_ctx_t *c = ctx;
    cJSON *rec = jsonl_parse_line(line);
    free(line);
    if (!rec) {
        dspy_error_line(c->s, EC_INVALID_RECORD, "malformed json line");
        c->rc = EXIT_INVALID_RECORD;
        return;
    }
    int k = rec_classify(rec);
    /* the conversation view of the catalogue: expose/hide are proxy
       config, anything unknown is not a record at all */
    if (k == R_UNKNOWN || k == R_EXPOSE || k == R_HIDE) {
        dspy_error_line(c->s, EC_INVALID_RECORD, "unknown record type");
        cJSON_Delete(rec);
        c->rc = EXIT_INVALID_RECORD;
        return;
    }
    if (k == R_USER) { /* the one record whose shape the framing leans on */
        char *m = validate_content(
            cJSON_GetObjectItemCaseSensitive(rec, "content"));
        if (m) {
            dspy_error_line(c->s, EC_INVALID_RECORD, m);
            free(m);
            cJSON_Delete(rec);
            c->rc = EXIT_INVALID_RECORD;
            return;
        }
    }
    pretty_record(c->s, rec);
    cJSON_Delete(rec);
}

/* ================= command ================= */

/* render the conversation read from in onto out; the exit code:
   0 rendered, 2 invalid record, 1 stdout write failure */
int pretty_run(FILE *in, FILE *out) {
    style_t st;
    style_probe(&st, out);
    dspy_t sink;
    memset(&sink, 0, sizeof sink);
    sink.out = out;
    sink.st = &st;
    sink.cur = -1;

    pretty_ctx_t c = { &sink, EXIT_OK };
    bool ok = jsonl_read_stream(in, pretty_line, &c);

    int rc = c.rc;
    if (!ok) {
        if (rc == EXIT_OK)
            dspy_error_line(&sink, EC_INVALID_RECORD,
                            "invalid utf-8 or NUL byte in input");
        rc = EXIT_INVALID_RECORD;
    }
    if (sink.io_fail) rc = EXIT_OUT_OF_CHANNEL;
    dspy_brief_flush(&sink); /* held request lines, not lost */
    dspy_md_free(&sink);
    free(sink.brief_tools);
    free(sink.brief_strip);
    dspy_brief_clear(&sink);
    return rc;
}

static void pretty_usage(FILE *out) {
    fputs("usage: llmkit prettyprint [conversation.jsonl]\n"
          "       (no argument, or '-', reads stdin)\n",
          out);
}

int cmd_prettyprint(const char *path) {
    FILE *in = stdin;
    if (path && strcmp(path, "-")) {
        in = fopen(path, "r");
        if (!in) {
            fprintf(stderr, "llmkit prettyprint: cannot open '%s'\n", path);
            pretty_usage(stderr);
            return EXIT_OUT_OF_CHANNEL;
        }
    }
    int rc = pretty_run(in, stdout);
    if (in != stdin) fclose(in);
    return rc;
}

/* ================= compaction ================= */

/* the conversation filter: returns 1 emit, 0 drop. Levels cumulative:
   1 rewrite non-empty tool_response text, 2 also drop tool records,
   3 also drop thinking (every fragment). Never touched: user, system,
   llm, tools, options, response, config and lifecycle records.
   Levels mirror tlist_compact in jsonl.c: change both. */
static int compaction_record(cJSON *rec, int level) {
    switch (rec_classify(rec)) {
    case R_TOOL_RESPONSE:
        if (level < 1) return 1;
        if (level >= 2) return 0;
        {
            cJSON *t = cJSON_GetObjectItemCaseSensitive(rec, "text");
            if (cJSON_IsString(t) && t->valuestring &&
                t->valuestring[0])
                cJSON_SetValuestring(t, "content removed");
        }
        return 1;
    case R_TOOL_REQUEST:
        return level < 2;
    case R_THINKING: /* partial or not: every fragment goes */
        return level < 3;
    default: /* pass through, engine-replayable as-is */
        return 1;
    }
}

typedef struct compaction_ctx {
    int level;
    long line; /* 1-based, for the malformed message */
    int rc;    /* EXIT_INVALID_RECORD once a line failed, else EXIT_OK */
    FILE *out; /* compacted records, one per line */
} compaction_ctx_t;

static void compaction_line(void *ctx, char *line /*malloc'd*/) {
    compaction_ctx_t *c = ctx;
    c->line++;
    cJSON *rec = jsonl_parse_line(line);
    free(line);
    if (!rec) {
        fprintf(stderr,
                "llmkit compaction: malformed json line on line %ld\n",
                c->line);
        c->rc = EXIT_INVALID_RECORD;
        return;
    }
    if (compaction_record(rec, c->level)) {
        char *s = cJSON_PrintUnformatted(rec);
        if (s) {
            fputs(s, c->out);
            fputc('\n', c->out);
        }
        free(s);
    }
    cJSON_Delete(rec);
}

/* compact the conversation read from in onto out; the exit code:
   0 compacted, 2 invalid record, 1 stdout write failure */
int compaction_run(FILE *in, FILE *out, int level) {
    compaction_ctx_t c = { level, 0, EXIT_OK, out };
    bool ok = jsonl_read_stream(in, compaction_line, &c);
    int rc = c.rc;
    if (!ok) {
        if (rc == EXIT_OK)
            fprintf(stderr,
                    "llmkit compaction: invalid utf-8 or NUL byte in input\n");
        rc = EXIT_INVALID_RECORD;
    }
    if (ferror(out)) rc = EXIT_OUT_OF_CHANNEL;
    return rc;
}

static void compaction_usage(FILE *out) {
    fputs("usage: llmkit compaction [--level N] [conversation.jsonl]\n"
          "       (no argument, or '-', reads stdin; --level 1..3,\n"
          "       default 1)\n",
          out);
}

int cmd_compaction(int argc, char **argv) {
    int level = 1;
    const char *path = NULL;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--level")) {
            if (i + 1 >= argc) {
                compaction_usage(stderr);
                return EXIT_OUT_OF_CHANNEL;
            }
            level = atoi(argv[++i]);
            if (level < 1 || level > 3) {
                compaction_usage(stderr);
                return EXIT_OUT_OF_CHANNEL;
            }
        } else if (argv[i][0] == '-' && argv[i][1]) {
            compaction_usage(stderr);
            return EXIT_OUT_OF_CHANNEL;
        } else if (!path) {
            path = argv[i];
        } else {
            compaction_usage(stderr);
            return EXIT_OUT_OF_CHANNEL;
        }
    }
    FILE *in = stdin;
    if (path && strcmp(path, "-")) {
        in = fopen(path, "r");
        if (!in) {
            fprintf(stderr, "llmkit compaction: cannot open '%s'\n", path);
            compaction_usage(stderr);
            return EXIT_OUT_OF_CHANNEL;
        }
    }
    int rc = compaction_run(in, stdout, level);
    if (in != stdin) fclose(in);
    return rc;
}
