/* plugins.c - stdio json-rpc conversation plugins (docs/plugins.md).
   a plugin is an mcp-shaped child process: full initialize handshake,
   no tools/list (its tools never join the model listing). the engine
   sends `llmkit/`-prefixed events; a request event's reply text decides
   - empty string = pass, non-empty = deny/stop. a missing handler
   (json-rpc -32601) is an implicit pass, so a plugin implements only
   the events it cares about. transport framing mirrors mcp.c's stdio
   client: one json message per line, CR dropped, strict utf-8. */
#include "llmkit.h"
#include "crash_report.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void plugin_on_line(void *ctx, char *line) {
    plugin_t *p = ctx;
    cJSON *t = jsonl_parse_line(line);
    free(line);
    if (!t) return;
    /* only responses (id + result/error) are enqueued; notifications
       and server-to-client requests are dropped */
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(t, "id");
    const cJSON *res = cJSON_GetObjectItemCaseSensitive(t, "result");
    const cJSON *err = cJSON_GetObjectItemCaseSensitive(t, "error");
    if ((res || err) && id && !cJSON_IsNull(id))
        queue_push(p->q, t);
    else
        cJSON_Delete(t);
}

static void *plugin_reader_thread(void *arg) {
    plugin_t *p = arg;
    jsonl_pusher_t push;
    jsonl_pusher_init(&push, plugin_on_line, p);
    char bbuf[8192];
    for (;;) {
        ssize_t n = read(p->sp.from_fd, bbuf, sizeof bbuf);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        if (jsonl_feed(&push, bbuf, (size_t)n) != 0) break;
    }
    jsonl_pusher_free(&push);
    spawn_wait(&p->sp);
    p->dead = true;
    /* queue_close is this thread's last touch of p and p->q: the free
       path waits for it before freeing (kill + queue_wait_closed) */
    queue_close(p->q);
    return NULL;
}

static cJSON *plugin_rpc_make(plugin_t *p, const char *method,
                              cJSON *params) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "jsonrpc", "2.0");
    cJSON_AddNumberToObject(r, "id", (double)++p->next_id);
    cJSON_AddStringToObject(r, "method", method);
    cJSON_AddItemToObject(r, "params", params ? params
                                              : cJSON_CreateObject());
    return r;
}

/* a json-rpc response tree -> the reply's result (owned) or err (1).
   *rpc_code takes the json-rpc error code when one came. the message
   tree is consumed */
static int plugin_take_reply(cJSON *msg, cJSON **reply, long *rpc_code,
                             char *err, size_t errsz) {
    const cJSON *e = cJSON_GetObjectItemCaseSensitive(msg, "error");
    if (e) {
        const cJSON *c = cJSON_GetObjectItemCaseSensitive(e, "code");
        const char *m = rec_str(e, "message");
        if (rpc_code && cJSON_IsNumber(c)) *rpc_code = (long)c->valuedouble;
        snprintf(err, errsz, "%s",
                 m ? m : "json-rpc error from plugin");
        cJSON_Delete(msg);
        return 1;
    }
    const cJSON *res = cJSON_GetObjectItemCaseSensitive(msg, "result");
    *reply = res ? cJSON_Duplicate(res, 1) : cJSON_CreateObject();
    cJSON_Delete(msg);
    return 0;
}

/* one request round trip: 0 ok (reply owned), 1 failed (err; rpc_code
   filled when the plugin answered a json-rpc error), 2 timeout */
static int plugin_rpc(plugin_t *p, cJSON *req, cJSON **reply,
                      long *rpc_code, char *err, size_t errsz) {
    if (rpc_code) *rpc_code = 0;
    if (p->dead) {
        snprintf(err, errsz, "plugin died");
        return 1;
    }
    char *line = cJSON_PrintUnformatted(req);
    if (!line) {
        snprintf(err, errsz, "out of memory");
        return 1;
    }
    size_t len = strlen(line);
    if (write_all(p->sp.to_fd, line, len) ||
        write_all(p->sp.to_fd, "\n", 1)) {
        cJSON_free(line);
        p->dead = true;
        snprintf(err, errsz, "cannot write to plugin");
        return 1;
    }
    cJSON_free(line);
    double reqid = rec_num(req, "id", 0);
    /* the per-round-trip bound: the plugins_t owner copies its
       --plugin-timeout onto p at add time; <0 = no timeout */
    double timeout = p->timeout;
    bool no_to = timeout < 0;
    double deadline =
        mono_now() + (no_to ? 0.0 : (timeout > 0 ? timeout : 30.0));
    for (;;) {
        double left = no_to ? 1.0 : deadline - mono_now();
        if (left <= 0) {
            snprintf(err, errsz, "plugin timed out");
            return 2;
        }
        cJSON *t = queue_pop_timeout(p->q, left);
        if (!t) {
            if (p->dead) {
                snprintf(err, errsz, "plugin died");
                return 1;
            }
            if (no_to && g_stop_flag) { /* ctrl-c ends the wait in order */
                snprintf(err, errsz, "plugin interrupted");
                return 1;
            }
            continue; /* spurious wakeup: recompute the deadline */
        }
        if (rec_num(t, "id", -1) == reqid)
            return plugin_take_reply(t, reply, rpc_code, err, errsz);
        cJSON_Delete(t); /* stale response */
    }
}

plugins_t *plugins_new(double timeout, bool deny_default) {
    plugins_t *pl = calloc(1, sizeof *pl);
    pl->timeout = timeout;
    pl->deny_default = deny_default;
    return pl;
}

void plugins_add(plugins_t *pl, const char *cmd) {
    if (pl->n == pl->cap) {
        pl->cap = pl->cap ? pl->cap * 2 : 4;
        pl->v = realloc(pl->v, pl->cap * sizeof *pl->v);
    }
    plugin_t *p = &pl->v[pl->n++];
    memset(p, 0, sizeof *p);
    p->cmd = strdup(cmd);
    p->timeout = pl->timeout;
}

void plugins_free(plugins_t *pl) {
    if (!pl) return;
    for (size_t i = 0; i < pl->n; i++) {
        plugin_t *p = &pl->v[i];
        if (p->have_reader) {
            /* kill the child (EOF for the reader), then wait until the
               reader closed the queue: after that it touches nothing we
               free here */
            spawn_kill(&p->sp);
            queue_wait_closed(p->q);
        }
        free(p->cmd);
        if (p->q) queue_free(p->q);
    }
    free(pl->v);
    free(pl);
}

/* spawn + initialize handshake. the initialize negotiation mirrors
   mcp.c's client: protocolRevision echo, capabilities, clientInfo */
int plugins_connect(plugins_t *pl, char *err, size_t errsz) {
    if (!pl) return 0;
    for (size_t i = 0; i < pl->n; i++) {
        plugin_t *p = &pl->v[i];
        if (spawn_shell(p->cmd, &p->sp)) {
            snprintf(err, errsz, "cannot spawn '%s'", p->cmd);
            return 1;
        }
        p->q = queue_new();
        if (thread_start_detached(plugin_reader_thread, p) != 0) {
            snprintf(err, errsz, "cannot start reader for '%s'", p->cmd);
            return 1;
        }
        p->have_reader = true;
        cJSON *params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "protocolVersion", "2025-11-25");
        cJSON_AddItemToObject(params, "capabilities", cJSON_CreateObject());
        cJSON *ci = cJSON_CreateObject();
        cJSON_AddStringToObject(ci, "name", "llmkit");
        cJSON_AddStringToObject(ci, "version", LLMKIT_VERSION);
        cJSON_AddItemToObject(params, "clientInfo", ci);
        cJSON *req = plugin_rpc_make(p, "initialize", params);
        cJSON *reply = NULL;
        long code = 0;
        int rc = plugin_rpc(p, req, &reply, &code, err, errsz);
        cJSON_Delete(req);
        if (rc) {
            p->dead = true;
            return 1;
        }
        cJSON_Delete(reply);
        /* the initialized notification: no reply expected */
        cJSON *note = cJSON_CreateObject();
        cJSON_AddStringToObject(note, "jsonrpc", "2.0");
        cJSON_AddStringToObject(note, "method", "notifications/initialized");
        char *nl = cJSON_PrintUnformatted(note);
        cJSON_Delete(note);
        if (nl) {
            if (write_all(p->sp.to_fd, nl, strlen(nl)) ||
                write_all(p->sp.to_fd, "\n", 1))
                p->dead = true;
            cJSON_free(nl);
        }
        if (p->dead) {
            snprintf(err, errsz, "cannot write to plugin '%s'", p->cmd);
            return 1;
        }
    }
    return 0;
}

bool plugins_any(const plugins_t *pl) {
    if (!pl) return false;
    for (size_t i = 0; i < pl->n; i++)
        if (!pl->v[i].dead) return true;
    return false;
}

/* fire-and-forget: no id, no wait. a dead or slow plugin costs one
   write attempt (its stderr is the log channel, stdout stays json) */
void plugins_notify(plugins_t *pl, const char *method, cJSON *params) {
    if (!pl) {
        cJSON_Delete(params);
        return;
    }
    for (size_t i = 0; i < pl->n; i++) {
        plugin_t *p = &pl->v[i];
        if (p->dead) continue;
        cJSON *note = cJSON_CreateObject();
        cJSON_AddStringToObject(note, "jsonrpc", "2.0");
        cJSON_AddStringToObject(note, "method", method);
        cJSON_AddItemToObject(note, "params",
                              params ? cJSON_Duplicate(params, 1)
                                     : cJSON_CreateObject());
        char *nl = cJSON_PrintUnformatted(note);
        cJSON_Delete(note);
        if (!nl) continue;
        if (write_all(p->sp.to_fd, nl, strlen(nl)) ||
            write_all(p->sp.to_fd, "\n", 1))
            p->dead = true;
        cJSON_free(nl);
    }
    cJSON_Delete(params);
}

/* the reply text of one request event: a bare string, {text}, or an
   mcp content array of text blocks all collapse to text. "" = pass */
static void plugin_reply_text(const cJSON *result, buf_t *out) {
    if (cJSON_IsString(result)) {
        buf_append_str(out, result->valuestring);
        return;
    }
    if (cJSON_IsObject(result)) {
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(result, "text");
        if (cJSON_IsString(t)) {
            buf_append_str(out, t->valuestring);
            return;
        }
        const cJSON *content =
            cJSON_GetObjectItemCaseSensitive(result, "content");
        if (cJSON_IsArray(content)) {
            bool first = true;
            for (const cJSON *b = content->child; b; b = b->next) {
                const char *ty = rec_str(b, "type");
                const char *tx = rec_str(b, "text");
                if (!ty || strcmp(ty, "text") || !tx) continue;
                if (!first) buf_append_byte(out, '\n');
                buf_append_str(out, tx);
                first = false;
            }
        }
    }
}

/* one plugin's verdict on a request event. 0 = pass, 1 = deny (text_out
   holds the reason), 2 = transport failure (err holds a description;
   the caller applies deny_default) */
static int plugin_verdict(plugins_t *pl, plugin_t *p, const char *method,
                          cJSON *params, buf_t *text_out, char *err,
                          size_t errsz) {
    (void)pl;
    buf_clear(text_out);
    cJSON *req = plugin_rpc_make(p, method, params);
    cJSON *reply = NULL;
    long code = 0;
    int rc = plugin_rpc(p, req, &reply, &code, err, errsz);
    cJSON_Delete(req);
    if (rc == 2) { /* timeout: a late answer stays unmatched in the queue */
        buf_clear(text_out);
        return 2;
    }
    if (rc == 1) {
        if (code == -32601) return 0; /* no handler: implicit pass */
        buf_clear(text_out);
        return 2;
    }
    plugin_reply_text(reply, text_out);
    cJSON_Delete(reply);
    return text_out->len ? 1 : 0;
}

int plugins_request(plugins_t *pl, const char *method, cJSON *params,
                    buf_t *text_out) {
    if (!pl) {
        cJSON_Delete(params);
        return 0;
    }
    buf_clear(text_out);
    for (size_t i = 0; i < pl->n; i++) {
        plugin_t *p = &pl->v[i];
        if (p->dead) {
            if (pl->deny_default) {
                buf_clear(text_out);
                buf_appendf(text_out, "plugin '%s' is not running", p->cmd);
                goto deny;
            }
            continue;
        }
        char err[256] = "";
        cJSON *args = params ? cJSON_Duplicate(params, 1) : NULL;
        int v = plugin_verdict(pl, p, method, args, text_out, err,
                               sizeof err);
        if (v == 1) goto deny; /* deny: short-circuit */
        if (v == 2) {          /* failure: the configured default */
            if (pl->deny_default) {
                buf_clear(text_out);
                buf_appendf(text_out, "plugin '%s' failed on %s", p->cmd,
                            method);
                goto deny;
            }
            buf_clear(text_out);
        }
        /* pass: keep asking the next plugin */
    }
    cJSON_Delete(params);
    return 0;
deny:
    cJSON_Delete(params);
    return 1;
}
