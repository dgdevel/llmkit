/* llmkit.h - shared declarations. Design doc: git show docs-archive:docs/design.md */
#ifndef LLMKIT_H
#define LLMKIT_H

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <time.h>
#include <pthread.h>

#include <curl/curl.h>
#include <cjson/cJSON.h>

/* the repl line editor: vendored linenoise (design sec.14) - the state
   type is embedded in the editor below */
#include "vendor/linenoise/linenoise.h"

/* ---- windows port (mingw-w64, msys2) ----
   the code below is posix-shaped; platform.c carries the win32 half of
   every os-dependent primitive and this header picks types accordingly. */
#ifdef _WIN32
#include <stdlib.h>
#include <string.h>
/* msys2 declares these inconsistently across strict-ansi settings; the
   ms crt equivalents are always there */
#define strcasecmp  _stricmp
#define strncasecmp _strnicmp
/* mingw has no strndup */
static inline char *llmkit_strndup(const char *s, size_t n) {
    char *d = malloc(n + 1);
    if (!d) return NULL;
    memcpy(d, s, n);
    d[n] = '\0';
    return d;
}
#define strndup llmkit_strndup
#endif

/* release builds stamp this: tools/release.sh passes VERSION=<x.y.z> to make */
#define LLMKIT_IMAGE_MAX (5u * 1024u * 1024u)

#ifndef LLMKIT_VERSION
#define LLMKIT_VERSION "1.0"
#endif

struct engine;
typedef struct engine engine_t;

/* ---- exit codes (design sec.11) ---- */
#define EXIT_OK                 0
#define EXIT_OUT_OF_CHANNEL     1
#define EXIT_INVALID_RECORD     2
#define EXIT_CONNECT_FAILED     3
#define EXIT_HTTP_ERROR         4
#define EXIT_API_ERROR          5
#define EXIT_MAX_TOOL_ROUNDS    6
#define EXIT_IO_ERROR           7
#define EXIT_INTERRUPTED        8
#define EXIT_TERMINAL_TOOL      9

/* ---- error codes ---- */
#define EC_INVALID_RECORD   "invalid_record"
#define EC_CONNECT_FAILED   "connect_failed"
#define EC_HTTP_ERROR       "http_error"
#define EC_API_ERROR        "api_error"
#define EC_TOOL_FAILED      "tool_failed"
#define EC_TOOL_TIMEOUT     "tool_timeout"
#define EC_MAX_ROUNDS       "max_tool_rounds_exceeded"
#define EC_IO_ERROR         "io_error"
#define EC_INTERRUPTED      "interrupted"
#define EC_PLUGIN_STOP      "plugin_stop"
#define EC_COMPACTION       "compaction" /* non-fatal: the automatic
                                            compaction's report line */

int exit_code_of(const char *error_code);

/* ---- protocols ---- */
enum { PROTO_OPENAI = 0, PROTO_RESPONSES = 1, PROTO_ANTHROPIC = 2 };
int protocol_of(const char *s); /* -1 unknown */

/* ================= buf.c ================= */
typedef struct buf {
    char *data;
    size_t len, cap;
} buf_t;

void buf_init(buf_t *b);
void buf_free(buf_t *b);
void buf_reserve(buf_t *b, size_t extra);
void buf_append(buf_t *b, const void *p, size_t n);
void buf_append_str(buf_t *b, const char *s);
void buf_append_byte(buf_t *b, char c);
void buf_appendf(buf_t *b, const char *fmt, ...);
void buf_clear(buf_t *b); /* keep capacity */
char *buf_steal(buf_t *b, size_t *len_out); /* NUL-terminated; resets b */
/* growable pointer array: append one item, doubling (unchecked like buf) */
void ptr_push(void ***v, size_t *n, size_t *cap, void *item);

/* append a JSON-encoded string literal (with quotes) */
void buf_append_jstr(buf_t *b, const char *s);
/* append a base64 encoding of p (standard alphabet, with padding) */
void buf_append_b64(buf_t *b, const void *p, size_t n);
/* append a JSON string literal of s's first head and last tail bytes
   around [...] as one elided value (the trim list's tool arguments) */
void buf_append_jstr_headtail(buf_t *b, const char *s, size_t head,
                              size_t tail);
/* append the serialization of a cJSON tree (unformatted) */
void buf_append_tree(buf_t *b, const cJSON *t);
/* the same, but string values longer than twenty bytes render elided -
   their first and last ten around [...] (agent display only, the trim
   list's tools) */
void buf_append_tree_trim(buf_t *b, const cJSON *t);
/* append a JSON number from a double, cJSON-style (deterministic) */
void buf_append_jnum(buf_t *b, double d);

/* ================= jstream.c ================= */

/* incremental decoder over a streaming JSON object (tool arguments):
   the wanted string field's decoded bytes leave through cb as they
   become known. jstream.c holds the state machine (repl/agent live
   file preview: file_create's `content` streams to the screen while
   the wire still delivers it) */
typedef void (*jstream_cb)(void *ctx, const char *bytes, size_t n);
typedef struct jstream {
    jstream_cb cb;
    void *ctx;
    const char *field;  /* the wanted key; entries after the first do
                           not re-match (the state machine resets it) */
    int state;
    bool wanting;       /* inside the wanted string */
    bool done;          /* the top object closed */
    unsigned surrogate; /* a held \uD800..DBFF lead */
    buf_t key;          /* the key being collected */
    buf_t hex;          /* the \uXXXX digits being collected */
    int skip_depth;     /* nesting inside a skipped container value */
} jstream_t;
void jstream_init(jstream_t *js, jstream_cb cb, void *ctx,
                  const char *field);
void jstream_free(jstream_t *js);
/* feed raw JSON bytes; false = syntax break, the stream is dead */
bool jstream_feed(jstream_t *js, const char *p, size_t n);

bool utf8_valid(const uint8_t *p, size_t n);
/* the same, but a final sequence cut short by the buffer end is a
   prefix, not an error (stream feed re-checks the split character) */
bool utf8_valid_prefix(const uint8_t *p, size_t n);
/* one UTF-8 sequence's byte length from its lead byte; malformed leads
   count one - the callers land inside valid UTF-8 only */
size_t utf8_seq_len(const char *p);

/* ================= platform.c ================= */
typedef struct queue queue_t;

queue_t *queue_new(void);
void queue_free(queue_t *q); /* drops remaining items (freed with free()) */
void queue_push(queue_t *q, void *item);
void *queue_try_pop(queue_t *q);        /* NULL if empty */
void *queue_pop_timeout(queue_t *q, double seconds); /* NULL on timeout/empty */
void queue_close(queue_t *q);
bool queue_closed(queue_t *q);
void queue_wait_closed(queue_t *q);

/* threads (detached readers) */
typedef void *(*thread_fn)(void *);
int thread_start_detached(thread_fn fn, void *arg);

/* monotonic clock seconds */
double mono_now(void);

/* timegm portable: tm read as utc only (no tz, no dst), the same
   contract as the posix call mingw lacks; the models.c iso-8601 parser
   is the caller */
time_t ll_timegm(struct tm *tm);

/* overwrite a parsed secret argument in place so ps/htop (which read
   the same argv bytes) stop showing it: "--key" masks the whole value,
   "--header <name>=<value>" masks the value half when the name half
   contains key/password/token/authorization (case-insensitive).
   callers must have copied the value out of argv first - this destroys
   the original */
void argv_mask_secret(const char *flag, char *value);

/* shell spawn with pipes (posix: /bin/sh -c; win: %ComSpec% /c);
   returns 0, or -1 with all fields reset */
#ifdef _WIN32
typedef struct spawn {
    void *hproc; /* HANDLE, owned; NULL when not running */
    void *hjob;  /* HANDLE, owned; kill-on-close job over hproc: when the
                    llmkit process dies, the kernel closes it and reaps
                    the whole child tree (the helper must not outlive
                    its caller); NULL when not running */
    long pid;    /* GetProcessId(), for messages only */
    int to_fd;   /* write to child stdin; -1 if none */
    int from_fd; /* read child stdout; -1 if none */
} spawn_t;
#else
typedef struct spawn {
    pid_t pid;
    int to_fd;   /* write to child stdin; -1 if none */
    int from_fd; /* read child stdout; -1 if none */
} spawn_t;
#endif
int spawn_shell(const char *command_line, spawn_t *out);
void spawn_kill(spawn_t *s);  /* terminate + reap + close; idempotent */
void spawn_wait(spawn_t *s);  /* block until exit, reap; idempotent */

/* ---- tty (repl editor) ----
   raw mode = byte-at-a-time, no echo, no line editing; ctrl-c is a 0x03
   input byte on windows (processed input off) and a signal on posix. */
#ifndef _WIN32
#include <termios.h>
#endif
typedef struct tty_raw {
    int fd;
    bool on;
#ifdef _WIN32
    unsigned long orig; /* console mode */
#else
    struct termios orig;
#endif
} tty_raw_t;

bool tty_raw_on(tty_raw_t *t, int fd); /* false: not a tty / failed */
void tty_raw_off(tty_raw_t *t);        /* restore; safe when never on */
/* 1: one byte in *c ('\r' normalized to '\n'); 0: EOF or read error;
   -1: stop flag observed mid-read (posix EINTR path) */
int tty_read_byte(tty_raw_t *t, unsigned char *c);
/* terminal width in columns, 0 when not a terminal; the _fd variant is
   the same query from a raw descriptor (linenoise's) */
int tty_cols(FILE *out);
int tty_cols_fd(int fd);
/* SGR escapes render: posix callers gate on TERM themselves */
bool tty_vt_enabled(int fd);

/* milliseconds, interruptible by nothing (same contract as usleep) */
void msleep(int ms);

/* own executable path with argv0 fallback: the mcp-proxy command line */
void self_exe(char *out, size_t sz, const char *argv0);

/* path helpers: separators are canonicalized to '/' everywhere in
   llmkit; windows input may arrive with '\' and is normalized at the
   entry points. path_slashes rewrites '\\' -> '/' in place.
   path_basename points at the last component after '/' or '\'; never
   past a leading separator, never NULL (empty string yields itself). */
void path_slashes(char *s);
const char *path_basename(const char *p);
/* working directory: 0 with *out malloc'd (absolute, '/' separators) or
   the errno-ish failure code; path_relative: `to` as seen from `from`,
   shortest "../" walk when they share a directory beyond the root,
   `to` itself otherwise (malloc'd) */
int path_getcwd(char **out);
int path_chdir(const char *dir);
char *path_relative(const char *from, const char *to);

/* one-time process setup: utf-8 console, binary pipes (win); no-op posix */
void platform_init(void);

/* signals */
extern volatile int g_stop_flag; /* SIGINT observed */
void signals_init(void);           /* SIGINT handler, SIGPIPE ignore */

/* ---- curl helpers ---- */
typedef struct http_req {
    const char *url;
    struct curl_slist *hdrs; /* caller-built, freed by http_perform */
    const char *body;        /* request body bytes */
    size_t body_len;
    /* response capture (always filled) */
    buf_t resp;
    long status;
    buf_t content_type;
    char session_id[256]; /* Mcp-Session-Id response header, "" if none */
    char retry_after[32]; /* Retry-After response header, "" if none */
    /* streaming: if set, response bytes go here instead of resp (resp still
       captures when on_data is NULL) */
    void (*on_data)(void *ctx, const char *bytes, size_t n);
    void *cb_ctx;
    bool got_data;
    /* timeouts, seconds; <=0 means unset. whole-second options are floored */
    double connect_to, read_to, total_to;
    CURLcode curl_res; /* set when transport error */
    /* GET mode: no POST (no body sent), redirects followed (builtin-mcp
       web tools); the mcp transports always POST */
    bool is_get;
    const char *ua; /* user agent override, NULL = llmkit default */
} http_req_t;

/* 0 = 2xx, 1 = non-2xx (body captured), -1 = transport error */
int http_perform(http_req_t *r);
bool http_hdr_add(struct curl_slist **list, const char *name, const char *value);
void http_hdr_add_json(struct curl_slist **list);
/* build a header list from a cJSON object of name->value strings; false on
   bad type. err may be NULL (config-time validation already reports) */
bool http_hdrs_from_json(struct curl_slist **list, const cJSON *obj,
                         char *err, size_t errsz);

/* llm endpoint error mapping shared by both wires (from curl result /
   http status + captured body; fatal records) */
cJSON *http_transport_error(http_req_t *req);
/* with_type: include the openai error.type suffix in the message */
cJSON *http_status_error(http_req_t *req, bool with_type);

/* the per-turn llm request shared by both wires: url (api_base + path),
   headers (content type, bearer key unless overridden, custom, sse
   accept), timeouts, stream callback. The caller sets body/body_len,
   performs and calls llm_http_teardown. */
void llm_http_setup(engine_t *e, const char *path, bool stream,
                    void (*on_data)(void *, const char *, size_t), void *ctx,
                    buf_t *url, struct curl_slist **hdrs, http_req_t *r);
void llm_http_teardown(buf_t *url, struct curl_slist *hdrs, http_req_t *r);

/* ================= sse.c ================= */
typedef struct sse_parser sse_parser_t;
typedef void (*sse_cb)(void *ctx, const char *event, const char *data, size_t data_len);

struct sse_parser {
    sse_cb cb;
    void *ctx;
    buf_t line;    /* current line accumulation */
    buf_t event;   /* pending event name */
    buf_t data;    /* pending data lines (joined with \n) */
    bool have_data;
};

void sse_init(sse_parser_t *p, sse_cb cb, void *ctx);
void sse_free(sse_parser_t *p);
void sse_feed(sse_parser_t *p, const char *bytes, size_t n);
void sse_eof(sse_parser_t *p); /* dispatch any unterminated event */

/* ---- llm stream accumulation (shared by the wires and the proxy) ---- */

enum { MAX_SSE_SLOTS = 1024, MAX_SSE_BLOCKS = 64 };

/* a streamed tool call assembling itself: chat tool_calls[] by index,
   responses function_calls by output_index */
typedef struct sse_slot {
    char *id, *name;
    buf_t args;
} sse_slot_t;

/* an anthropic content block by index */
typedef struct sse_block {
    int type; /* -1 unset, 0 text, 1 thinking, 2 tool_use */
    char *id, *name, *signature;
    buf_t args;
} sse_block_t;

/* endpoint-controlled slot index (tool_calls[].index / output_index):
   bounded and allocation-checked. Out-of-range, non-finite or
   unallocatable indices yield NULL and the chunk is dropped - a hostile
   endpoint must not be able to size an allocation. */
sse_slot_t *sse_slot_at(sse_slot_t **arr, size_t *n, double idx);
void sse_slots_reset(sse_slot_t **arr, size_t *n);
/* id/name/args capture into a slot; NULL keeps the current value, a
   non-NULL args replaces the accumulated one */
void sse_slot_set(sse_slot_t *s, const char *id, const char *name,
                  const char *args);
/* the fixed block table both anthropic consumers index into */
sse_block_t *sse_block_at(sse_block_t *blocks, size_t *n, int idx);
void sse_blocks_reset(sse_block_t *blocks, size_t *n);

/* ================= jsonl.c ================= */

/* record classification */
enum {
    R_UNKNOWN = -1,
    R_HEADER = 0, R_LLM, R_TOOLS, R_OPTIONS, R_SYSTEM, R_USER,
    R_FLUSH, R_START, R_ERROR,
    R_THINKING, R_RESPONSE, R_TOOL_REQUEST, R_TOOL_RESPONSE,
    R_AGENT, R_EXPOSE, R_HIDE,
};
int rec_classify(const cJSON *tree); /* R_* or R_UNKNOWN */

/* validators return NULL or a malloc'd message (invalid reason) */
char *validate_llm(const cJSON *t);
char *validate_tools(const cJSON *t);
char *validate_options(const cJSON *t);        /* merged options object */
char *validate_content(const cJSON *content);  /* list of {type:"text",text} */

const char *rec_str(const cJSON *t, const char *field); /* string field or NULL */
bool rec_bool(const cJSON *t, const char *field, bool dflt);
double rec_num(const cJSON *t, const char *field, double dflt);

/* byte-level line pusher: drops 0x0d, splits on 0x0a, holds trailing
   fragment, strict UTF-8, NUL rejection. Returns:
   0 ok, -1 invalid line (callback NOT invoked; caller gets reason) */
typedef void (*jsonl_line_fn)(void *ctx, char *line /*malloc'd*/);
typedef struct jsonl_pusher {
    jsonl_line_fn on_line;
    void *ctx;
    buf_t hold; /* pending fragment without \n */
    bool done;  /* eof processed */
} jsonl_pusher_t;

void jsonl_pusher_init(jsonl_pusher_t *p, jsonl_line_fn fn, void *ctx);
void jsonl_pusher_free(jsonl_pusher_t *p);
/* returns 0 ok, -1 invalid utf-8 / NUL byte in chunk (fatal invalid_record) */
int jsonl_feed(jsonl_pusher_t *p, const char *bytes, size_t n);
/* process held fragment at EOF (if non-empty); returns as jsonl_feed */
int jsonl_eof(jsonl_pusher_t *p);
/* parse one line; NULL on malformed json (or embedded NUL - pre-checked) */
cJSON *jsonl_parse_line(const char *line);

/* feed a whole stream through the byte pipeline; false on io error or a
   byte-rule violation (record validity is the callback's business) */
bool jsonl_read_stream(FILE *in, jsonl_line_fn on_line, void *ctx);
bool jsonl_read_file(const char *path, jsonl_line_fn on_line, void *ctx);

/* output record builders (field order fixed, deterministic) */
cJSON *rec_error(const char *code, const char *message, bool fatal);
cJSON *rec_start(void);
cJSON *rec_text(const char *type /*"response"|"thinking"*/, const char *text,
                bool partial);
cJSON *rec_thinking_final(const char *text, const char *signature);
cJSON *rec_tool_request(const char *tool, const cJSON *arguments, const char *id);
cJSON *rec_tool_response(const char *id, const char *text, bool is_error);
void rec_attach_usage(cJSON *rec, double in, double out);
void rec_attach_finish(cJSON *rec, const char *finish);

/* ---- transcript (internal record view) ---- */
enum { T_USER = 1, T_THINK, T_TEXT, T_TREQ, T_TRESP };

typedef struct trec {
    uint8_t kind;
    cJSON *tree;     /* owning record tree (input or synthesized) */
    /* T_USER: content array borrowed from tree */
    /* T_THINK/T_TEXT: */
    char *text;      /* owned, concatenated block text */
    char *signature; /* T_THINK: owned or NULL */
    bool complete;   /* block closed by a partial:false record */
    /* T_TREQ: */
    char *tool, *id;
    cJSON *args; /* owned (borrowed from tree when input) */
    /* T_TRESP: */
    bool is_error;
} trec_t;

void trec_free(trec_t *r);

/* appends (or extends) transcript records from an input/emitted record tree;
   returns the new tail or NULL (caller owns tree regardless) */
typedef struct tlist {
    trec_t **v;
    size_t n, cap;
} tlist_t;

void tlist_clear(tlist_t *l);
bool tlist_ingest(tlist_t *l, cJSON *record_tree); /* false = wrong type */

/* the rebuilt record of a transcript entry: a fresh tree the caller
   deletes (T_THINK/T_TEXT from their fields, T_USER a duplicate) */
cJSON *trec_record(const trec_t *t);

/* transcript sizes in bytes: the sum of cJSON_PrintUnformatted over
   the transcript's records (T_THINK/T_TEXT rebuilt from their fields
   through the record builders, the same shape store_persist writes) */
size_t tlist_bytes(const tlist_t *l);
/* compact the transcript in place with the `compaction` levels: 1 rewrite
   non-empty tool response text to "content removed", 2 also drop tool
   requests and responses, 3 also drop thinking. user and response
   records are never touched. returns the number of records removed;
   before/after (either may be NULL) receive the byte sizes. */
size_t tlist_compact(tlist_t *l, int level, size_t *before, size_t *after);
/* does this entry die at `level` (tool records at 2, thinking at 3)? */
bool trec_drops(const trec_t *t, int level);
/* the size tlist_compact at `level` would leave, on the list as it
   stands (no mutation, no block merge): the repl's preview */
size_t tlist_bytes_level(const tlist_t *l, int level);

/* group iteration over a transcript: groups are
   G_USER (one T_USER) or G_ASSIST (block/req run + following TRESP run) */
enum { G_DONE = 0, G_USER, G_ASSIST };
typedef struct group_iter {
    const tlist_t *l;
    size_t i;
    /* filled per group: */
    size_t start, stop;  /* whole-group span [start, stop) */
    size_t begin, end;   /* blocks + treqs  (G_ASSIST) */
    size_t rbegin, rend; /* tool responses  (G_ASSIST) */
    const trec_t *user;  /* G_USER */
    bool complete;       /* G_ASSIST: last block closed / has responses */
} group_iter_t;

/* streaming block emitter: interval-grouped partial records; the block-final
   record of the last block of a final turn is held for the engine's boundary
   decision (drop-rule ordering, design sec.4) */
typedef struct blkemit blkemit_t;
struct blkemit {
    engine_t *e;
    bool streaming;
    double interval, next_flush;
    bool have_open;
    int open_kind; /* 0 = response, 1 = thinking */
    buf_t text;     /* text since the last flush */
    cJSON *pending_final;
};

void blk_init(blkemit_t *b);
void blk_free(blkemit_t *b);
void blk_begin_turn(blkemit_t *b, engine_t *e); /* reset per-turn state */
void blk_delta(blkemit_t *b, int kind, const char *text, size_t n);
void blk_stop_thinking(blkemit_t *b, const char *signature);
void blk_stop(blkemit_t *b);
void blk_emit_pending(blkemit_t *b);        /* emit held block-final now */
cJSON *blk_take_pending(blkemit_t *b);      /* hand off (NULL if none) */
void blk_abort(blkemit_t *b);               /* external stop: trailing partial */

void group_begin(group_iter_t *g, const tlist_t *l);
int group_next(group_iter_t *g); /* G_DONE / G_USER / G_ASSIST */

/* join of a user record's text blocks with \n; false if no text blocks */
bool user_text_join(const trec_t *u, buf_t *out);

/* ================= engine ================= */
struct engine;
struct wire;

typedef void (*emit_fn)(void *ctx, cJSON *record);

typedef struct turn_out {
    int kind; /* TURN_* */
    cJSON *final_rec; /* TURN_FINAL: held final response (not yet emitted) */
    cJSON *error_rec; /* TURN_FATAL */
} turn_out_t;

enum { TURN_FINAL = 1, TURN_TOOLS, TURN_FATAL, TURN_ABORTED };

typedef struct wire {
    int (*turn)(struct wire *w, struct engine *e, turn_out_t *out);
    /* serialization only: fills last_body, no network (tests, sec.13) */
    int (*build)(struct wire *w, struct engine *e); /* 0 ok, 2 invalid_record */
    void (*destroy)(struct wire *w);
    /* the last completed turn's token reading; false when the endpoint
       reported none (non-streaming, or the record lacked usage) */
    bool (*usage)(const struct wire *w, double *in, double *out,
                  bool *have_in, bool *have_out);
    buf_t last_body; /* request body of the most recent build */
} wire_t;

/* helper-reported token usage of one tools/call, when the server's
   structuredContent carries it; have=false when it does not */
typedef struct mcp_usage {
    double in, out;
    bool have;
} mcp_usage_t;

/* tool execution seam: returns 0 ok, 1 failed (err filled), 2 timeout.
   text_out is the tool payload; on failure it may carry a message.
   helper-reported token usage lands on the engine's `usage` field
   (reset by the engine before every call) */
typedef int (*tool_exec_fn)(struct engine *e, const char *tool, cJSON *args,
                            buf_t *text_out, bool *is_error, char *err,
                            size_t errsz);

struct engine {
    /* config snapshots (owned trees) */
    cJSON *llm, *options, *system, *tools_cfg;
    size_t llm_mark; /* transcript length when current llm took effect */
    int protocol;
    /* bumped on every llm/system snapshot change: prefix rebuild trigger.
       Pointer identity is unsafe here - a replaced tree can be allocated
       at the address of the freed one (allocator reuse), which would hide
       the change and keep stale request bytes. */
    unsigned long cfg_epoch;

    /* transcript */
    tlist_t tr;

    /* mcp servers (mcp.c) */
    struct mcp_servers *mcp;
    /* ordered tool listing snapshot: entries {server, tool tree} */
    struct tool_listing *tools;

    /* emit sink */
    emit_fn emit;
    void *emit_ctx;

    /* live tool-args preview (repl/agent display): the wires call it as
       a streaming tool call's arguments accumulate; NULL = no preview
       (runner, agent-as-tool, tests). never a record - display only,
       so the runner's stdout and every store stay clean */
    void (*tool_preview)(void *ctx, const char *tool, const char *id,
                         const char *args, size_t n, bool done);
    void *tool_preview_ctx;

    /* wire */
    wire_t *wire;

    /* parsed option cache */
    double stream_interval; /* 1 default */
    double tool_call_timeout; /* <0 = none */
    double llm_connect_timeout; /* 5 */
    double llm_read_timeout; /* 1200 */
    long max_tool_rounds;    /* -1 none */

    /* automatic compaction: the token reading of each ended llm round
       (its input_tokens, the conversation's size as the endpoint counts
       it) is checked against compact_tokens; past the limit the engine
       appends the bundled compaction ask as a user record, the turn that
       answers it ends the handoff, tlist_compact runs at compact_level
       and the bundled resume record restarts the work. 0 = off. */
    long compact_tokens;     /* -1 off */
    int compact_level;       /* 1-3, tlist_compact's levels; 3 default */
    bool compact_armed;      /* the ask landed: the next turn that ends
                                cleanly (final response or answered tool
                                batch) is the handoff - the model may
                                answer the ask with tool calls first */
    unsigned long compactions; /* count of compactions this session */
    /* fired after each automatic compaction, before the resume record:
       the sinks whose files mirror the transcript rewrite them here (the
       repl's store). NULL = none */
    void (*on_compacted)(void *ctx, engine_t *e);
    void *on_compacted_ctx; /* the store path rides here as (const char *)
                               cast away - the callback reads only */

    /* input (runner mode) */
    queue_t *inq;
    bool inq_shared; /* a detached stdin reader still pushes to inq */
    bool stdin_eof;
    bool stdin_ioerr;
    bool running;
    bool first_record_seen;
    bool ever_flushed;
    size_t records_since_flush;
    bool flush_seen;
    cJSON **pending; /* buffered steering candidate trees */
    size_t npending, cappending;
    int fatal_code; /* set when a drained record failed validation */
    char *terminal_id; /* id of the answered terminal tool_request, NULL
                          when none ran (design sec.4; the sinks read it) */
    int wire_proto;
    bool keep_mcp; /* repl and agent-as-tool: sessions continue after
                       engine_run endings;
                      mcp children die at engine_free only (sec.12) */
    bool llm_retry; /* agent: retry failed llm calls on the fibonacci
                       schedule 2,3,5,8,13,21,34,... seconds (sec.12) */
    bool vision_tool; /* --vision: the engine-owned `load_image` tool
                         rides the listing; run_tool intercepts it */
    cJSON *vision_pending_user; /* load_image's image record, emitted
                                    right after its tool_response */

    /* helper-reported token usage of the last tool call (reset per
       call; run_tool attaches it to the tool_response) */
    mcp_usage_t usage;

    /* the agent's file_read enrichment (run_tool): paths already read
       this session, and paths the model analyzed before reading. the
       first read of a not-yet-analyzed file with more than
       FR_ENRICH_MIN_LINES lines is prefixed with its file_analyze
       outline. NULL/empty = no state yet */
    char **fr_seen;    /* strdup'd paths, read or analyzed */
    size_t nfr_seen, cfr_seen;
    char **fr_analyzed; /* strdup'd paths with a file_analyze in the
                           session */
    size_t nfr_analyzed, cfr_analyzed;

    /* agent mode: skills_read loads the skill into the system record
       instead of returning the body (runner/call keep it off) */
    bool skill_inject;
    char **skill_loaded; /* names already injected (dedupe) */
    size_t nskill_loaded, capskill_loaded;

    /* seams for tests */
    tool_exec_fn tool_exec;
    wire_t *(*wire_factory)(struct engine *e);

    /* conversation plugins (plugins.c), NULL = none: every plugin hook
       is a no-op then. owned externally (repl builds and frees it) */
    struct plugins *plugins;
};

/* engine.c */
engine_t *engine_new(emit_fn emit, void *ctx);
void engine_free(engine_t *e);
void engine_emit_record(engine_t *e, cJSON *rec); /* sink + ingest */
/* forward one tool-args accumulation state to the preview hook; a NULL
   hook (or empty args) is a no-op, so the wires call it freely */
void engine_tool_preview(engine_t *e, const char *tool, const char *id,
                         const char *args, size_t n, bool done);
void engine_apply_config_record(engine_t *e, cJSON *tree); /* llm/options/system/tools snapshot */
/* the engine-owned load_image tool (the --vision flag): on = one listing
   entry (srv NULL) + the run_tool intercept; survives listing rebuilds */
void engine_set_vision(engine_t *e, bool on);
/* rebuild the skill dedupe list from the system record's <skill name="...">
   blocks (a replayed store carries the blocks but not the list) */
void engine_skill_loaded_rebuild(engine_t *e);
/* is `name` already in the engine's loaded-skill dedupe list */
bool engine_skill_loaded(const engine_t *e, const char *name);
/* load one skill body into the system record as a `<skill name="...">`
 * block (agent mode; both the skills_read intercept and the user's
 * /skills command ride here): validates, applies and emits the new
 * system record, adds the name to the dedupe list. 0 loaded, 1 the
 * name is already loaded (nothing changes), -1 validation failure (a
 * fatal invalid_record error is emitted) */
int engine_skill_load(engine_t *e, const char *name, const char *body);
/* the plugins' conversationResume gate (plugins.c): asks every plugin
   on one user record entering the conversation. 0 = go on, 1 = stop
   (msg holds the user-facing reason). source: "start"|"new"|"steer".
   no plugins = 0 */
int engine_plugin_resume(engine_t *e, const char *source,
                         const cJSON *record, buf_t *msg);
int engine_input_record(engine_t *e, cJSON *tree); /* reading-state dispatch:
                                                      0 ok, 1 start now, 2 fatal(rec emitted) */
int engine_start(engine_t *e); /* validate + connect; 0 ok, exit code on fatal */
int engine_run(engine_t *e);   /* turn loop; returns exit code */
void engine_drain_input(engine_t *e); /* non-blocking drain into pending */
int engine_stop_orderly(engine_t *e); /* returns EXIT_INTERRUPTED */
int engine_pre_start_stop(engine_t *e);  /* SIGINT before start; returns exit code */
void engine_rebuild_options_cache(engine_t *e);
wire_t *wire_factory_default(engine_t *e);

/* stdin reader thread body (arg is the engine) */
void *stdin_reader_thread(void *arg);

/* jsonl.c */
void jsonl_stdout_sink(void *ctx, cJSON *rec);

/* ================= mcp.c ================= */
enum { MCP_STDIO = 0, MCP_HTTP, MCP_SSE };

typedef struct mcp_server {
    char *name;
    cJSON *cfg; /* server object from the tools record */
    int type;
    bool required;
    char protocol_req[32]; /* requested revision */
    bool v2;
    /* stdio */
    spawn_t sp;
    queue_t *q;
    bool dead;
    bool have_reader;
    /* http */
    char *url;     /* request url (sse: from endpoint event) */
    char *session; /* Mcp-Session-Id */
    bool sse_ready;
    bool have_sse_th;
    /* common */
    int next_id;
    cJSON *tools; /* listing array snapshot */
    bool connected;
} mcp_server_t;

typedef struct tool_entry {
    mcp_server_t *srv;
    cJSON *tool; /* owned snapshot of the upstream tool object */
    char *exposed_name;
    bool terminal; /* terminal_tools marks it (design sec.6) */
} tool_entry_t;

typedef struct tool_listing {
    tool_entry_t *v;
    size_t n, cap;
} tool_listing_t;

typedef struct mcp_servers {
    mcp_server_t **v;
    size_t n, cap;
    tool_listing_t listing; /* ordered snapshot, rebuilt by mcp_reconcile */
    bool vision; /* the engine's load_image entry rides every rebuild */
} mcp_servers_t;

mcp_servers_t *mcp_servers_new(void);
void mcp_servers_free(mcp_servers_t *m);
/* protocol revision accepted on either side of a connection (server
   config, client initialize) */
bool mcp_protocol_supported(const char *rev);
/* reconcile server set with a validated tools record; connects new servers.
   Emits connect_failed error records through e->emit (if set) for
   non-required failures. Returns 0, or exit code 3 if a required server
   failed. */
int mcp_reconcile(mcp_servers_t *m, engine_t *e, const cJSON *tools_record);
const tool_listing_t *mcp_listing(mcp_servers_t *m); /* ordered snapshot */
/* rebuild the ordered listing from the connected servers (and the
   engine's load_image entry when the vision flag is on) */
void mcp_listing_rebuild(mcp_servers_t *m);
mcp_server_t *mcp_find(mcp_servers_t *m, const char *name);
/* exposed name (server.tool) marked terminal by its server's
   terminal_tools; false when unknown (design sec.6) */
bool mcp_tool_is_terminal(mcp_servers_t *m, const char *tool);
/* whether the exposed tool name resolves to the named server through
   the listing (bare names included; false when unknown) */
bool mcp_tool_of_server(mcp_servers_t *m, const char *tool, const char *server);
/* raw call: 0 ok (result tree owned by caller), 1 failed (err), 2 timeout */
int mcp_call_raw(mcp_server_t *srv, const char *upstream_tool,
                 const cJSON *args, cJSON **result_out, char *err, size_t errsz,
                 double timeout);
/* raw json-rpc round trip against one upstream: the request goes out as
   given (a fresh id is minted), its result tree comes back. Same codes
   as mcp_call_raw. For proxy passthrough of non-tool methods. */
int mcp_request_raw(mcp_server_t *srv, const char *method,
                    const cJSON *params, cJSON **result_out, char *err,
                    size_t errsz, double timeout);
/* helper-reported token usage of one tools/call, when the server's
   structuredContent carries it; have=false when it does not */
/* call: 0 ok (text_out,is_error), 1 failed (err), 2 timeout */
int mcp_call(mcp_servers_t *m,
             const char *tool /* server.tool; a bare name matches a
                                 flattened server's listing entry */,
             cJSON *args,
             buf_t *text_out, bool *is_error, char *err, size_t errsz,
             double timeout /*<0 none*/,
             mcp_usage_t *usage /* out, NULL-safe: the structuredContent
                                   .usage helper-reported token counts */);
/* join a tools/call result's text blocks with \n; text-block count, or
   -1 when a non-text block appears */
int mcp_content_join(const cJSON *result, buf_t *out);
void mcp_kill_all(mcp_servers_t *m);
/* drop the stdio servers only: the session's cwd moved, their children
   carry the stale one; the tools record stays whole, the next
   mcp_reconcile respawns them at the new cwd */
void mcp_drop_stdio(mcp_servers_t *m);

/* ================= plugins.c ================= */
/* stdio json-rpc plugins (--plugin): conversation safeguards. a plugin
   is an mcp-shaped child (initialize handshake, no tools/list) that
   receives `llmkit/`-prefixed events; its reply text decides - empty =
   pass, non-empty = deny/stop. the engine evaluates plugins in command
   line order; the first non-empty verdict short-circuits. */

#define PLUGIN_RESULT_CAP (64u * 1024u)

typedef struct plugin {
    char *cmd;   /* the --plugin command line */
    spawn_t sp;
    queue_t *q;  /* parsed responses (cJSON trees) from the reader */
    bool dead;   /* EOF/write failure: no further round trips */
    bool have_reader;
    int next_id;
    double timeout; /* copy of the owner's --plugin-timeout */
} plugin_t;

typedef struct plugins {
    plugin_t *v;
    size_t n, cap;
    double timeout;    /* --plugin-timeout per round trip; 0 = forever */
    bool deny_default; /* --plugin-timeout-default deny */
} plugins_t;

plugins_t *plugins_new(double timeout, bool deny_default);
void plugins_free(plugins_t *pl);
/* append one --plugin command; the child spawns at plugins_connect */
void plugins_add(plugins_t *pl, const char *cmd);
/* spawn + initialize every plugin; 0 ok, 1 failed (err filled) */
int plugins_connect(plugins_t *pl, char *err, size_t errsz);
/* fire-and-forget event to every live plugin */
void plugins_notify(plugins_t *pl, const char *method, cJSON *params /* taken */);
/* request event: every plugin in order until one denies. 0 = pass,
   1 = denied (text_out holds the reason), 2 = stopped (conversationResume
   veto: text_out holds the user-facing message) */
int plugins_request(plugins_t *pl, const char *method,
                    cJSON *params /* taken */, buf_t *text_out);
/* convenience for tests and the engine: true when at least one plugin
   is connected and alive */
bool plugins_any(const plugins_t *pl);

/* json-rpc stdio server loop (agent-as-tool + mcp-proxy) */
typedef struct rpc_handler {
    /* return: 0 = reply with result tree (ownership taken), 1 = reply with
       error {code,message} (errmsg malloc'd), 2 = no reply (notification),
       -1 = fatal, stop serving */
    int (*handle)(void *ctx, const char *method, cJSON *params, cJSON *id,
                  cJSON **result_out, char **errmsg_out);
    void *ctx;
} rpc_handler_t;

/* serves json-rpc until EOF or fatal. read_fn returns <=0 on end/error. */
typedef int (*rpc_read_fn)(void *ctx, char *buf, size_t bufsz);
typedef void (*rpc_write_fn)(void *ctx, const char *line, size_t n);
void rpc_serve(rpc_handler_t *h, rpc_read_fn rd, rpc_write_fn wr, void *io_ctx);
int rpc_serve_stdio(rpc_handler_t *h);
/* the initialize reply tree every stdio server handler sends */
cJSON *rpc_initialize_result(const cJSON *params, const char *server_name);
/* initialize / initialized / ping, shared by every stdio server handler */
int rpc_common(const char *method, cJSON *params, const char *server_name,
               cJSON **result_out);

/* transcript truncation (agent rollback) */
void tlist_truncate(tlist_t *l, size_t n);

/* engine helpers used by the other entry points */
int engine_validate_start(engine_t *e); /* llm+user presence; 0 or exit code */
void http_global_init(void);

/* test hooks (selfcheck): push input into the engine queue as the stdin
   reader thread would */
void engine_test_push_record(engine_t *e, cJSON *tree); /* takes tree */
void engine_test_push_eof(engine_t *e);

/* ================= wire constructors ================= */
wire_t *wire_openai_new(int proto /*PROTO_OPENAI|PROTO_RESPONSES*/);
wire_t *wire_anthropic_new(void);

/* ---- shared wire helpers (engine.c / jsonl.c) ---- */
/* the message-array separator of the wires' append-only prefix */
void append_msg_sep(buf_t *b);
/* join a group's T_TEXT records with \n */
void group_text_join(const group_iter_t *g, buf_t *out);
/* inference_options field, NULL when absent or null */
const cJSON *wire_io_get(engine_t *e, const char *field);
/* one tool listing entry: schema under schema_field, openai nested in a
   function object (chat) or flat with the type discriminator
   (responses), anthropic flat with the trailing cache mark */
void append_tool_json(buf_t *b, const tool_entry_t *t, const char *schema_field,
                      bool nested, bool flat_type, const char *tail);
/* the post-transfer verdict both wires share: transport error, http
   error or an in-stream failure; 0 = the body still needs mapping */
int wire_http_verdict(int rc, http_req_t *req, blkemit_t *be, bool failed,
                      const char *fail_msg, bool with_type, turn_out_t *out);

/* ================= proxy internals (shared with the selfcheck) ========== */
typedef struct exposed_tool {
    struct mcp_server *srv;
    char *upstream_name;
    char *upstream_srv;
    cJSON *presentation;
    char **from;
    char **to;
    size_t nmap;
} exposed_tool_t;

typedef struct proxy_state {
    mcp_servers_t *servers;
    exposed_tool_t *ex;
    size_t nex, capex;
    bool ok;
    bool first;
    cJSON *tools_record;
} proxy_state_t;

void proxy_state_init(proxy_state_t *p);
void proxy_state_free(proxy_state_t *p);
/* feed a config line; false on fatal error (already printed to stderr) */
bool proxy_config_line(proxy_state_t *p, char *line /* stolen */);
int proxy_resolve_and_build(proxy_state_t *p); /* 0 ok, -1 fatal */
/* the json-rpc method handler the stdio server loop serves (selfcheck) */
int proxy_handle(void *ctx, const char *method, cJSON *params, cJSON *id,
                 cJSON **result_out, char **errmsg_out);

/* ================= builtin internals (shared with the selfcheck) ======== */

/* posix ere match the builtin file tools use (libc regcomp; the windows
   build compiles the vendored openbsd one). \d \w \s and negations,
   \n \t \r \f \v and (?:...) groups are translated to plain ere;
   unanchored search semantics. false on invalid pattern (err filled)
   or no match. */
bool builtin_regex_match(const char *pattern, const char *text,
                         char *err, size_t errsz);
/* the agent's head-start listing: files_list(".", ".*", false, true) -
   the working directory's entries, hidden included; malloc'd text,
   NULL when the directory cannot be read */
char *builtin_headstart_listing(const char *dir);
/* readability-style reduction of an html page plus conversion to markdown;
   returns a malloc'd string ("" on parse failure, never NULL) */
char *builtin_html_to_markdown(const char *html, size_t n);
/* duckduckgo html results page -> "URL:/Description:" blocks; malloc'd */
char *builtin_ddg_results(const char *html, size_t n);
/* brave search api json answer -> the same "URL:/Description:" blocks;
   malloc'd ("" when no result carries a url) */
char *builtin_brave_results(const char *json, size_t n);
/* the json-rpc method handler of `llmkit builtin-mcp` (selfcheck); ctx is
   ignored */
int builtin_handle(void *ctx, const char *method, cJSON *params, cJSON *id,
                   cJSON **result_out, char **errmsg_out);
/* flip the server into --read-only (the hidden file-writing tools;
   process-local, no lock - one flag setter before serving or testing) */
void builtin_set_read_only(bool ro);
/* the directory the tool calls resolve relative paths against (the
   acp server's per-session children); NULL = inherit the spawner's */
void builtin_set_cwd(const char *cwd);
/* --brave-key: web_search goes through brave's search api instead of
   duckduckgo; NULL/empty = duckduckgo (process-local, like read-only) */
void builtin_set_brave_key(const char *key);
/* run one builtin tool in-process (the agent's file_read enrichment
   runs file_analyze this way): name and json arguments as the
   tools/call request carries them. returns the malloc'd text payload,
   NULL on a failed call (unknown tool, bad arguments, is_error) */
char *builtin_tool_call_text(const char *name, const char *json_args);
/* the installed skills as one json array of {"id","name","description"}
 * objects in discovery order (the same scan skills_search/skills_read
 * walk: <cwd>/.agents/skills, parents up to the git root, then
 * ~/.agents/skills). description is "" when the frontmatter omits it,
 * name falls back to the id. NULL when no skill is installed or the
 * scan runs out of memory. free with cJSON_Delete */
cJSON *builtin_skills_catalog(void);

/* ================= call.c ================= */

/* parsed `llmkit call` command line; the parser owns CLI shape only
   (design sec.11) */
typedef struct call_cfg {
    int protocol;                    /* PROTO_* */
    char *api_base;                  /* owned */
    char *key, *model, *system, *prompt; /* owned, NULL = absent */
    char *reasoning_effort;          /* owned, NULL = absent; value not
                                        constrained (providers differ) */
    long max_tokens;                 /* -1 absent, >0 sent */
    char **hdr_names, **hdr_values;  /* owned, parallel arrays */
    size_t nhdrs;
    char **proxies;                  /* owned config paths, argv order */
    size_t nproxies, capproxies;
    char **terminals;                /* owned --terminal-tool values */
    size_t nterminals, capterminals;
    char **images;                   /* owned --image paths, argv order */
    size_t nimages, capimages;
    char **image_urls;               /* owned --image-url values */
    size_t nimage_urls, capimage_urls;
    bool vision;                     /* --vision: the load_image tool */
} call_cfg_t;

void call_cfg_free(call_cfg_t *c);
/* the CLI parsers' usage-error report (call, mcp-repl, proxy): fills
   err, returns 1 */
int usage_err(char *err, size_t errsz, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
/* 0 ok, 1 usage error (err filled, cfg freed). with_prompt false is the
   repl surface: --prompt is an unknown flag there (requirements sec.12) */
int call_parse_ex(int argc, char **argv, call_cfg_t *c, char *err,
                  size_t errsz, bool with_prompt);
/* 0 ok, 1 usage error (err filled, cfg freed) */
int call_parse(int argc, char **argv, call_cfg_t *c, char *err, size_t errsz);
cJSON *call_build_llm(const call_cfg_t *c);
cJSON *call_build_system(const call_cfg_t *c); /* NULL when absent */
cJSON *call_build_tools(const call_cfg_t *c, const char *exe_path); /* NULL */
/* call_build_tools plus the built-in server (`llmkit builtin-mcp` on
   stdio, name "builtin") appended - the agent surface's one record.
   read_only: the --read-only spawn flag; cwd: the child's workspace
   (NULL = inherit); brave_key: the --brave-key value (NULL = none) */
cJSON *call_build_agent_tools(const call_cfg_t *c, const char *exe_path,
                              bool read_only, const char *cwd,
                              const char *brave_key);
cJSON *call_build_user(const char *prompt);
/* user record with text block first, then image blocks in flag order;
   NULL + err on image load failure */
cJSON *call_build_user_ex(const char *prompt, const call_cfg_t *c, char *err,
                         size_t errsz);
/* quote for the shell spawn_shell uses (posix sh / windows cmd.exe) */
void call_shell_quote(buf_t *b, const char *s);
/* compile the leading records - llm, optional system, optional tools -
   into the engine, validation included; 0 ok or the exit code, errors
   rendered through the engine sink (design sec.11/12) */
int call_compile(const call_cfg_t *c, engine_t *e, const char *exe_path);
/* compile + run one conversation; returns the exit code (design sec.11) */
int call_run(const call_cfg_t *c, FILE *out, FILE *errf, const char *exe_path,
             wire_t *(*factory)(engine_t *));

/* ================= image.c ================= */

/* build an image content block from a file path; NULL + err on failure */
cJSON *image_block_from_path(const char *path, char *err, size_t errsz);
/* build an image content block from an http(s) url; NULL on bad url */
cJSON *image_block_from_url(const char *url);
/* short display text ("image/png, 1.2M b64"); owned */
char *image_block_desc(const cJSON *blk);

/* ================= editor.c ================= */

/* line input results, shared by both interactive front-ends */
enum {
    ED_SUBMIT = 0, /* line ready in the editor buffer */
    ED_EOF,        /* end of input: session ends */
    ED_CLEAR,      /* Ctrl-C with typed input: discarded, prompt again */
    ED_QUIT,       /* Ctrl-C at a clear prompt: session ends */
    ED_BAD,        /* byte hygiene violation: invalid_record tier */
};

/* completion candidates the on_tab hook fills: whole lines, one
   editor_add_candidate per match (linenoise's table shape) */
typedef struct linenoiseCompletions editor_candidates_t;

/* the raw-mode line editor: vendored linenoise (src/vendor/linenoise,
   design sec.14) driven through the platform tty layer - posix and
   windows alike. The prompt is the editor's own (it may carry ANSI
   escapes; their width is not counted as columns), and so are the
   echo, the refreshes and the newline that closes a finished line.
   The editing set is linenoise's full one - backspace, line kill,
   word delete, left/right/home/end, arrow-key history - with llmkit's
   contract on top: enter and Ctrl-D submit (Ctrl-D on an empty buffer
   is EOF), the two Ctrl-C stages, NUL rejected. Tab goes to the
   on_tab hook when one is set. */
typedef void (*editor_tab_fn)(void *ctx, const char *line,
                              editor_candidates_t *c);
typedef struct editor {
    FILE *out;
    int in_fd;
    const char *prompt; /* drawn by the editor, redrawn on refresh */
    buf_t line;         /* the submitted line, empty when interrupted */
    char *lbuf;         /* linenoise's growable edit buffer */
    struct linenoiseState ls; /* the live edit session, valid in editor_line */
    editor_tab_fn on_tab;
    void *tab_ctx;
    const char *hint;   /* placeholder drawn right of the prompt while
                           the buffer is empty (may carry escapes) */
} editor_t;

void editor_init(editor_t *ed, FILE *out, int in_fd, const char *prompt);
void editor_free(editor_t *ed);
int editor_line(editor_t *ed); /* ED_* */
void editor_hist_push(editor_t *ed, const char *line);
/* swap the placeholder (NULL = none); the next editor_line() draws it */
void editor_set_hint(editor_t *ed, const char *hint);
/* the on_tab hook's one helper: add one whole-line candidate */
void editor_add_candidate(editor_candidates_t *c, const char *line);
/* filesystem completion over the line's trailing @-sigiled word: the
   word's directory lists, entries matching its tail extend the line
   (directories with a trailing slash). The editor's whole-line
   candidates contract; no-op when the line ends without a sigiled
   word. */
void editor_complete_path(void *ctx, const char *line,
                          editor_candidates_t *c);

/* the non-tty line reader: same results, same byte hygiene */
typedef struct plain_reader {
    int fd;
    buf_t hold; /* bytes after the last \n of the previous chunk */
} plain_reader_t;

void plain_init(plain_reader_t *pr, int fd);
void plain_free(plain_reader_t *pr);
int plain_line(plain_reader_t *pr, buf_t *line); /* ED_* */

/* "[HH:MM:SS] " wall-clock stamp of a display line; length written */
size_t stamp_now(char *dst, size_t cap);

/* ================= mcprepl.c ================= */

/* parsed `llmkit mcp-repl` command line; the parser owns CLI shape only */
typedef struct mcp_repl_cfg {
    int type;      /* MCP_STDIO / MCP_HTTP / MCP_SSE, -1 absent */
    char *target;  /* owned: command_line (stdio) or url (http/sse) */
    char *protocol; /* owned, NULL = server default revision */
    char **hdrs;   /* owned "name=value" strings, argv order */
    size_t nhdrs;
} mcp_repl_cfg_t;

void mcp_repl_cfg_free(mcp_repl_cfg_t *c);
/* 0 ok, 1 usage error (err filled, cfg freed) */
int mcp_repl_parse(int argc, char **argv, mcp_repl_cfg_t *c, char *err,
                   size_t errsz);
/* the one-entry tools record of the session (validate_tools-legal) */
cJSON *mcp_repl_build_tools(const mcp_repl_cfg_t *c);
/* the tool's listing record, newline-terminated: the header line
   "add(float a, float b): sum" then one "- float a: first addend"
   line per described argument - schema json types, number rendered
   as float */
void mcp_repl_record(const cJSON *tool, buf_t *out);
/* "name(json, ...)" -> name (malloc'd) + positional literals (array);
   bare name = zero arguments. NULL ok, else malloc'd message */
char *mcp_repl_split(const char *line, char **name_out, cJSON **vals_out);
/* positional literals onto the schema properties; NULL ok, else message */
char *mcp_repl_bind(const cJSON *tool, const cJSON *vals, cJSON **args_out);
/* run the console session: input lines from in_fd, rendering on out.
   Returns the exit code. */
int mcp_repl_run(const mcp_repl_cfg_t *c, int in_fd, FILE *out);

/* ================= repl.c ================= */

/* the agent session's extras over the repl surface (design sec.12) */
typedef struct repl_opts {
    const char *default_prompt; /* the bundled default when --system-prompt
                                   is absent; NULL = no default */
    bool builtin_mcp;           /* attach the built-in mcp server */
    bool agents_md;             /* inject ./AGENTS.md as a second system
                                   content block, after the prompt */
    bool user_md;               /* inject .agents/USER.md (cwd then
                                   $HOME) as a block after AGENTS.md */
    const char *instructions;   /* agent --instructions: one more text block
                                   after USER.md, the user's own additions */
    bool headstart;             /* agent: the working directory's listing
                                   (files_list(".", ".*", false, true)) as
                                   an extra system block, before AGENTS.md */
    const char *store;          /* conversation store path; NULL = none */
    bool llm_retry;             /* retry failed llm calls, fibonacci delays */
    bool full_tools;            /* tool replies render whole; default off =
                                   listed tools show one summary line
                                   (agent's --verbose sets it) */
    bool quiet_think;           /* thinking collapses to one `thinking`
                                   line per turn; the agent's default,
                                   --verbose renders it whole */
    bool trim_args;             /* the trim list's tools (DSPY_TRIM_TOOLS)
                                   render long string arguments elided on
                                   the request lines; the agent's quiet
                                   default, --verbose restores them */
    bool helper_tool;           /* agent: attach the `helper` subagent -
                                   this same agent as one tool (the
                                   subagent's copy lacks it) */
    const char *plugin_cmds;    /* --plugin commands, '|'-joined in
                                   command line order; NULL/empty = none */
    double plugin_timeout;      /* --plugin-timeout per round trip; 0 =
                                   forever; also bounds the handshake */
    bool plugin_deny_default;   /* --plugin-timeout-default deny */
    const char *helper_model;   /* agent --helper-model: the helper's
                                   own model, NULL = inherit the
                                   session's */
    const char *helper_effort;  /* agent --helper-reasoning-effort: the
                                    helper's own reasoning effort, NULL =
                                    inherit the session's */
    int helper_protocol;        /* agent --helper-openai |
                                   --helper-openai-responses |
                                   --helper-anthropic: the helper's own
                                    endpoint protocol; -1 = inherit the
                                    session's */
    const char *helper_api_base; /* agent --helper-api-base <url>: the
                                    helper's own api base; NULL = inherit
                                    the session's */
    const char *helper_key;     /* agent --helper-key <token>: the
                                    helper's own api key; NULL = inherit
                                    the session's */
    bool deepwiki_tool;         /* agent: attach the free deepwiki server
                                   through an mcp-proxy wrapper that
                                   renames its tools */
    bool read_only;            /* agent --read-only: spawn the built-in
                                   server with its file-writing tools
                                   hidden */
    const char *brave_key;     /* agent --brave-key: the built-in server
                                   searches through brave's api instead
                                   of duckduckgo; NULL = duckduckgo */
    bool end_turn_bell;        /* ring the terminal bell when the llm
                                   ends a turn */
    const char *end_turn_command; /* shell command run when the llm ends
                                   a turn; NULL = none */
    long max_tool_rounds;     /* --max-tool-rounds: cap on the llm rounds
                                   per turn; -1 = the engine's default
                                   (unlimited) */
    long compaction_tokens;   /* --compaction-tokens: automatic compaction
                                  when a round's input tokens reach it;
                                  -1 = off (the plain repl keeps it off) */
    int compaction_level;     /* --compaction-level 1-3 of the automatic
                                  compaction; 0 = the default (3) */
                                  bool skill_inject;        /* agent mode: a skills_read result is
                                  loaded into the system record as a
                                  <skill> block, the tool answers "skill
                                  loaded"; the plain repl keeps the body
                                  in the tool response */
                                  } repl_opts_t;

cJSON *repl_build_options(const repl_opts_t *o); /* stream_interval 0
    (requirements sec.12); --max-tool-rounds lands here as an options
    field when set */

/* run the chat session: records compiled from c, input lines from in_fd,
   rendered transcript on out. Returns the exit code (design sec.12). */
int repl_run(const call_cfg_t *c, int in_fd, FILE *out, const char *exe_path,
             wire_t *(*factory)(engine_t *));
/* inject ./AGENTS.md of the current working directory as one more text
   block after prompt_text (NULL = no leading block); returns the exit
   code on a read/validation failure, 0 otherwise (shared with acp.c) */
int inject_agents_md(engine_t *e, const char *dir, const char *prompt_text);
/* append one text block to the system record, prompt_text first when
   the record is new (shared with acp.c: the headstart listing) */
int system_append_block(engine_t *e, const char *prompt_text,
                        const char *block);
/* the conversation store primitives, shared with the acp session store
   (repl.c): the record classes a store keeps, one record as a jsonl
   line, a silent replay into the transcript, the whole-file rewrite
   after an in-place transcript change */
bool store_keeps(const cJSON *rec);
bool store_write(FILE *f, const cJSON *rec);
int store_load_quiet(engine_t *e, const char *path, bool *system_seen);
bool store_rewrite_file(engine_t *e, const char *path,
                        const char *backup_suffix, FILE **handle);
/* inject .agents/USER.md of dir (NULL/empty = the cwd) then
   $HOME/.agents/USER.md, first found wins, as one more text block after
   prompt_text; 0 when absent or on success, exit code on failure
   (shared with acp.c) */
int inject_user_md(engine_t *e, const char *dir, const char *prompt_text);
/* repl_run with the agent extras: the default prompt, the built-in mcp
   server, AGENTS.md injection, conversation store load/persist */
int repl_run_ex(const call_cfg_t *c, const repl_opts_t *o, int in_fd,
                FILE *out, const char *exe_path,
                wire_t *(*factory)(engine_t *));
/* pull --conversation-store <path> out of the agent flag range, in
   place; returns the compacted flag count, or -1 with err filled */
int repl_store_extract(int argc, char **argv, const char **store,
                       char *err, size_t errsz);
/* pull --verbose out of the agent flag range, in place; returns 1 seen,
   0 absent, -1 on a duplicate (err filled) */
int repl_verbose_extract(int argc, char **argv, char *err, size_t errsz);
/* the same for --no-helper */
int repl_nohelper_extract(int argc, char **argv, char *err, size_t errsz);
/* pull --helper-model <m> and --helper-reasoning-effort <e> out of the
    agent flag range, in place; NULL keeps each unset. returns the
    compacted count, or -1 with err filled */
int repl_helperopts_extract(int argc, char **argv, const char **model,
                            const char **effort, char *err, size_t errsz);
/* pull --instructions <text> out of the agent flag range, in place;
    NULL keeps it unset. returns the compacted count, or -1 with err
    filled */
int repl_instructions_extract(int argc, char **argv,
                              const char **instructions, char *err,
                              size_t errsz);
/* pull --helper-openai | --helper-openai-responses | --helper-anthropic
    (one at most), --helper-api-base <url> and --helper-key <token> out
    of the agent flag range, in place; *proto_out -1, NULL strings keep
    each unset (= inherit the session's). the key is dup'd (*key_out,
    caller frees) and its argv copy masked. returns the compacted
    count, or -1 with err filled */
int repl_helperllm_extract(int argc, char **argv, int *proto_out,
                           const char **api_base, char **key_out,
                           char *err, size_t errsz);
/* the same for --read-only */
int repl_readonly_extract(int argc, char **argv, char *err, size_t errsz);
/* pull --no-agents-md and --no-user-md out of the agent flag range, in
    place; each lands false in its out param when seen. returns the
    compacted flag count, or -1 with err filled */
int repl_mdskip_extract(int argc, char **argv, bool *agents_md_out,
                        bool *user_md_out, char *err, size_t errsz);
/* pull --brave-key <token> out of the agent flag range, in place; the
   value is dup'd (*key_out, caller frees; NULL when absent) and the
   argv copy masked. returns the compacted flag count, or -1 with err
   filled */
int repl_bravekey_extract(int argc, char **argv, char **key_out,
                          char *err, size_t errsz);
/* pull --bell (seen when *bell_out) and --end-turn-command <cmd>
   (NULL when absent; owned by argv) out of the repl/agent flag range,
   in place; returns the compacted flag count, or -1 with err filled */
int repl_endturn_extract(int argc, char **argv, bool *bell_out,
                         const char **cmd_out, char *err, size_t errsz);
/* pull --plugin <cmd> (repeatable; commands collected into *cmds_out
   as a '|'-joined malloc'd string), --plugin-timeout <sec> and
   --plugin-timeout-default <allow|deny> out of the repl/agent flag
   range, in place; returns the compacted count, or -1 with err filled.
   *cmds_out is NULL when no --plugin was seen */
int repl_plugin_extract(int argc, char **argv, char **cmds_out,
                        double *timeout_out, bool *deny_out, char *err,
                        size_t errsz);
/* pull --max-tool-rounds <n> out of the repl/agent flag range, in place;
 * -1 when absent (the engine's default: unlimited). returns the compacted
 * count, or -1 with err filled */
int repl_rounds_extract(int argc, char **argv, long *rounds_out, char *err,
                        size_t errsz);
/* pull --compaction-tokens <n> and --compaction-level <1-3> out of the
 * repl/agent flag range, in place; -1 / 0 keep each unset (the engine's
 * defaults: off, level 3). returns the compacted count, or -1 with err
 * filled */
int repl_compaction_extract(int argc, char **argv, long *tokens_out,
                            int *level_out, char *err, size_t errsz);
/* build the helper's two config files (a jsonl seed for agent-as-tool,
   a jsonl mcp-proxy config renaming its `invoke` to `helper`) plus the
   helper server entry for the session's tools record; the seed carries
   the session's llm/system records and base_tools' servers verbatim,
   and the session's --verbose as a `verbose` options record (the
   helper's live mirror renders the whole traffic when set). 0 ok
   (seed_path/cfg_path filled, srv owned), else the exit code with the
   error rendered through e */
int repl_helper_build(const call_cfg_t *c, const char *system_prompt,
                       const cJSON *base_tools, const char *exe_path,
                       bool verbose,
                       const char *plugin_cmds /* joined '\x1f', NULL=none */,
                       double plugin_timeout, bool plugin_deny,
                       engine_t *e, char *seed_path,
                       size_t seed_sz, char *cfg_path, size_t cfg_sz,
                       cJSON **srv_out, bool skill_inject,
                       long compaction_tokens, int compaction_level);
/* wipe the helper's temp files (safe when never built) */
void repl_helper_cleanup(const char *seed_path, const char *cfg_path);
/* build the deepwiki server's proxy config (a jsonl mcp-proxy file in a
   temp path: the http upstream plus three renamed/described expose
   records) and the session's `deepwiki` stdio server entry (never
   required - a failed connect warns and the agent runs without it).
   always returns EXIT_OK: a failed temp file degrades to no server */
int repl_deepwiki_build(const char *exe_path, engine_t *e,
                        char *cfg_path, size_t cfg_sz, cJSON **srv_out);
/* wipe the deepwiki temp config (safe when never built) */
void repl_deepwiki_cleanup(const char *cfg_path);
/* pull --no-deepwiki out of the agent flag range, in place; returns 1
   seen, 0 absent, -1 on a duplicate (err filled) */
int repl_nodeepwiki_extract(int argc, char **argv, char *err, size_t errsz);

/* ================= pretty.c ================= */

/* ---- display framing (shared with the repl's live sink) ---- */

/* the tty/TERM typography probe: "" fields when styling is off */
typedef struct style {
    char bold[32], italic[32], reset[32]; /* "" = attribute off */
} style_t;

void style_probe(style_t *st, FILE *out);

/* the framing state machine under the front-end sinks: rules, lazy
   separators, styled spans, the error line */
typedef struct dspy {
    FILE *out;
    const style_t *st;
    bool io_fail;     /* stdout write failed: out-of-channel exit 1 */
    bool wrote;       /* any transcript byte written */
    bool last_nl;     /* last written byte was \n */
    int cur;          /* open streamed block: R_THINKING/R_RESPONSE, -1 */
    bool sep_pending; /* a block opened, its rule not yet drawn (lazy) */
    bool trim_args;   /* tool request lines on the trim list render
                         their string arguments elided: first and last
                         ten characters around [...] when longer than
                         twenty (agent display) */
    /* the status-line stamp of the traffic lines (tool request, brief
       summary, the thinking line): fills "[00:00:02] [123 tk] " into
       the buffer - the live sink's session-elapsed clock + the turn's
       last reading (the token bracket only when usage was reported);
       NULL = the wall-clock stamp of a replay (stamp_now) */
    void (*line_stamp)(void *ctx, char *dst, size_t cap);
    void *line_stamp_ctx;
    /* brief tool mode (llmkit agent): the collapsed tools' name list
       (NULL = none), and the in-flight brief replies - a queue, one
       entry per unanswered request: entries pair with responses by the
       request id (engine.c runs the tools sequentially, but a round
       can mix brief and full-render calls, order alone is not the
       pair), and each entry holds its rendered request line back until
       the answer - a batch reads call-then-answer, not every call
       stacked above every answer */
    char *brief_tools;
    char *brief_strip; /* agent display: the `server.` prefix dropped,
                          NULL = names render whole */
    struct dspy_brief_q *brief_head; /* the in-flight entries, FIFO */
    struct dspy_brief_q *brief_tail;
    size_t brief_n; /* its length */
    /* markdown rendering state for streamed response text: created
       lazily by dspy_md_feed, owned until dspy_md_free (mdterm.c's
       streaming line machine; opaque here to keep the header clean) */
    struct md_line *md;
} dspy_t;

void dspy_write(dspy_t *s, const char *t, size_t n);
void dspy_write_str(dspy_t *s, const char *t);
void dspy_ensure_nl(dspy_t *s);
/* a full-width glyph rule: plain dashes, no stamp leads it */
void dspy_rule(dspy_t *s, char glyph);
void dspy_sep_flush(dspy_t *s);
void dspy_styled(dspy_t *s, const char *on, const char *text);
/* markdown paths (mdterm.c): stream response text through the line
   machine (partial deltas) and close it at the block's end; whole
   text renders in one pass. Styling self-gates on the output's tty
   probe - a pipe yields the plain bytes verbatim */
void dspy_md_feed(dspy_t *s, const char *text);
void dspy_md_close(dspy_t *s);
void dspy_md_free(dspy_t *s);
void dspy_error_line(dspy_t *s, const char *code, const char *msg);
/* the tool traffic arms both record dispatchers share */
void dspy_tool_request(dspy_t *s, const cJSON *rec);
void dspy_tool_response(dspy_t *s, const cJSON *rec);
/* agent's default: these tools collapse to one timing summary line */
#define DSPY_BRIEF_TOOLS "web_fetch files_search file_read skills_read"
/* agent's quiet default: these tools' long string arguments render
   elided (file bodies, the helper's whole-task prompt); the rest stay
   whole, long or not - their length is information */
#define DSPY_TRIM_TOOLS "file_edit file_create helper"
void dspy_brief_tools(dspy_t *s, const char *names /* NULL = full output */);
/* the request line renders `<prefix>.<tool>` as `<tool>` for each
   space-separated prefix (the agent surface's bundled server and its
   helper subagent, the ones whose prefixes add no signal); NULL
   disarms, exposed names still drive match and wire */
void dspy_brief_strip(dspy_t *s, const char *prefix);
/* tally the reply's lines/bytes of the in-flight brief tool call */
void dspy_brief_count(dspy_t *s, const cJSON *rec);
/* free the in-flight brief queue (session teardown) */
void dspy_brief_clear(dspy_t *s);
/* print the request lines still held by unanswered brief calls, then
   empty the queue: the session/turn teardown must not lose them */
void dspy_brief_flush(dspy_t *s);
/* a record's content text blocks joined with \n */
void dspy_content_text(const cJSON *rec, buf_t *out);

/* render the conversation read from in with the repl's display shapes;
   returns the exit code: 0 rendered, 2 invalid record, 1 write failure */
int pretty_run(FILE *in, FILE *out);

/* the same display fed record by record instead of from a file: the live
   wire viewer's renderer (llmkit proxy). Renders what prettyprint renders;
   ownership of the record stays with the caller. */
typedef struct pretty_live pretty_live_t;
pretty_live_t *pretty_live_new(FILE *out);
void pretty_live_record(pretty_live_t *l, cJSON *rec);
bool pretty_live_io_failed(const pretty_live_t *l);
/* print held brief request lines, then empty the queue */
void pretty_live_flush(pretty_live_t *l);
void pretty_live_free(pretty_live_t *l);

/* ================= llmproxy.c ================= */

/* parsed `llmkit proxy` command line; the parser owns CLI shape only */
typedef struct llm_proxy_cfg {
    int protocol;                          /* PROTO_* */
    char *api_base;                        /* owned (rides the protocol flag) */
    char *key, *listen;                    /* owned, NULL = absent */
} llm_proxy_cfg_t;

void llm_proxy_cfg_free(llm_proxy_cfg_t *c);
/* 0 ok, 1 usage error (err filled, cfg freed) */
int llm_proxy_parse(int argc, char **argv, llm_proxy_cfg_t *c, char *err,
                    size_t errsz);

/* the wire -> record interception (selfcheck seams): a request body, a
   complete response body (any status) and a streamed response fed live
   map to the record catalogue in the protocol's shapes; the emit sink
   owns each record */
void llm_proxy_map_request(int proto, const char *body, size_t n,
                           emit_fn em, void *ctx);
void llm_proxy_map_response(int proto, long status, const char *body,
                            size_t n, emit_fn em, void *ctx);
/* upstream url for a passthrough (non-llm) request: api_base + the
   client path past its first segment, query string kept (selfcheck seam) */
void llm_proxy_pt_url(const char *api_base, const char *target, buf_t *out);

typedef struct llm_proxy_sse llm_proxy_sse_t;
llm_proxy_sse_t *llm_proxy_sse_new(int proto, emit_fn em, void *ctx);
void llm_proxy_sse_feed(llm_proxy_sse_t *s, const char *bytes, size_t n);
void llm_proxy_sse_finish(llm_proxy_sse_t *s); /* closes the turn's blocks */
void llm_proxy_sse_free(llm_proxy_sse_t *s);

/* ================= commands ================= */

int cmd_runner(int argc, char **argv);
int cmd_agent(int argc, char **argv);
int cmd_proxy(const char *config_path);
int cmd_builtin(int argc, char **argv);
int cmd_call(int argc, char **argv);
int cmd_repl(int argc, char **argv);
int cmd_agent_repl(int argc, char **argv); /* llmkit agent */
int cmd_mcp_repl(int argc, char **argv);
int cmd_acp(int argc, char **argv); /* llmkit acp: ACP agent on stdio */
/* the pure record -> session/update translation (selfcheck): returns the
   notification tree (caller deletes) or NULL when the record carries no
   acp update (config, control, error records) */
cJSON *acp_record_to_update(const char *session_id, const cJSON *record);
/* test hooks (selfcheck): the protocol output channel (stdout in
   production), and one message served against a test-built state */
extern FILE *g_acp_out;
extern wire_t *(*g_acp_wire_factory)(struct engine *);
extern tool_exec_fn g_acp_tool_exec;
void *acp_test_state_new(const char *flag_line); /* NULL on a bad line */
void acp_test_serve(void *st, const char *line); /* one ndjson line */
void acp_test_state_free(void *st);
int cmd_prettyprint(const char *path); /* NULL or "-": stdin */
int cmd_compaction(int argc, char **argv);
/* compact the conversation read from in onto stdout; returns the exit
   code: 0 compacted, 2 invalid record, 1 write failure */
int compaction_run(FILE *in, FILE *out, int level);
int cmd_llmproxy(int argc, char **argv);
int cmd_models(int argc, char **argv); /* llmkit models: GET /models */
int cmd_update(int argc, char **argv); /* llmkit update: self-update */
/* the shared /models core: one paginated GET <api_base>/models in the
   caller's llm dialect; the normalized model objects (id/created/
   display_name/owned_by) as an array, NULL + err on a failure */
cJSON *models_fetch(int protocol, const char *api_base, const char *key,
                    const cJSON *headers, char *err, size_t errsz);
int cmd_help(void);
int cmd_version(void);

#endif /* LLMKIT_H */
