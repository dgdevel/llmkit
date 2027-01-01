/* repl.c - llmkit repl and llmkit agent: the interactive chat front-end
   (design sec.12).
   call's compiler minus --prompt, one session loop over one engine, and
   the display sink: ascii separators, tty-gated bold and italic,
   thinking and tool traffic rendered. Input is the shared raw-mode line
   editor of src/editor.c on a tty - the two Ctrl-C stages and the typed
   echo lean on it - or its plain line loop on anything else. Without
   --system-prompt the session starts from the bundled default prompt
   (src/prompts/system_prompts/repl.txt, tools/gen-prompts.sh).
   `agent` is the same session with the extras of repl_opts_t: the
   built-in mcp server rides the tools record, ./AGENTS.md is injected
   as a second system content block, and --conversation-store persists
   the conversation as jsonl - the runner's record catalogue - replaying
   an existing file's records through the prettyprint renderer before
   the first prompt. the session's system blocks in order: the bundled
   (or --system-prompt) prompt, the headstart listing, AGENTS.md,
   USER.md, and --instructions <text> last; every skill load (the
   model's skills_read, the user's /skills) appends its own `<skill>`
   block after them (engine.c engine_skill_load). */
#include "llmkit.h"
#include "prompts.gen.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

/* the line that prefixes the AGENTS.md content block */
#define AGENTS_MD_PREFIX "##### Content of AGENTS.md #####\n"

/* the line that prefixes the USER.md content block */
#define USER_MD_PREFIX "##### Content of USER.md #####\n"

/* ================= display sink ================= */
/* the shared framing state machine (pretty.c) plus the session's own
   extras: the conversation store and the turn's timing spans and token
   totals */

typedef struct repl_sink {
    dspy_t d; /* the framing state (out, styles, rules) */
    /* the conversation store: appended per completed record when set */
    FILE *store;
    bool store_fail; /* a store write failed: io_error exit 7 */
    /* per-turn timing, the mono clock taken at sink depth: reset by the
       session loop before each engine_run */
    double t_turn;   /* the request clock: prompt processing counts here */
    double t_first;  /* first streamed token of the turn, 0 until it lands */
    double t_think;  /* open thinking generation segment, 0 when closed */
    double t_resp;   /* open response generation segment, 0 when closed */
    double think_s;  /* thinking generation, accumulated over all blocks */
    double resp_s;   /* response generation, accumulated over all blocks */
    bool resp_done;  /* a response block completed this turn */
    double turn_s;   /* the turn's wall time, from the final record */
    double t_session; /* the session's start: every status line's
                         `[HH:MM:SS]` stamp counts from here */
    /* the turn's tokens as the endpoint reported them: each model round
       re-sends the whole conversation, so the reading that matches the
       endpoint's own log is the LAST round's - input is the conversation's
       size at the turn's end, output that round's generation */
    double tok_in;   /* input tokens */
    double tok_out;  /* output tokens */
    bool have_usage; /* a record of this turn reported usage */
    /* the helper subagent's own model spend, summed across the turn's
       helper invokes: a tool_response record's usage field is the
       helper's own model usage, distinct from the session's (whose
       last-round reading sits above) */
    double h_tok_in;  /* helper input tokens */
    double h_tok_out; /* helper output tokens */
    double h_dur;     /* helper invoke seconds, summed across the turn */
    double h_t0;      /* the open helper invoke's request moment */
    char h_id[128];   /* and its request id, for the pairing */
    bool h_have_usage; /* a tool_response of this turn carried usage */
    /* the agent's quiet display: thinking text suppressed to one
        `thinking` line per turn (--verbose renders it whole) */
    bool quiet_think; /* armed at startup, never reset */
    bool think_shown; /* this turn's line drew already */
    bool think_done;  /* this turn's thinking blocks all closed */
    bool turn_had_tool; /* a tool_request landed this turn: the model
                           re-engages after it, the token reading line
                           precedes the response */
    bool tok_line_done; /* this turn's standalone reading line drew */
    /* the live file preview: one streaming file_create call at a time.
       the wires feed the raw argument bytes (engine_tool_preview); the
       jstream decodes the `content` field as it parses and the decoded
       bytes go straight to the display. the preview's frame is closed
       when the call's tool_request record renders (dspy_tool_request
       sees the same tool+id) or the turn ends. armed only when the
       session carries the bundled built-in server (agent): its
       file_create is the schema the decoder assumes, a user-added
       server's same-named tool is not */
    bool pv_enabled;   /* the bundled server rides this session */
    jstream_t pv;     /* decoder state, live mid-call */
    bool pv_active;   /* a wanted call's decoder is armed */
    bool pv_open;     /* the frame is open (header + rule drawn) */
    bool pv_dead;     /* a syntax break: silent rest of the call */
    char pv_tool[64]; /* the call's exposed tool name */
    char pv_id[128];  /* and its id, for the pairing */
    size_t pv_bytes;  /* content bytes shown so far */
    /* the file_edit twin: oldString and newString collect whole (two
       decoders, two buffers) and render as one side-by-side split at
       the call's request record - a line-by-line old|new table, the
       terminal's width halved, lines truncated at their half */
    jstream_t pe_old; /* oldString decoder */
    jstream_t pe_new; /* newString decoder */
    buf_t pe_old_buf; /* its decoded bytes */
    buf_t pe_new_buf; /* and newString's */
    bool pe_active;   /* a file_edit call is collecting */
    bool pe_dead;     /* a syntax break: no split renders */
} repl_sink_t;

/* the record classes a store keeps: every transcript record, partials
   included (a streamed block arrives as partial chunks plus an
   empty-text final, the text only exists whole in that sequence - the
   runner's stdout stream, refolded by tlist_ingest on load). Config and
   control records are not conversation - the system record is the
   exception: it carries the session's loaded skills, so a resumed
   session can rebuild its dedupe list. shared with the acp session
   store */
bool store_keeps(const cJSON *rec) { return rec_classify(rec) == R_USER ||
                                         rec_classify(rec) == R_ERROR ||
                                         rec_classify(rec) == R_TOOL_REQUEST ||
                                         rec_classify(rec) == R_TOOL_RESPONSE ||
                                         rec_classify(rec) == R_THINKING ||
                                         rec_classify(rec) == R_RESPONSE ||
                                         rec_classify(rec) == R_SYSTEM; }

/* one record as a jsonl line on f; false on a write failure */
bool store_write(FILE *f, const cJSON *rec) {
    char *p = cJSON_PrintUnformatted((cJSON *)rec);
    if (!p) return false;
    size_t n = strlen(p);
    bool ok = fwrite(p, 1, n, f) == n && fputc('\n', f) != EOF;
    cJSON_free(p);
    return ok;
}

/* the store's write side: called from the sink for every emitted record
   and from the loop for every submitted user record */
static void store_persist(repl_sink_t *s, const cJSON *rec) {
    if (!s->store || s->store_fail) return;
    if (!store_keeps(rec)) return;
    if (!store_write(s->store, rec) || fflush(s->store) != 0)
        s->store_fail = true;
}

/* the turn's timing spans and token totals, reset by the session loop at
   turn start */
static void timing_reset(repl_sink_t *s) {
    s->t_turn = mono_now();
    s->t_first = 0;
    s->t_think = 0;
    s->t_resp = 0;
    s->think_s = 0;
    s->resp_s = 0;
    s->turn_s = 0;
    s->resp_done = false;
    s->think_shown = false; /* the quiet line draws once per turn */
    s->turn_had_tool = false;
    s->tok_line_done = false;
    s->tok_in = 0;
    s->tok_out = 0;
    s->have_usage = false;
    s->h_tok_in = 0;
    s->h_tok_out = 0;
    s->h_dur = 0;
    s->h_t0 = 0;
    s->h_id[0] = '\0';
    s->h_have_usage = false;
    s->think_done = false;
}

/* the turn's token reading, round by round: usage rides the last record
   of each model round (the wires' rule), so a turn whose tools took
   several rounds reports several. Every round's input already counts the
   whole conversation again - summing the rounds would inflate the turn
   far past the endpoint's own numbers - so the LAST round's usage is
   kept instead: input = the conversation's size at the turn's end,
   output = the final round's generation, exactly what the endpoint
   logged for the turn's last request. Absent usage is simply not
   counted - the rendering shows only what the endpoint reported */
static void usage_accum(repl_sink_t *s, const cJSON *rec) {
    /* a tool_response's usage is the helper subagent's own model spend:
       each helper invoke is a separate conversation, so those sum, while
       the model's own usage (response/tool_request records) keeps the
       last-round reading below */
    if (rec_classify(rec) == R_TOOL_RESPONSE) {
        const cJSON *hu = cJSON_GetObjectItemCaseSensitive(rec, "usage");
        if (!cJSON_IsObject(hu)) return;
        s->h_tok_in += rec_num(hu, "input_tokens", 0.0);
        s->h_tok_out += rec_num(hu, "output_tokens", 0.0);
        s->h_have_usage = true;
        return;
    }
    const cJSON *u = cJSON_GetObjectItemCaseSensitive(rec, "usage");
    if (!cJSON_IsObject(u)) return;
    s->tok_in = rec_num(u, "input_tokens", 0.0);
    s->tok_out = rec_num(u, "output_tokens", 0.0);
    s->have_usage = true;
}

/* ---- the live file preview (file_create) ----
   The wires stream a tool call's accumulating argument bytes through
   engine_tool_preview as they arrive; a jstream decodes the `content`
   field as the bytes parse and the decoded bytes go straight to the
   display, so the user watches the file generate ahead of the request
   completing and the tool running. The frame:

     file_create (streaming <n> bytes)
     ------------------------------------ (light rule)
     the content bytes, as they parse

   drawn when the first decoded byte lands. It closes (one blank line)
   when the paired tool_request record renders - the request line below
   is the storage moment - or at the turn's end. A syntax break (the
   wire delivered something the decoder cannot walk) kills the preview
   silently; the record still renders as always. */

/* the tool name a preview follows: exactly the bundled server's
   file_create. the bundled server and the helper flatten (mcp.c): a
   bare name on the wire is one of theirs - and only the bundled server
   exposes file_create - while every user-added mcp server carries its
   prefix (`fs.file_create`), whatever schema that tool really has.
   together with the session gate (pv_enabled, agent only) the preview
   follows the one call whose `content` is a file body by contract */
static bool preview_wanted(const char *tool) {
    return tool && !strcmp(tool, "file_create");
}

/* the content decoder's sink: decoded bytes go to the display */
/* the file_edit collectors' sink: decoded bytes append to a buffer */
static void pv_buf_cb(void *ctx, const char *bytes, size_t n) {
    buf_t *b = ctx;
    buf_append(b, bytes, n);
}

/* the split renderer: one row per line, old left and new right, the
   terminal's width halved (80 when not a tty - pipes keep a shape),
   each side truncated at its half minus the ellipsis. the row count is
   the longer side's; a missing side renders empty cells */
static void preview_edit_render(repl_sink_t *s) {
    dspy_ensure_nl(&s->d);
    dspy_write_str(&s->d, "file_edit (old | new)\n");
    dspy_rule(&s->d, '-');
    int cols = tty_cols(s->d.out);
    if (cols <= 0 || cols > 512) cols = 80;
    int half = (cols - 3) / 2; /* the ` | ` divider costs three */
    if (half < 8) half = 8;
    /* line cursors over both buffers; a buffer without a trailing
   newline still yields its last line */
    const char *op = s->pe_old_buf.data ? s->pe_old_buf.data : "";
    const char *oe = op + s->pe_old_buf.len;
    const char *np = s->pe_new_buf.data ? s->pe_new_buf.data : "";
    const char *ne = np + s->pe_new_buf.len;
    for (;;) {
        const char *ol = memchr(op, '\n', (size_t)(oe - op));
        const char *nl = memchr(np, '\n', (size_t)(ne - np));
        if (!ol && !nl && op == oe && np == ne) break; /* both spent */
        size_t on = ol ? (size_t)(ol - op) : (size_t)(oe - op);
        size_t nn = nl ? (size_t)(nl - np) : (size_t)(ne - np);
        /* old cell: padded to half, truncated with `...` */
        size_t show = on < (size_t)half ? on : (size_t)half - 3;
        if (on > show) {
            dspy_write(&s->d, op, show);
            dspy_write_str(&s->d, "...");
        } else {
            dspy_write(&s->d, op, on);
            for (size_t k = on; k < (size_t)half; k++)
                dspy_write_str(&s->d, " ");
        }
        dspy_write_str(&s->d, " | ");
        show = nn < (size_t)half ? nn : (size_t)half - 3;
        if (nn > show) {
            dspy_write(&s->d, np, show);
            dspy_write_str(&s->d, "...");
        } else {
            dspy_write(&s->d, np, nn);
        }
        dspy_write_str(&s->d, "\n");
        op = ol ? ol + 1 : oe;
        np = nl ? nl + 1 : ne;
    }
    dspy_write_str(&s->d, "\n");
}

/* close the file_edit twin: the split renders (unless a syntax break
   killed it), then the state resets */
static void preview_edit_close(repl_sink_t *s) {
    if (!s->pe_active) return;
    if (!s->pe_dead) preview_edit_render(s);
    jstream_free(&s->pe_old);
    jstream_free(&s->pe_new);
    buf_free(&s->pe_old_buf);
    buf_free(&s->pe_new_buf);
    memset(&s->pe_old, 0, sizeof s->pe_old);
    memset(&s->pe_new, 0, sizeof s->pe_new);
    s->pe_active = false;
    s->pe_dead = false;
}

static void pv_content(void *ctx, const char *bytes, size_t n) {
    repl_sink_t *s = ctx;
    if (!s->pv_open) {
        /* the first decoded byte opens the frame */
        s->pv_open = true;
        s->d.sep_pending = false; /* the preview owns its own rule */
        dspy_ensure_nl(&s->d);
        dspy_write_str(&s->d, s->pv_tool);
        dspy_write_str(&s->d, " (streaming...)\n");
        dspy_rule(&s->d, '-');
    }
    s->pv_bytes += n;
    dspy_write(&s->d, bytes, n);
}

/* close the preview frame: blank line, state reset. safe when never
   opened */
static void preview_close(repl_sink_t *s) {
    if (s->pv_open) {
        dspy_ensure_nl(&s->d);
        dspy_write_str(&s->d, "\n");
        s->pv_open = false;
    }
    jstream_free(&s->pv);
    memset(&s->pv, 0, sizeof s->pv);
    s->pv_dead = false;
    s->pv_active = false;
    s->pv_bytes = 0;
    s->pv_id[0] = '\0';
}

/* the wires' feed: one call's argument bytes as they accumulate. done
   = the arguments string closed (the request record follows) */
static void repl_tool_preview(void *ctx, const char *tool, const char *id,
                              const char *args, size_t n, bool done) {
    repl_sink_t *s = ctx;
    /* done carries the closing flush (whole args): the decoder already
       consumed every byte incrementally, nothing feeds - the frame
       closes at the record or the turn end. disabled sessions (no
       bundled server) never preview */
    if (done || !s->pv_enabled) return;
    if (!strcmp(tool ? tool : "", "file_edit")) {
        /* the file_edit twin: both strings collect whole; the split
           renders at the request record (preview_edit_close below) */
        if (!s->pe_active || (id && *id && s->pv_id[0] &&
                              strcmp(id, s->pv_id))) {
            /* fresh state (first call, or a second call before its
               record: the id changed - chat slots may reuse a pair) */
            if (s->pe_active) {
                jstream_free(&s->pe_old);
                jstream_free(&s->pe_new);
                buf_free(&s->pe_old_buf);
                buf_free(&s->pe_new_buf);
            }
            jstream_init(&s->pe_old, pv_buf_cb, &s->pe_old_buf, "oldString");
            jstream_init(&s->pe_new, pv_buf_cb, &s->pe_new_buf, "newString");
            buf_init(&s->pe_old_buf);
            buf_init(&s->pe_new_buf);
            s->pe_active = true;
            s->pe_dead = false;
            snprintf(s->pv_id, sizeof s->pv_id, "%s", id ? id : "");
        }
        if (!s->pe_dead) {
            if (!jstream_feed(&s->pe_old, args, n) ||
                !jstream_feed(&s->pe_new, args, n))
                s->pe_dead = true;
        }
        return;
    }
    if (!preview_wanted(tool)) return;
    /* a new call: a fresh id (or none, chat slots stream name-less
       until their first delta) starts a fresh decoder */
    if (!s->pv_active || (id && *id && s->pv_id[0] && strcmp(id, s->pv_id))) {
        preview_close(s);
        jstream_init(&s->pv, pv_content, s, "content");
        s->pv_active = true;
        snprintf(s->pv_tool, sizeof s->pv_tool, "%s", tool);
        snprintf(s->pv_id, sizeof s->pv_id, "%s", id ? id : "");
    }
    if (!s->pv_dead && !jstream_feed(&s->pv, args, n)) s->pv_dead = true;
}


/* the session's elapsed clock as a `[HH:MM:SS] ` stamp */
static void repl_elapsed_stamp(repl_sink_t *s, char *dst, size_t cap) {
    double secs = mono_now() - s->t_session;
    if (secs < 0) secs = 0;
    int isec = (int)(secs + 0.5), h = isec / 3600, m = (isec / 60) % 60;
    isec %= 60;
    snprintf(dst, cap, "[%02d:%02d:%02d] ", h, m, isec);
}

/* the status-line stamp of the live sink's traffic lines: the session's
   elapsed clock since its start (`[00:00:02] `, the doc sketch's shape)
   and the last reading of the turn's tokens - `[00:00:02] [1234 tk] `.
   the token bracket shows only when the endpoint reported usage: no
   `[0 tk]` placeholder */
static void repl_line_stamp(void *ctx, char *dst, size_t cap) {
    repl_sink_t *s = ctx;
    repl_elapsed_stamp(s, dst, cap);
    size_t n = strlen(dst);
    if (s->have_usage && n < cap)
        snprintf(dst + n, cap - n, "[%d tk] ",
                 (int)(s->tok_in + s->tok_out));
}

/* the turn's end line, drawn at every request's end whatever the
   termination, the doc's shape: `[00:00:06] [10123 tk] response
   provided in 0m06s` - the session's elapsed clock, the last reading of
   the turn's tokens (the endpoint's own numbers), the turn's own span
   since the enter key in human minutes. No usage, no token bracket. An
   end that was not a completed response shows its exit code instead */
static void render_stats_exit(repl_sink_t *s, int rc) {
    char ts[32] = "", tok[96] = "", line[320];
    repl_elapsed_stamp(s, ts, sizeof ts);
    if (s->have_usage)
        snprintf(tok, sizeof tok, "[%d tk] ", (int)(s->tok_in + s->tok_out));
    double turn = s->turn_s > 0 ? s->turn_s : mono_now() - s->t_turn;
    int m = (int)(turn + 0.5) / 60, sec = (int)(turn + 0.5) - m * 60;
    int n;
    if (rc == EXIT_OK)
        n = snprintf(line, sizeof line,
                     "%s%sresponse provided in %dm%02ds\n",
                     ts, tok, m, sec);
    else
        n = snprintf(line, sizeof line,
                     "%s%sturn ended %d\n", ts, tok, rc);
    if (n <= 0) return;
    dspy_ensure_nl(&s->d);
    dspy_write(&s->d, line,
               (size_t)n >= sizeof line ? sizeof line - 1 : (size_t)n);
    /* the helper subagent's own spend, when any helper invoke reported
       it this turn: summed, unlike the session's last-round reading.
       the span is the helper's own - the request-to-reply time the sink
       measured - not the turn's */
    if (s->h_have_usage) {
        double hd = s->h_dur;
        int hm = (int)(hd + 0.5) / 60, hs = (int)(hd + 0.5) - hm * 60;
        n = snprintf(line, sizeof line,
                     "%s[%d tk] helper invocation replied in %dm%02ds\n",
                     ts, (int)(s->h_tok_in + s->h_tok_out), hm, hs);
                     if (n > 0)
            dspy_write(&s->d, line,
                       (size_t)n >= sizeof line ? sizeof line - 1 : (size_t)n);
    }
}

static void repl_sink_fn(void *ctx, cJSON *rec) {
    repl_sink_t *s = ctx;
    store_persist(s, rec);
    usage_accum(s, rec); /* the turn's totals, round by round */
    int k = rec_classify(rec);
    const char *tx = rec_str(rec, "text");
    if (k == R_THINKING && s->quiet_think) {
        /* agent's quiet display: one line stands for the block, the
           streamed text never renders (timing still counts it). the
           line draws at the block's start - the final-only block's own
           record or the first partial - so a thinking-only turn shows
           its line even when no text chunk survives the wire */
        bool partial = rec_bool(rec, "partial", false);
        if (!partial) s->think_done = true;
        if (!s->think_shown && (!partial || (tx && *tx))) {
            s->think_shown = true;
            s->d.sep_pending = true;
            char ts[32];
            repl_line_stamp(s, ts, sizeof ts);
            dspy_styled(&s->d, s->d.st->italic, ts);
            dspy_styled(&s->d, s->d.st->italic, "thinking");
            dspy_ensure_nl(&s->d);
            s->d.cur = -1;
        }
        if (tx && *tx) { /* the token clock still counts the thinking */
            double now = mono_now();
            if (!s->t_first) s->t_first = now;
            if (!s->t_think) s->t_think = now;
        }
        if (s->think_done && s->t_think) {
            double now = mono_now();
            s->think_s += now - s->t_think;
            s->t_think = 0;
        }
    } else if (k == R_THINKING || k == R_RESPONSE) {
        /* arm the separator only when something will render: the wire's
           block-close records carry empty text (signature, usage) and
           must not open a block that never draws */
        if (tx && *tx && s->d.cur != k) {
            s->d.sep_pending = true;
            s->d.cur = k;
            /* the model re-engages after the tools: the reading known
               now stands as its own line ahead of the response (the
               doc sketch's standalone `[00:00:05] [5678 tk]`) */
            if (k == R_RESPONSE && s->turn_had_tool && !s->tok_line_done) {
                char ts[32], line[64];
                s->tok_line_done = true;
                if (s->have_usage) {
                    repl_line_stamp(s, ts, sizeof ts);
                    /* drop the stamp's trailing space: the line ends
                       at the token bracket */
                    size_t tl = strlen(ts);
                    if (tl && ts[tl - 1] == ' ') ts[tl - 1] = '\0';
                    snprintf(line, sizeof line, "%s\n", ts);
                    dspy_sep_flush(&s->d);
                    dspy_write_str(&s->d, line);
                    s->d.sep_pending = true; /* the response still opens */
                }
            }
        }
        if (tx && *tx) { /* a token landed: open its generation segment */
            double now = mono_now();
            if (!s->t_first) s->t_first = now;
            if (k == R_THINKING) {
                if (!s->t_think) s->t_think = now;
            } else if (!s->t_resp) {
                s->t_resp = now;
            }
        }
        if (k == R_THINKING) {
            dspy_styled(&s->d, s->d.st->italic, tx);
        } else {
            dspy_md_feed(&s->d, tx);
        }
        if (!rec_bool(rec, "partial", false)) {
            double now = mono_now(); /* the block closed its segment */
            if (k == R_THINKING) {
                if (s->t_think) {
                    s->think_s += now - s->t_think;
                    s->t_think = 0;
                }
            } else {
                if (s->t_resp) {
                    s->resp_s += now - s->t_resp;
                    s->t_resp = 0;
                }
                s->resp_done = true;
                s->turn_s = rec_num(rec, "duration_s", 0.0);
                dspy_md_close(&s->d);
            }
            dspy_ensure_nl(&s->d); /* per-block trailing newline, call's rule */
            s->d.cur = -1;
        }
    } else if (k == R_TOOL_REQUEST) {
        /* a tool call completed: the streaming preview's frame closes
            here - the request line below is the storage moment */
        preview_close(s);
        preview_edit_close(s); /* the file_edit split, same moment */
        s->turn_had_tool = true;
        /* the helper invoke opens: its reply closes the span the
           summary line reports (tools run one at a time) */
        if (rec_str(rec, "tool") && !strcmp(rec_str(rec, "tool"), "helper")) {
            s->h_t0 = mono_now();
            snprintf(s->h_id, sizeof s->h_id, "%s",
                     rec_str(rec, "id") ? rec_str(rec, "id") : "");
        }
        dspy_tool_request(&s->d, rec);
    } else if (k == R_TOOL_RESPONSE) {
        const char *rid = rec_str(rec, "id");
        if (s->h_t0 > 0 && rid && !strcmp(rid, s->h_id)) {
            s->h_dur += mono_now() - s->h_t0;
            s->h_t0 = 0;
        }
        dspy_brief_count(&s->d, rec);
        dspy_tool_response(&s->d, rec);
    } else if (k == R_ERROR) {
        dspy_error_line(&s->d, rec_str(rec, "code"), rec_str(rec, "message"));
    }
    /* everything else - start markers above all - renders nothing */
    cJSON_Delete(rec);
    }

/* the user block in non-tty mode: no editor echoed it, the loop renders
   it - the ruleless shape: a blank line opens the block */
static void render_user_block(repl_sink_t *s, const char *text) {
    if (s->d.wrote) {
        dspy_ensure_nl(&s->d);
        dspy_write_str(&s->d, "\n");
    }
    dspy_styled(&s->d, s->d.st->bold, text);
    dspy_ensure_nl(&s->d);
}

/* ================= input: line results ================= */
/* (ED_SUBMIT/ED_EOF/ED_CLEAR/ED_QUIT/ED_BAD live in llmkit.h: the editor
   is shared with mcp-repl, src/editor.c) */

/* ================= conversation store ================= */
/* the store is the conversation as jsonl - the runner's record
   catalogue, exactly what prettyprint renders and what a resumed
   session replays into its transcript. One line per transcript record,
   appended as the session runs. */

/* ---- store load: replay through the prettyprint renderer, records
   into the transcript ---- */

typedef struct store_load {
    engine_t *e;
    pretty_live_t *live;
    bool system_seen; /* the store carried a system record */
    int rc;           /* EXIT_OK until a line fails */
    } store_load_t;

static void store_load_fail(store_load_t *sc, const char *msg) {
    if (sc->rc != EXIT_OK) return;
    sc->rc = EXIT_INVALID_RECORD;
    cJSON *err = rec_error(EC_INVALID_RECORD, msg, true);
    pretty_live_record(sc->live, err);
    cJSON_Delete(err);
}

/* one store line into the transcript: the shared core of the repl's
   display replay and the acp session load. the record classes mirror
   store_keeps; a system record applies onto the engine and rebuilds the
   skill dedupe list. the record class lands in *kind (R_UNKNOWN on a
   malformed line), 0 on success else the exit code */
static int store_ingest_line(engine_t *e, const char *line, int *kind,
                             bool *system_seen) {
    *kind = R_UNKNOWN;
    cJSON *rec = jsonl_parse_line((char *)line);
    if (!rec) return EXIT_INVALID_RECORD;
    int k = rec_classify(rec);
    *kind = k;
    int rc = EXIT_OK;
    switch (k) {
    case R_USER:
    case R_THINKING:
    case R_RESPONSE:
    case R_TOOL_REQUEST:
    case R_TOOL_RESPONSE:
    case R_ERROR: {
        if (k == R_USER) {
            char *m = validate_content(
                cJSON_GetObjectItemCaseSensitive(rec, "content"));
            if (m) {
                free(m);
                rc = EXIT_INVALID_RECORD;
            }
        }
        if (rc == EXIT_OK) tlist_ingest(&e->tr, rec); /* dups what it needs */
        break;
    }
    case R_SYSTEM: {
        char *m = validate_content(
            cJSON_GetObjectItemCaseSensitive(rec, "content"));
        if (m) {
            free(m);
            rc = EXIT_INVALID_RECORD;
        } else {
            engine_apply_config_record(e, rec);
            engine_skill_loaded_rebuild(e);
            if (system_seen) *system_seen = true;
        }
        break;
        }
    default: /* config and control records: not conversation */
        break;
    }
    cJSON_Delete(rec);
    return rc;
}

static void store_load_line(void *ctx, char *line /*malloc'd*/) {
    store_load_t *sc = ctx;
    if (sc->rc != EXIT_OK) {
        free(line);
        return;
    }
    /* the display hook first: the replayed record renders through the
       prettyprint renderer as the line is read (the acp load has no
       display - its replay ships session/update notifications) */
    cJSON *rec = jsonl_parse_line(line);
    if (rec) {
        int k = rec_classify(rec);
        if (k == R_USER || k == R_THINKING || k == R_RESPONSE ||
            k == R_TOOL_REQUEST || k == R_TOOL_RESPONSE || k == R_ERROR)
            pretty_live_record(sc->live, rec);
        cJSON_Delete(rec);
    }
    int kind = R_UNKNOWN;
    if (store_ingest_line(sc->e, line, &kind, &sc->system_seen) != 0)
        store_load_fail(sc, "malformed json line in the conversation store");
    free(line);
}

/* the store replay's shared tail: a store that ends mid-block - an
   interrupted turn's trailing partial - closes the block, so the next
   turn starts a fresh one (the acp load shares it) */
void store_load_close_tail(engine_t *e) {
    if (!e->tr.n) return;
    trec_t *last = e->tr.v[e->tr.n - 1];
    if ((last->kind == T_THINK || last->kind == T_TEXT) && !last->complete)
        last->complete = true;
}

/* replay a store onto out and into the engine transcript; 0 ok - a file
   that does not exist is a fresh conversation - else the exit code.
   system_seen (may be NULL) tells whether the store carried a system
   record: the session's boot-time system is persisted only when it
   did not, so a resumed session keeps the stored one byte for byte */
static int store_load(engine_t *e, FILE *out, const char *path,
                      bool *system_seen) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    pretty_live_t *live = pretty_live_new(out);
    if (!live) {
        fclose(f);
        return EXIT_OUT_OF_CHANNEL;
    }
    store_load_t sc = { e, live, false, EXIT_OK };
    bool ok = jsonl_read_stream(f, store_load_line, &sc);
    fclose(f);
    int rc = sc.rc;
    if (system_seen) *system_seen = sc.system_seen;
    if (!ok) {
        if (rc == EXIT_OK)
            store_load_fail(&sc,
                            "invalid utf-8 or NUL byte in the conversation "
                            "store");
        rc = EXIT_INVALID_RECORD;
    }
    if (rc == EXIT_OK) store_load_close_tail(e);
    if (pretty_live_io_failed(live)) rc = EXIT_OUT_OF_CHANNEL;
    pretty_live_flush(live); /* held brief request lines, not lost */
    pretty_live_free(live);
    return rc;
}

/* the quiet twin of store_load_line (the acp session load): no display,
   the ingest core alone */
static void store_load_line_quiet(void *ctx, char *line /*malloc'd*/) {
    store_load_t *sc = ctx;
    int kind = R_UNKNOWN;
    if (store_ingest_line(sc->e, line, &kind, &sc->system_seen) != 0)
        sc->rc = EXIT_INVALID_RECORD;
    free(line);
}

/* replay a store into the engine transcript with no display (the acp
   session load). same contract as store_load minus the out channel:
   0 ok - a file that does not exist is a fresh conversation - else the
   exit code */
int store_load_quiet(engine_t *e, const char *path, bool *system_seen) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    store_load_t sc = { e, NULL, false, EXIT_OK };
    bool ok = jsonl_read_stream(f, store_load_line_quiet, &sc);
    fclose(f);
    if (system_seen) *system_seen = sc.system_seen;
    int rc = sc.rc;
    if (!ok && rc == EXIT_OK) rc = EXIT_INVALID_RECORD;
    if (rc == EXIT_OK) store_load_close_tail(e);
    return rc;
}

/* ---- the second system entry: ./AGENTS.md ---- */

/* one more text block appended to the session's system record: the
   record's current blocks are kept (empty prompt text and no record
   yet leave the block standing alone), the new one rides last.
   validate_content vets the assembled record. shared with the acp
   server (headstart listing, AGENTS.md, USER.md) */
int system_append_block(engine_t *e, const char *prompt_text,
                        const char *block) {
    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "type", "system");
    cJSON *content = cJSON_AddArrayToObject(sys, "content");
    const cJSON *cur =
        e->system
            ? cJSON_GetObjectItemCaseSensitive(e->system, "content") : NULL;
    if (cJSON_IsArray(cur))
        for (const cJSON *b = cur->child; b; b = b->next)
            cJSON_AddItemToArray(content, cJSON_Duplicate((cJSON *)b, 1));
    if (prompt_text && *prompt_text &&
        !(cJSON_IsArray(cur) && cur->child)) { /* nothing carried yet */
        cJSON *blk = cJSON_CreateObject();
        cJSON_AddStringToObject(blk, "type", "text");
        cJSON_AddStringToObject(blk, "text", prompt_text);
        cJSON_AddItemToArray(content, blk);
    }
    cJSON *blk = cJSON_CreateObject();
    cJSON_AddStringToObject(blk, "type", "text");
    cJSON_AddStringToObject(blk, "text", block);
    cJSON_AddItemToArray(content, blk);
    int rc = 0;
    char *m = validate_content(content);
    if (m) {
        engine_emit_record(e, rec_error(EC_INVALID_RECORD, m, true));
        free(m);
        rc = EXIT_INVALID_RECORD;
    } else {
        engine_apply_config_record(e, sys);
    }
    cJSON_Delete(sys);
    return rc;
}

/* the shared open/read/BOM/utf8/prefix/append pipeline behind
   inject_agents_md and inject_user_md: reads path whole, strips a
   leading BOM, validates utf8, and appends the content as one text
   block prefixed with `prefix`; label names the file in error
   messages. absent file = 0, nothing injected */
static int md_inject_file(engine_t *e, const char *path,
                          const char *prefix, const char *label,
                          const char *prompt_text) {
    FILE *f = fopen(path, "r");
    if (!f) return 0; /* absent: nothing to inject */
    buf_t b;
    buf_init(&b);
    char tmp[8192];
    size_t n;
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0)
        buf_append(&b, tmp, n);
    bool ioerr = ferror(f) != 0;
    fclose(f);

    int rc = 0;
    if (ioerr) {
        char m[256];
        snprintf(m, sizeof m, "cannot read %s", label);
        engine_emit_record(e, rec_error(EC_IO_ERROR, m, true));
        rc = EXIT_IO_ERROR;
    } else {
        if (b.len >= 3 && !memcmp(b.data, "\xef\xbb\xbf", 3)) {
            memmove(b.data, b.data + 3, b.len - 3); /* editor artifact */
            b.len -= 3;
        }
        if (!utf8_valid((const uint8_t *)(b.data ? b.data : ""), b.len)) {
            char m[256];
            snprintf(m, sizeof m, "invalid UTF-8 in %s", label);
            engine_emit_record(e, rec_error(EC_INVALID_RECORD, m, true));
            rc = EXIT_INVALID_RECORD;
        } else {
            buf_t tx;
            buf_init(&tx);
            buf_append_str(&tx, prefix);
            buf_append(&tx, b.data ? b.data : "", b.len);
            rc = system_append_block(e, prompt_text,
                                     tx.data ? tx.data : "");
            buf_free(&tx);
        }
    }
    buf_free(&b);
    return rc;
}

/* the prompt's own content block stays first; the file's content rides
   in its own block after it, prefixed with the content line. shared
   with the acp server (one engine session per acp session). dir: the
   workspace to read AGENTS.md from (NULL/empty = the cwd, the repl's
   own single-session world) */
int inject_agents_md(engine_t *e, const char *dir, const char *prompt_text) {
    char path[4096];
    if (dir && *dir) {
        snprintf(path, sizeof path, "%s/AGENTS.md", dir);
        path_slashes(path); /* windows '\' folds like the /cd path */
    } else {
        snprintf(path, sizeof path, "AGENTS.md");
    }
    return md_inject_file(e, path, AGENTS_MD_PREFIX, "AGENTS.md",
                          prompt_text);
}

/* inject the user's USER.md (info about the user) as one more text
   block after AGENTS.md: searched in `<dir>/.agents/USER.md` (or
   `.agents/USER.md` relative to the cwd when dir is NULL/empty) then
   `$HOME/.agents/USER.md` (USERPROFILE on windows); first found wins,
   no merge, neither present = 0 (shared with acp.c) */
int inject_user_md(engine_t *e, const char *dir, const char *prompt_text) {
    char path[4096];
    if (dir && *dir) {
        snprintf(path, sizeof path, "%s/.agents/USER.md", dir);
        path_slashes(path); /* windows '\' folds like the /cd path */
    } else {
        snprintf(path, sizeof path, ".agents/USER.md");
    }
    FILE *f = fopen(path, "r");
    if (f) {
        fclose(f);
        return md_inject_file(e, path, USER_MD_PREFIX, "USER.md",
                              prompt_text);
    }
    const char *home = getenv("HOME");
#ifdef _WIN32
    if (!home || !*home) home = getenv("USERPROFILE");
#endif
    if (!home || !*home) return 0;
    snprintf(path, sizeof path, "%s/.agents/USER.md", home);
    path_slashes(path);
    f = fopen(path, "r");
    if (!f) return 0;
    fclose(f);
    return md_inject_file(e, path, USER_MD_PREFIX, "USER.md", prompt_text);
}

/* ================= the helper subagent ================= */

/* one temp jsonl per session, both writable only by us: the seed the
   subagent boots from and the proxy config that renames its tool. Same
   recipe as builtin/process.c's temp pair, minus the reuse-the-pid
   trick. */
static FILE *repl_mktemp(char *path, size_t sz) {
#ifdef _WIN32
    static unsigned seq;
    char dir[264];
    DWORD dn = GetTempPathA(sizeof dir, dir);
    if (!dn || dn >= sizeof dir) return NULL;
    for (int i = 0; i < 4096; i++) {
        snprintf(path, sz, "%sllmkit-helper-%lu-%u.tmp", dir,
                 (unsigned long)GetCurrentProcessId(), ++seq);
        HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            int fd = _open_osfhandle((intptr_t)h, _O_BINARY | _O_NOINHERIT);
            if (fd < 0) {
                CloseHandle(h);
                return NULL;
            }
            return fdopen(fd, "wb");
        }
        DWORD err = GetLastError();
        if (err != ERROR_FILE_EXISTS && err != ERROR_ACCESS_DENIED)
            return NULL;
    }
    return NULL;
#else
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    if (snprintf(path, sz, "%s/llmkit-helper-XXXXXX", dir) >= (int)sz &&
        snprintf(path, sz, "/tmp/llmkit-helper-XXXXXX") >= (int)sz)
        return NULL; /* an overlong TMPDIR falls back, then gives up */
    int fd = mkstemp(path);
    if (fd < 0) return NULL;
    return fdopen(fd, "w");
#endif
}

static void write_jsonl_line(FILE *f, const cJSON *rec) {
    char *p = cJSON_PrintUnformatted((cJSON *)rec);
    if (p) {
        fputs(p, f);
        fputc('\n', f);
        cJSON_free(p);
    }
}

static void helper_fail(engine_t *e, const char *what) {
    char msg[256];
    snprintf(msg, sizeof msg,
             "cannot prepare the helper subagent: %s failed", what);
    engine_emit_record(e, rec_error(EC_IO_ERROR, msg, true));
}

int repl_helper_build(const call_cfg_t *c, const char *system_prompt,
                       const cJSON *base_tools, const char *exe_path,
                       bool verbose, const char *plugin_cmds,
                       double plugin_timeout, bool plugin_deny,
                       engine_t *e, char *seed_path,
                       size_t seed_sz, char *cfg_path, size_t cfg_sz,
                       cJSON **srv_out, bool skill_inject,
                       long compaction_tokens, int compaction_level) {
    *srv_out = NULL;
    *seed_path = *cfg_path = '\0';
    FILE *seed = repl_mktemp(seed_path, seed_sz);
    if (!seed) {
        helper_fail(e, "the seed temp file");
        return EXIT_IO_ERROR;
    }
    FILE *cfg = repl_mktemp(cfg_path, cfg_sz);
    if (!cfg) {
        fclose(seed);
        remove(seed_path);
        *seed_path = '\0';
        helper_fail(e, "the config temp file");
        return EXIT_IO_ERROR;
    }
    /* the seed: header, the session's llm and system records, the
       subagent's tools (the session's servers minus the helper entry
       itself - the recursion cut), and the agent-as-tool record */
    cJSON *hdr = cJSON_Parse("{\"type\":\"header\",\"version\":1}");
    write_jsonl_line(seed, hdr);
    cJSON_Delete(hdr);
    cJSON *llm = call_build_llm(c);
    write_jsonl_line(seed, llm);
    cJSON_Delete(llm);
    /* the session's --verbose: the helper's live mirror renders the
       whole thinking and tool traffic; absent (the quiet default) it
       draws one thinking line, trimmed arguments, reply summaries. the
       compaction flags ride the same record: the helper's conversation
       gets the automatic compaction too */
    cJSON *hopts = NULL;
    if (verbose)
        hopts = cJSON_Parse(
            "{\"type\":\"options\",\"verbose\":true}");
    if (compaction_tokens > 0) {
        if (!hopts) hopts = cJSON_Parse("{\"type\":\"options\"}");
        if (hopts) {
            cJSON_AddNumberToObject(hopts, "compaction_tokens",
                                    compaction_tokens);
            cJSON_AddNumberToObject(
                hopts, "compaction_level",
                compaction_level >= 1 && compaction_level <= 3
                    ? compaction_level
                    : 3);
        }
    }
    if (hopts) {
        write_jsonl_line(seed, hopts);
        cJSON_Delete(hopts);
    }
    if (system_prompt && *system_prompt) {
        cJSON *sys = cJSON_CreateObject();
        cJSON_AddStringToObject(sys, "type", "system");
        cJSON *content = cJSON_AddArrayToObject(sys, "content");
        cJSON *blk = cJSON_CreateObject();
        cJSON_AddStringToObject(blk, "type", "text");
        cJSON_AddStringToObject(blk, "text", system_prompt);
        cJSON_AddItemToArray(content, blk);
        write_jsonl_line(seed, sys);
        cJSON_Delete(sys);
    }
    if (base_tools) {
        const cJSON *list =
            cJSON_GetObjectItemCaseSensitive(base_tools, "tools");
        if (cJSON_IsArray(list) && list->child) {
            cJSON *t = cJSON_CreateObject();
            cJSON_AddStringToObject(t, "type", "tools");
            cJSON *arr = cJSON_AddArrayToObject(t, "tools");
            for (const cJSON *s = list->child; s; s = s->next)
                if (strcmp(rec_str(s, "name"), "helper"))
                    cJSON_AddItemToArray(arr, cJSON_Duplicate((cJSON *)s, 1));
            write_jsonl_line(seed, t);
            cJSON_Delete(t);
        }
    }
    /* the agent-as-tool record, its two descriptions bundled with the
       rest of the prompt texts (src/prompts/mcp/helper/) */
    cJSON *aat = cJSON_CreateObject();
    cJSON_AddStringToObject(aat, "type", "agent-as-tool");
    cJSON_AddStringToObject(aat, "tool_description",
                            prompt_mcp_helper_description);
    cJSON_AddStringToObject(aat, "input_description",
                            prompt_mcp_helper_arguments_prompt);
    write_jsonl_line(seed, aat);
    cJSON_Delete(aat);
    fclose(seed);

    /* the proxy config: one server exposing the subagent, one expose
       renaming its tool `helper(prompt)`. the session's plugins ride
       the subagent's own command line: the helper inherits the
       safeguards (same flags, same semantics) */
    buf_t cl;
    buf_init(&cl);
    call_shell_quote(&cl, exe_path);
    buf_append_str(&cl, " agent-as-tool ");
    call_shell_quote(&cl, seed_path);
    if (skill_inject) buf_append_str(&cl, " --skill-inject");
    if (plugin_cmds && *plugin_cmds) {
        /* the joined commands split on the unit separator: each becomes
           its own --plugin flag on the subagent's command line */
        const char *p = plugin_cmds;
        while (*p) {
            const char *q = strchr(p, '\x1f');
            size_t len = q ? (size_t)(q - p) : strlen(p);
            if (len) {
                buf_append_str(&cl, " --plugin ");
                buf_t one;
                buf_init(&one);
                buf_append(&one, p, len);
                buf_append_byte(&one, '\0');
                call_shell_quote(&cl, one.data);
                buf_free(&one);
            }
            p = q ? q + 1 : p + len;
        }
        char num[64];
        snprintf(num, sizeof num, " --plugin-timeout %.17g", plugin_timeout);
        buf_append_str(&cl, num);
        buf_append_str(&cl, plugin_deny ? " --plugin-timeout-default deny"
                                        : " --plugin-timeout-default allow");
    }
    cJSON *tools = cJSON_CreateObject();
    cJSON_AddStringToObject(tools, "type", "tools");
    cJSON *arr = cJSON_AddArrayToObject(tools, "tools");
    cJSON *srv1 = cJSON_CreateObject();
    cJSON_AddStringToObject(srv1, "type", "stdio");
    cJSON_AddStringToObject(srv1, "name", "as-tool");
    cJSON_AddStringToObject(srv1, "command_line", cl.data);
    cJSON_AddItemToArray(arr, srv1);
    write_jsonl_line(cfg, tools);
    cJSON_Delete(tools);
    buf_free(&cl);
    cJSON *expose = cJSON_CreateObject();
    cJSON_AddStringToObject(expose, "type", "expose");
    cJSON_AddStringToObject(expose, "tool", "as-tool.invoke");
    cJSON_AddStringToObject(expose, "name", "helper");
    cJSON *args = cJSON_AddObjectToObject(expose, "arguments");
    cJSON *arg = cJSON_CreateObject();
    cJSON_AddStringToObject(arg, "name", "prompt");
    cJSON_AddItemToObject(args, "input", arg);
    write_jsonl_line(cfg, expose);
    cJSON_Delete(expose);
    fclose(cfg);

    /* the session's tools entry: the proxy as the `helper` server */
    cJSON *srv = cJSON_CreateObject();
    cJSON_AddStringToObject(srv, "type", "stdio");
    cJSON_AddStringToObject(srv, "name", "helper");
    buf_init(&cl);
    call_shell_quote(&cl, exe_path);
    buf_append_str(&cl, " mcp-proxy ");
    call_shell_quote(&cl, cfg_path);
    cJSON_AddStringToObject(srv, "command_line", cl.data);
    buf_free(&cl);
    /* not required: a helper that fails to spawn (full temp dir, moved
       exe) degrades to a missing tool instead of killing the session */
    cJSON_AddBoolToObject(srv, "required", false);
    *srv_out = srv;
    return EXIT_OK;
}

void repl_helper_cleanup(const char *seed_path, const char *cfg_path) {
    if (seed_path && *seed_path) remove(seed_path);
    if (cfg_path && *cfg_path) remove(cfg_path);
}

/* the free deepwiki server: one jsonl mcp-proxy config (an http
   upstream plus three expose records) in a temp file, plus the stdio
   server entry that runs it. exposes rename its tools per the bundled
   descriptor: repo_topics/repo_info/repo_ask with argument
   descriptions. failure is never fatal here: the entry carries
   required:false, and the build itself only fails when no temp file
   can be made - then the agent simply runs without the server */
int repl_deepwiki_build(const char *exe_path, engine_t *e,
                        char *cfg_path, size_t cfg_sz, cJSON **srv_out) {
    *srv_out = NULL;
    *cfg_path = '\0';
    FILE *cfg = repl_mktemp(cfg_path, cfg_sz);
    if (!cfg) {
        engine_emit_record(
            e, rec_error(EC_IO_ERROR,
                         "cannot prepare the deepwiki server: the config "
                         "temp file failed",
                         false));
        return EXIT_OK; /* degraded: no server, the session lives */
    }
    /* the upstream: streamable http, mcp.deepwiki.com */
    cJSON *tools = cJSON_CreateObject();
    cJSON_AddStringToObject(tools, "type", "tools");
    cJSON *arr = cJSON_AddArrayToObject(tools, "tools");
    cJSON *up = cJSON_CreateObject();
    cJSON_AddStringToObject(up, "type", "http");
    cJSON_AddStringToObject(up, "name", "deepwiki-upstream");
    cJSON_AddStringToObject(up, "url", "https://mcp.deepwiki.com/mcp");
    cJSON_AddItemToArray(arr, up);
    write_jsonl_line(cfg, tools);
    cJSON_Delete(tools);
    /* the exposes: upstream tool -> renamed with a fresh description */
    static const struct {
        const char *tool, *name, *desc, *arg, *argdesc;
    } ex[] = {
        { "read_wiki_structure", "repo_topics",
          "List of topics for a GitHub repo",
          "repoName", "GitHub repo in owner/repo format" },
        { "read_wiki_contents", "repo_info",
          "Extensive info about GitHub repo",
          "repoName", "GitHub repo in owner/repo format" },
        { "ask_wiki_question", "repo_ask",
          "Ask question about repo",
          "repoName", "GitHub repo in owner/repo format" },
    };
    for (size_t i = 0; i < sizeof ex / sizeof ex[0]; i++) {
        cJSON *er = cJSON_CreateObject();
        cJSON_AddStringToObject(er, "type", "expose");
        char sel[128];
        snprintf(sel, sizeof sel, "deepwiki-upstream.%s", ex[i].tool);
        cJSON_AddStringToObject(er, "tool", sel);
        cJSON_AddStringToObject(er, "name", ex[i].name);
        cJSON_AddStringToObject(er, "description", ex[i].desc);
        cJSON *args = cJSON_AddObjectToObject(er, "arguments");
        cJSON *a1 = cJSON_CreateObject();
        cJSON_AddStringToObject(a1, "description", ex[i].argdesc);
        cJSON_AddItemToObject(args, ex[i].arg, a1);
        if (!strcmp(ex[i].tool, "ask_wiki_question")) { /* the second arg */
            cJSON *a2 = cJSON_CreateObject();
            cJSON_AddStringToObject(a2, "description",
                                    "question to ask, in natural language");
            cJSON_AddItemToObject(args, "question", a2);
        }
        write_jsonl_line(cfg, er);
        cJSON_Delete(er);
    }
    fclose(cfg);
    /* the session's tools entry: the proxy as the `deepwiki` server,
       not required - offline (or a blocked endpoint) degrades to a
       warning line and a session without the server */
    cJSON *srv = cJSON_CreateObject();
    cJSON_AddStringToObject(srv, "type", "stdio");
    cJSON_AddStringToObject(srv, "name", "deepwiki");
    buf_t cl;
    buf_init(&cl);
    call_shell_quote(&cl, exe_path);
    buf_append_str(&cl, " mcp-proxy ");
    call_shell_quote(&cl, cfg_path);
    cJSON_AddStringToObject(srv, "command_line", cl.data);
    buf_free(&cl);
    cJSON_AddBoolToObject(srv, "required", false);
    *srv_out = srv;
    return EXIT_OK;
}

/* wipe the deepwiki temp config (safe when never built) */
void repl_deepwiki_cleanup(const char *cfg_path) {
    if (cfg_path && *cfg_path) remove(cfg_path);
}

/* ================= session ================= */

/* ================= slash commands ================= */

/* the session's slash state: shared by the dispatch and the model
   picker's line reads. No key-macro generalization - every command
   owns its whole flow. */
typedef struct slash_state {
    editor_t *ed;             /* the session's tty editor, NULL = plain */
    plain_reader_t *pr;       /* the session's plain reader, NULL = tty */
    dspy_t *d;                /* the session's sink display */
    const repl_opts_t *o;     /* the session's extras (helper tool) */
    const char *exe_path;     /* the helper seed's command lines */
    const char *main_prompt;  /* the session's own prompt, restored */
    buf_t pick;               /* the picker's last submitted line */
    const char *seed_path;    /* the helper's seed file (agent) */
    const char *cfg_path;     /* the helper's proxy config (agent) */
    call_cfg_t cfg;           /* the helper seed's source (its own copy) */
    char *model;              /* owned: the cfg copy's model, swapped by
                                 /models (the borrowed pointer of the
                                 shallow copy must never be freed) */
    char *effort;             /* owned: the cfg copy's reasoning_effort,
                                 swapped by /thinking (same rule as the
                                 model's) */
    char *h_model;            /* owned: the helper's own model when the
                                 flags or /helper-model set it; NULL =
                                 inherit the session's (cfg copy) */
    char *h_effort;           /* owned: the helper's own reasoning
                                  effort, /helper-thinking's; NULL =
                                  inherit the session's */
    int h_proto;              /* the helper's own endpoint protocol
                                  (--helper-openai et al); -1 = inherit
                                  the session's */
    char *h_base;             /* owned: the helper's own api base
                                  (--helper-api-base); NULL = inherit */
    char *h_key;              /* owned: the helper's own api key
                                  (--helper-key); NULL = inherit */
    cJSON **pending_images;   /* owned image blocks, argv order */
    size_t npending, cappending;
    bool new_marker; /* /new ran: the next user record's plugin event
                        reports source "new" (consumed by the submit) */
} slash_state_t;

/* the session's command catalogue: one table for /help, the unknown-
   command hint and tab completion */
static const struct {
    const char *name;
    const char *desc;
} slash_commands[] = {
    { "/help", "this list" },
    { "/models", "pick the model of the session" },
    { "/thinking", "pick the reasoning effort of the session" },
    { "/helper-model", "pick the model of the helper subagent" },
    { "/helper-thinking", "pick the reasoning effort of the helper" },
    { "/cd", "change the working directory" },
    { "/new", "start a fresh conversation" },
    { "/compaction",
      "shrink the conversation: drop tool results, tool calls, reasoning" },
    { "/image", "attach an image to the next message" },
    { "/skills", "list the skills and load one into the conversation" },
    };

/* the reasoning-effort ladder /thinking lists: the common rungs of the
   provider families, least to most thinking. the endpoint itself has
   the last word - a model supports a subset, an unsupported pick is
   the endpoint's own api_error on the next turn, not this list's job
   to police */
static const char *const effort_rungs[] = { "none", "minimal", "low",
                                            "medium", "high", "xhigh" };

/* `/help`: the session's command catalogue */
static void slash_help(dspy_t *d) {
    dspy_ensure_nl(d);
    dspy_write_str(d, "commands:\n");
    for (size_t i = 0; i < sizeof slash_commands / sizeof slash_commands[0];
         i++) {
        char line[128];
        snprintf(line, sizeof line, "  %-14s %s", slash_commands[i].name,
                 slash_commands[i].desc);
        dspy_write_str(d, line);
        dspy_write_str(d, "\n");
    }
}

/* errno text when the platform's codes are errno (posix); windows
   GetLastError codes fall to the lead text */
static const char *cd_err_of(int code, const char *lead) {
    if (code >= 0 && code < 200 && strerror(code) && *strerror(code))
        return strerror(code);
    return lead;
}

/* `/cd <dir>`: move the session's working directory. the tool children
   (builtin mcp, helper, stdio proxies) inherit the cwd of their spawn:
   they drop and reconcile respawns them in the new directory. the model
   hears one system block - "current working directory changed to <dir>"
   - the dir relative to the old one when they share a directory beyond
   the root ("../prj2"), the absolute path otherwise ("/dir2"). 0 the
   directory changed (line drawn, message queued), 1 not */
static int slash_cd(slash_state_t *sl, const char *arg, engine_t *e) {
    dspy_t *d = sl->d;
    char msg[512];
    int mn;
    if (!*arg) {
        dspy_ensure_nl(d);
        mn = snprintf(msg, sizeof msg, "usage: /cd <directory>");
        dspy_write(d, msg, (size_t)mn >= sizeof msg ? sizeof msg - 1
                                                    : (size_t)mn);
        dspy_write_str(d, "\n");
        return 1;
    }
    char cwd[4096] = "";
    char *cwdh = NULL;
    int rc = path_getcwd(&cwdh);
    if (rc) {
        dspy_error_line(d, NULL, cd_err_of(rc, "cannot get the cwd"));
        return 1;
    }
    snprintf(cwd, sizeof cwd, "%s", cwdh);
    free(cwdh);
    /* the direct syscall takes the raw path: windows '\' folds to the
       canonical '/' first, no shell ever sees it */
    char dir[4096];
    snprintf(dir, sizeof dir, "%s", arg);
    path_slashes(dir);
    int cdrc = path_chdir(dir);
    if (cdrc) {
        char why[280];
        snprintf(why, sizeof why, "cannot chdir to '%s': %s", arg,
                 cd_err_of(cdrc, "failed"));
        dspy_error_line(d, NULL, why);
        return 1;
    }
    char *now = NULL;
    rc = path_getcwd(&now);
    if (rc) {
        dspy_error_line(d, NULL, cd_err_of(rc, "cannot get the cwd"));
        return 1;
    }
    if (!strcmp(cwd, now)) {
        free(now);
        return 1; /* same place: nothing to tell the model */
    }
    char *rel = path_relative(cwd, now);
    if (!rel) {
        free(now);
        dspy_error_line(d, NULL, "out of memory");
        return 1;
    }
    /* the tool children that carry a cwd: gone, reconcile respawns */
    mcp_drop_stdio((mcp_servers_t *)e->mcp);
    /* the system block the model reads before its next turn */
    buf_t blk;
    buf_init(&blk);
    buf_appendf(&blk,
                "current working directory changed to %s\n"
                "the current working directory is now the root of the "
                "conversation: file tools and commands below it resolve "
                "without a path, the ones outside need an absolute path",
                rel);
    rc = system_append_block(e, NULL, blk.data ? blk.data : "");
    buf_free(&blk);
    free(rel);
    dspy_ensure_nl(d);
    mn = snprintf(msg, sizeof msg, "cd: %s", now);
    dspy_write(d, msg, (size_t)mn >= sizeof msg ? sizeof msg - 1
                                                : (size_t)mn);
    dspy_write_str(d, "\n");
    free(now);
    return rc ? 1 : 0;
}

/* tab completion over the model ids (mcprepl's shape, whole lines) */
static void complete_model(void *ctx, const char *line,
                           editor_candidates_t *c) {
    const cJSON *models = ctx;
    const cJSON *it;
    cJSON_ArrayForEach(it, models) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (cJSON_IsString(id) && id->valuestring &&
            strstr(id->valuestring, line) == id->valuestring)
            editor_add_candidate(c, id->valuestring);
    }
}

/* tab completion over the reasoning-effort rungs (prefix matches) */
static void complete_effort(void *ctx, const char *line,
                            editor_candidates_t *c) {
    (void)ctx;
    size_t n = line ? strlen(line) : 0;
    for (size_t i = 0; i < sizeof effort_rungs / sizeof effort_rungs[0];
         i++)
        if (!strncmp(effort_rungs[i], line ? line : "", n))
            editor_add_candidate(c, effort_rungs[i]);
}

/* tab completion over the skill ids of the /skills catalog (prefix
   matches); ctx is the catalog json array */
static void complete_skill(void *ctx, const char *line,
                           editor_candidates_t *c) {
    const cJSON *it;
    cJSON_ArrayForEach(it, (const cJSON *)ctx) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (cJSON_IsString(id) && id->valuestring &&
            strstr(id->valuestring, line ? line : "") == id->valuestring)
            editor_add_candidate(c, id->valuestring);
    }
}

/* tab completion on the slash commands: a line that starts with the
   sigil and carries no blank yet offers the matching commands as
   whole-line candidates - a unique match is taken as typed-for (then
   /cd still wants its argument), several extend to the longest common
   prefix, one that adds nothing lists the menu below the line
   (the editor's contract, requirements sec.13). Any other line falls
   through to the path completion of the @ sigil. */
static void complete_slash(void *ctx, const char *line,
                           editor_candidates_t *c) {
    if (!line || line[0] != '/' || strpbrk(line, " \t")) {
        editor_complete_path(ctx, line, c);
        return;
    }
    size_t tlen = strlen(line);
    for (size_t i = 0; i < sizeof slash_commands / sizeof slash_commands[0];
         i++) {
        const char *nm = slash_commands[i].name;
        if (!strncmp(nm, line, tlen))
            editor_add_candidate(c, nm);
    }
}

/* one plain (non-tty) line, the editor's results: ED_QUIT/ED_CLEAR
   counts as a cancel, EOF as a failure */
static int pick_read_line(plain_reader_t *pr, buf_t *out) {
    int r = plain_line(pr, out);
    if (r == ED_SUBMIT) return 0;
    if (r == ED_QUIT || r == ED_CLEAR) return 1;
    return 2; /* EOF (and the hygiene codes, never here) */
}

/* one picker line with the model ids as tab completions; 0 submit, 1
   cancel (ctrl-c / empty-line clear), 2 failure */
static int pick_read_model(slash_state_t *sl, const cJSON *models) {
    if (sl->ed) {
        /* the picker owns the tab hook for its read: the session's own
           (path completion) swaps out for the model ids, then back */
        editor_tab_fn save_tab = sl->ed->on_tab;
        void *save_ctx = sl->ed->tab_ctx;
        sl->ed->on_tab = complete_model;
        sl->ed->tab_ctx = (void *)models;
        int r = editor_line(sl->ed);
        sl->ed->on_tab = save_tab;
        sl->ed->tab_ctx = save_ctx;
        if (r == ED_SUBMIT) {
            buf_clear(&sl->pick);
            buf_append(&sl->pick, sl->ed->line.data, sl->ed->line.len);
            return 0;
        }
        if (r == ED_QUIT || r == ED_CLEAR) return 1;
        return 2;
    }
    buf_clear(&sl->pick);
    return pick_read_line(sl->pr, &sl->pick);
}

/* defined below (after the picker helpers): the shared llm-record swap
   /models and /thinking both apply */
static int slash_llm_swap(slash_state_t *sl, engine_t *e, const char *field,
                          const char *value, const char *done_fmt);

/* the /models picker: fetch the endpoint's list, let the user choose
   one (tab completion on a tty), apply it to the session - engine,
   seed, cfg - and inherit it to the helper. 0 picked and applied, 1
   canceled, 2 failure (message already drawn) */
static int slash_models(slash_state_t *sl, engine_t *e) {
    dspy_t *d = sl->d;
    /* the list is the session's own flags' - one source of truth */
    const cJSON *headers =
        cJSON_GetObjectItemCaseSensitive(e->llm, "headers");
    char err[256] = "";
    cJSON *models = models_fetch(e->protocol, rec_str(e->llm, "api_base"),
                                 rec_str(e->llm, "api_key"), headers, err,
                                 sizeof err);
    if (!models) {
        dspy_error_line(d, NULL, err);
        return 2;
    }
    if (d->io_fail) { /* the fetch drew, the write failed */
        cJSON_Delete(models);
        return 2;
    }
    size_t n = cJSON_GetArraySize(models);
    if (!n) {
        dspy_error_line(d, NULL, "no models reported");
        cJSON_Delete(models);
        return 2;
    }
    /* the list: ids aligned to the widest, owner and created inline */
    size_t idw = 2, obw = 5;
    const cJSON *it;
    cJSON_ArrayForEach(it, models) {
        const cJSON *v;
        size_t w;
        if ((v = cJSON_GetObjectItemCaseSensitive(it, "id")) &&
            cJSON_IsString(v) && (w = strlen(v->valuestring)) > idw)
            idw = w;
        if ((v = cJSON_GetObjectItemCaseSensitive(it, "owned_by")) &&
            cJSON_IsString(v) && (w = strlen(v->valuestring)) > obw)
            obw = w;
    }
    char hdr[300];
    int hn = snprintf(hdr, sizeof hdr, "%-*s  %-*s  %s", (int)idw, "id",
                      (int)obw, "owner", "created");
    dspy_ensure_nl(d);
    dspy_write(d, hdr, (size_t)hn >= sizeof hdr ? sizeof hdr - 1
                                                : (size_t)hn);
    dspy_write_str(d, "\n");
    cJSON_ArrayForEach(it, models) {
        char created[32] = "-";
        const cJSON *cr = cJSON_GetObjectItemCaseSensitive(it, "created");
        if (cJSON_IsNumber(cr)) {
            time_t t = (time_t)cr->valuedouble;
            struct tm tm;
            gmtime_r(&t, &tm);
            strftime(created, sizeof created, "%Y-%m-%d", &tm);
        }
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
        const cJSON *ob = cJSON_GetObjectItemCaseSensitive(it, "owned_by");
        char ln[512];
        int wn = snprintf(ln, sizeof ln, "%-*s  %-*s  %s", (int)idw,
                          cJSON_IsString(id) ? id->valuestring : "",
                          (int)obw,
                          cJSON_IsString(ob) ? ob->valuestring : "",
                          created);
        dspy_write(d, ln, (size_t)wn >= sizeof ln ? sizeof ln - 1
                                                  : (size_t)wn);
        dspy_write_str(d, "\n");
    }
    char cur[128] = "";
    const cJSON *cm = cJSON_GetObjectItemCaseSensitive(e->llm, "model");
    if (cJSON_IsString(cm)) {
        snprintf(cur, sizeof cur, "%s", cm->valuestring);
        char msg[300];
        int mn = snprintf(msg, sizeof msg,
                          "(current %s - empty keeps it, ctrl-c cancels)",
                          cur);
        dspy_write(d, msg, (size_t)mn >= sizeof msg ? sizeof msg - 1
                                                    : (size_t)mn);
        dspy_write_str(d, "\n");
    }
    for (;;) {
        int r = pick_read_model(sl, models);
        if (r) { /* canceled or failed: the session's own prompt again */
            if (r == 2) d->io_fail = true;
            cJSON_Delete(models);
            return r;
        }
        if (!sl->pick.len) {
            if (*cur) break; /* empty line: keep the current model */
            dspy_write_str(d, "(no model yet - pick one)\n");
            continue;
        }
        bool found = false;
        cJSON_ArrayForEach(it, models) {
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
            if (cJSON_IsString(id) && id->valuestring &&
                !strcmp(id->valuestring, sl->pick.data))
                found = true;
        }
        if (found) break;
        char msg[400];
        int mn = snprintf(msg, sizeof msg,
                          "no '%s' in the list - pick again", sl->pick.data);
        dspy_write(d, msg,
                   (size_t)mn >= sizeof msg ? sizeof msg - 1 : (size_t)mn);
        dspy_write_str(d, "\n");
    }
    char *model = NULL;
    if (sl->pick.len) {
        model = sl->pick.data;
    } else if (*cur) {
        model = cur;
    }
    cJSON_Delete(models);
    if (!model) /* no current model and none picked: stay unset */
        return 1;
    if (*cur && !strcmp(model, cur))
        return 0; /* the current model unchanged: nothing to swap */
    return slash_llm_swap(sl, e, "model", model, "model: %s");
}

/* the llm record swap both /models and /thinking apply: engine first
   (the llm record is the source the wire reads per turn), then the
   helper's seed rewrite - spawn and cfg files keep their paths, the
   files carry the new value. the named field must be a string field
   of the llm record (model) or a string field of its
   inference_options object (reasoning_effort). 0 applied, 2 failure
   (message already drawn) */

/* the cfg copy's field of a session-owned string: where /models and
   /thinking park their swaps (the borrowed pointers never freed) */
static char **cfg_ptr(slash_state_t *sl, const char *field) {
    return !strcmp(field, "model") ? &sl->cfg.model
                                   : &sl->cfg.reasoning_effort;
}

/* the helper's cfg view: the session's fields with the helper's own
    overrides standing in (--helper-model, --helper-reasoning-effort,
    --helper-openai et al, --helper-api-base, --helper-key). shallow
    copy: the strings outlive the call - the slash state owns them */
static call_cfg_t helper_cfg_view(const slash_state_t *sl) {
    call_cfg_t hc = sl->cfg;
    if (sl->h_model) hc.model = sl->h_model;
    if (sl->h_effort) hc.reasoning_effort = sl->h_effort;
    if (sl->h_proto != -1) hc.protocol = sl->h_proto;
    if (sl->h_base) hc.api_base = sl->h_base;
    if (sl->h_key) hc.key = sl->h_key;
    return hc;
}

/* drop the helper entry from the live tools record, rewrite its seed
    and proxy-config files from the cfg copy, re-add it - the reconcile
    respawns the child on the fresh seed. the seed's llm carries the
    helper's own overrides (h_model/h_effort) when set, the session's
    fields otherwise. 0 rebuilt, 2 failure (message already drawn) */
static int helper_rebuild(slash_state_t *sl, engine_t *e) {
    dspy_t *d = sl->d;
    if (e->tools_cfg) {
        cJSON *list = cJSON_GetObjectItemCaseSensitive(e->tools_cfg,
                                                       "tools");
        if (cJSON_IsArray(list)) {
            cJSON *kept = cJSON_CreateArray();
            if (!kept) return 2;
            const cJSON *s;
            cJSON_ArrayForEach(s, list) {
                if (strcmp(rec_str(s, "name"), "helper"))
                    cJSON_AddItemToArray(kept, cJSON_Duplicate((cJSON *)s, 1));
            }
            cJSON_DeleteItemFromObject(e->tools_cfg, "tools");
            cJSON_AddItemToObject(e->tools_cfg, "tools", kept);
        }
    }
    /* the rebuild's cfg view: the helper's own overrides stand in the
       session's fields for the seed's llm record (shallow copy, the
       strings outlive the call - the slash state owns them) */
    call_cfg_t hc = helper_cfg_view(sl);
    /* the rewrite: the old seed and cfg files (their children hold no
       descriptors - each read its file fully at startup) go first, the
       rebuild fills the slots with its own fresh temps */
    remove(sl->seed_path);
    remove(sl->cfg_path);
    cJSON *helper_srv = NULL;
    int rc = repl_helper_build(&hc, prompt_system_prompts_helper,
                                e->tools_cfg, sl->exe_path, sl->o->full_tools,
                                sl->o->plugin_cmds, sl->o->plugin_timeout,
                                sl->o->plugin_deny_default,
                                e, (char *)sl->seed_path,
                                strlen(sl->seed_path) + 1,
                                (char *)sl->cfg_path,
                                strlen(sl->cfg_path) + 1, &helper_srv,
                                sl->o->skill_inject,
                                sl->o->compaction_tokens,
                                sl->o->compaction_level);
    if (rc == EXIT_OK) {
        cJSON *tools = e->tools_cfg
                           ? cJSON_Duplicate(e->tools_cfg, 1)
                           : cJSON_Parse("{\"type\":\"tools\",\"tools\":[]}");
        cJSON_AddItemToArray(cJSON_GetObjectItemCaseSensitive(tools, "tools"),
                             helper_srv);
        char *m2 = validate_tools(tools);
        if (m2) {
            dspy_error_line(d, NULL, m2);
            free(m2);
            cJSON_Delete(tools);
            rc = EXIT_IO_ERROR;
        } else {
            engine_apply_config_record(e, tools);
            cJSON_Delete(tools);
        }
    } else if (helper_srv) {
        cJSON_Delete(helper_srv);
    }
    return rc == EXIT_OK ? 0 : 2;
}

static int slash_llm_swap(slash_state_t *sl, engine_t *e, const char *field,
                          const char *value, const char *done_fmt) {
    dspy_t *d = sl->d;
    const repl_opts_t *o = sl->o;
    cJSON *llm = cJSON_Duplicate(e->llm, 1);
    cJSON *target = llm;
    if (!strcmp(field, "reasoning_effort")) {
        target = cJSON_GetObjectItemCaseSensitive(llm, "inference_options");
        if (!target) target = cJSON_AddObjectToObject(llm,
                                                      "inference_options");
    }
    if (!llm || !target) {
        cJSON_Delete(llm);
        return 2;
    }
    cJSON_DeleteItemFromObject(target, field);
    cJSON_AddStringToObject(target, field, value);
    char *verr = validate_llm(llm);
    if (verr) {
        dspy_error_line(d, NULL, verr);
        free(verr);
        cJSON_Delete(llm);
        return 2;
    }
    engine_apply_config_record(e, llm);
    cJSON_Delete(llm);
    if (o->helper_tool) { /* the subagent inherits the session's swap */
        /* the seed rebuild reads the cfg copy: the field moves to the
           picked one there too (the session's llm record already did).
           the copy's string is session-owned (repl_run_ex swapped the
           borrowed pointers out) - only that one frees. a helper with
           its own override of this field keeps it - /models and
           /thinking never clobber it */
        char **slot = !strcmp(field, "model") ? &sl->model : &sl->effort;
        char *over =
            !strcmp(field, "model") ? sl->h_model : sl->h_effort;
        if (!over) {
            free(*slot);
            *slot = strdup(value);
            if (!*slot) return 2; /* engine already applied - nothing
                                     more */
            *cfg_ptr(sl, field) = *slot;
        }
        helper_rebuild(sl, e);
    }
    {
        char msg[300];
        int mn = snprintf(msg, sizeof msg, done_fmt, value);
        dspy_write(d, msg,
                   (size_t)mn >= sizeof msg ? sizeof msg - 1 : (size_t)mn);
        dspy_write_str(d, "\n");
    }
    return 0;
}

/* one picker line with the effort rungs as tab completions; 0 submit,
   1 cancel, 2 failure */
static int pick_read_effort(slash_state_t *sl) {
    if (sl->ed) {
        editor_tab_fn save_tab = sl->ed->on_tab;
        void *save_ctx = sl->ed->tab_ctx;
        sl->ed->on_tab = complete_effort;
        int r = editor_line(sl->ed);
        sl->ed->on_tab = save_tab;
        sl->ed->tab_ctx = save_ctx;
        if (r == ED_SUBMIT) {
            buf_clear(&sl->pick);
            buf_append(&sl->pick, sl->ed->line.data, sl->ed->line.len);
            return 0;
        }
        if (r == ED_QUIT || r == ED_CLEAR) return 1;
        return 2;
    }
    buf_clear(&sl->pick);
    return pick_read_line(sl->pr, &sl->pick);
}

/* `/thinking`: list the reasoning-effort rungs, let the user pick one
   (tab completion on a tty), apply it to the session - engine, seed,
   cfg. an empty line keeps the current setting, a typed line is taken
   verbatim (endpoints' own spellings vary), ctrl-c cancels. 0 picked
   and applied, 1 canceled, 2 failure (message already drawn) */
static int slash_thinking(slash_state_t *sl, engine_t *e) {
    dspy_t *d = sl->d;
    /* anthropic carries the reasoning budget as thinking_budget
     * tokens, not a named effort - /thinking lists the rungs for the
     * two openai protocols, anthropic keeps its budget */
    if (e->protocol == PROTO_ANTHROPIC) {
        dspy_ensure_nl(d);
        dspy_write_str(d,
                       "no reasoning-effort levels on the anthropic "
                       "protocol - its thinking rides a token budget "
                       "(--max-tokens and inference_options "
                       "thinking_budget)\n");
        return 1;
    }
    /* the current effort, the llm record's own */
    char cur[64] = "";
    {
        const cJSON *io = cJSON_GetObjectItemCaseSensitive(e->llm,
                                                    "inference_options");
        const cJSON *ce =
            cJSON_GetObjectItemCaseSensitive(io, "reasoning_effort");
        if (cJSON_IsString(ce) && ce->valuestring)
            snprintf(cur, sizeof cur, "%s", ce->valuestring);
    }
    /* the list: rungs comma-joined, the common rungs of the provider
       families, least to most thinking */
    dspy_ensure_nl(d);
    dspy_write_str(d, "reasoning effort levels: ");
    for (size_t i = 0; i < sizeof effort_rungs / sizeof effort_rungs[0];
         i++) {
        if (i) dspy_write_str(d, ", ");
        dspy_write_str(d, effort_rungs[i]);
    }
    dspy_write_str(d, "\n");
    dspy_write_str(d,
                   "(endpoints may support a subset or other spellings - "
                   "a typed line is taken verbatim)\n");
    if (*cur) {
        char msg[160];
        int mn = snprintf(msg, sizeof msg,
                          "(current %s - empty keeps it, ctrl-c cancels)",
                          cur);
        dspy_write(d, msg, (size_t)mn >= sizeof msg ? sizeof msg - 1
                                                    : (size_t)mn);
        dspy_write_str(d, "\n");
    }
    for (;;) {
        int r = pick_read_effort(sl);
        if (r) { /* canceled or failed: the session's own prompt again */
            if (r == 2) d->io_fail = true;
            return r;
        }
        if (!sl->pick.len) {
            if (*cur) return 1; /* empty line: keep the current effort */
            dspy_write_str(d, "(no effort set yet - pick one)\n");
            continue;
        }
        break; /* a typed line: taken verbatim */
    }
    const char *effort = sl->pick.data;
    if (*cur && !strcmp(effort, cur))
        return 0; /* the current effort unchanged: nothing to swap */
    return slash_llm_swap(sl, e, "reasoning_effort", effort,
                          "reasoning effort: %s");
}

/* the helper's own override of one field: its current value (the
   override when set, the session's inherited one otherwise), the
   shared picker prompt, and whether an override is live */
static void helper_cur(slash_state_t *sl, const char *field, char *cur,
                       size_t sz, bool *over) {
    const char *own = !strcmp(field, "model") ? sl->h_model : sl->h_effort;
    const char *sess = !strcmp(field, "model") ? sl->cfg.model
                                               : sl->cfg.reasoning_effort;
    *over = own != NULL;
    snprintf(cur, sz, "%s", own ? own : (sess ? sess : ""));
}

/* apply one helper field: set (or reset, value NULL) the override,
   rebuild the helper's seed. the session's llm record is never
   touched. 0 applied, 2 failure (message already drawn) */
static int helper_set(slash_state_t *sl, engine_t *e, const char *field,
                      const char *value) {
    dspy_t *d = sl->d;
    char **slot = !strcmp(field, "model") ? &sl->h_model : &sl->h_effort;
    if (!value) { /* `inherit`: the override drops, the session's field
                     stands again */
        free(*slot);
        *slot = NULL;
    } else {
        char *nv = strdup(value);
        if (!nv) return 2;
        free(*slot);
        *slot = nv;
    }
    int rc = helper_rebuild(sl, e);
    if (rc) return rc;
    bool over;
    char cur[128];
    helper_cur(sl, field, cur, sizeof cur, &over);
    char msg[300];
    int mn;
    if (!*slot) /* the reset: the inherited value, spelled out */
        mn = snprintf(msg, sizeof msg,
                      !strcmp(field, "model")
                          ? "helper model: %s (inherited)"
                          : "helper reasoning effort: %s (inherited)",
                      *cur ? cur : "(none)");
    else
        mn = snprintf(msg, sizeof msg,
                      !strcmp(field, "model") ? "helper model: %s"
                                              : "helper reasoning effort: %s",
                      *slot);
    dspy_write(d, msg, (size_t)mn >= sizeof msg ? sizeof msg - 1
                                                : (size_t)mn);
    dspy_write_str(d, "\n");
    return 0;
}

/* `/helper-model` and `/helper-thinking`: the same pickers the
   session's own /models and /thinking run, but the pick lands on the
   helper's seed alone - the session's llm record never moves. `inherit`
   as the typed line drops the override, the helper follows the
   session's field again. 0 applied, 1 canceled, 2 failure */
/* `/helper-model` and `/helper-thinking`: the same pickers the
   session's own /models and /thinking run, but the pick lands on the
   helper's seed alone - the session's llm record never moves. `inherit`
   as the typed line drops the override, the helper follows the
   session's field again. 0 applied, 1 canceled, 2 failure */
static int slash_helper_pick(slash_state_t *sl, engine_t *e,
                             const char *field) {
    dspy_t *d = sl->d;
    bool is_model = !strcmp(field, "model");
    if (!sl->o->helper_tool) {
        dspy_ensure_nl(d);
        dspy_write_str(d, "no helper in this session - agent attaches it, "
                          "--no-helper drops it\n");
        return 1;
    }
    if (!is_model && e->protocol == PROTO_ANTHROPIC) {
        /* the session's /thinking note holds here: anthropic carries a
           token budget, no effort ladder */
        dspy_ensure_nl(d);
        dspy_write_str(d,
                       "no reasoning-effort levels on the anthropic "
                       "protocol - its thinking rides a token budget "
                       "(--max-tokens and inference_options "
                       "thinking_budget)\n");
        return 1;
    }
    bool over;
    char cur[128];
    helper_cur(sl, field, cur, sizeof cur, &over);
    /* the model picker's list (the session's own flags' source of
       truth), held for the tab completion and the loop's validation;
       the effort picker needs no fetch */
    cJSON *models = NULL;
    if (is_model) {
        const cJSON *headers =
            cJSON_GetObjectItemCaseSensitive(e->llm, "headers");
        char err[256] = "";
        models = models_fetch(e->protocol, rec_str(e->llm, "api_base"),
                              rec_str(e->llm, "api_key"), headers, err,
                              sizeof err);
        if (!models) {
            dspy_error_line(d, NULL, err);
            return 2;
        }
        if (d->io_fail) {
            cJSON_Delete(models);
            return 2;
        }
        if (!cJSON_GetArraySize(models)) {
            dspy_error_line(d, NULL, "no models reported");
            cJSON_Delete(models);
            return 2;
        }
    }
    /* the listing */
    dspy_ensure_nl(d);
    if (is_model) {
        size_t idw = 2;
        const cJSON *it;
        cJSON_ArrayForEach(it, models) {
            const cJSON *v = cJSON_GetObjectItemCaseSensitive(it, "id");
            if (cJSON_IsString(v) && strlen(v->valuestring) > idw)
                idw = strlen(v->valuestring);
        }
        cJSON_ArrayForEach(it, models) {
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
            if (!cJSON_IsString(id)) continue;
            char ln[512];
            int wn = snprintf(ln, sizeof ln, "  %-*s", (int)idw,
                              id->valuestring);
            dspy_write(d, ln, (size_t)wn >= sizeof ln ? sizeof ln - 1
                                                      : (size_t)wn);
            dspy_write_str(d, "\n");
        }
    } else {
        dspy_write_str(d, "reasoning effort levels: ");
        for (size_t i = 0; i < sizeof effort_rungs / sizeof effort_rungs[0];
             i++) {
            if (i) dspy_write_str(d, ", ");
            dspy_write_str(d, effort_rungs[i]);
        }
        dspy_write_str(d, "\n");
        dspy_write_str(d,
                       "(endpoints may support a subset or other spellings - "
                       "a typed line is taken verbatim)\n");
    }
    {
        char msg[220];
        int mn = snprintf(msg, sizeof msg,
                          "(current %s%s - empty keeps it, 'inherit' "
                          "follows the session, ctrl-c cancels)",
                          *cur ? cur : "(none)", over ? ", own" : "");
        dspy_write(d, msg, (size_t)mn >= sizeof msg ? sizeof msg - 1
                                                    : (size_t)mn);
        dspy_write_str(d, "\n");
    }
    int rc = 1;
    for (;;) {
        int r = is_model ? pick_read_model(sl, models) : pick_read_effort(sl);
        if (r) { /* canceled or failed */
            if (r == 2) d->io_fail = true;
            rc = r;
            break;
        }
        if (!sl->pick.len) break; /* empty line: keep the current */
        if (!strcmp(sl->pick.data, "inherit")) {
            rc = helper_set(sl, e, field, NULL);
            break;
        }
        if (is_model) {
            bool found = false;
            const cJSON *it;
            cJSON_ArrayForEach(it, models) {
                const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
                if (cJSON_IsString(id) && id->valuestring &&
                    !strcmp(id->valuestring, sl->pick.data))
                    found = true;
            }
            if (!found) {
                char msg[400];
                int mn = snprintf(msg, sizeof msg,
                                  "no '%s' in the list - pick again",
                                  sl->pick.data);
                dspy_write(d, msg,
                           (size_t)mn >= sizeof msg ? sizeof msg - 1
                                                    : (size_t)mn);
                dspy_write_str(d, "\n");
                continue;
            }
        }
        rc = helper_set(sl, e, field, sl->pick.data);
        break;
    }
    cJSON_Delete(models);
    return rc;
}

/* the headstart's display twin: the listing is a system block, not a
    transcript tool call, but --verbose shows it as the files_list call
    it stands for - request line then reply text, brief style. display
    only: no record reaches the engine, the store, or the transcript */
static void headstart_show(dspy_t *d, const char *ls) {
    cJSON *args = cJSON_Parse(
        "{\"path\":\".\",\"regex\":\".*\",\"show_hidden_files\":true}");
    cJSON *req = rec_tool_request("files_list", args, "headstart");
    dspy_tool_request(d, req);
    cJSON *resp = rec_tool_response("headstart", ls, false);
    dspy_brief_count(d, resp);
    dspy_tool_response(d, resp);
    cJSON_Delete(args);
    cJSON_Delete(req);
    cJSON_Delete(resp);
}

/* the store rewrite /new and /compaction share (defined below the
    slash commands that use it) */
static bool store_rewrite(engine_t *e, const char *path,
                          const char *backup_suffix);
static void store_rewrite_fail(slash_state_t *sl, engine_t *e);

/* `/new`: drop the conversation, start fresh like a boot. the model
    keeps the session's llm (and model) and tool children - what clears
    is the transcript and the system blocks the boot wrote (the
    session's own system prompt, the headstart listing, AGENTS.md),
    rebuilt from the same sources. a store that runs is rewritten whole
    to the new system record alone (store_rewrite): append-only, the
    replay would otherwise resurrect the dropped conversation. */
static int slash_new(slash_state_t *sl, engine_t *e) {
    dspy_t *d = sl->d;
    tlist_clear(&e->tr);
    e->llm_mark = 0; /* thinking of the dropped turns is gone with them */
    /* the boot's system blocks, rebuilt: the prompt text (an explicit
       --system-prompt overrode the default, sl->cfg carries it), then
       headstart and AGENTS.md as their own blocks */
    const char *prompt_text = sl->cfg.system;
    if (prompt_text) {
        cJSON *sys = call_build_system(&sl->cfg);
        char *m = validate_content(
            cJSON_GetObjectItemCaseSensitive(sys, "content"));
        if (m) { /* the prompt text itself: immutable since the boot */
            dspy_error_line(d, NULL, m);
            free(m);
            cJSON_Delete(sys);
            return 1;
        }
        engine_apply_config_record(e, sys);
        cJSON_Delete(sys);
    }
    if (sl->o->headstart) {
        char *ls = builtin_headstart_listing(NULL);
        if (ls) {
            if (sl->o->full_tools) headstart_show(d, ls);
            int rc = system_append_block(e, NULL, ls);
            free(ls);
            if (rc) return 1;
        }
    }
    if (sl->o->agents_md) {
        int rc = inject_agents_md(e, NULL, NULL);
        if (rc) return 1;
    }
    if (sl->o->user_md) {
        int rc = inject_user_md(e, NULL, NULL);
        if (rc) return 1;
    }
    if (sl->o->instructions && *sl->o->instructions) {
        int rc = system_append_block(e, NULL, sl->o->instructions);
        if (rc) return 1;
    }
    dspy_ensure_nl(d);
    dspy_write_str(d, "new conversation\n");
    /* the store: the dropped conversation's bytes move to the backup,
        the file restarts from the rebuilt system record; a failed
        rewrite keeps the in-memory session, the exit reports it */
    if (sl->o->store && *sl->o->store &&
        !store_rewrite(e, sl->o->store, ".pre-new"))
        store_rewrite_fail(sl, e);
    sl->new_marker = true; /* the next prompt reports source "new" */
    return 0;
    }

/* rewrite the conversation store whole - the session's system record
   (when one stands), then the transcript as it is now: the file is
   append-only, so a transcript changed in place (/compaction's drops,
   /new's clear) must be written out again or the next session's replay
   would resurrect what the session dropped. the previous bytes move to
   `path` + backup_suffix (a previous backup is overwritten), then the
   store is truncated and rewritten. the system line rides the rewrite
   too: a skill block loaded this session lives in the record alone.
   handle: the store's open append handle (NULL when none) - closed
   first, reopened for append on success. shared with the acp session
   store. returns true on success. */
bool store_rewrite_file(engine_t *e, const char *path,
                        const char *backup_suffix, FILE **handle) {
    if (handle && *handle) { /* closed first: the rewrite owns the file */
        fclose(*handle);
        *handle = NULL;
    }
    char bak[4096];
    snprintf(bak, sizeof bak, "%s%s", path, backup_suffix);
    remove(bak);
    if (rename(path, bak) != 0) return false;
    FILE *f = fopen(path, "w");
    if (!f) {
        rename(bak, path); /* the original back in place */
        return false;
    }
    bool ok = true;
    if (e->system) {
        if (!store_write(f, e->system)) ok = false;
    }
    for (size_t i = 0; i < e->tr.n && ok; i++) {
        cJSON *rec = trec_record(e->tr.v[i]);
        if (!rec || !store_write(f, rec)) ok = false;
        cJSON_Delete(rec);
    }
    if (fflush(f) != 0) ok = false;
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        /* the rewrite failed midway: the original replaces the partial
         file, nothing is lost */
        remove(path);
        rename(bak, path);
        return false;
    }
    if (!handle) return true;
    /* reopened for append: the session keeps persisting from here */
    *handle = fopen(path, "a");
    return *handle != NULL;
}

static bool store_rewrite(engine_t *e, const char *path,
                          const char *backup_suffix) {
    repl_sink_t *s = e->emit_ctx;
    if (!store_rewrite_file(e, path, backup_suffix, &s->store)) {
        if (s->store) { /* the reopen left a handle: not ours */
            fclose(s->store);
            s->store = NULL;
        }
        return false;
    }
    return true;
}

    /* a failed store rewrite: the handle (if the reopen left one) closes,
    the store is marked failed - the exit turns io_error - and the line
    says why. the session itself continues: the transcript is intact in
    memory, only its file fell behind */
    static void store_rewrite_fail(slash_state_t *sl, engine_t *e) {
    repl_sink_t *sink = e->emit_ctx;
    if (sink->store) {
        fclose(sink->store);
        sink->store = NULL;
    }
    sink->store_fail = true;
    char emsg[300 + 64];
    int en = snprintf(emsg, sizeof emsg,
                      "cannot rewrite the conversation store '%s'",
                      sl->o->store);
    dspy_error_line(sl->d, NULL, emsg);
    (void)en;
    }

    /* the engine's on_compacted callback (ctx = the store path): the
    automatic compaction changed the transcript in place, the append-only
    store rewrites whole or the next replay resurrects the dropped
    records. the backup suffix names the trigger. a failed rewrite closes
    the handle, marks the store failed (io_error exit) and draws the
    line - the session continues on the in-memory transcript */
    static void store_rewritten_by_compaction(void *ctx, engine_t *e) {
    const char *path = ctx;
    repl_sink_t *sink = e->emit_ctx;
    if (!path || !*path) return;
    if (!store_rewrite(e, path, ".pre-auto-compaction")) {
        if (sink->store) {
            fclose(sink->store);
            sink->store = NULL;
        }
        sink->store_fail = true;
        char emsg[300 + 64];
        int en = snprintf(emsg, sizeof emsg,
                          "cannot rewrite the conversation store '%s' "
                          "after the automatic compaction",
                          path);
        if (en > 0)
            dspy_error_line(&sink->d, NULL, emsg);
    }
    }

    /* `/compaction`: measure what each level would leave of the live
    transcript, let the user pick one, apply it in place. the store (when
    one runs) is rewritten whole - see store_rewrite. always
    0: whatever happens, the session continues. */
    static int slash_compaction(slash_state_t *sl, engine_t *e) {
    dspy_t *d = sl->d;
    dspy_ensure_nl(d);
    if (e->tr.n == 0) {
        dspy_write_str(d, "nothing to compact\n");
        return 0;
    }
    size_t orig = tlist_bytes(&e->tr);
    for (int level = 1; level <= 3; level++) {
        int pct = orig ? (int)((100 * tlist_bytes_level(&e->tr, level) +
                               orig / 2) / orig)
                       : 100;
        char msg[64];
        int mn = snprintf(msg, sizeof msg, "Level %d: %d%% of original\n",
                          level, pct);
        dspy_write(d, msg, (size_t)mn >= sizeof msg ? sizeof msg - 1
                                                    : (size_t)mn);
    }
    dspy_write_str(d, "(1-3 to apply, empty or ctrl-c cancels)\n");
    /* the pick: the same reader the other pickers ride - on the tty the
       swapped bold `compact> ` prompt reads through the editor (the
       restore is the dispatch wrapper's), plain through the plain
       reader */
    if (sl->ed) {
        int r = editor_line(sl->ed);
        if (r != ED_SUBMIT) return 0; /* cancel/EOF: the session stays */
        buf_clear(&sl->pick);
        buf_append(&sl->pick, sl->ed->line.data, sl->ed->line.len);
    } else if (pick_read_line(sl->pr, &sl->pick))
        return 0; /* cancel/EOF */
    const char *s = sl->pick.data;
    while (*s == ' ' || *s == '\t') s++;
    size_t ln = strlen(s);
    while (ln && (s[ln - 1] == ' ' || s[ln - 1] == '\t')) ln--;
    if (ln != 1 || s[0] < '1' || s[0] > '3') {
        dspy_write_str(d, "(1, 2 or 3 - canceled)\n");
        return 0;
    }
    int level = s[0] - '0';
    /* the llm mark is an index: recount it as the survivors of the
       records it covered before the compaction drops any */
    size_t mark_old = e->llm_mark, mark_new = 0;
    for (size_t i = 0; i < mark_old && i < e->tr.n; i++)
        if (!trec_drops(e->tr.v[i], level)) mark_new++;
    size_t before, after;
    size_t removed = tlist_compact(&e->tr, level, &before, &after);
    e->llm_mark = mark_new;
    e->cfg_epoch++; /* both wires rebuild their cached serialized history */
    int pct = before ? (int)((100 * after + before / 2) / before) : 100;
    char msg[160];
    int mn = snprintf(msg, sizeof msg,
                      "compacted to level %d: %zu records removed, "
                      "%zu -> %zu bytes (%d%% of original)\n",
                      level, removed, before, after, pct);
    dspy_write(d, msg, (size_t)mn >= sizeof msg ? sizeof msg - 1 : (size_t)mn);
    /* the store: rewritten whole or the replay resurrects the dropped
        records (store_rewrite's comment) */
    if (sl->o->store && *sl->o->store &&
        !store_rewrite(e, sl->o->store, ".pre-compaction"))
        store_rewrite_fail(sl, e);
    return 0;
    }

/* one input line: a slash command consumed (its own result), any other
   input falls through to the prompt (1). The model picker gets the
   `model> ` prompt; the session's own is restored around it. */
static int slash_image(slash_state_t *sl, const char *arg) {
    dspy_t *d = sl->d;
    while (*arg == ' ') arg++;
    if (!*arg) {
        dspy_ensure_nl(d);
        if (!sl->npending) {
            dspy_write_str(d, "no images pending\n");
            return 0;
        }
        dspy_write_str(d, "pending images:\n");
        for (size_t i = 0; i < sl->npending; i++) {
            char *desc = image_block_desc(sl->pending_images[i]);
            dspy_write_str(d, "  ");
            dspy_write_str(d, desc ? desc : "image");
            dspy_write_str(d, "\n");
            free(desc);
        }
        return 0;
    }
    if (!strcmp(arg, "clear")) {
        for (size_t i = 0; i < sl->npending; i++) cJSON_Delete(sl->pending_images[i]);
        free(sl->pending_images);
        sl->pending_images = NULL;
        sl->npending = sl->cappending = 0;
        dspy_ensure_nl(d);
        dspy_write_str(d, "cleared pending images\n");
        return 0;
    }
    char err[512] = "";
    cJSON *blk = image_block_from_path(arg, err, sizeof err);
    if (!blk) {
        dspy_error_line(d, NULL, err);
        return 1;
    }
    if (sl->npending == sl->cappending) {
        sl->cappending = sl->cappending ? sl->cappending * 2 : 4;
        sl->pending_images = realloc(sl->pending_images,
                                     sl->cappending * sizeof(cJSON *));
    }
    sl->pending_images[sl->npending++] = blk;
    char *desc = image_block_desc(blk);
    dspy_ensure_nl(d);
    dspy_write_str(d, "attached ");
    dspy_write_str(d, desc ? desc : "image");
    dspy_write_str(d, " (");
    char buf[64];
    snprintf(buf, sizeof buf, "%zu pending)\n", sl->npending);
    dspy_write_str(d, buf);
    free(desc);
    return 0;
}

/* `/skills`: the installed skills as a numbered list, the loaded ones
   marked, then the pick - a number or an id, tab completion on the ids
   (a tty) - loads the skill into the conversation exactly as the
   model's own skills_read would: the body lands in the system record
   as a `<skill name="...">` block (engine_skill_load), the user reads
   `skill loaded: NAME`. an empty line or ctrl-c cancels, a repeat load
   answers `skill already loaded: NAME`. agent mode only - the plain
   repl keeps the skill text out of its system record (the engine's
   skill_inject flag is off there), the command refuses. always 0:
   whatever happens, the session continues */
static int slash_skills(slash_state_t *sl, engine_t *e) {
    dspy_t *d = sl->d;
    if (!sl->o->skill_inject) {
        dspy_ensure_nl(d);
        dspy_write_str(d, "no skill loading in this session - agent "
                          "attaches it\n");
        return 0;
    }
    cJSON *cat = builtin_skills_catalog();
    size_t n = cat ? cJSON_GetArraySize(cat) : 0;
    if (!n) {
        cJSON_Delete(cat);
        dspy_ensure_nl(d);
        dspy_write_str(d, "no skills installed\n");
        return 0;
    }
    /* the list: index, id (aligned to the widest), the loaded marker */
    size_t idw = 2;
    const cJSON *it;
    cJSON_ArrayForEach(it, cat) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (cJSON_IsString(id) && strlen(id->valuestring) > idw)
            idw = strlen(id->valuestring);
    }
    dspy_ensure_nl(d);
    dspy_write_str(d, "skills:\n");
    size_t idx = 0;
    cJSON_ArrayForEach(it, cat) {
        const char *id = rec_str(it, "id");
        const char *ds = rec_str(it, "description");
        char ln[600];
        int wn = snprintf(ln, sizeof ln, "  %2zu. %-*s  %s%s\n", ++idx,
                          (int)idw, id ? id : "",
                          engine_skill_loaded(e, id) ? "(loaded) " : "",
                          ds ? ds : "");
        dspy_write(d, ln, (size_t)wn >= sizeof ln ? sizeof ln - 1
                                                  : (size_t)wn);
    }
    dspy_write_str(d, "(number or id - empty or ctrl-c cancels)\n");
    const cJSON *pick = NULL;
    for (;;) {
        int r;
        if (sl->ed) {
            editor_tab_fn save_tab = sl->ed->on_tab;
            void *save_ctx = sl->ed->tab_ctx;
            sl->ed->on_tab = complete_skill;
            sl->ed->tab_ctx = cat;
            r = editor_line(sl->ed);
            sl->ed->on_tab = save_tab;
            sl->ed->tab_ctx = save_ctx;
            if (r == ED_SUBMIT) {
                buf_clear(&sl->pick);
                buf_append(&sl->pick, sl->ed->line.data, sl->ed->line.len);
            }
        } else {
            buf_clear(&sl->pick);
            int pr = pick_read_line(sl->pr, &sl->pick);
            r = pr == 0 ? ED_SUBMIT : pr == 1 ? ED_QUIT : ED_EOF;
        }
        if (r == ED_QUIT || r == ED_CLEAR) break; /* cancel */
        if (r == ED_EOF) {
            d->io_fail = true;
            break;
        }
        /* trim, then number or id (the pick buffer is raw bytes:
           terminate before the string walks) */
        buf_append_byte(&sl->pick, '\0');
        const char *s = sl->pick.data ? sl->pick.data : "";
        while (*s == ' ' || *s == '\t') s++;
        size_t slen = strlen(s);
        while (slen && (s[slen - 1] == ' ' || s[slen - 1] == '\t')) slen--;
        if (!slen) break; /* empty: cancel */
        if (slen == 1 && s[0] >= '1' && s[0] <= '9' && (size_t)(s[0] - '0') <= n)
            pick = cJSON_GetArrayItem(cat, s[0] - '1');
        else {
            const cJSON *cand;
            cJSON_ArrayForEach(cand, cat) {
                const char *cid = rec_str(cand, "id");
                if (cid && strlen(cid) == slen && !strncmp(cid, s, slen))
                    pick = cand;
            }
        }
        if (pick) break;
        char msg[300];
        int mn = snprintf(msg, sizeof msg,
                          "no '%.*s' in the list - pick again", (int)slen, s);
        dspy_write(d, msg, (size_t)mn >= sizeof msg ? sizeof msg - 1
                                                    : (size_t)mn);
        dspy_write_str(d, "\n");
        }
        char id[128] = "";
        if (pick) snprintf(id, sizeof id, "%s", rec_str(pick, "id"));
        cJSON_Delete(cat);
        if (!pick || !*id) return 0; /* canceled */
        /* the body through the bundled skills_read, in-process: the same
        path the model's call takes (the id, resolved against the same
        roots) */
        cJSON *args = cJSON_CreateObject();
        cJSON_AddStringToObject(args, "name", id);
        char *ja = cJSON_PrintUnformatted(args);
        cJSON_Delete(args);
        char *body = ja ? builtin_tool_call_text("skills_read", ja) : NULL;
        cJSON_free(ja);
        if (!body) {
        char msg[300];
        int mn = snprintf(msg, sizeof msg, "cannot read skill '%s'", id);
        dspy_error_line(d, NULL, msg);
        (void)mn;
        return 0;
        }
        int lr = engine_skill_load(e, id, body);
    free(body);
    dspy_ensure_nl(d);
    if (lr == 0) {
        char msg[300];
        int mn = snprintf(msg, sizeof msg, "skill loaded: %s", id);
        dspy_write(d, msg,
                   (size_t)mn >= sizeof msg ? sizeof msg - 1 : (size_t)mn);
        dspy_write_str(d, "\n");
    } else if (lr > 0) {
        char msg[300];
        int mn = snprintf(msg, sizeof msg, "skill already loaded: %s", id);
        dspy_write(d, msg,
                   (size_t)mn >= sizeof msg ? sizeof msg - 1 : (size_t)mn);
        dspy_write_str(d, "\n");
    } /* lr < 0: engine_skill_load emitted the fatal error line itself */
    return 0;
}

/* the empty-line placeholder (design sec.12): dim gray through the
   editor's hints bridge, gone with the first typed byte, back on
   every cleared or submitted line - and off under the pickers' own
   prompts */
static const char placeholder[] =
    "Type your prompt (Ctrl-C to stop the turn, Ctrl-D to exit)";

static void sp_ed_set(editor_t *ed, const char *prompt, const char *hint) {
    ed->prompt = prompt;
    ed->hint = hint;
}

/* swap the session prompt for a prompts picker's own, placeholder off:
   the restore is the caller's. No-op without a tty editor. */
static void picker_prompt_on(slash_state_t *sl, const char *pp) {
    if (!sl->ed) return;
    sp_ed_set(sl->ed, pp, NULL);
}

static void picker_prompt_off(slash_state_t *sl) {
    if (!sl->ed) return;
    sp_ed_set(sl->ed, sl->main_prompt, placeholder);
}

static int slash_dispatch(slash_state_t *sl, const char *s, engine_t *e) {
    if (!strncmp(s, "/image", 6) && (!s[6] || s[6] == ' ')) {
        const char *arg = s + 6;
        while (*arg == ' ') arg++;
        slash_image(sl, arg);
        return 0;
    }
    if (!strcmp(s, "/help")) {
        slash_help(sl->d);
        return 0;
    }
    if (!strcmp(s, "/models")) {
        /* the bold `model> ` prompt, styled like the session's own */
        static _Thread_local char pp[80];
        snprintf(pp, sizeof pp, "%smodel> ", sl->d->st->bold);
        picker_prompt_on(sl, pp);
        int r = slash_models(sl, e);
        picker_prompt_off(sl);
        (void)r; /* both cancel and failure leave the session intact */
        return 0;
    }
    if (!strcmp(s, "/thinking")) {
        /* the bold `effort> ` prompt, styled like the session's own */
        static _Thread_local char pp[80];
        snprintf(pp, sizeof pp, "%seffort> ", sl->d->st->bold);
        picker_prompt_on(sl, pp);
        int r = slash_thinking(sl, e);
        picker_prompt_off(sl);
        (void)r; /* both cancel and failure leave the session intact */
        return 0;
    }
    if (!strcmp(s, "/helper-model") || !strcmp(s, "/helper-thinking")) {
        const char *field = !strcmp(s, "/helper-model") ? "model"
                                                        : "reasoning_effort";
        /* the bold `helper model> `/`helper effort> ` prompt */
        static _Thread_local char pp[96];
        snprintf(pp, sizeof pp, "%s%s> ", sl->d->st->bold,
                 !strcmp(field, "model") ? "helper model"
                                         : "helper effort");
        picker_prompt_on(sl, pp);
        int r = slash_helper_pick(sl, e, field);
        picker_prompt_off(sl);
        (void)r;
        return 0;
    }
    if (!strncmp(s, "/cd", 3) && (!s[3] || s[3] == ' ')) {
        /* the directory: everything after the command, leading spaces
           skipped - the typed line is the path, quotes never stripped */
        const char *arg = s + 3;
        while (*arg == ' ') arg++;
        slash_cd(sl, arg, e);
        return 0;
    }
    if (!strcmp(s, "/new")) {
        slash_new(sl, e);
        return 0;
    }
    if (!strcmp(s, "/compaction")) {
        /* the bold `compact> ` prompt, styled like the session's own */
        static _Thread_local char pp[80];
        snprintf(pp, sizeof pp, "%scompact> ", sl->d->st->bold);
        picker_prompt_on(sl, pp);
        int r = slash_compaction(sl, e);
        picker_prompt_off(sl);
        (void)r; /* whatever happened, the session continues */
        return 0;
    }
    if (!strcmp(s, "/skills")) {
        /* the bold `skill> ` prompt, styled like the session's own */
        static _Thread_local char pp[80];
        snprintf(pp, sizeof pp, "%sskill> ", sl->d->st->bold);
        picker_prompt_on(sl, pp);
        int r = slash_skills(sl, e);
        picker_prompt_off(sl);
        (void)r; /* cancel and failure alike leave the session intact */
        return 0;
    }
    {
        char msg[300];
        int mn = snprintf(msg, sizeof msg,
                          "unknown command '%s' - /help lists them", s);
        dspy_write(sl->d, msg,
                   (size_t)mn >= sizeof msg ? sizeof msg - 1 : (size_t)mn);
        dspy_write_str(sl->d, "\n");
    }
    return 0;
}

cJSON *repl_build_options(const repl_opts_t *o) {
    cJSON *t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "options");
    cJSON_AddNumberToObject(t, "stream_interval", 0);
    /* --max-tool-rounds: the engine's unlimited default stays when the
       flag is absent or negative (the record's own floor is -1) */
    if (o && o->max_tool_rounds >= 0)
        cJSON_AddNumberToObject(t, "max_tool_rounds", o->max_tool_rounds);
    /* --compaction-tokens: the automatic compaction arms when the flag
       set a positive limit; the level lands with it (0 = the default 3,
       spelled out so the helper seed carries the same meaning) */
    if (o && o->compaction_tokens > 0) {
        cJSON_AddNumberToObject(t, "compaction_tokens",
                                o->compaction_tokens);
        cJSON_AddNumberToObject(t, "compaction_level",
                                o->compaction_level >= 1 &&
                                        o->compaction_level <= 3
                                    ? o->compaction_level
                                    : 3);
    }
    return t;
}

/* hygiene of a submitted line: strict UTF-8 (CR and NUL never arrive) */
static bool line_valid(const buf_t *b) {
    return utf8_valid((const uint8_t *)(b->data ? b->data : ""), b->len);
}

int repl_run(const call_cfg_t *c, int in_fd, FILE *out, const char *exe_path,
             wire_t *(*factory)(engine_t *)) {
    repl_opts_t o = { .default_prompt = prompt_system_prompts_repl,
                      .max_tool_rounds = -1 };
    /* zero opts: no quiet trims - those are the agent's defaults */
    return repl_run_ex(c, &o, in_fd, out, exe_path, factory);
}

int repl_run_ex(const call_cfg_t *c, const repl_opts_t *o, int in_fd,
                FILE *out, const char *exe_path,
                wire_t *(*factory)(engine_t *)) {
    style_t st;
    style_probe(&st, out);
    char helper_seed[512] = "", helper_cfg[512] = "";
    char deepwiki_cfg[512] = "";
    repl_sink_t sink;
    memset(&sink, 0, sizeof sink);
    sink.d.out = out;
    sink.d.st = &st;
    sink.d.cur = -1;
    sink.d.line_stamp = repl_line_stamp;
    sink.d.line_stamp_ctx = &sink;
    sink.t_session = mono_now(); /* the elapsed stamps' zero */
    /* agent's brief tool traffic: the listed tools collapse to one
       summary line each unless --verbose kept the full replies; the
       bundled server's prefix never shows - its tools flatten to bare
       names, old stored transcripts with dotted names still strip */
    dspy_brief_tools(&sink.d, o->full_tools
                                  ? NULL
                                  : (o->helper_tool
                                         ? DSPY_BRIEF_TOOLS " helper"
                                         : DSPY_BRIEF_TOOLS));
    /* the prefixes whose names add no signal: the flattened bundled
       server and helper subagent (bare names on the wire now; the
       strip covers the dotted form of replayed records) */
    {
        char strip[64] = "";
        if (o->builtin_mcp) snprintf(strip, sizeof strip, "builtin");
        if (o->helper_tool)
            snprintf(strip + strlen(strip), sizeof strip - strlen(strip),
                     "%shelper", *strip ? " " : "");
        if (*strip) dspy_brief_strip(&sink.d, strip);
    }
    /* agent's quiet display, --verbose restores the full traffic: the
       trim list's tools render long string arguments elided, thinking
       collapses to one line */
    sink.d.trim_args = o->trim_args;
    sink.quiet_think = o->quiet_think;

    engine_t *e = engine_new(repl_sink_fn, &sink);
    /* the live file preview: streaming file_create arguments decode and
       render as they arrive (display only, never a record) */
    e->tool_preview = repl_tool_preview;
    sink.pv_enabled = o->builtin_mcp; /* the bundled server's schema */
    e->tool_preview_ctx = &sink;
    if (factory) e->wire_factory = factory;
    e->keep_mcp = true; /* the session continues; engine_free tears down */
    e->llm_retry = o->llm_retry; /* agent: fibonacci retry of llm calls */
    if (c->vision) engine_set_vision(e, true); /* --vision: load_image */

    /* input first: every goto done below releases what it meets */
    bool tty = isatty(in_fd);
    editor_t ed;
    plain_reader_t pr;
    char prompt[48]; /* the editor draws it; escapes cost no columns */
    snprintf(prompt, sizeof prompt, "%s> ", st.bold);
    if (tty) {
        /* the typed line is the user block: the prompt carries the bold
           sequence, the editor counts its width past the escape */
        editor_init(&ed, out, in_fd, prompt);
        /* tab completes the slash commands on a sigil-led word, the
           trailing @-sigiled path word on anything else */
        ed.on_tab = complete_slash;
        /* the empty-line placeholder (dim gray): gone with the first
           typed byte, back on every cleared/submitted line */
        editor_set_hint(&ed, placeholder);
    } else
        plain_init(&pr, in_fd);
    int last_ending = EXIT_OK; /* EOF before any input exits 0 */
    bool need_rule = true;     /* rule vs no-rule prompt redraws */
    buf_t line;
    buf_init(&line);
    /* the session's slash command state: bound fully after the cfg's
       own copy exists (the /models picker owns its inputs) */
    slash_state_t sl;
    memset(&sl, 0, sizeof sl);
    buf_init(&sl.pick);

    /* the bundled default system prompt: an explicit --system-prompt
       replaces it, and (per the call contract) a different empty text vs
       no record stays distinguishable on the wire. the cast is safe: the
       config is read-only past this point (call_compile never writes
       through the pointer, cmd_repl frees the original). */
    call_cfg_t cfg = *c;
    if (!cfg.system && o->default_prompt)
        cfg.system = (char *)o->default_prompt;

    /* the slash state binds the session's own inputs: the editor or
       plain reader, the display, the helper's file slots and the cfg
       copy the seed rebuild reads */
    sl.ed = tty ? &ed : NULL;
    sl.pr = tty ? NULL : &pr;
    sl.d = &sink.d;
    sl.o = o;
    sl.exe_path = exe_path;
    sl.main_prompt = prompt;
    sl.seed_path = helper_seed;
    sl.cfg_path = helper_cfg;
    sl.cfg = cfg;
    /* the cfg copy's model and reasoning effort go session-owned: the
       shallow copy borrows the caller's strings, /models and /thinking
       swap them - their frees must never hit the borrowed pointers */
    if (cfg.model) {
        sl.model = strdup(cfg.model);
        if (sl.model) sl.cfg.model = sl.model;
        /* a failed strdup leaves the borrowed one: no swap, no free */
    }
    if (cfg.reasoning_effort) {
        sl.effort = strdup(cfg.reasoning_effort);
        if (sl.effort) sl.cfg.reasoning_effort = sl.effort;
    }
    /* the helper's own model and reasoning effort (--helper-model,
       --helper-reasoning-effort): NULL keeps the inheritance, the
       value arms the override for the seed build below and every
       rebuild after */
    int rc = EXIT_IO_ERROR; /* the early gotos below never leave it */
    if (o->helper_tool && o->helper_model) {
        sl.h_model = strdup(o->helper_model);
        if (!sl.h_model) goto done;
    }
    if (o->helper_tool && o->helper_effort) {
        sl.h_effort = strdup(o->helper_effort);
        if (!sl.h_effort) goto done;
    }
    /* the helper's own endpoint and key (--helper-openai et al,
       --helper-api-base, --helper-key): the protocol override is a
       value (-1 = none), the two strings NULL keeps inherited. armed
       only when the helper rides along (--no-helper drops the lot) */
    sl.h_proto = o->helper_tool ? o->helper_protocol : -1;
    if (o->helper_tool && o->helper_api_base) {
        sl.h_base = strdup(o->helper_api_base);
        if (!sl.h_base) goto done;
    }
    if (o->helper_tool && o->helper_key) {
        sl.h_key = strdup(o->helper_key);
        if (!sl.h_key) goto done;
    }

    rc = call_compile(&cfg, e, exe_path);
    if (rc) goto done;
    {
        /* the one record call does not compile: display latency is the
           point, every streamed chunk renders as it arrives */
        cJSON *opts = repl_build_options(o);
        engine_apply_config_record(e, opts);
        cJSON_Delete(opts);
        }
        e->skill_inject = o->skill_inject; /* agent mode only */
        /* the greeting banner: the interactive shell's first sight, ahead
       of every block the session opens (the agent's headstart listing,
       a store replay). tty only - a piped session's stdout stays the
       clean transcript; an empty banner.txt bundles as "" and shows
       nothing */
    if (tty && *banner_txt) dspy_write_str(&sink.d, banner_txt);
    if (tty && o->headstart) {
        /* the session's opening line, the doc sketch: what the cwd is,
           ahead of every block (the agent's headstart listing, a store
           replay, the first prompt). agent only: the repl feeds no
           directory listing, the line would announce nothing */
        char ts[32] = "", cwd[4096] = "", line[4256];
        repl_elapsed_stamp(&sink, ts, sizeof ts);
        char *cwdh = NULL;
        if (path_getcwd(&cwdh) == 0 && cwdh) {
            snprintf(cwd, sizeof cwd, "%s", cwdh);
            free(cwdh);
        } else {
            snprintf(cwd, sizeof cwd, "?");
        }
        int n = snprintf(line, sizeof line,
                         "%sstart of conversation, current working directory "
                         "provided: %s\n",
                         ts, cwd);
        if (n > 0)
            dspy_write(&sink.d, line,
                       (size_t)n >= sizeof line ? sizeof line - 1
                                                : (size_t)n);
    }
    if (o->headstart) {
        /* the agent's head start: the working directory's listing as
           the session's first extra system block, ahead of AGENTS.md -
           the tool call the model would open with, answered before the
           first prompt. an unreadable directory leaves the prompt as
           is, the model lists on its own */
        char *ls = builtin_headstart_listing(NULL);
        if (ls) {
            if (o->full_tools) headstart_show(&sink.d, ls);
            rc = system_append_block(e, cfg.system, ls);
            free(ls);
            if (rc) goto done;
            cfg.system = NULL; /* already carried: AGENTS.md appends */
        }
    }
    if (o->agents_md) {
        rc = inject_agents_md(e, NULL, cfg.system);
        if (rc) goto done;
    }
    if (o->user_md) {
        rc = inject_user_md(e, NULL, NULL);
        if (rc) goto done;
    }
    if (o->instructions && *o->instructions) {
        /* --instructions: the user's own additions ride last, after
           AGENTS.md and USER.md */
        rc = system_append_block(e, NULL, o->instructions);
        if (rc) goto done;
    }
    if (o->builtin_mcp) {
        /* the built-in server rides the proxies' tools record: one
           record owns the whole server set (engine_apply replaces) */
        cJSON *tools = call_build_agent_tools(&cfg, exe_path,
                                              o->read_only, NULL,
                                              o->brave_key);
        char *m = validate_tools(tools);
        if (m) {
            engine_emit_record(e, rec_error(EC_INVALID_RECORD, m, true));
            free(m);
            cJSON_Delete(tools);
            rc = EXIT_INVALID_RECORD;
            goto done;
        }
        engine_apply_config_record(e, tools);
        cJSON_Delete(tools);
    }
    if (o->deepwiki_tool) {
        /* the free deepwiki server: wrapped in an mcp-proxy child that
           renames its tools (repo_topics/repo_info/repo_ask). skipped
           whole when a server of that name already exists (a
           --mcp-proxy config may carry its own). non-required: a
           failed connect renders a warning, the session continues */
        cJSON *cur = e->tools_cfg
                         ? cJSON_GetObjectItemCaseSensitive(e->tools_cfg,
                                                            "tools")
                         : NULL;
        bool taken = false;
        if (cJSON_IsArray(cur))
            for (const cJSON *s = cur->child; s && !taken; s = s->next)
                if (!strcmp(rec_str(s, "name"), "deepwiki")) taken = true;
        if (taken) {
            engine_emit_record(
                e, rec_error(EC_INVALID_RECORD,
                             "a server named 'deepwiki' already exists: the "
                             "bundled deepwiki server is skipped",
                             false));
        } else {
            cJSON *dw = NULL;
            rc = repl_deepwiki_build(exe_path, e, deepwiki_cfg,
                                     sizeof deepwiki_cfg, &dw);
            if (rc) goto done;
            if (dw) {
                cJSON *tools =
                    e->tools_cfg
                        ? cJSON_Duplicate(e->tools_cfg, 1)
                        : cJSON_Parse("{\"type\":\"tools\",\"tools\":[]}");
                cJSON_AddItemToArray(
                    cJSON_GetObjectItemCaseSensitive(tools, "tools"), dw);
                char *m = validate_tools(tools);
                if (m) {
                    engine_emit_record(e, rec_error(EC_INVALID_RECORD, m,
                                                    true));
                    free(m);
                    cJSON_Delete(tools);
                    rc = EXIT_INVALID_RECORD;
                    goto done;
                }
                engine_apply_config_record(e, tools);
                cJSON_Delete(tools);
            }
        }
    }
    if (o->helper_tool) {
        /* the helper subagent: this same agent as one `helper(prompt)`
           tool; its seed copies the session's llm and every tool server
           but the helper itself (the recursion cut); its system prompt
           is the helper's own bundled text (system_prompts/helper.txt),
           not the session's. the seed's llm carries the helper's own
           overrides when the flags set them (the cfg view's fields
           swap, the strings stay the slash state's) */
           call_cfg_t hc = helper_cfg_view(&sl);
        cJSON *helper_srv = NULL;
        rc = repl_helper_build(&hc, prompt_system_prompts_helper,
                               e->tools_cfg, exe_path, o->full_tools,
                               o->plugin_cmds, o->plugin_timeout,
                               o->plugin_deny_default,
                               e, helper_seed, sizeof helper_seed,
                               helper_cfg, sizeof helper_cfg, &helper_srv,
                               o->skill_inject, o->compaction_tokens,
                               o->compaction_level);
        if (rc) goto done;
        cJSON *tools =
            e->tools_cfg
                ? cJSON_Duplicate(e->tools_cfg, 1)
                : cJSON_Parse("{\"type\":\"tools\",\"tools\":[]}");
        cJSON_AddItemToArray(
            cJSON_GetObjectItemCaseSensitive(tools, "tools"), helper_srv);
        char *m = validate_tools(tools);
        if (m) {
            engine_emit_record(e, rec_error(EC_INVALID_RECORD, m, true));
            free(m);
            cJSON_Delete(tools);
            rc = EXIT_INVALID_RECORD;
            goto done;
        }
        engine_apply_config_record(e, tools);
        cJSON_Delete(tools);
    }
    if (o->store && *o->store) {
        /* an existing store replays fully - display and transcript -
           before the first prompt; either way the session appends */
        bool system_seen = false;
        rc = store_load(e, out, o->store, &system_seen);
        if (rc) goto done;
        sink.store = fopen(o->store, "a");
        if (!sink.store) {
            char msg[512];
            snprintf(msg, sizeof msg,
                     "cannot open the conversation store '%s'", o->store);
            engine_emit_record(e, rec_error(EC_IO_ERROR, msg, true));
            rc = EXIT_IO_ERROR;
            goto done;
        }
        /* the boot's system record (prompt, headstart, AGENTS.md, USER.md,
           --instructions) lands in a store that carried none: the next
           resume replays it instead of rebuilding it from the files as
           they stand then - the system block, messages[0], stays byte
           for byte what the model already cached. engine_apply_config_
           record emits nothing, so the record goes out here; the sink
           persists it and renders nothing for a system record */
        if (!system_seen && e->system)
            engine_emit_record(e, cJSON_Duplicate(e->system, 1));
        /* the store mirrors the transcript: an automatic compaction
           changes it in place, so the file rewrites whole here (the
           same rewrite /compaction rides - append-only, the replay
           would otherwise resurrect what the engine dropped). a failed
           rewrite marks the store failed: the exit reports it */
        e->on_compacted_ctx = (void *)o->store; /* read-only: the path */
        e->on_compacted = store_rewritten_by_compaction;
        }
    /* the conversation plugins: spawned and initialized before the first
       prompt. the engine owns the pointer from here (engine_free tears
       the children down with the session) */
    if (o->plugin_cmds && *o->plugin_cmds) {
        plugins_t *pl = plugins_new(o->plugin_timeout, o->plugin_deny_default);
        /* work on a copy: strtok would cut NULs into the const string,
           and the /helper-model rebuild re-reads it later */
        char *cmds = strdup(o->plugin_cmds);
        char *save = NULL;
        for (char *tok = strtok_r(cmds, "\x1f", &save); tok;
             tok = strtok_r(NULL, "\x1f", &save))
            plugins_add(pl, tok);
        free(cmds);
        e->plugins = pl;
        char perr[256] = "";
        if (plugins_connect(pl, perr, sizeof perr)) {
            engine_emit_record(
                e, rec_error(EC_CONNECT_FAILED, perr, true));
            rc = EXIT_CONNECT_FAILED;
            goto done;
        }
    }

    for (;;) {
        int r;
        /* a SIGINT racing the read start still meets the stage rule: at a
           fresh prompt the line is empty by construction, so it quits */
        if (g_stop_flag) {
            g_stop_flag = 0;
            r = ED_QUIT;
            goto handled;
        }
        if (tty) {
            if (need_rule) dspy_ensure_nl(&sink.d);
            r = editor_line(&ed); /* prompt, echo and the closing newline
                                 are the editor's (linenoise) */
            dspy_write_str(&sink.d, st.reset); /* the bold user block closed */
            } else {
            r = plain_line(&pr, &line);
        }
    handled:
        if (r == ED_QUIT) { /* Ctrl-C at a clear prompt: exit 8 */
            rc = EXIT_INTERRUPTED;
            goto done;
        }
        if (r == ED_EOF) { /* EOF: the last ending's code */
            rc = last_ending;
            goto done;
        }
        if (r == ED_BAD) {
            dspy_error_line(&sink.d, EC_INVALID_RECORD,
                            "NUL byte in input line");
            rc = EXIT_INVALID_RECORD;
            goto done;
        }
        if (r == ED_CLEAR) { /* discarded input, fresh prompt line */
            need_rule = false;
            continue;
        }
        /* ED_SUBMIT: the editor owns its buffer, the loop works on
           line - transfer before the shared checks */
        if (tty) {
            buf_clear(&line);
            if (ed.line.len)
                buf_append(&line, ed.line.data, ed.line.len);
        }
        if (!line.len && !sl.npending) { /* empty input: ignored */
            need_rule = false;
            continue;
        }
        if (!line_valid(&line)) {
            dspy_error_line(&sink.d, EC_INVALID_RECORD,
                            "invalid UTF-8 in input line");
            rc = EXIT_INVALID_RECORD;
            goto done;
        }
        need_rule = true;
        if (tty) editor_hist_push(&ed, line.data);

        /* slash commands: consumed before any user record - the line is
           the session's own control, not the conversation's */
        if (line.data[0] == '/') {
            slash_dispatch(&sl, line.data, e);
            if (sink.d.io_fail) { /* the command drew, the write failed */
                rc = EXIT_OUT_OF_CHANNEL;
                goto done;
            }
            continue;
        }

        if (!tty) render_user_block(&sink, line.data);

        /* the plugins' verdict on this prompt, filled below the record
           build: a non-empty reason stops the turn before it starts */
        bool plugin_stopped = false;
        char plugin_msg[512] = "";

        /* the @ sigil is prompt-side only: a word-initial @ before a
           path drops from the record - the model reads the bare path.
           History keeps the typed form (recall shows what was typed),
           and only the final word's sigil goes - mid-line ones stay */
        {
            bool stripped = false;
            size_t i = 0;
            while (i < line.len) {
                if (line.data[i] == '@' && (i == 0 || line.data[i - 1] == ' ') &&
                    i + 1 < line.len && line.data[i + 1] != ' ') {
                    memmove(line.data + i, line.data + i + 1,
                            line.len - i - 1);
                    line.len--;
                    stripped = true;
                    continue;
                }
                i++;
            }
            if (stripped) {
                /* an @ path entered the line: normalize its separators
                   to '/' - windows typing shows '\', the model record
                   and every tool argument speak '/' */
                path_slashes(line.data);
                line.data[line.len] = '\0';
            }
        }

        {
            cJSON *user = cJSON_CreateObject();
            cJSON_AddStringToObject(user, "type", "user");
            cJSON *content = cJSON_CreateArray();
            if (line.len) {
                cJSON *blk = cJSON_CreateObject();
                cJSON_AddStringToObject(blk, "type", "text");
                cJSON_AddStringToObject(blk, "text", line.data);
                cJSON_AddItemToArray(content, blk);
            }
            for (size_t i = 0; i < sl.npending; i++)
                cJSON_AddItemToArray(content, sl.pending_images[i]);
            cJSON_AddItemToObject(user, "content", content);
            char *m = validate_content(
                cJSON_GetObjectItemCaseSensitive(user, "content"));
            if (m) {
                dspy_error_line(&sink.d, EC_INVALID_RECORD, m);
                free(m);
                cJSON_Delete(user);
                free(sl.pending_images);
                sl.pending_images = NULL;
                sl.npending = sl.cappending = 0;
                rc = EXIT_INVALID_RECORD;
                goto done;
            }
            store_persist(&sink, user); /* the store's turn opener */
            /* the plugins' gate on the prompt: a non-empty verdict stops
               the turn before it starts - the reason shows, the record
               still lands in the transcript (the store kept it) */
            if (e->plugins && plugins_any(e->plugins)) {
                buf_t why;
                buf_init(&why);
                int v = engine_plugin_resume(
                    e, sl.new_marker ? "new" : "start", user, &why);
                if (v) {
                    plugin_stopped = true;
                    snprintf(plugin_msg, sizeof plugin_msg, "%.436s",
                             why.data && why.len ? why.data
                                                 : "stopped by a plugin");
                }
                buf_free(&why);
                sl.new_marker = false;
            }
            tlist_ingest(&e->tr, user);
            /* the transcript duplicated the blocks; user owns the pending
               blocks now - clear the list without freeing */
            cJSON_Delete(user);
            free(sl.pending_images);
            sl.pending_images = NULL;
            sl.npending = sl.cappending = 0;
        }

        /* a turn runs against the cooked terminal: raw mode cycles per
           line now (the editor enters and leaves it), so ctrl-c raises
           the stop signal on both platforms - no byte queues behind it */
        timing_reset(&sink);
        if (plugin_stopped) {
            /* the plugin's veto: the record landed, no turn runs - the
               error line carries the reason to the user, the session
               continues with a fresh prompt */
            rc = EXIT_OK;
            engine_emit_record(
                e, rec_error(EC_PLUGIN_STOP, plugin_msg, false));
        } else {
            rc = engine_start(e);
            if (rc == 0) rc = engine_run(e);
        }
        preview_close(&sink); /* a frame the record never closed */
        preview_edit_close(&sink); /* a split the record never drew */
        render_stats_exit(&sink, rc); /* every end of the request */
        /* the turn's end signal: the bell rings and the command runs on
           every end - a completed response, but an interrupted or failed
           turn too (the user's attention was the point) */
        if (o->end_turn_bell) {
            dspy_ensure_nl(&sink.d);
            dspy_write(&sink.d, "\a", 1);
        }
        if (o->end_turn_command && *o->end_turn_command) {
            /* spawn + wait: the command's stdin/stdout are pipes the
               parent holds closed right away (its output is not the
               transcript's), stderr passes through as the log channel.
               blocking by design - a slow notifier would race the next
               prompt's redraw otherwise */
            spawn_t sp;
            if (spawn_shell(o->end_turn_command, &sp) == 0) {
                if (sp.to_fd >= 0) close(sp.to_fd);
                if (sp.from_fd >= 0) close(sp.from_fd);
                spawn_wait(&sp);
            }
        }
        last_ending = rc;
        if (rc == EXIT_INTERRUPTED) {
            g_stop_flag = 0; /* consumed: the session continues */
            continue;
        }
        if (rc == EXIT_OK) continue;
        goto done; /* fatal codes and the terminal 9 end the session */
    }

done:
    buf_free(&line);
    buf_free(&sl.pick);
    free(sl.model); /* the cfg copy's model, when /models armed it */
    free(sl.effort); /* the cfg copy's reasoning effort, /thinking's */
    free(sl.h_model); /* the helper's own model override */
    free(sl.h_effort); /* the helper's own effort override */
    free(sl.h_base);  /* the helper's own api base override */
    free(sl.h_key);   /* the helper's own api key override */
    /* the dspy sink's strdup'd brief state (agent display) */
    dspy_brief_flush(&sink.d); /* held request lines, not lost */
    dspy_md_free(&sink.d);
    free(sink.d.brief_tools);
    dspy_brief_clear(&sink.d);
    free(sink.d.brief_strip);
    if (tty) editor_free(&ed);
    else plain_free(&pr);
    if (sink.store) fclose(sink.store);
    if (sink.store_fail && rc == EXIT_OK) {
        /* the session ran, its transcript did not land whole */
        engine_emit_record(e, rec_error(EC_IO_ERROR,
                                        "the conversation store write failed",
                                        true));
        rc = EXIT_IO_ERROR;
    }
    engine_free(e); /* process teardown: the mcp children die here */
    repl_helper_cleanup(helper_seed, helper_cfg);
    repl_deepwiki_cleanup(deepwiki_cfg);
    if (sink.d.io_fail) rc = EXIT_OUT_OF_CHANNEL;
    return rc;
}

/* ================= command ================= */

static void repl_usage(FILE *out) {
    fputs("usage: llmkit repl (--anthropic|--openai|--openai-responses) "
          "<api_base>\n"
          "                [--key <token>] [--model <name>] "
          "[--max-tokens <n>]\n"
          "                [--reasoning-effort <value>] "
          "[--system-prompt <text>]\n"
          "                [--header <name=value>]...\n"
          "                [--mcp-proxy <config>]... "
          "[--terminal-tool <name.tool>]... [--vision]\n"
          "                [--max-tool-rounds <n>] "
          "[--plugin <command>]... "
          "[--plugin-timeout <sec>] "
          "[--plugin-timeout-default allow|deny]\n"
          "                [--bell] [--end-turn-command <command>]\n",
          out);
}

int cmd_repl(int argc, char **argv) {
    signals_init(); /* SIGINT is an input control here: the stage rule at
                       the prompt, the orderly stop in a turn */
    call_cfg_t c;
    char err[256] = "";
    bool bell = false;
    const char *endcmd = NULL;
    char *plugin_cmds = NULL;
    double plugin_timeout = 10.0;
    bool plugin_deny = true;
    long max_rounds = -1;
    int n = repl_plugin_extract(argc - 2, argv + 2, &plugin_cmds,
                                &plugin_timeout, &plugin_deny, err,
                                sizeof err);
    if (n >= 0) {
        int m = repl_rounds_extract(n, argv + 2, &max_rounds, err,
                                    sizeof err);
        if (m < 0) n = -1;
        else n = m;
    }
    if (n >= 0) {
        int t = repl_endturn_extract(n, argv + 2, &bell, &endcmd, err,
                                     sizeof err);
        if (t < 0) n = -1;
        else n = t;
    }
    if (n < 0 ||
        call_parse_ex(n, argv + 2, &c, err, sizeof err, false) != 0) {
        fprintf(stderr, "llmkit repl: %s\n", err);
        repl_usage(stderr);
        free(plugin_cmds);
        return EXIT_OUT_OF_CHANNEL;
    }
    char exe[4096];
    self_exe(exe, sizeof exe, argv ? argv[0] : NULL);
    repl_opts_t o = { .default_prompt = prompt_system_prompts_repl,
                      .end_turn_bell = bell,
                      .end_turn_command = endcmd,
                      .plugin_cmds = plugin_cmds,
                      .plugin_timeout = plugin_timeout,
                      .plugin_deny_default = plugin_deny,
                      .max_tool_rounds = max_rounds };
    int rc = repl_run_ex(&c, &o, STDIN_FILENO, stdout, exe, NULL);
    call_cfg_free(&c);
    free(plugin_cmds);
    return rc;
}

/* ================= agent command ================= */

int repl_store_extract(int argc, char **argv, const char **store,
                       char *err, size_t errsz) {
    int n = 0;
    *store = NULL;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--conversation-store")) {
            if (*store) {
                snprintf(err, errsz, "--conversation-store given twice");
                return -1;
            }
            if (i + 1 >= argc) {
                snprintf(err, errsz,
                         "missing value for --conversation-store");
                return -1;
            }
            *store = argv[i + 1];
            i++;
            continue;
        }
        argv[n++] = argv[i];
    }
    return n;
}

/* pull --verbose out of the agent flag range, in place; returns 1 when
   seen, 0 when absent, -1 on a duplicate (err filled) */
int repl_verbose_extract(int argc, char **argv, char *err, size_t errsz) {
    bool seen = false;
    int n = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--verbose")) {
            if (seen) {
                snprintf(err, errsz, "--verbose given twice");
                return -1;
            }
            seen = true;
            continue;
        }
        argv[n++] = argv[i];
    }
    return seen ? 1 : 0;
}

/* pull --no-helper out of the agent flag range, in place; returns 1
   when seen, 0 when absent, -1 on a duplicate (err filled) */
int repl_nohelper_extract(int argc, char **argv, char *err, size_t errsz) {
    bool seen = false;
    int n = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--no-helper")) {
            if (seen) {
                snprintf(err, errsz, "--no-helper given twice");
                return -1;
            }
            seen = true;
            continue;
        }
        argv[n++] = argv[i];
    }
    return seen ? 1 : 0;
}

/* pull --no-deepwiki out of the agent flag range, in place; returns 1
   when seen, 0 when absent, -1 on a duplicate (err filled) */
int repl_nodeepwiki_extract(int argc, char **argv, char *err, size_t errsz) {
    bool seen = false;
    int n = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--no-deepwiki")) {
            if (seen) {
                snprintf(err, errsz, "--no-deepwiki given twice");
                return -1;
            }
            seen = true;
            continue;
        }
        argv[n++] = argv[i];
    }
    return seen ? 1 : 0;
}

/* pull --read-only out of the agent flag range, in place; returns 1
   when seen, 0 when absent, -1 on a duplicate (err filled) */
int repl_readonly_extract(int argc, char **argv, char *err, size_t errsz) {
    bool seen = false;
    int n = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--read-only")) {
            if (seen) {
                snprintf(err, errsz, "--read-only given twice");
                return -1;
            }
            seen = true;
            continue;
        }
        argv[n++] = argv[i];
    }
    return seen ? 1 : 0;
}

/* pull --no-agents-md and --no-user-md out of the agent flag range, in
    place; each seen at most once. returns the compacted flag count
    (each counts 1), or -1 with err filled. *agents_md_out and
    *user_md_out land false when their flag was seen */
int repl_mdskip_extract(int argc, char **argv, bool *agents_md_out,
                        bool *user_md_out, char *err, size_t errsz) {
    int n = 0;
    *agents_md_out = true;
    *user_md_out = true;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--no-agents-md")) {
            if (!*agents_md_out) {
                snprintf(err, errsz, "--no-agents-md given twice");
                return -1;
            }
            *agents_md_out = false;
            continue;
        }
        if (!strcmp(argv[i], "--no-user-md")) {
            if (!*user_md_out) {
                snprintf(err, errsz, "--no-user-md given twice");
                return -1;
            }
            *user_md_out = false;
            continue;
        }
        argv[n++] = argv[i];
        }
        return (*agents_md_out ? 0 : 1) + (*user_md_out ? 0 : 1);
        }

        /* pull --brave-key <token> out of the agent flag range, in place; the
   value is dup'd (*key_out, caller frees; NULL when absent). returns
   the compacted count, or -1 with err filled. the argv copy is masked
   in place (ps/htop) once dup'd */
int repl_bravekey_extract(int argc, char **argv, char **key_out,
                          char *err, size_t errsz) {
    int n = 0;
    *key_out = NULL;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--brave-key")) {
            if (*key_out) {
                free(*key_out);
                *key_out = NULL;
                snprintf(err, errsz, "--brave-key given twice");
                return -1;
            }
            if (i + 1 >= argc) {
                snprintf(err, errsz, "missing value for --brave-key");
                return -1;
            }
            *key_out = strdup(argv[i + 1]);
            if (!*key_out) {
                snprintf(err, errsz, "out of memory");
                return -1;
            }
            argv_mask_secret("--key", argv[i + 1]);
            i++;
            continue;
        }
        argv[n++] = argv[i];
    }
    return n;
}

/* pull --bell and --end-turn-command <cmd> out of the repl/agent flag
   range, in place; both share the one pass (a range holds both at most
   once each). returns the compacted count, or -1 with err filled */
int repl_endturn_extract(int argc, char **argv, bool *bell_out,
                         const char **cmd_out, char *err, size_t errsz) {
    int n = 0;
    *bell_out = false;
    *cmd_out = NULL;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--bell")) {
            if (*bell_out) {
                snprintf(err, errsz, "--bell given twice");
                return -1;
            }
            *bell_out = true;
            continue;
        }
        if (!strcmp(argv[i], "--end-turn-command")) {
            if (*cmd_out) {
                snprintf(err, errsz, "--end-turn-command given twice");
                return -1;
            }
            if (i + 1 >= argc) {
                snprintf(err, errsz, "missing value for --end-turn-command");
                return -1;
            }
            *cmd_out = argv[i + 1];
            i++;
            continue;
        }
        argv[n++] = argv[i];
    }
    return n;
}

/* pull --helper-model <m> and --helper-reasoning-effort <e> out of the
   agent flag range, in place; NULL keeps each unset. returns the
   compacted count, or -1 with err filled */
int repl_helperopts_extract(int argc, char **argv, const char **model,
                            const char **effort, char *err, size_t errsz) {
    int n = 0;
    *model = *effort = NULL;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--helper-model") ||
            !strcmp(argv[i], "--helper-reasoning-effort")) {
            bool is_model = argv[i][9] == 'm'; /* --helper-model vs
                                                   --helper-reasoning-effort
                                                   (char 9: 'm'/'r') */
            const char **slot = is_model ? model : effort;
            const char *nm =
                is_model ? "--helper-model" : "--helper-reasoning-effort";
            if (*slot) {
                snprintf(err, errsz, "%s given twice", nm);
                return -1;
            }
            if (i + 1 >= argc) {
                snprintf(err, errsz, "missing value for %s", nm);
                return -1;
            }
            *slot = argv[i + 1];
            i++;
            continue;
            }
            argv[n++] = argv[i];
            }
            return n;
            }

            /* pull --instructions <text> out of the agent flag range, in place.
               returns the compacted count, or -1 with err filled (duplicate, or a
               missing value) */
            int repl_instructions_extract(int argc, char **argv, const char **instructions,
                                          char *err, size_t errsz) {
                int n = 0;
                *instructions = NULL;
                for (int i = 0; i < argc; i++) {
                    if (!strcmp(argv[i], "--instructions")) {
                        if (*instructions) {
                            snprintf(err, errsz, "--instructions given twice");
                            return -1;
                        }
                        if (i + 1 >= argc) {
                            snprintf(err, errsz, "missing value for --instructions");
                            return -1;
                        }
                        *instructions = argv[i + 1];
                        i++;
                        continue;
                    }
                    argv[n++] = argv[i];
                }
                return n;
            }

        /* pull --helper-openai | --helper-openai-responses | --helper-anthropic
        (the three share one slot: at most one), --helper-api-base <url> and
        --helper-key <token> out of the agent flag range, in place. the key
        is dup'd and its argv copy masked (ps/htop), the pattern of
        --brave-key. returns the compacted count, or -1 with err filled */
        int repl_helperllm_extract(int argc, char **argv, int *proto_out,
                           const char **api_base, char **key_out,
                           char *err, size_t errsz) {
        int n = 0;
        *proto_out = -1;
        *api_base = NULL;
        *key_out = NULL;
        for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--helper-openai") ||
            !strcmp(a, "--helper-openai-responses") ||
            !strcmp(a, "--helper-anthropic")) {
            if (*proto_out != -1) {
                snprintf(err, errsz, "helper protocol flag given twice");
                free(*key_out);
                *key_out = NULL;
                return -1;
            }
            *proto_out = !strcmp(a, "--helper-anthropic") ? PROTO_ANTHROPIC
                          : !strcmp(a, "--helper-openai") ? PROTO_OPENAI
                                                          : PROTO_RESPONSES;
            continue;
        }
        if (!strcmp(a, "--helper-api-base") || !strcmp(a, "--helper-key")) {
            bool is_base = a[9] == 'a'; /* --helper-api-base vs
                                           --helper-key (char 9) */
            const char *nm = is_base ? "--helper-api-base" : "--helper-key";
            if (is_base ? *api_base != NULL : *key_out != NULL) {
                snprintf(err, errsz, "%s given twice", nm);
                free(*key_out);
                *key_out = NULL;
                return -1;
            }
            if (i + 1 >= argc) {
                snprintf(err, errsz, "missing value for %s", nm);
                free(*key_out);
                *key_out = NULL;
                return -1;
            }
            if (is_base) {
                *api_base = argv[i + 1];
            } else {
                *key_out = strdup(argv[i + 1]);
                if (!*key_out) {
                    snprintf(err, errsz, "out of memory");
                    return -1;
                }
                argv_mask_secret("--key", argv[i + 1]);
            }
            i++;
            continue;
        }
        argv[n++] = argv[i];
        }
        return n;
        }

        /* pull --plugin <cmd> (repeatable), --plugin-timeout <sec> and
   --plugin-timeout-default <allow|deny> out of the repl/agent flag
   range, in place. the commands join into one '|'-separated string
   (a '|' inside a command line would split wrong - plugin commands
   are shell command lines, '|' pipes are legal; so the join uses the
   unit separator \x1f instead). returns the compacted count, or -1
   with err filled */
int repl_plugin_extract(int argc, char **argv, char **cmds_out,
                        double *timeout_out, bool *deny_out, char *err,
                        size_t errsz) {
    int n = 0;
    buf_t joined;
    buf_init(&joined);
    *cmds_out = NULL;
    *timeout_out = 10.0;
    *deny_out = true;
    bool to_seen = false, def_seen = false;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--plugin")) {
            if (i + 1 >= argc) {
                snprintf(err, errsz, "missing value for --plugin");
                buf_free(&joined);
                return -1;
            }
            if (joined.len) buf_append_byte(&joined, '\x1f');
            buf_append_str(&joined, argv[i + 1]);
            i++;
            continue;
        }
        if (!strcmp(argv[i], "--plugin-timeout")) {
            if (to_seen) {
                snprintf(err, errsz, "--plugin-timeout given twice");
                buf_free(&joined);
                return -1;
            }
            if (i + 1 >= argc) {
                snprintf(err, errsz, "missing value for --plugin-timeout");
                buf_free(&joined);
                return -1;
            }
            char *end = NULL;
            double v = strtod(argv[i + 1], &end);
            if (!end || *end || v < 0) {
                snprintf(err, errsz, "bad --plugin-timeout value '%s'",
                         argv[i + 1]);
                buf_free(&joined);
                return -1;
            }
            *timeout_out = v;
            to_seen = true;
            i++;
            continue;
        }
        if (!strcmp(argv[i], "--plugin-timeout-default")) {
            if (def_seen) {
                snprintf(err, errsz,
                         "--plugin-timeout-default given twice");
                buf_free(&joined);
                return -1;
            }
            if (i + 1 >= argc) {
                snprintf(err, errsz,
                         "missing value for --plugin-timeout-default");
                buf_free(&joined);
                return -1;
            }
            if (!strcmp(argv[i + 1], "allow"))
                *deny_out = false;
            else if (!strcmp(argv[i + 1], "deny"))
                *deny_out = true;
            else {
                snprintf(err, errsz,
                         "bad --plugin-timeout-default value '%s' "
                         "(allow|deny)",
                         argv[i + 1]);
                buf_free(&joined);
                return -1;
            }
            def_seen = true;
            i++;
            continue;
        }
        argv[n++] = argv[i];
    }
    *cmds_out = joined.data; /* NULL-equivalent when nothing joined */
    return n;
}

/* pull --max-tool-rounds <n> out of the repl/agent flag range, in place
   (the pattern of repl_store_extract above); -1 when absent */
int repl_rounds_extract(int argc, char **argv, long *rounds_out, char *err,
                        size_t errsz) {
    int n = 0;
    *rounds_out = -1;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--max-tool-rounds")) {
            if (*rounds_out >= 0) {
                snprintf(err, errsz, "--max-tool-rounds given twice");
                return -1;
            }
            if (i + 1 >= argc) {
                snprintf(err, errsz, "missing value for --max-tool-rounds");
                return -1;
            }
            char *end = NULL;
            long v = strtol(argv[i + 1], &end, 10);
            if (!end || *end || v < 0) {
                snprintf(err, errsz, "bad --max-tool-rounds value '%s' "
                                     "(a non-negative integer)",
                         argv[i + 1]);
                return -1;
            }
            *rounds_out = v;
            i++;
            continue;
            }
            argv[n++] = argv[i];
            }
            return n;
            }

            /* pull --compaction-tokens <n> and --compaction-level <1-3> out of the
            repl/agent flag range, in place; -1 / 0 keep each unset (the engine's
            defaults: off, level 3). returns the compacted count, or -1 with err
            filled */
            int repl_compaction_extract(int argc, char **argv, long *tokens_out,
                            int *level_out, char *err, size_t errsz) {
            int n = 0;
            bool have_tokens = false, have_level = false;
            *tokens_out = -1;
            *level_out = 0;
            for (int i = 0; i < argc; i++) {
            if (!strcmp(argv[i], "--compaction-tokens") ||
            !strcmp(argv[i], "--compaction-level")) {
            bool is_tokens = !strcmp(argv[i], "--compaction-tokens");
            bool *seen = is_tokens ? &have_tokens : &have_level;
            const char *flag = argv[i];
            if (*seen) {
                snprintf(err, errsz, "%s given twice", flag);
                return -1;
            }
            if (i + 1 >= argc) {
                snprintf(err, errsz, "missing value for %s", flag);
                return -1;
            }
            char *end = NULL;
            long v = strtol(argv[i + 1], &end, 10);
            if (!end || *end || v < 0) {
                snprintf(err, errsz, "bad %s value '%s' (a non-negative "
                                     "integer)",
                         flag, argv[i + 1]);
                return -1;
            }
            if (is_tokens) {
                if (v == 0) {
                    snprintf(err, errsz, "bad %s value '%s' (a positive "
                                         "integer)",
                             flag, argv[i + 1]);
                    return -1;
                }
                *tokens_out = v;
            } else {
                if (v < 1 || v > 3) {
                    snprintf(err, errsz, "bad %s value '%s' (1, 2 or 3)",
                             flag, argv[i + 1]);
                    return -1;
                }
                *level_out = (int)v;
            }
            *seen = true;
            i++;
            continue;
            }
            argv[n++] = argv[i];
            }
            return n;
            }

static void agent_usage(FILE *out) {
    fputs("usage: llmkit agent (--anthropic|--openai|--openai-responses) "
          "<api_base>\n"
          "                [--key <token>] [--model <name>] "
          "[--max-tokens <n>]\n"
          "                [--reasoning-effort <value>] "
          "[--system-prompt <text>]\n"
          "                [--instructions <text>]\n"
          "                [--header <name=value>]...\n"
          "                [--mcp-proxy <config>]... "
          "[--terminal-tool <name.tool>]...\n"
          "                [--conversation-store <file>] [--verbose] "
          "[--no-helper]\n"
          "                [--helper-model <name>] "
          "[--helper-reasoning-effort <value>]\n"
          "                [--helper-openai | --helper-openai-responses | "
          "--helper-anthropic]\n"
          "                [--helper-api-base <url>] [--helper-key <token>]\n"
          "                [--no-deepwiki] [--read-only] [--vision] [--bell]\n"
          "                [--no-agents-md] [--no-user-md]\n"
          "                [--brave-key <token>] "
          "[--plugin <command>]... "
          "[--plugin-timeout <sec>]\n"
          "                [--max-tool-rounds <n>] "
          "[--compaction-tokens <n> --compaction-level <1-3>] "
          "[--plugin-timeout-default allow|deny] "
          "[--end-turn-command <command>]\n",
          out);
}

/* the repl surface plus the agent extras: the built-in mcp server,
   AGENTS.md injected after the system prompt, the bundled agent prompt,
   and the conversation store when --conversation-store names one */
int cmd_agent_repl(int argc, char **argv) {
    signals_init(); /* SIGINT is an input control here, as in repl */
    char err[256] = "";
    const char *store = NULL;
    char *brave_key = NULL;
    const char *endcmd = NULL;
    const char *helper_model = NULL, *helper_effort = NULL;
    int helper_proto = -1;
    const char *helper_base = NULL;
    char *helper_key = NULL;
    const char *instructions = NULL;
    char *plugin_cmds = NULL;
    double plugin_timeout = 10.0;
    bool plugin_deny = true;
    bool bell = false;
    long max_rounds = -1;
    long compaction_tokens = -1;
    int compaction_level = 0;
    call_cfg_t c;
    int n = repl_store_extract(argc - 2, argv + 2, &store, err, sizeof err);
    if (n >= 0) {
        int bk = repl_bravekey_extract(n, argv + 2, &brave_key, err,
                                       sizeof err);
        if (bk < 0)
            n = -1;
        else {
        n = bk;
        int q = repl_rounds_extract(n, argv + 2, &max_rounds, err,
                                    sizeof err);
        if (q < 0)
            n = -1;
        else {
            n = q;
        int cp = repl_compaction_extract(n, argv + 2, &compaction_tokens,
                                         &compaction_level, err,
                                         sizeof err);
        if (cp < 0)
            n = -1;
        else {
            n = cp;
            int g = repl_plugin_extract(n, argv + 2, &plugin_cmds,
                                    &plugin_timeout, &plugin_deny, err,
                                    sizeof err);
        if (g < 0)
            n = -1;
        else {
            n = g;
            int h = repl_nohelper_extract(n, argv + 2, err, sizeof err);
        if (h < 0)
            n = -1;
        else {
            n -= h; /* the flag compacted away when seen */
            int p = repl_helperopts_extract(n, argv + 2, &helper_model,
                                            &helper_effort, err,
                                            sizeof err);
            if (p < 0)
                n = -1;
            else {
            n = p; /* the compacted count (values taken above) */
            int k = repl_helperllm_extract(n, argv + 2, &helper_proto,
                                           &helper_base, &helper_key, err,
                                           sizeof err);
            if (k < 0)
                n = -1;
            else {
            n = k; /* the compacted count (same rule) */
            int q = repl_instructions_extract(n, argv + 2, &instructions,
                                              err, sizeof err);
            if (q < 0)
                n = -1;
            else {
            n = q; /* the compacted count (same rule) */
            int w = repl_nodeepwiki_extract(n, argv + 2, err, sizeof err);
            if (w < 0)
                n = -1;
            else {
            n -= w; /* the deepwiki flag compacted away when seen */
            int r = repl_readonly_extract(n, argv + 2, err, sizeof err);
            if (r < 0)
                n = -1;
            else {
            n -= r; /* the read-only flag compacted away when seen */
            bool agents_md = true, user_md = true;
            int md = repl_mdskip_extract(n, argv + 2, &agents_md, &user_md,
                                         err, sizeof err);
            if (md < 0)
                n = -1;
            else {
            n -= md; /* both flags compacted away when seen */
            int v = repl_verbose_extract(n, argv + 2, err, sizeof err);
            if (v < 0)
                n = -1;
            else {
            n -= v; /* the verbose flag compacted away */
            int t = repl_endturn_extract(n, argv + 2, &bell, &endcmd,
                                         err, sizeof err);
            if (t < 0)
                n = -1;
            else {
            n = t; /* the compacted count, like store_extract (not a
                      0/1 like the boolean flag extracts above) */
                n = call_parse_ex(n, argv + 2, &c, err, sizeof err,
                                  false);
                if (n == 0) {
                    char exe[4096];
                    self_exe(exe, sizeof exe, argv ? argv[0] : NULL);
                    repl_opts_t o = { .default_prompt =
                                          h == 1
                                              ? prompt_system_prompts_agent_nohelper
                                              : prompt_system_prompts_agent,
                                      .builtin_mcp = true,
                                      .skill_inject = true,
                                      .agents_md = agents_md,
                                      .user_md = user_md,
                                      .headstart = true,
                                      .instructions = instructions,
                                      .store = store,
                                      .llm_retry = true,
                                      .full_tools = v == 1,
                                      /* quiet display defaults, --verbose
                                         restores both: thinking text whole,
                                         tool arguments untrimmed */
                                      .quiet_think = v != 1,
                                      .trim_args = v != 1,
                                      /* the helper subagent rides along
                                         unless --no-helper */
                                      .helper_tool = h != 1,
                                      /* the helper's own model and
                                         reasoning effort when the flags
                                         set them; NULL inherits the
                                         session's */
                                      .helper_model = helper_model,
                                      .helper_effort = helper_effort,
                                      /* the helper's own endpoint
                                         protocol, api base and key when
                                         the flags set them; unset
                                         inherits the session's */
                                      .helper_protocol = helper_proto,
                                      .helper_api_base = helper_base,
                                      .helper_key = helper_key,
                                      /* the bundled deepwiki server rides
                                         along unless --no-deepwiki */
                                      .deepwiki_tool = w != 1,
                                      /* the built-in server hides its
                                         file-writing tools with
                                         --read-only */
                                      .read_only = r == 1,
                                      /* the built-in server searches
                                         brave's api with --brave-key */
                                      .brave_key = brave_key,
                                      /* the turn-end signal flags */
                                      .end_turn_bell = bell,
                                      .end_turn_command = endcmd,
                                      .plugin_cmds = plugin_cmds,
                                      .plugin_timeout = plugin_timeout,
                                      .plugin_deny_default = plugin_deny,
                                      .max_tool_rounds = max_rounds,
                                      /* the automatic compaction:
                                         armed when the token limit is
                                         positive, its level (0 = the
                                         default 3) */
                                      .compaction_tokens = compaction_tokens,
                                      .compaction_level = compaction_level };
                    int rc = repl_run_ex(&c, &o, STDIN_FILENO, stdout, exe,
                                         NULL);
                    call_cfg_free(&c);
                    free(plugin_cmds);
                    free(brave_key);
                    free(helper_key);
                    return rc;
                    }
                    }
                    }
                    }
                    }
                    }
                    }
                    }
                    }
                    }
                    }
                    }
                    }
                    }
                    }
                    free(plugin_cmds);
                    free(brave_key);
                    free(helper_key);
                    fprintf(stderr, "llmkit agent: %s\n", err);
                    agent_usage(stderr);
                    return EXIT_OUT_OF_CHANNEL;
}
