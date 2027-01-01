#include "internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

/* process_exec runs a command line through the shell and waits 2min;
     process_status reports on a pid it spawned - or, minus the output,
     on any other pid in the os; process_wait blocks on one until it
     exits or a timeout passes; process_send_signal delivers a signal
     and, when the child dies within 5s, answers the same full report
     instead of a bare confirmation. Every process owns one
    record for the lifetime of the server: the pid, the exit code once
    reaped, and the output. stdout and stderr arrive on two pipes and
    land in two separate per-process temp files, <stem>.stdout and
    <stem>.stderr (the two streams stay
    distinguishable by file; a line's true writer is only known
    for whole lines - one write() spanning both streams cannot happen,
    but partial-line interleave at the boundary is accepted), plus the
    merged <stem>.both in true arrival order; a detached
    reader stamps each line "HH:MM:SS: ", appends it to the stream's
    temp file and to the merged file, and rotates
    a five-line tail. On posix a plain single command with no shell
   syntax, whose first word resolves to an executable file, is
   executed directly (execvp) with no temp script and no repeat
   line; everything else goes through the shell script as before.
   The reply quotes the last line only (cut at 150 bytes, utf-8
   safe, with a note) and points at the PID:<pid>:stdout and
   PID:<pid>:stderr pseudo-paths: file_read and files_search resolve
   them to the temp files (bare PID:<pid> is a merged snapshot). */

#define BM_PROC_WAIT_MS 120000 /* process_exec completion wait */
#define BM_PROC_WAIT_MAX_S 600 /* process_wait timeout ceiling, seconds */
#define BM_PROC_TAIL 5         /* last lines kept, oldest first */
#define BM_PROC_QUOTE 150      /* bytes of a quoted line before a cut */
#define BM_PROC_LINE_CAP 65536 /* one line's byte cap (newline floods) */

/* the process_exec completion wait in seconds: BM_PROC_WAIT_MS, or
   LLMKIT_EXEC_WAIT_MS (milliseconds) when it parses in 100..600000 */
static double exec_wait_s(void) {
    const char *e = getenv("LLMKIT_EXEC_WAIT_MS");
    if (e) {
        char *end = NULL;
        long v = strtol(e, &end, 10);
        if (end && *end == '\0' && v >= 100 && v <= 600000)
            return v / 1000.0;
    }
    return BM_PROC_WAIT_MS / 1000.0;
}

typedef struct proc_rec {
    struct proc_rec *next;
    long pid;
    bool exited;               /* reaped; exit_code is valid */
    int exit_code;
    double t_start;            /* mono clock at spawn, for the duration */
    double t_end;              /* mono clock at reap, when exited */
    bool eof;                  /* reader drained both pipes */
    unsigned long long nlines_out; /* lines in the .stdout temp file */
    unsigned long long nlines_err; /* lines in the .stderr temp file */
    unsigned long long nlines; /* nlines_out + nlines_err, both temp files */
    char *tail[BM_PROC_TAIL];  /* the last lines, oldest first */
    int ntail;
    char *out_path;            /* the temp file with stdout */
    char *err_path;            /* the temp file with stderr */
    char *both_path;           /* the temp file with both streams
                                  interleaved in arrival order */
    char *script_path;         /* the temp script the cmdline lives in;
                                  NULL when the cmdline runs directly */
    char **exec_argv;          /* NULL-terminated argv for direct exec
                                  (posix only), freed right after spawn */
    FILE *out;                 /* reader-owned while the reader lives */
    FILE *err;                 /* same, for stderr */
    FILE *both;                /* same, merged arrival-order stream */
    int out_fd;                /* the stdout pipe, reader-owned */
    int err_fd;                /* the stderr pipe, reader-owned */
    pthread_mutex_t m;         /* guards the fields the reader fills */
#ifdef _WIN32
    void *hproc; /* HANDLE; kept for the entry's lifetime */
    void *hjob; /* HANDLE; the job holding the whole child tree, or NULL
                   when job objects are unavailable */
    void *out_r; /* HANDLE, stdout read end; reader-owned */
    void *err_r; /* HANDLE, stderr read end; reader-owned */
#endif
} proc_rec_t;

static proc_rec_t *g_procs; /* every process this server spawned */

/* wall clock HH:MM:SS, the timestamp half of the line prefix */
static void hms_now(char out[9]) {
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    if (!tm) {
        snprintf(out, 9, "00:00:00");
        return;
    }
    snprintf(out, 9, "%02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec);
}

/* stamp one output line and record it: temp file, merged file, counter,
   tail. the stream file and the merged file get the same stamped line,
   in the same lock, so the merged order is the true arrival order */
static void proc_emit(proc_rec_t *p, FILE *f, const char *s,
                       size_t n) {
    char ts[9];
    hms_now(ts);
    buf_t ln;
    buf_init(&ln);
    buf_appendf(&ln, "%s: ", ts);
    for (size_t i = 0; i < n; i++) /* NUL bytes would cut the json reply */
        buf_append_byte(&ln, s[i] ? s[i] : '?');
    pthread_mutex_lock(&p->m);
    if (f) {
        fwrite(ln.data, 1, ln.len, f);
        fputc('\n', f);
        fflush(f); /* live readers must see each line */
    }
    if (p->both) {
        fwrite(ln.data, 1, ln.len, p->both);
        fputc('\n', p->both);
        fflush(p->both);
    }
    if (p->ntail == BM_PROC_TAIL) {
        free(p->tail[0]);
        memmove(p->tail, p->tail + 1, sizeof(char *) * (BM_PROC_TAIL - 1));
        p->ntail--;
    }
    p->tail[p->ntail++] = buf_steal(&ln, NULL);
    p->nlines++;
    if (f == p->err) p->nlines_err++;
    else p->nlines_out++;
    pthread_mutex_unlock(&p->m);
}

/* first writer of the exit code wins (reader thread vs proc_reap) */
static void proc_set_exit(proc_rec_t *p, int code) {
    pthread_mutex_lock(&p->m);
    if (!p->exited) {
        p->exited = true;
        p->exit_code = code;
        p->t_end = mono_now();
    }
    pthread_mutex_unlock(&p->m);
}

#ifndef _WIN32
/* wait status to exit code, shell convention for the signaled case */
static int wait_code(int st) {
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return 1; /* unreachable in practice, kept total */
}
#endif

#ifndef _WIN32
/* read one chunk from fd, emit the complete lines in it, keep the tail
   partial in pend. ONE read per call: the poll loop re-arms both fds
   between reads, so the two streams interleave in true arrival order
   in the merged file - draining a pipe dry here would serialize them.
   the caller decides, on eof, when the fd is spent */
static size_t proc_drain(proc_rec_t *p, int fd, FILE *f, buf_t *pend) {
    char chunk[8192];
    ssize_t n = read(fd, chunk, sizeof chunk);
    if (n < 0 && errno == EINTR) n = 0;
    if (n <= 0) return 0;
    {
        size_t start = 0;
        for (size_t i = 0; i < (size_t)n; i++) {
            if (chunk[i] != '\n') continue;
            size_t len = i - start;
            if (len && chunk[start + len - 1] == '\r') len--;
            if (pend->len) { /* a partial line from an earlier pass */
                buf_append(pend, chunk + start, len);
                proc_emit(p, f, pend->data, pend->len);
                pend->len = 0;
            } else {
                proc_emit(p, f, chunk + start, len);
            }
            start = i + 1;
        }
        buf_append(pend, chunk + start, (size_t)n - start);
        while (pend->len > BM_PROC_LINE_CAP) { /* a flood without newlines */
            proc_emit(p, f, pend->data, BM_PROC_LINE_CAP);
            size_t keep = pend->len - BM_PROC_LINE_CAP;
            memmove(pend->data, pend->data + BM_PROC_LINE_CAP, keep);
            pend->len = keep;
            pend->data[keep] = '\0';
            }
            }
            return (size_t)n;
            }

/* detached: drain both pipes, one annotated line per newline, stdout
   and stderr each into their own temp file. the process is reaped
   here too once its output ends, so no zombie survives even when it
   is never queried again */
static void *proc_reader(void *arg) {
    proc_rec_t *p = arg;
    buf_t pend_out, pend_err; /* the lines currently arriving */
    buf_init(&pend_out);
    buf_init(&pend_err);
    struct pollfd fds[2] = { { p->out_fd, POLLIN, 0 },
                             { p->err_fd, POLLIN, 0 } };
    bool open_out = true, open_err = true;
    while (open_out || open_err) {
        int r = poll(fds, 2, -1);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (open_out && (fds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            size_t got = proc_drain(p, p->out_fd, p->out, &pend_out);
            /* eof: poll says hangup/error and no bytes came: the write
               end is closed and the pipe is dry. never probe with a
               read: between FIONREAD and the read a new byte may land
               and get swallowed */
            if (got == 0 && (fds[0].revents & (POLLHUP | POLLERR))) {
                close(p->out_fd);
                p->out_fd = -1;
                open_out = false;
                fds[0].fd = -1;
            }
        }
        if (open_err && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            size_t got = proc_drain(p, p->err_fd, p->err, &pend_err);
            if (got == 0 && (fds[1].revents & (POLLHUP | POLLERR))) {
                close(p->err_fd);
                p->err_fd = -1;
                open_err = false;
                fds[1].fd = -1;
            }
        }
    }
    if (pend_out.len) { /* final lines without their newline */
        if (pend_out.data[pend_out.len - 1] == '\r') pend_out.len--;
        proc_emit(p, p->out, pend_out.data, pend_out.len);
    }
    if (pend_err.len) {
        if (pend_err.data[pend_err.len - 1] == '\r') pend_err.len--;
        proc_emit(p, p->err, pend_err.data, pend_err.len);
    }
    buf_free(&pend_out);
    buf_free(&pend_err);
    if (p->out_fd >= 0) close(p->out_fd);
    if (p->err_fd >= 0) close(p->err_fd);
    p->out_fd = -1;
    p->err_fd = -1;
#else
/* drain one pipe's buffered bytes, emitting one annotated line per
   newline; stops when the read fails or the pipe is empty. the caller
   decides, on eof, when the handle is spent */
static void proc_drainw(proc_rec_t *p, HANDLE h, FILE *f,
                        buf_t *pend) {
    char chunk[8192];
    DWORD n;
    for (;;) {
        if (!ReadFile(h, chunk, sizeof chunk, &n, NULL) || n == 0) return;
        size_t start = 0;
        for (size_t i = 0; i < (size_t)n; i++) {
            if (chunk[i] != '\n') continue;
            size_t len = i - start;
            if (len && chunk[start + len - 1] == '\r') len--;
            if (pend->len) { /* a partial line from an earlier pass */
                buf_append(pend, chunk + start, len);
                proc_emit(p, f, pend->data, pend->len);
                pend->len = 0;
            } else {
                proc_emit(p, f, chunk + start, len);
            }
            start = i + 1;
        }
        buf_append(pend, chunk + start, (size_t)n - start);
        while (pend->len > BM_PROC_LINE_CAP) { /* a flood without newlines */
            proc_emit(p, f, pend->data, BM_PROC_LINE_CAP);
            size_t keep = pend->len - BM_PROC_LINE_CAP;
            memmove(pend->data, pend->data + BM_PROC_LINE_CAP, keep);
            pend->len = keep;
            pend->data[keep] = '\0';
        }
    }
}

/* detached: drain both pipes, one annotated line per newline, stdout
   and stderr each into their own temp file. the process is reaped
   here too once its output ends, so no zombie survives even when it
   is never queried again */
static void *proc_reader(void *arg) {
    proc_rec_t *p = arg;
    HANDLE h[2] = { (HANDLE)p->out_r, (HANDLE)p->err_r };
    FILE *f[2] = { p->out, p->err };
    buf_t pend[2];
    buf_init(&pend[0]);
    buf_init(&pend[1]);
    int open = 2;
    while (open > 0) {
        DWORD w = WaitForMultipleObjects((DWORD)open, h, FALSE, INFINITE);
        if (w >= WAIT_OBJECT_0 + (DWORD)open) break; /* incl. WAIT_FAILED */
        int i = (int)(w - WAIT_OBJECT_0);
        proc_drainw(p, h[i], f[i], &pend[i]);
        /* a read yielding nothing means the write end is closed and the
           pipe holds no data: the handle is spent; flush its partial
           line now, its stream ends here */
        DWORD got = 0;
        char b;
        if (!ReadFile(h[i], &b, 1, &got, NULL) || got == 0) {
            CloseHandle(h[i]);
            if (pend[i].len) {
                if (pend[i].data[pend[i].len - 1] == '\r') pend[i].len--;
                proc_emit(p, f[i], pend[i].data, pend[i].len);
            }
            buf_free(&pend[i]);
            if (--open > 0) { /* swap the last one into the freed slot */
                h[i] = h[open];
                f[i] = f[open];
                pend[i] = pend[open];
            }
        }
    }
    for (int i = 0; i < open; i++) {
        if (pend[i].len) { /* final lines without their newline */
            if (pend[i].data[pend[i].len - 1] == '\r') pend[i].len--;
            proc_emit(p, f[i], pend[i].data, pend[i].len);
        }
        buf_free(&pend[i]);
    }
#endif
    if (p->out) {
        fclose(p->out);
        p->out = NULL;
    }
    if (p->err) {
        fclose(p->err);
        p->err = NULL;
    }
    if (p->both) {
        fclose(p->both);
        p->both = NULL;
    }
#ifdef _WIN32
    if (p->hproc) {
        DWORD code = 0;
        if (WaitForSingleObject((HANDLE)p->hproc, INFINITE) == WAIT_OBJECT_0 &&
            GetExitCodeProcess((HANDLE)p->hproc, &code))
            proc_set_exit(p, (int)code);
    }
#else
    {
        int st = 0;
        if (waitpid((pid_t)p->pid, &st, 0) == (pid_t)p->pid)
            proc_set_exit(p, wait_code(st));
    }
#endif
    pthread_mutex_lock(&p->m);
    p->eof = true;
    pthread_mutex_unlock(&p->m);
    return NULL;
}

/* one stem per process, holding the annotated output in two files,
   <stem>.stdout and <stem>.stderr; the reply names them once more is
   there than the quoted head and tail */
static bool proc_mktemp_pair(char *opath, size_t osz, FILE **of,
                             char *epath, size_t esz, FILE **ef) {
    *of = NULL;
    *ef = NULL;
#ifdef _WIN32
    static unsigned seq;
    char dir[264];
    DWORD dn = GetTempPathA(sizeof dir, dir);
    if (!dn || dn >= sizeof dir) return false;
    for (int i = 0; i < 4096; i++) {
        char stem[280];
        if (snprintf(stem, sizeof stem, "%sllmkit-proc-%lu-%u", dir,
                     (unsigned long)GetCurrentProcessId(), ++seq) >=
            (int)sizeof stem)
            return false;
        if (snprintf(opath, osz, "%s.stdout", stem) >= (int)osz ||
            snprintf(epath, esz, "%s.stderr", stem) >= (int)esz)
            return false;
        HANDLE ho = CreateFileA(opath, GENERIC_WRITE, FILE_SHARE_READ,
                                NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                                NULL);
        if (ho == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            if (e == ERROR_FILE_EXISTS || e == ERROR_ACCESS_DENIED) continue;
            return false;
        }
        HANDLE he = CreateFileA(epath, GENERIC_WRITE, FILE_SHARE_READ,
                                NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                                NULL);
        if (he == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            CloseHandle(ho);
            DeleteFileA(opath);
            if (e == ERROR_FILE_EXISTS || e == ERROR_ACCESS_DENIED) continue;
            return false;
        }
        int fdo = _open_osfhandle((intptr_t)ho, _O_BINARY | _O_NOINHERIT);
        int fde = _open_osfhandle((intptr_t)he, _O_BINARY | _O_NOINHERIT);
        if (fdo < 0 || fde < 0) {
            if (fdo >= 0) close(fdo);
            else CloseHandle(ho);
            if (fde >= 0) close(fde);
            else CloseHandle(he);
            DeleteFileA(opath);
            DeleteFileA(epath);
            return false;
        }
        *of = fdopen(fdo, "wb");
        *ef = fdopen(fde, "wb");
        if (!*of || !*ef) {
            if (*of) fclose(*of);
            else close(fdo);
            if (*ef) fclose(*ef);
            else close(fde);
            *of = NULL;
            *ef = NULL;
            DeleteFileA(opath);
            DeleteFileA(epath);
            return false;
        }
        return true;
    }
    return false;
#else
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    char stem[BM_PATH_MAX];
    if (snprintf(stem, sizeof stem, "%s/llmkit-proc-XXXXXX", dir) >=
            (int)sizeof stem &&
        snprintf(stem, sizeof stem, "/tmp/llmkit-proc-XXXXXX") >=
            (int)sizeof stem)
        return false; /* an overlong TMPDIR falls back, then gives up */
    int fd = mkstemp(stem);
    if (fd < 0) return false;
    close(fd);
    remove(stem); /* only the two suffix files are kept */
    if (snprintf(opath, osz, "%s.stdout", stem) >= (int)osz ||
        snprintf(epath, esz, "%s.stderr", stem) >= (int)esz)
        return false;
    int fdo = open(opath, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fdo < 0) return false;
    int fde = open(epath, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fde < 0) {
        close(fdo);
        remove(opath);
        return false;
    }
    *of = fdopen(fdo, "wb");
    *ef = fdopen(fde, "wb");
    if (!*of || !*ef) {
        if (*of) fclose(*of);
        else close(fdo);
        if (*ef) fclose(*ef);
        else close(fde);
        *of = NULL;
        *ef = NULL;
        remove(opath);
        remove(epath);
        return false;
    }
    return true;
    #endif
    }

    /* the merged arrival-order file <stem>.both next to the stream pair;
    optional: a failure leaves *bf NULL and the merged pseudo-path falls
    back to rebuilding the snapshot from the two stream files */
    static void proc_open_both(const char *opath, char *bpath, size_t bsz,
                           FILE **bf) {
    *bf = NULL;
    size_t len = strlen(opath); /* .../<stem>.stdout */
    if (len < 8 || strcmp(opath + len - 7, ".stdout")) return;
    if (snprintf(bpath, bsz, "%.*s.both", (int)(len - 7), opath) >=
        (int)bsz)
        return;
    #ifdef _WIN32
    HANDLE hb = CreateFileA(bpath, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hb == INVALID_HANDLE_VALUE) return;
    int fdb = _open_osfhandle((intptr_t)hb, _O_BINARY | _O_NOINHERIT);
    if (fdb < 0) {
        CloseHandle(hb);
        return;
    }
    *bf = fdopen(fdb, "wb");
    if (!*bf) {
        close(fdb);
        DeleteFileA(bpath);
    }
    #else
    int fdb = open(bpath, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fdb < 0) return;
    *bf = fdopen(fdb, "wb");
    if (!*bf) {
        close(fdb);
        remove(bpath);
    }
    #endif
    }

#ifndef _WIN32
/* whether the cmdline carries shell syntax: quotes, pipes,
   redirection, expansion, globbing, comments, leading assignment or
   newline-separated commands. false means "a single command with
   arguments, safe characters only" - the caller still has to find
   the executable before running it without the shell. conservative:
   when in doubt, use the shell */
static bool proc_needs_shell(const char *s) {
    if (!*s) return true;
    bool word_start = true;
    for (const char *c = s; *c; c++) {
        if (*c == ' ' || *c == '\t') {
            word_start = true;
            continue;
        }
        if (strchr("|&;<>()$`\\\"'~#\n", *c)) return true;
        if (word_start) {
            /* a leading assignment or a glob means shell */
            const char *w = c;
            bool glob = false, sep = false;
            if (*w == '~') return true;
            for (; *w && *w != ' ' && *w != '\t'; w++) {
                if (strchr("*?[", *w)) glob = true;
                if (*w == '=' && !sep) return true;
                if (strchr("/.-", *w)) sep = true;
            }
            if (glob) return true;
        }
        word_start = false;
    }
    return false;
}

/* resolve argv[0] to an executable file, the way a shell's PATH
   lookup does: a name with a separator is taken as a path, a bare
   name is searched in PATH (each candidate checked with access(X_OK),
   so a directory or a non-executable is skipped). posix only, and
   the reason the direct path is reliable: a shell builtin (exit, cd,
   test on some systems, echo where no binary exists) has no
   executable and lands in the shell. returns a malloc'd path, NULL
   when nothing executable is found */
static char *proc_resolve_exec(const char *name) {
    if (!*name) return NULL;
    if (strchr(name, '/')) {
        char *r = strdup(name);
        if (r && BM_ACCESS(r, X_OK) != 0) {
            free(r);
            return NULL;
        }
        return r;
    }
    const char *path = getenv("PATH");
    if (!path) path = "/usr/bin:/bin";
    char *full = malloc(strlen(path) + strlen(name) + 2);
    if (!full) return NULL;
    const char *seg = path;
    for (;;) {
        const char *colon = strchr(seg, ':');
        size_t slen = colon ? (size_t)(colon - seg) : strlen(seg);
        if (!slen) { /* an empty PATH segment means the cwd */
            if (snprintf(full, strlen(path) + strlen(name) + 2, "./%s",
                         name) > 0 &&
                BM_ACCESS(full, X_OK) == 0)
                return full;
        } else {
            memcpy(full, seg, slen);
            full[slen] = '/';
            memcpy(full + slen + 1, name, strlen(name) + 1);
            if (BM_ACCESS(full, X_OK) == 0) return full;
        }
        if (!colon) break;
        seg = colon + 1;
    }
    free(full);
    return NULL;
}
#endif

/* free a NULL-terminated argv array */
static void proc_free_argv(char **argv) {
    if (!argv) return;
    for (int i = 0; argv[i]; i++) free(argv[i]);
    free(argv);
}

/* split a plain cmdline into words: separators are runs of spaces,
   tabs and newlines, nothing else is special (the caller has already
   established there is no quote, escape, expansion or glob in it, so
   the words come out exactly as a shell would split them). returns
   argc, or -1 on out of memory. always NULL-terminated */
#ifndef _WIN32
static int proc_split_args(const char *s, char ***out) {
    char **argv = NULL;
    int n = 0, cap = 0;
    while (*s) {
        while (*s == ' ' || *s == '\t' || *s == '\n') s++;
        if (!*s) break;
        if (n + 1 >= cap) {
            int ncap = cap ? cap * 2 : 8;
            char **na = realloc(argv, ncap * sizeof *na);
            if (!na) {
                if (argv) argv[n] = NULL;
                proc_free_argv(argv);
                return -1;
            }
            argv = na;
            cap = ncap;
        }
        const char *start = s;
        while (*s && *s != ' ' && *s != '\t' && *s != '\n') s++;
        char *word = malloc((size_t)(s - start) + 1);
        if (!word) {
            argv[n] = NULL;
            proc_free_argv(argv);
            return -1;
        }
        memcpy(word, start, (size_t)(s - start));
        word[s - start] = '\0';
        argv[n++] = word;
    }
    if (n + 1 > cap) {
        char **na = realloc(argv, (n + 1) * sizeof *na);
        if (!na) {
            argv[n] = NULL;
            proc_free_argv(argv);
            return -1;
        }
        argv = na;
    }
    argv[n] = NULL;
    *out = argv;
    return n;
}
#endif /* !_WIN32 */

#ifdef _WIN32

/* powershell -File <script>, stdin on NUL, stdout and stderr on two
   pipes so the streams stay distinguishable */
static int proc_spawn(const char *cmdline, proc_rec_t *p) {
    (void)cmdline; /* windows runs the script below, not the line */
    p->hproc = NULL;
    p->out_fd = -1;
    p->err_fd = -1;
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof sa;
    sa.lpSecurityDescriptor = NULL;
    sa.bInheritHandle = TRUE;
    HANDLE out_r = NULL, out_w = NULL, err_r = NULL, err_w = NULL;
    HANDLE in_r = CreateFileA("NUL", GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              OPEN_EXISTING, 0, NULL);
    if (in_r == INVALID_HANDLE_VALUE ||
        !CreatePipe(&out_r, &out_w, &sa, 0) ||
        !CreatePipe(&err_r, &err_w, &sa, 0)) {
        if (in_r != INVALID_HANDLE_VALUE) CloseHandle(in_r);
        if (out_r) CloseHandle(out_r);
        if (out_w) CloseHandle(out_w);
        if (err_r) CloseHandle(err_r);
        if (err_w) CloseHandle(err_w);
        return -1;
    }
    fflush(NULL);
    wchar_t wcl[BM_PATH_MAX];
    if (MultiByteToWideChar(CP_UTF8, 0, p->script_path, -1, wcl,
                            (int)(sizeof wcl / sizeof *wcl)) == 0) {
        CloseHandle(in_r);
        CloseHandle(out_r);
        CloseHandle(out_w);
        CloseHandle(err_r);
        CloseHandle(err_w);
        return -1;
    }
    wchar_t cmd[4096];
    /* powershell runs the temp script directly: no cmd /c, no
       quote-stripping workaround */
    _snwprintf(cmd, 4096,
               L"\"%%SystemRoot%%\\System32\\WindowsPowerShell\\v1.0\\"
               L"powershell.exe\" -NoProfile -NonInteractive "
               L"-ExecutionPolicy Bypass -File \"%ls\"",
               wcl);

    STARTUPINFOEXW si;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_r;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError = err_w;
    SIZE_T asz = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
    si.lpAttributeList = HeapAlloc(GetProcessHeap(), 0, asz);
    HANDLE inherit[3] = { in_r, out_w, err_w };
    BOOL ok = si.lpAttributeList &&
              InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0,
                                                &asz) &&
              UpdateProcThreadAttribute(
                  si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                  inherit, sizeof inherit, NULL, NULL);
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    if (ok)
        ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE,
                            EXTENDED_STARTUPINFO_PRESENT |
                                CREATE_NEW_PROCESS_GROUP, NULL, NULL,
                            &si.StartupInfo, &pi);
    if (si.lpAttributeList) {
        DeleteProcThreadAttributeList(si.lpAttributeList);
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    }
    CloseHandle(in_r); /* child ends: owned by the child now */
    CloseHandle(out_w);
    CloseHandle(err_w);
    if (!ok) {
        CloseHandle(out_r);
        CloseHandle(err_r);
        return -1;
    }
    CloseHandle(pi.hThread);
    p->hproc = pi.hProcess; /* the failure paths below leave the child to
                               the caller's kill-and-wipe cleanup */
    /* a job holds the child's whole tree: on this server's exit, or on
       an explicit kill, the grandchildren die with the shell instead
       of surviving it as orphans. best-effort: a job-less child still
       works, only without tree kill */
    HANDLE hj = CreateJobObjectW(NULL, NULL);
    if (hj) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        memset(&jeli, 0, sizeof jeli);
        jeli.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
            JOB_OBJECT_LIMIT_BREAKAWAY_OK; /* a child may opt out with
                                              CREATE_BREAKAWAY_FROM_JOB */
        if (SetInformationJobObject(hj, JobObjectExtendedLimitInformation,
                                    &jeli, sizeof jeli) &&
            AssignProcessToJobObject(hj, pi.hProcess))
            p->hjob = hj;
        else
            CloseHandle(hj);
    }
    p->out_r = out_r;
    p->err_r = err_r;
    p->pid = (long)GetProcessId(pi.hProcess);
    return 0;
}

/* non-blocking check; records the code when the process ended */
static void proc_reap(proc_rec_t *p) {
    pthread_mutex_lock(&p->m);
    bool done = p->exited;
    pthread_mutex_unlock(&p->m);
    if (done || !p->hproc) return;
    DWORD code = 0;
    if (WaitForSingleObject((HANDLE)p->hproc, 0) == WAIT_OBJECT_0 &&
        GetExitCodeProcess((HANDLE)p->hproc, &code))
        proc_set_exit(p, (int)code);
}

#else /* posix */

/* execvp on the split argv, or /bin/sh <script>; stdin on /dev/null,
   stdout and stderr on two pipes so the streams stay distinguishable */
static int proc_spawn(const char *cmdline, proc_rec_t *p) {
    (void)cmdline; /* posix runs the script below, not the line */
    int out_pipe[2], err_pipe[2];
    if (pipe(out_pipe)) return -1;
    if (pipe(err_pipe)) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        return -1;
    }
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return -1;
    }
    if (pid == 0) {
        /* own process group, leader this pid: a signal to the group
           reaches the whole tree, not the shell alone (the children
           would be orphaned otherwise) */
        setpgid(0, 0);
        /* stdin must not be ours (the json-rpc channel): the child reads
           /dev/null instead; each output stream gets its own pipe */
        int nul = open("/dev/null", O_RDONLY);
        if (nul < 0) _exit(127);
        dup2(nul, 0);
        dup2(out_pipe[1], 1);
        dup2(err_pipe[1], 2);
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        /* nothing else is inherited: other servers' pipes and any open
           sockets belong to the parent, not to this process */
        long maxfd = sysconf(_SC_OPEN_MAX);
        if (maxfd < 0) maxfd = 16384;
        for (int fd = 3; fd < maxfd; fd++) close(fd);
        if (p->exec_argv)
            execvp(p->exec_argv[0], p->exec_argv);
        else
            execl("/bin/sh", "sh", p->script_path, (char *)NULL);
        _exit(127);
    }
    close(out_pipe[1]);
    close(err_pipe[1]);
    setpgid(pid, pid); /* races the child's own setpgid: one of the two
                          wins, both end with the same group */
    p->pid = (long)pid;
    p->out_fd = out_pipe[0];
    p->err_fd = err_pipe[0];
    return 0;
}

/* non-blocking check; records the code when the process ended */
static void proc_reap(proc_rec_t *p) {
    pthread_mutex_lock(&p->m);
    bool done = p->exited;
    pthread_mutex_unlock(&p->m);
    if (done) return;
    int st = 0;
    if (waitpid((pid_t)p->pid, &st, WNOHANG) == 0) return; /* running */
    proc_set_exit(p, wait_code(st));
}

#endif

/* one quoted line, capped at BM_PROC_QUOTE bytes; a cut at a utf-8
   seam would corrupt the json string, so it steps back to whole
   characters */
static void proc_quote(buf_t *out, const char *line, bool *cut) {
    size_t n = strlen(line);
    if (n <= BM_PROC_QUOTE) {
        buf_append_str(out, line);
        return;
    }
    size_t end = BM_PROC_QUOTE;
    while (end > 0 && ((unsigned char)line[end] & 0xC0) == 0x80)
        end--; /* back onto the start byte of the character */
    buf_append(out, line, end);
    *cut = true;
}

/* the shared reply body: state line, last line, temp files, advice */
static void proc_report(buf_t *out, proc_rec_t *p) {
    pthread_mutex_lock(&p->m);
    /* last output line for a quick glance */
    const char *last = "(no output yet)";
    if (p->ntail > 0) last = p->tail[p->ntail - 1];
    if (p->exited) {
        buf_appendf(out, "PID %ld terminated.\n", p->pid);
        buf_appendf(out, "Exit Code: %d\n", p->exit_code);
        buf_appendf(out, "Duration: %.3fs\n",
                    (p->t_end ? p->t_end : mono_now()) - p->t_start);
        if (p->script_path)
            buf_appendf(out, "To repeat invocation use %s as cmdline.\n",
                        p->script_path);
    } else {
        buf_appendf(out, "PID %ld is still running.\n", p->pid);
        buf_appendf(out, "Duration so far: %.3fs\n",
                    mono_now() - p->t_start);
    }
    bool cut = false;
    buf_append_str(out, "Last line: ");
    proc_quote(out, last, &cut);
    buf_append_byte(out, '\n');
    if (cut)
        buf_appendf(out,
                    "Output was cut at 150 characters, see full output "
                    "file for full data\n");
    /* the output is reached through the PID pseudo-paths, not the temp
       file names: the paths survive in the conversation, the files may
       be cleaned up */
    buf_appendf(out,
                "Process output available in PID:%ld:stdout (%s%llu "
                "lines) and PID:%ld:stderr (%s%llu lines): use them as "
                "file_read or files_search path.\n",
                p->pid, p->exited ? "" : "currently ", p->nlines_out,
                p->pid, p->exited ? "" : "currently ", p->nlines_err);
    if (!p->exited)
        buf_append_str(out, "Use process_status or process_wait.\n");
    pthread_mutex_unlock(&p->m);
    }
        /* whether a pid exists on this machine, whoever spawned it. a zombie
   still counts: only its parent can tell the difference, and a
   permission wall (eperm / access denied) proves one is there */
static bool pid_exists(long long pid) {
    if (pid <= 0) return false;
#ifdef _WIN32
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                           (DWORD)pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
#else
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
#endif
}

/* the reply for a pid this server did not spawn: the state alone. the
   exit code and the pipes belong to whoever spawned it, so neither is
   reportable here */
static void proc_report_foreign(buf_t *out, long long pid, bool alive) {
    if (alive) {
        buf_appendf(out, "PID %lld is still running.\n", pid);
        buf_append_str(out, "Use process_wait to wait for it.\n");
    } else {
        buf_appendf(out, "PID %lld terminated.\n", pid);
    }
    buf_append_str(out,
                   "No exit code or output: this pid was not spawned by "
                   "this server.\n");
}

/* ---- process tools ---- */

/* the wait for a signalled child to die: when it ends inside this
   window the reply is the full process_status report, so the caller
   learns the exit code and the output paths without a second call */
#define BM_PROC_SIG_WAIT_S 5.0

/* poll the reap for up to wait_s; true when the process exited */
static bool proc_wait_exit(proc_rec_t *p, double wait_s) {
    double t0 = mono_now();
    for (;;) {
        proc_reap(p);
        if (p->exited) return true;
        if (mono_now() - t0 >= wait_s) return false;
        msleep(20);
    }
}

void tool_process_exec(const cJSON *args, buf_t *out, bool *is_error) {
    const char *cmdline = NULL;
    if (!bm_need_str(args, "cmdline", &cmdline, out)) {
        *is_error = true;
        return;
    }
    if (!strlen(cmdline)) {
        buf_clear(out);
        buf_append_str(out, "cmdline must not be empty");
        *is_error = true;
        return;
    }
    proc_rec_t *p = calloc(1, sizeof *p);
    char path[BM_PATH_MAX], epath[BM_PATH_MAX];
    if (!p) {
        buf_clear(out);
        buf_append_str(out, "process_exec failed: out of memory");
        *is_error = true;
        return;
    }
    p->out_fd = -1;
    p->err_fd = -1;
    p->t_start = mono_now(); /* before spawn: the spawn itself counts */
    if (!proc_mktemp_pair(path, sizeof path, &p->out,
                          epath, sizeof epath, &p->err)) {
        buf_clear(out);
        buf_append_str(out, "process_exec failed: cannot create temp output files");
        *is_error = true;
        free(p);
        return;
    }
    p->out_path = strdup(path);
    p->err_path = strdup(epath);
    {
        char bpath[BM_PATH_MAX];
        proc_open_both(path, bpath, sizeof bpath, &p->both);
        if (p->both) p->both_path = strdup(bpath);
    }
    /* the cmdline goes verbatim into a sibling temp script: stem is
       the pair's path minus the ".stdout" suffix. a plain single
       command with no shell syntax skips the script and runs
       directly from a split argv; a split failure falls back to the
       shell path */
    char spath[BM_PATH_MAX];
    size_t slen = strlen(path);
    bool need_shell = true;
#ifndef _WIN32 /* powershell builtins (echo, dir, ...) have no file to
                 resolve: windows always runs the script */
    need_shell = proc_needs_shell(cmdline);
    if (!need_shell) {
        p->exec_argv = NULL;
        int argc = proc_split_args(cmdline, &p->exec_argv);
        /* argv[0] must resolve to an executable file, else a shell
           builtin (exit, cd, ...) or a missing program would change
           meaning or lose the shell's error message: shell path */
        char *exe = argc > 0 && p->exec_argv
                        ? proc_resolve_exec(p->exec_argv[0]) : NULL;
        if (!exe) {
            proc_free_argv(p->exec_argv);
            p->exec_argv = NULL;
            need_shell = true;
        } else {
            free(p->exec_argv[0]);
            p->exec_argv[0] = exe; /* the resolved path: execvp would
                                      re-search PATH and could pick a
                                      different file than the one checked */
        }
    }
#endif
    if (slen < 8 || strcmp(path + slen - 7, ".stdout")) {
        buf_clear(out);
        buf_append_str(out, "process_exec failed: cannot create temp script");
        *is_error = true;
        fclose(p->out);
        remove(p->out_path);
        free(p->out_path);
        fclose(p->err);
        remove(p->err_path);
        free(p->err_path);
        if (p->both) {
            fclose(p->both);
            remove(p->both_path);
            free(p->both_path);
        }
        free(p);
        return;
        }
        if (need_shell) {
    memcpy(spath, path, slen - 7);
#ifdef _WIN32
    memcpy(spath + slen - 7, ".ps1", 5);
#else
    memcpy(spath + slen - 7, ".sh", 4);
#endif
    int sfd = BM_OPEN_NEW(spath);
    if (sfd >= 0) {
        bool wok;
#ifndef _WIN32
        size_t srem = strlen(cmdline) + sizeof "#!/bin/sh\n" - 1;
        char *sbuf = malloc(srem + 1);
        ssize_t swn = sbuf ? 1 : -1;
        if (sbuf) {
            snprintf(sbuf, srem + 1, "#!/bin/sh\n%s\n", cmdline);
            swn = write(sfd, sbuf, srem);
            free(sbuf);
        }
        wok = swn == (ssize_t)srem;
        BM_CLOSE(sfd);
#else
        HANDLE sh = (HANDLE)_get_osfhandle(sfd);
        DWORD swn = 0, srem = (DWORD)strlen(cmdline);
        wok = WriteFile(sh, cmdline, srem, &swn, NULL) && swn == srem &&
              WriteFile(sh, "\r\n", 2, &swn, NULL);
        BM_CLOSE(sfd);
#endif
        if (wok && BM_CHMOD(spath, 0700) == 0)
            p->script_path = strdup(spath);
    }
    } /* need_shell */
    if (need_shell && !p->script_path) {
        remove(spath);
        buf_clear(out);
        buf_append_str(out, "process_exec failed: cannot create temp script");
        *is_error = true;
        fclose(p->out);
        remove(p->out_path);
        free(p->out_path);
        fclose(p->err);
        remove(p->err_path);
        free(p->err_path);
        if (p->both) {
            fclose(p->both);
            remove(p->both_path);
            free(p->both_path);
        }
        free(p);
        return;
        }
        pthread_mutex_init(&p->m, NULL);
    int spawn_rc = proc_spawn(cmdline, p);
    proc_free_argv(p->exec_argv); /* child's exec already done or failed */
    p->exec_argv = NULL;
    if (spawn_rc || thread_start_detached(proc_reader, p) != 0) {
        /* nothing is watching the child yet: kill, reap, wipe */
#ifdef _WIN32
        if (p->hproc) {
            TerminateProcess((HANDLE)p->hproc, 1);
            CloseHandle((HANDLE)p->hproc);
        }
        if (p->hjob) CloseHandle((HANDLE)p->hjob);
        if (p->out_r) CloseHandle((HANDLE)p->out_r);
        if (p->err_r) CloseHandle((HANDLE)p->err_r);
#else
        if (p->pid > 0) {
            kill(-(pid_t)p->pid, SIGTERM); /* whole group: setpgid ran */
            waitpid((pid_t)p->pid, NULL, 0);
        }
#endif
        if (p->out_fd >= 0) close(p->out_fd);
        if (p->err_fd >= 0) close(p->err_fd);
        fclose(p->out);
        remove(p->out_path);
        free(p->out_path);
        fclose(p->err);
        remove(p->err_path);
        free(p->err_path);
        if (p->both) {
            fclose(p->both);
            remove(p->both_path);
            free(p->both_path);
        }
        if (p->script_path) {
            remove(p->script_path);
            free(p->script_path);
            }
            for (int i = 0; i < p->ntail; i++) free(p->tail[i]);
            pthread_mutex_destroy(&p->m);
            free(p);
        buf_clear(out);
        buf_appendf(out, "process_exec failed: cannot spawn '%s'", cmdline);
        *is_error = true;
        return;
    }
    p->next = g_procs;
    g_procs = p;
    /* wait for completion, polled; LLMKIT_EXEC_WAIT_MS overrides the
       default for the tests */
    double wait_s = exec_wait_s();
    double t0 = mono_now();
    for (;;) {
        proc_reap(p);
        if (p->exited) break;
        if (mono_now() - t0 >= wait_s) break;
        msleep(50);
    }
    if (p->exited) {
        /* the reader still holds what the pipe buffered: give it a
           moment, bounded - a grandchild may hold the pipe open forever */
        double t1 = mono_now();
        pthread_mutex_lock(&p->m);
        bool eof = p->eof;
        pthread_mutex_unlock(&p->m);
        while (!eof && mono_now() - t1 < 2.0) {
            msleep(25);
            pthread_mutex_lock(&p->m);
            eof = p->eof;
            pthread_mutex_unlock(&p->m);
        }
    }
    proc_report(out, p);
    bm_sanitize_utf8(out);
}

/* the record of a pid this server spawned, NULL when there is none */
static proc_rec_t *proc_find(long long pid) {
    for (proc_rec_t *it = g_procs; it; it = it->next)
        if ((long long)it->pid == pid) return it;
    return NULL;
}

/* "PID:<n>", "PID:<n>:stdout", "PID:<n>:stderr" -> malloc'd real path of
    the process temp file, NULL when the path is not a PID path; the pid
    was not spawned by this server or the path is malformed when err is
    filled. Bare "PID:<n>" means BOTH streams: the live <stem>.both file,
    written in true arrival order by the reader thread. when that file
    could not be opened at spawn time the fallback below rebuilds a
    snapshot from the two stream files, in that order */
static void pid_merge_streams(const char *opath, const char *epath,
                              const char *bpath) {
    FILE *b = fopen(bpath, "wb");
    if (!b) return;
    const char *srcs[2] = { opath, epath };
    for (int i = 0; i < 2; i++) {
        FILE *f = fopen(srcs[i], "rb");
        if (!f) continue; /* unreadable stream treated as empty */
        char tmp[8192];
        size_t n;
        while ((n = fread(tmp, 1, sizeof tmp, f)) > 0)
            fwrite(tmp, 1, n, b);
        fclose(f);
    }
    fclose(b);
}

char *bm_pid_path(const char *path, char *err, size_t errsz) {
    if (err && errsz) *err = '\0';
    if (strncmp(path, "PID:", 4)) return NULL;
    const char *s = path + 4;
    if (*s < '0' || *s > '9') {
        if (err) snprintf(err, errsz, "malformed PID path: '%s'", path);
        return NULL;
    }
    long long pid = 0;
    while (*s >= '0' && *s <= '9') {
        pid = pid * 10 + (*s - '0');
        s++;
    }
    bool stderr_sel = false, both = false;
    if (!strcmp(s, ":stdout")) {
    } else if (!strcmp(s, ":stderr")) {
        stderr_sel = true;
    } else if (*s) {
        if (err) snprintf(err, errsz, "malformed PID path: '%s'", path);
        return NULL; /* trailing garbage */
    } else {
        both = true;
    }
    if (pid <= 0) {
        if (err) snprintf(err, errsz, "malformed PID path: '%s'", path);
        return NULL;
    }
    proc_rec_t *p = proc_find(pid);
    if (!p) {
        if (err) snprintf(err, errsz, "unknown pid: PID:%lld", pid);
        return NULL;
    }
    if (!both) return strdup(stderr_sel ? p->err_path : p->out_path);
    /* the merged file, live and in true arrival order; when its open
       failed at spawn time the snapshot below is rebuilt from the two
       stream files instead */
    if (p->both_path) return strdup(p->both_path);
    size_t len = strlen(p->out_path); /* .../<stem>.stdout */
    if (len < 8 || strcmp(p->out_path + len - 7, ".stdout")) {
        if (err) snprintf(err, errsz, "unknown pid: PID:%lld", pid);
        return NULL;
    }
    char bpath[1024];
    if (snprintf(bpath, sizeof bpath, "%.*s.both", (int)(len - 7),
                 p->out_path) >= (int)sizeof bpath) {
        if (err) snprintf(err, errsz, "unknown pid: PID:%lld", pid);
        return NULL;
    }
    pid_merge_streams(p->out_path, p->err_path, bpath);
    return strdup(bpath);
}

void tool_process_status(const cJSON *args, buf_t *out, bool *is_error) {
    long long pid = 0;
    if (!bm_need_int(args, "pid", &pid, out)) {
        *is_error = true;
        return;
    }
    proc_rec_t *p = proc_find(pid);
    if (p) { /* this server spawned it: the full report */
        proc_reap(p);
        proc_report(out, p);
    } else if (pid > 0) { /* any other pid in the os, no output */
        proc_report_foreign(out, pid, pid_exists(pid));
    } else {
        buf_clear(out);
        buf_append_str(out, "pid must be a positive process id");
        *is_error = true;
        return;
    }
    bm_sanitize_utf8(out);
}

/* process_status plus a bounded wait: polls until the pid exits or the
   timeout passes, then answers the same report */
void tool_process_wait(const cJSON *args, buf_t *out, bool *is_error) {
    long long pid = 0, timeout = 0;
    if (!bm_need_int(args, "pid", &pid, out) ||
        !bm_need_int(args, "timeout", &timeout, out)) {
        *is_error = true;
        return;
    }
    if (timeout < 0 || timeout > BM_PROC_WAIT_MAX_S) {
        buf_clear(out);
        buf_appendf(out, "timeout must be between 0 and %d seconds",
                    BM_PROC_WAIT_MAX_S);
        *is_error = true;
        return;
    }
    proc_rec_t *p = proc_find(pid);
    if (p) { /* this server spawned it: the full report */
        double t0 = mono_now();
        for (;;) {
            proc_reap(p);
            if (p->exited) break;
            if (mono_now() - t0 >= (double)timeout) break;
            msleep(50);
        }
        proc_report(out, p);
    } else if (pid > 0) { /* any other pid in the os, no output */
        bool alive = pid_exists(pid);
        double t0 = mono_now();
        while (alive && mono_now() - t0 < (double)timeout) {
            msleep(50);
            alive = pid_exists(pid);
        }
        proc_report_foreign(out, pid, alive);
    } else {
        buf_clear(out);
        buf_append_str(out, "pid must be a positive process id");
        *is_error = true;
        return;
    }
    bm_sanitize_utf8(out);
}

/* ---- process_send_signal ---- */

enum {
    BMSIG_INT, BMSIG_TERM, BMSIG_HUP, BMSIG_USR1, BMSIG_USR2, BMSIG_KILL,
    BMSIG_N
};
static const char *const BMSIG_NAMES[BMSIG_N] = {
    "int", "term", "hup", "usr1", "usr2", "kill",
};

static int sig_parse(const char *name) {
    for (int i = 0; i < BMSIG_N; i++)
        if (!strcmp(name, BMSIG_NAMES[i])) return i;
    return -1;
}

void tool_process_send_signal(const cJSON *args, buf_t *out,
                                     bool *is_error) {
    long long pid = 0;
    const char *signame = NULL;
    if (!bm_need_int(args, "pid", &pid, out) ||
        !bm_need_str(args, "signal", &signame, out)) {
        *is_error = true;
        return;
    }
    if (pid <= 0) {
        buf_clear(out);
        buf_append_str(out, "pid must be a positive process id");
        *is_error = true;
        return;
    }
    int sig = sig_parse(signame);
    if (sig < 0) {
        buf_clear(out);
        buf_appendf(out, "unknown signal '%s': use one of int, term, hup, "
                         "usr1, usr2, kill", signame);
        *is_error = true;
        return;
    }
    proc_rec_t *p = proc_find(pid);
#ifdef _WIN32
    /* the crt's SIGINT/SIGTERM exist but reach only this process; the
       only cross-process mechanisms are ctrl events and Terminate */
    if (sig != BMSIG_KILL && sig != BMSIG_INT && sig != BMSIG_TERM) {
        buf_clear(out);
        buf_appendf(out, "signal '%s' does not exist on windows; use "
                         "int, term or kill", signame);
        *is_error = true;
        return;
    }
    if (sig == BMSIG_KILL) {
        /* own child with a job: the whole tree dies, grandchildren
           included */
        if (p && p->hjob) {
            if (!TerminateJobObject((HANDLE)p->hjob, 1)) {
                buf_clear(out);
                buf_appendf(out, "TerminateJobObject failed on pid %lld "
                                 "(error %lu)", pid,
                            (unsigned long)GetLastError());
                *is_error = true;
                return;
            }
            if (p && proc_wait_exit(p, BM_PROC_SIG_WAIT_S)) {
                proc_report(out, p);
                bm_sanitize_utf8(out);
                return;
            }
            buf_appendf(out, "pid %lld and its process tree "
                             "force-terminated (exit code 1); no cleanup "
                             "handlers ran", pid);
            } else {
            HANDLE h = p && p->hproc ? (HANDLE)p->hproc
                                 : OpenProcess(PROCESS_TERMINATE, FALSE,
                                               (DWORD)pid);
        if (!h) {
            DWORD e = GetLastError();
            buf_clear(out);
            buf_appendf(out, "cannot open pid %lld: %s", pid,
                        e == ERROR_ACCESS_DENIED ? "access denied"
                                                 : "no such process");
            *is_error = true;
            return;
        }
        BOOL ok = TerminateProcess(h, 1);
        DWORD e = GetLastError();
        if (h != (HANDLE)p->hproc) CloseHandle(h);
        if (!ok) {
            buf_clear(out);
            buf_appendf(out, "TerminateProcess failed on pid %lld "
                             "(error %lu)", pid, (unsigned long)e);
            *is_error = true;
            return;
        }
        if (p && proc_wait_exit(p, BM_PROC_SIG_WAIT_S)) {
            proc_report(out, p);
            bm_sanitize_utf8(out);
            return;
        }
        buf_appendf(out, "pid %lld force-terminated (exit code 1); no "
                         "cleanup handlers ran", pid);
        }
        } else {
        /* ctrl events: only our own children - they are the only targets
           with a known process group; needs a shared console too */
        if (!p || !p->hproc) {
            buf_clear(out);
            buf_append_str(out, "int/term only work on processes this "
                                "server spawned; use kill for anything "
                                "else");
            *is_error = true;
            return;
        }
        /* children spawn with CREATE_NEW_PROCESS_GROUP, so the group id
           is the pid; ctrl-break (not ctrl-c: disabled in new groups) */
        if (!GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, (DWORD)pid)) {
            buf_clear(out);
            buf_appendf(out, "console ctrl event failed (error %lu): the "
                             "child may not share this console; use kill",
                        (unsigned long)GetLastError());
            *is_error = true;
            return;
            }
            if (p && proc_wait_exit(p, BM_PROC_SIG_WAIT_S)) {
            proc_report(out, p);
            bm_sanitize_utf8(out);
            return;
            }
            buf_appendf(out, "ctrl-break sent to process group %lld; some "
                         "programs ignore it - use kill if it survives",
                    pid);
    }
#else
    static const int nums[BMSIG_N] = {
        SIGINT, SIGTERM, SIGHUP, SIGUSR1, SIGUSR2, SIGKILL
    };
    /* own children lead their process group: the signal reaches the
       whole tree, grandchildren included. a foreign pid gets the plain
       single-process signal: its group is unknown and may be shared */
    pid_t target = p ? -(pid_t)p->pid : (pid_t)pid;
    if (kill(target, nums[sig]) != 0) {
        buf_clear(out);
        const char *why = errno == ESRCH ? "no such process"
                        : errno == EPERM ? "permission denied"
                        : strerror(errno);
        buf_appendf(out, "kill %lld %s failed: %s", pid, signame, why);
        *is_error = true;
        return;
    }
    if (p && proc_wait_exit(p, BM_PROC_SIG_WAIT_S)) {
        /* died on the signal (or inside the window): the full report,
           the caller needs no process_status round trip */
        proc_report(out, p);
    } else {
        buf_appendf(out, "signal %s sent to pid %lld%s", signame, pid,
                    p ? " and its process group" : "");
    }
    #endif
    bm_sanitize_utf8(out);
    }

/* ---- skills tools ---- */
