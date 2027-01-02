#include "internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <limits.h>
#include <time.h>

static int cmp_names(const void *a, const void *b) {
    return bm_cmp_names(a, b);
}

/* the reply's entry cap: the first 30 lines render, a count line
   reports the rest (the full tree is not hidden, the filters are the
   way in). the headstart listing runs uncapped */
#define BM_LIST_CAP 30

/* per-file match line cap in content search mode */
#define BM_MATCH_CAP 10

/* how many bytes of a match line to keep; cut on a UTF-8 char
   boundary so no multibyte sequence is split */
#define BM_LINE_CUT 80

static size_t utf8_cut(const unsigned char *s, size_t len) {
    size_t keep = len < BM_LINE_CUT ? len : BM_LINE_CUT;
    if (keep < len) {
        /* back up to a char boundary (skip continuation bytes 10xxxxxx) */
        while (keep > 0 && (s[keep] & 0xC0) == 0x80) keep--;
    }
    return keep;
}

/* ---- listing walk ---- */

typedef struct walk_ctx {
    buf_t *out;
    regex_t rx;   /* compiled pattern */
    bool content; /* files_search: pattern matches content lines */
    bool recurse; /* descend into subdirectories */
    bool hidden;  /* show_hidden_files: keep dot-prefixed entries */
    bool cap;     /* apply BM_LIST_CAP (the tool calls; not headstart) */
    size_t shown; /* lines written so far */
    size_t total; /* every line the walk would have written */
    size_t cut;   /* bytes of path to drop when printing (headstart: the
                     root prefix, so a non-cwd workspace lists ./name) */
    } walk_ctx_t;

/* one reply line under the cap: counts every would-be line, allows
   the write only while the budget holds */
static bool line_budget(walk_ctx_t *w) {
    w->total++;
    if (w->cap && w->shown >= BM_LIST_CAP) return false; /* cut */
    w->shown++;
    return true;
}

static void entry_line(buf_t *out, const char *path, size_t cut,
                        const struct stat *st, unsigned long long lines,
                        bool has_lines) {
    char perm[4], hs[48];
    bm_perms_of(path, perm);
    bm_human_size((unsigned long long)st->st_size, hs, sizeof hs);
    /* a cut root (headstart) leaves "/name" or "./name": both print
       as ./name; the tools' own paths (cut 0) print as given */
    const char *shown = path;
    if (cut) {
        shown = path + cut;
        if (*shown == '/') shown++;
        else if (shown[0] == '.' && shown[1] == '/') shown += 2;
        buf_appendf(out, "%s %s ./%s%s", perm, hs, shown,
                    S_ISDIR(st->st_mode) ? "/" : "");
    } else {
        buf_appendf(out, "%s %s %s%s", perm, hs, shown,
                    S_ISDIR(st->st_mode) ? "/" : "");
    }
    if (has_lines) buf_appendf(out, ", %llu lines", lines);
    else if (S_ISDIR(st->st_mode)) {
        /* a hidden directory the walk will not descend into unless the
           caller names it: its line says so */
        const char *base = path_basename(path);
        if (*base == '.' && base[1])
            buf_append_str(out, " (files inside)");
    }
    buf_append_byte(out, '\n');
}

static void emit_entry(walk_ctx_t *w, const char *path,
                       const struct stat *st) {
    if (!w->content && !bm_rx_match(&w->rx, path, strlen(path))) return;
    if (S_ISDIR(st->st_mode)) {
        if (!w->content && line_budget(w))
            entry_line(w->out, path, w->cut, st, 0, false);
        return;
    }
    if (w->content) {
        /* content search: read, validate, collect matching line numbers */
        buf_t b;
        buf_init(&b);
        int rc = bm_read_whole(path, &b, BM_SEARCH_CAP);
        if (rc != 0 || memchr(b.data ? b.data : "", 0, b.len) ||
            !utf8_valid((const uint8_t *)(b.data ? b.data : ""), b.len)) {
            buf_free(&b);
            return;
        }
        /* pass 1: count lines, collect up to BM_MATCH_CAP matches */
        unsigned long long lno = 0, nlines = 0, total = 0;
        struct {
            unsigned long long lno;
            size_t off, len;
        } hits[BM_MATCH_CAP];
        size_t nhits = 0;
        size_t start = 0;
        for (size_t i = 0; i < b.len; i++) {
            if (b.data[i] == '\n') {
                size_t len = i - start;
                if (len && b.data[start + len - 1] == '\r') len--;
                lno++;
                if (bm_rx_match(&w->rx, b.data + start, len)) {
                    total++;
                    if (nhits < BM_MATCH_CAP) {
                        hits[nhits].lno = lno;
                        hits[nhits].off = start;
                        hits[nhits].len = len;
                        nhits++;
                    }
                }
                nlines++;
                start = i + 1;
            }
        }
        if (start < b.len) { /* final line without terminator */
            size_t len = b.len - start;
            if (len && b.data[start + len - 1] == '\r') len--;
            lno++;
            if (bm_rx_match(&w->rx, b.data + start, len)) {
                total++;
                if (nhits < BM_MATCH_CAP) {
                    hits[nhits].lno = lno;
                    hits[nhits].off = start;
                    hits[nhits].len = len;
                    nhits++;
                }
            }
            nlines++;
        }
        if (total && line_budget(w)) {
            entry_line(w->out, path, w->cut, st, nlines, true);
            for (size_t h = 0; h < nhits; h++) {
                const unsigned char *ln = (const unsigned char *)b.data + hits[h].off;
                size_t keep = utf8_cut(ln, hits[h].len);
                buf_appendf(w->out, "%llu: ", hits[h].lno);
                buf_append(w->out, b.data + hits[h].off, keep);
                if (keep < hits[h].len) buf_append_str(w->out, "...");
                buf_append(w->out, "\n", 1);
            }
            if (total > BM_MATCH_CAP)
                buf_appendf(w->out, "... +%llu more\n", total - BM_MATCH_CAP);
        }
        buf_free(&b);
        return;
    }
    tscan_t ts = bm_scan_text(path, BM_FILE_CAP);
    if (!line_budget(w)) return;
    entry_line(w->out, path, w->cut, st, ts.lines, ts.ok && ts.textual);
}

static void walk_dir(walk_ctx_t *w, const char *dirpath, int depth) {
    if (depth > 64) return;
    DIR *d = opendir(dirpath);
    if (!d) return;
    char **names = NULL;
    size_t n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!w->hidden && de->d_name[0] == '.') continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            names = realloc(names, cap * sizeof *names);
        }
        names[n++] = strdup(de->d_name);
    }
    closedir(d);
    qsort(names, n, sizeof *names, cmp_names);
    for (size_t i = 0; i < n; i++) {
        char child[BM_PATH_MAX];
        if (snprintf(child, sizeof child, "%s/%s", dirpath, names[i]) >=
            (int)sizeof child) {
            free(names[i]);
            continue;
        }
        struct stat st;
        if (!BM_LSTAT(child, &st)) {
            emit_entry(w, child, &st);
            /* recursion never opens a hidden directory: an explicit
               root naming one is the only way inside */
            if (w->recurse && S_ISDIR(st.st_mode) && names[i][0] != '.')
                walk_dir(w, child, depth + 1);
        }
        free(names[i]);
    }
    free(names);
}

/* top-level entry: root dir walks, root file lists once */
static bool walk_start(walk_ctx_t *w, const char *root, char *err,
                       size_t errsz) {
    struct stat st;
    if (stat(root, &st)) {
        snprintf(err, errsz, "cannot access '%s': %s", root, strerror(errno));
        return false;
    }
    if (S_ISDIR(st.st_mode)) walk_dir(w, root, 0);
    else emit_entry(w, root, &st);
    return true;
}

/* the agent's head start: the first listing the model would otherwise
   call for - files_list(".", ".*", false, true), the working
   directory's entries, hidden ones included (their marker says which
   hold more), under a one-line header. dir: the workspace to list
   (NULL/empty = the cwd); the entries print relative to it as ./name,
   the form the session's tools resolve - the acp server lists its
   per-session workspace this way without a process chdir. malloc'd
   text, NULL when the directory cannot be read */
char *builtin_headstart_listing(const char *dir) {
    if (!dir || !*dir) dir = ".";
    buf_t out;
    buf_init(&out);
    buf_append_str(&out, "Content of current working directory\n");
    regex_t rx;
    char rxerr[128] = ""; /* ".*" cannot fail, the slot is a safety net */
    if (!bm_rx_compile(&rx, ".*", rxerr, sizeof rxerr)) {
        buf_free(&out);
        return NULL;
    }
    /* cut drops the root prefix; a following '/' or the '.' of "./" goes
       with it, so every entry prints as ./name whatever the root was */
    size_t cut = strlen(dir);
    walk_ctx_t w = { &out, rx, false, false, true, false, 0, 0, cut };
    char err[256] = "";
    bool ok = walk_start(&w, dir, err, sizeof err);
    regfree(&rx);
    size_t head = strlen("Content of current working directory\n");
    if (!ok || out.len <= head) {
        buf_free(&out);
        return ok ? strdup("(empty directory)") : NULL;
    }
    return out.data; /* the buf's heap block, NUL-terminated */
}

/* mkdir -p for the parent directory of a path */
bool bm_ensure_parent_dirs(const char *path) {
    char tmp[BM_PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s", path) >= (int)sizeof tmp) return false;
    char *slash = strrchr(tmp, '/');
    if (!slash) return true; /* cwd */
    *slash = '\0';
    if (!tmp[0]) return true; /* "/file" root */
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            BM_MKDIR(tmp);
            *p = '/';
        }
    }
    return BM_MKDIR(tmp) == 0 || errno == EEXIST;
}

/* ================= agent skills ================= */

/* a skill is a directory holding a SKILL.md (yaml frontmatter with at
   least name and description, then the body) or a flat <name>.md file;
   discovery walks .agents/skills from the current directory up to the
   git root, then the home directory (see builtin/skills.c) */

static void tool_files(const cJSON *args, buf_t *out, bool *is_error,
                       bool content, bool recurse, bool hidden) {
    char *path = NULL;
    const char *regex = NULL;
    if (!(path = bm_need_path(args, "path", out)) ||
        !bm_need_str(args, "regex", &regex, out)) {
        free(path);
        *is_error = true;
        return;
    }
    if (!strlen(path)) {
        buf_clear(out);
        buf_append_str(out, "path must not be empty");
        free(path);
        *is_error = true;
        return;
    }
    char err[192] = "";
    regex_t rx;
    if (!bm_rx_compile(&rx, regex, err, sizeof err)) {
        buf_clear(out);
        buf_appendf(out, "%s", err);
        free(path);
        *is_error = true;
        return;
    }
    if (content) { /* content search on a process temp file pseudo-path */
        char perr[128] = "";
        char *pidp = bm_pid_path(path, perr, sizeof perr);
        if (perr[0]) {
            buf_clear(out);
            buf_appendf(out, "%s", perr);
            free(path);
            *is_error = true;
            regfree(&rx);
            return;
        }
        if (pidp) {
            free(path);
            path = pidp;
            struct stat pst;
            walk_ctx_t w = { out, rx, true, false, hidden, true, 0, 0, 0 };
            if (stat(path, &pst) == 0 && S_ISREG(pst.st_mode))
                emit_entry(&w, path, &pst);
            regfree(&rx);
            free(path);
            if (!w.total) {
                buf_clear(out);
                buf_append_str(out,
                               "No files or directory match the requested "
                               "filters");
            }
            return;
        }
    }
    walk_ctx_t w = { out, rx, content, recurse, hidden, true, 0, 0, 0 };
    char werr[256] = "";
    bool ok = walk_start(&w, path, werr, sizeof werr);
    regfree(&rx);
    free(path);
    if (!ok) {
        buf_clear(out);
        buf_appendf(out, "%s", werr);
        *is_error = true;
    } else if (!w.total) {
        buf_clear(out);
        buf_append_str(out, "No files or directory match the requested filters");
    } else if (w.total > w.shown) {
        buf_appendf(out, "%zu Matches, only first %d displayed, refine "
                         "filters if needed\n",
                    w.total, BM_LIST_CAP);
    }
}

void tool_files_list(const cJSON *a, buf_t *o, bool *e) {
    tool_files(a, o, e, false, rec_bool(a, "recurse_subdirectories", false),
               rec_bool(a, "show_hidden_files", false));
}

void tool_files_search(const cJSON *a, buf_t *o, bool *e) {
    tool_files(a, o, e, true, true, rec_bool(a, "show_hidden_files", false));
}

/* process output lines carry an "HH:MM:SS: " stamp from the reader;
   strip it when the bytes match, else leave the line alone */
static void strip_hms(const char **s, size_t *len) {
    const char *b = *s;
    if (*len < 10 || b[2] != ':' || b[5] != ':' || b[8] != ':' ||
        b[9] != ' ')
        return;
    for (int i = 0; i < 8; i++)
        if (i != 2 && i != 5 && (b[i] < '0' || b[i] > '9')) return;
    *s += 10;
    *len -= 10;
}

void tool_file_read(const cJSON *args, buf_t *out, bool *is_error) {
    char *path;
    long long off = 0, count = -1;
    if (!(path = bm_need_path(args, "path", out)) ||
        !bm_opt_int(args, "offset", &off, out) ||
        !bm_opt_int(args, "length", &count, out)) {
        free(path);
        *is_error = true;
        return;
    }
    if (off < 0) {
        buf_clear(out);
        buf_append_str(out, "offset must not be negative");
        free(path);
        *is_error = true;
        return;
    }
    /* PID pseudo-path: read the process stdout/stderr temp file */
    char perr[128] = "";
    char *pidp = bm_pid_path(path, perr, sizeof perr);
    if (perr[0]) {
        buf_clear(out);
        buf_appendf(out, "%s", perr);
        free(path);
        *is_error = true;
        return;
    }
    if (pidp) {
        free(path);
        path = pidp;
    }
    /* PID pseudo-paths read process output: the reader stamps each line
       "HH:MM:SS: " there; stripping it leaves the bare payload plus the
       line number, no double prefix */
    bool strip_ts = pidp != NULL;
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode)) {
        buf_clear(out);
        buf_appendf(out, "'%s' is not a regular file", path);
        free(path);
        *is_error = true;
        return;
    }
    buf_t b;
    buf_init(&b);
    int rc = bm_read_whole(path, &b, BM_FILE_CAP);
    if (rc == -2) {
        buf_free(&b);
        buf_clear(out);
        buf_appendf(out, "file too large (over %llu bytes)", BM_FILE_CAP);
        free(path);
        *is_error = true;
        return;
    }
    if (rc == -1) {
        buf_free(&b);
        buf_clear(out);
        buf_appendf(out, "cannot read '%s'", path);
        free(path);
        *is_error = true;
        return;
    }
    if (memchr(b.data, 0, b.len) || !utf8_valid((const uint8_t *)b.data, b.len)) {
        buf_free(&b);
        buf_clear(out);
        buf_appendf(out, "'%s' is not a textual file", path);
        free(path);
        *is_error = true;
        return;
    }
    /* negative length: tail window of |count| lines ending at file end,
       starting off lines into that window. positive: [off, off+count).
       absent (or 0): to end of file. */
    const cJSON *lenarg = cJSON_GetObjectItemCaseSensitive(args, "length");
    unsigned long long first_line, last_line; /* inclusive, 0-based */
    bool tail_mode = count < 0 && cJSON_IsNumber(lenarg);
    unsigned long long want =
        tail_mode ? (unsigned long long)(-count) : (unsigned long long)count;
    /* split lines, count them in a first pass */
    size_t start = 0, nlines = 0;
    for (size_t i = 0; i < b.len; i++)
        if (b.data[i] == '\n') {
            nlines++;
            start = i + 1;
        }
    if (start < b.len) nlines++;
    if (tail_mode) {
        if (want == 0 || off >= (long long)want) {
            buf_free(&b);
            free(path);
            return; /* empty result, valid */
        }
        unsigned long long win = want < nlines ? want : nlines;
        unsigned long long skip = (unsigned long long)off < win
                                      ? (unsigned long long)off : win;
        last_line = nlines - 1;
        first_line = last_line + 1 - (win - skip);
    } else {
        first_line = (unsigned long long)off;
        if (count <= 0) /* absent or 0: to end of file */
            last_line = ULLONG_MAX;
        else
            last_line = first_line + (unsigned long long)count - 1;
        if ((unsigned long long)off > nlines) {
            buf_free(&b);
            buf_clear(out);
            buf_appendf(out,
                        "offset %lld beyond end of file (%llu lines)",
                        off, nlines);
            free(path);
            *is_error = true;
            return;
        }
    }
    /* emit selected lines */
    start = 0;
    unsigned long long lno = 0;
    bool first = true;
    for (size_t i = 0; i < b.len; i++) {
        if (b.data[i] == '\n') {
            size_t len = i - start;
            if (len && b.data[start + len - 1] == '\r') len--;
            if (lno >= first_line && lno <= last_line) {
                if (!first) buf_append_byte(out, '\n');
                buf_appendf(out, "%llu: ", lno + 1);
                const char *ls = b.data + start;
                size_t ll = len;
                if (strip_ts) strip_hms(&ls, &ll);
                buf_append(out, ls, ll);
                first = false;
            }
            lno++;
            start = i + 1;
        }
    }
    if (start < b.len) { /* final line without terminator */
        size_t len = b.len - start;
        if (len && b.data[start + len - 1] == '\r') len--;
        if (lno >= first_line && lno <= last_line) {
            if (!first) buf_append_byte(out, '\n');
            buf_appendf(out, "%llu: ", lno + 1);
            const char *ls = b.data + start;
            size_t ll = len;
            if (strip_ts) strip_hms(&ls, &ll);
            buf_append(out, ls, ll);
            }
            lno++;
        }
        buf_free(&b);
        free(path);
        }

void tool_file_create(const cJSON *args, buf_t *out, bool *is_error) {
    char *path;
    const char *content = NULL;
    if (!(path = bm_need_path(args, "path", out)) ||
        !bm_need_str(args, "content", &content, out)) {
        *is_error = true;
        goto done;
    }
    bool overwrite = rec_bool(args, "overwrite", false);
    if (!strlen(path)) {
        buf_clear(out);
        buf_append_str(out, "path must not be empty");
        *is_error = true;
        goto done;
    }
    struct stat st;
    if (!stat(path, &st) && S_ISDIR(st.st_mode)) {
        buf_clear(out);
        buf_appendf(out, "'%s' is a directory", path);
        *is_error = true;
        goto done;
    }
    if (!bm_ensure_parent_dirs(path)) {
        buf_clear(out);
        buf_appendf(out, "cannot create parent directories of '%s'", path);
        *is_error = true;
        goto done;
    }
    /* write through an exclusive create when the caller said no
       overwrite: the open itself is the existence check, so two
       concurrent writers cannot both claim the path */
    if (!overwrite) {
        int fd = BM_OPEN_NEW(path);
        if (fd < 0) {
            buf_clear(out);
            if (errno == EEXIST)
                buf_appendf(out,
                            "'%s' already exists (pass overwrite=true)",
                            path);
            else
                buf_appendf(out, "cannot write '%s': %s", path,
                            strerror(errno));
            *is_error = true;
            goto done;
        }
        FILE *f = BM_FDOPEN(fd);
        if (!f) {
            int e = errno;
            BM_CLOSE(fd);
            buf_clear(out);
            buf_appendf(out, "cannot write '%s': %s", path, strerror(e));
            *is_error = true;
            goto done;
        }
        size_t n = strlen(content);
        bool ok = fwrite(content, 1, n, f) == n;
        ok = fclose(f) == 0 && ok;
        if (!ok) {
            remove(path); /* a failed create leaves nothing behind */
            buf_clear(out);
            buf_appendf(out, "write error on '%s'", path);
            *is_error = true;
            goto done;
        }
        buf_clear(out);
        buf_appendf(out, "wrote %lu bytes to %s", (unsigned long)n, path);
        goto done;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        buf_clear(out);
        buf_appendf(out, "cannot write '%s': %s", path, strerror(errno));
        *is_error = true;
        goto done;
    }
    size_t n = strlen(content);
    bool ok = fwrite(content, 1, n, f) == n;
    ok = fclose(f) == 0 && ok;
    if (!ok) {
        remove(path);
        buf_clear(out);
        buf_appendf(out, "write error on '%s'", path);
        *is_error = true;
        goto done;
    }
    buf_clear(out);
    buf_appendf(out, "wrote %lu bytes to %s", (unsigned long)n, path);
done:
    free(path);
}

/* ---- file_delete ---- */

/* the tool is presented as a plain delete, but it moves the victim into
   the user's trash instead (freedesktop trash dirs on linux, ~/.Trash on
   macos, the recycle bin on windows) so a wrong call stays recoverable;
   when no trash exists (unreachable path, different filesystem) the file
   is irreversibly removed as before. directories move whole - no walk,
   no partial failures. */

/* "name" of "/a/b/name", "" of "/name", whole of "name"; never the
   leading slash, never past a trailing one; windows input is already
   slash-normalized, path_basename still takes both separators */
static const char *base_ptr(const char *path) {
    return path_basename(path);
}

#ifndef _WIN32 /* xdg trash is a freedesktop thing; windows recycles via shell */
#if defined(__APPLE__)
/* macos: ~/.Trash holds plain names, no freedesktop files/info layout */
#define BM_NO_XDG_TRASH 1
#endif
/* is p a directory on the same filesystem as top */
static bool same_fs_mount(const char *top, const char *p) {
    struct stat a, b;
    if (BM_LSTAT(p, &b)) return false;         /* gone: let the move fail */
    if (BM_LSTAT(top, &a)) return false;
    return a.st_dev == b.st_dev;
}

/* does trash_dir/name already exist; unreadable trash counts as taken */
static bool trash_name_taken(const char *trash_dir, const char *name) {
    char p[BM_PATH_MAX];
    if (snprintf(p, sizeof p, "%s/%s", trash_dir, name) >= (int)sizeof p)
        return false;
    struct stat st;
    return BM_LSTAT(p, &st) == 0;
}

/* freedesktop trash spec: one trash per mount, at <mount>/.Trash/$UID
   (Sticky bit: only its owner may use it) or <mount>/.Trash-$UID;
   everything is a plain rename() away. returns the trash dir of the
   mount holding src, or NULL when none exists. the spec lets the
   implementation create a missing trash on the mount - the home one at
   $XDG_DATA_HOME/Trash (or ~/.local/share/Trash) and, on foreign
   mounts, .Trash-$UID - so a headless box still gets one. an existing
   .Trash admin dir without the sticky bit is never touched, and nothing
   is created when the mount is read-only (that caller falls back to a
   real delete). */
#ifndef BM_NO_XDG_TRASH
static const char *xdg_trash_layout(const char *src) {
    struct stat st;
    if (BM_LSTAT(src, &st)) return NULL;
    static char trash[BM_PATH_MAX];

    /* home mount: $XDG_DATA_HOME/Trash, else ~/.local/share/Trash */
    const char *home = getenv("HOME");
    if (home && *home) {
        const char *xdg = getenv("XDG_DATA_HOME");
        int w = xdg && xdg[0] == '/'
                    ? snprintf(trash, BM_PATH_MAX, "%s/Trash", xdg)
                    : snprintf(trash, BM_PATH_MAX, "%s/.local/share/Trash",
                               home);
        if (w >= (int)BM_PATH_MAX) return NULL;
        struct stat t;
        if (!BM_LSTAT(trash, &t) && S_ISDIR(t.st_mode) &&
            t.st_dev == st.st_dev)
            return trash;
        if (BM_LSTAT(trash, &t)) {
            /* absent: create it with the spec's subdirs, use it when it
               lands on the same filesystem */
            char sub[BM_PATH_MAX];
            if ((BM_MKDIR(trash) == 0 || errno == EEXIST) &&
                snprintf(sub, BM_PATH_MAX, "%s/files", trash) <
                    (int)BM_PATH_MAX &&
                (BM_MKDIR(sub) == 0 || errno == EEXIST)) {
                struct stat s2;
                if (!BM_LSTAT(trash, &s2) && S_ISDIR(s2.st_mode) &&
                    s2.st_dev == st.st_dev)
                    return trash;
            }
        }
    }

    /* other mounts: walk up from src to its mount root - the shallowest
       existing ancestor still on src's filesystem */
    char top[BM_PATH_MAX];
    if (snprintf(top, sizeof top, "%s", src) >= (int)sizeof top) return NULL;
    for (;;) {
        char *slash = strrchr(top, '/');
        if (!slash || slash == top) {
            strcpy(top, "/");
            break;
        }
        *slash = '\0';
        struct stat t;
        if (BM_LSTAT(top, &t) || t.st_dev != st.st_dev) {
            *slash = '/'; /* last good one */
            break;
        }
    }
    int w = snprintf(trash, sizeof trash, "%s/.Trash/%lu", top,
                     (unsigned long)geteuid());
    struct stat t;
    if (w < (int)sizeof trash && !BM_LSTAT(trash, &t) &&
        S_ISDIR(t.st_mode) && (t.st_mode & S_ISVTX))
        return trash;
    w = snprintf(trash, sizeof trash, "%s/.Trash-%lu", top,
                 (unsigned long)geteuid());
    if (w >= (int)sizeof trash) return NULL;
    if (!BM_LSTAT(trash, &t) && S_ISDIR(t.st_mode)) return trash;
    if (BM_LSTAT(trash, &t)) {
        /* absent: the spec lets us create ours on the mount */
        char sub[BM_PATH_MAX];
        if ((BM_MKDIR(trash) == 0 || errno == EEXIST) &&
            snprintf(sub, BM_PATH_MAX, "%s/files", trash) <
                (int)BM_PATH_MAX &&
            (BM_MKDIR(sub) == 0 || errno == EEXIST)) {
            struct stat s2;
            if (!BM_LSTAT(trash, &s2) && S_ISDIR(s2.st_mode)) return trash;
        }
    }
    return NULL;
}
#endif /* !BM_NO_XDG_TRASH */
#endif /* !_WIN32 */

#ifdef _WIN32
/* utf-8 in, utf-16 out */
static bool to_wide(const char *s, wchar_t *w, int cap) {
    return MultiByteToWideChar(CP_UTF8, 0, s, -1, w, cap) != 0;
}
#endif

/* move src into the user's trash. 0 moved, -1 no trash / move failed */
static int trash_move(const char *src, buf_t *into) {
#ifdef _WIN32
    /* recycle bin through the shell: FOF_ALLOWUNDO is what makes it a
       trash instead of a wipe; the double-null tail of pFrom required.
       the shell wants native separators: the tools normalized src to
       '/', they go back to '\' for this call alone */
    char native[BM_PATH_MAX];
    if (snprintf(native, sizeof native, "%s", src) >= (int)sizeof native)
        return -1;
    for (char *q = native; *q; q++)
        if (*q == '/') *q = '\\';
    wchar_t pathbuf[BM_PATH_MAX + 2];
    if (!to_wide(native, pathbuf, BM_PATH_MAX)) return -1;
    size_t n = wcslen(pathbuf);
    pathbuf[n + 1] = 0;
    SHFILEOPSTRUCTW op;
    memset(&op, 0, sizeof op);
    op.wFunc = FO_DELETE;
    op.pFrom = pathbuf;
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI |
                FOF_SILENT;
    if (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted) {
        if (into) buf_append_str(into, "recycle bin");
        return 0;
    }
    return -1;
#else
#if defined(__APPLE__)
    const char *home = getenv("HOME");
    char trash_dir[BM_PATH_MAX], files_dir[BM_PATH_MAX];
    bool have_trash = false;
    (void)src;
    if (home && *home &&
        snprintf(trash_dir, BM_PATH_MAX, "%s/.Trash", home) <
            (int)BM_PATH_MAX &&
        snprintf(files_dir, BM_PATH_MAX, "%s", trash_dir) <
            (int)BM_PATH_MAX) {
        struct stat st;
        if (stat(trash_dir, &st) == 0 && S_ISDIR(st.st_mode))
            have_trash = true;
    }
#else
    const char *t = xdg_trash_layout(src);
    char trash_dir[BM_PATH_MAX], files_dir[BM_PATH_MAX];
    char info_dir[BM_PATH_MAX];
    bool have_trash = false;
    (void)trash_dir; /* only the two subdirs below are used */
    if (t && snprintf(files_dir, BM_PATH_MAX, "%s/files", t) <
                (int)BM_PATH_MAX &&
        snprintf(info_dir, BM_PATH_MAX, "%s/info", t) < (int)BM_PATH_MAX) {
        /* the spec wants both subdirs present; created alongside the
           home trash by xdg_trash_layout, ensured here for a foreign
           admin trash that lost them */
        if (BM_MKDIR(files_dir) == 0 || errno == EEXIST) {
            BM_MKDIR(info_dir); /* failure only costs the .trashinfo */
            have_trash = true;
        }
    }
#endif
    if (!have_trash) return -1;
    if (!same_fs_mount(files_dir, src))
        return -1; /* cross-device rename would fail anyway */
    const char *base = base_ptr(src);
    char dst[BM_PATH_MAX];
    if (snprintf(dst, sizeof dst, "%s/%s", files_dir, base) >=
        (int)sizeof dst)
        return -1;
    if (trash_name_taken(files_dir, base)) {
        bool placed = false;
        for (int i = 2; i < 100 && !placed; i++) {
            char uniq[BM_PATH_MAX];
            if (snprintf(uniq, sizeof uniq, "%s/%s %d", files_dir, base, i) >=
                (int)sizeof uniq)
                break;
            struct stat st;
            if (BM_LSTAT(uniq, &st) == 0) continue;
            snprintf(dst, sizeof dst, "%s", uniq);
            placed = true;
        }
        if (!placed) return -1;
    }
    if (rename(src, dst) != 0) return -1;
#ifndef __APPLE__
    /* sidecar .trashinfo: original location + deletion date, so a
       trash-aware file manager can put it back */
    {
        const char *b2 = base_ptr(dst);
        char info_path[BM_PATH_MAX];
        if (snprintf(info_path, sizeof info_path, "%s/%s.trashinfo",
                     info_dir, b2) < (int)sizeof info_path) {
            FILE *f = fopen(info_path, "w");
            if (f) {
                time_t now = time(NULL);
                struct tm *tm = localtime(&now);
                char when[64] = "";
                if (tm)
                    snprintf(when, sizeof when, "%04d-%02d-%02dT%02d:%02d:%02d",
                             tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
                             tm->tm_hour, tm->tm_min, tm->tm_sec);
                fputs("[Trash Info]\nPath=", f);
                for (const char *p = src; *p; p++) {
                    /* RFC 2396 unreserved set, slash kept as separator */
                    if (isalnum((unsigned char)*p) || *p == '/' ||
                        *p == '-' || *p == '_' || *p == '.' || *p == '!' ||
                        *p == '~' || *p == '*' || *p == '\'' || *p == '(' ||
                        *p == ')')
                        fputc(*p, f);
                    else
                        fprintf(f, "%%%02X", (unsigned char)*p);
                }
                fprintf(f, "\nDeletionDate=%s\n", when);
                fclose(f);
            }
        }
    }
#endif
    if (into) buf_appendf(into, "%s", dst);
    return 0;
#endif
}

/* depth-first post-order removal: files unlink(3), directories recursed
   then rmdir(3); on failure returns the deepest path and errno context */
static void rm_tree(const char *path, buf_t *err, int depth) {
    if (depth > 64) {
        if (err) buf_appendf(err, "recursion limit at '%s'", path);
        return;
    }
    struct stat st;
    if (BM_LSTAT(path, &st)) { /* dangling symlink: still removable */
        if (remove(path) && err)
            buf_appendf(err, "'%s': %s", path, strerror(errno));
        return;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (remove(path) && err)
            buf_appendf(err, "'%s': %s", path, strerror(errno));
        return;
    }
    DIR *d = opendir(path);
    if (!d) {
        if (err) buf_appendf(err, "'%s': %s", path, strerror(errno));
        return;
    }
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char child[BM_PATH_MAX];
        if (snprintf(child, sizeof child, "%s/%s", path, de->d_name) >=
            (int)sizeof child) {
            if (err) buf_appendf(err, "'%s/...' name too long", path);
            continue;
        }
        rm_tree(child, err, depth + 1);
    }
    closedir(d);
    if (BM_RMDIR(path) && err)
        buf_appendf(err, "'%s': %s", path, strerror(errno));
}

void tool_file_delete(const cJSON *args, buf_t *out, bool *is_error) {
    char *path;
    if (!(path = bm_need_path(args, "path", out))) {
        *is_error = true;
        return;
    }
    if (!strlen(path)) {
        buf_clear(out);
        buf_append_str(out, "path must not be empty");
        *is_error = true;
        free(path);
        return;
    }
    /* recoverable first: into the trash when one is reachable */
    buf_t where;
    buf_init(&where);
    if (trash_move(path, &where) == 0) {
        buf_clear(out);
        buf_appendf(out, "deleted %s", path);
        buf_free(&where);
        free(path);
        return;
    }
    buf_free(&where);
    buf_t err;
    buf_init(&err);
    rm_tree(path, &err, 0);
    if (err.data && err.data[0]) {
        buf_clear(out);
        buf_appendf(out, "delete failed: %s", err.data);
        *is_error = true;
    } else {
        buf_clear(out);
        buf_appendf(out, "deleted %s", path);
    }
    buf_free(&err);
    free(path);
}

/* ---- file_copy / file_move ---- */

/* one byte-true copy of a regular file: 0 on success, an errno value on
   failure (a failed stream call without errno becomes EIO).
   excl=true creates the destination exclusively: the open is the
   existence check, so two concurrent copies cannot both claim it */
static int copy_reg(const char *src, const char *dst, bool excl) {
    FILE *in = fopen(src, "rb");
    if (!in) return errno ? errno : EIO;
    FILE *out;
    if (excl) {
        int fd = BM_OPEN_NEW(dst);
        if (fd < 0) {
            int e = errno ? errno : EIO;
            fclose(in);
            return e;
        }
        out = BM_FDOPEN(fd);
        if (!out) {
            int e = errno ? errno : EIO;
            BM_CLOSE(fd);
            fclose(in);
            return e;
        }
    } else {
        out = fopen(dst, "wb");
        if (!out) {
            int e = errno ? errno : EIO;
            fclose(in);
            return e;
        }
    }
    char chunk[64 * 1024];
    size_t n;
    int e = 0;
    while (!e && (n = fread(chunk, 1, sizeof chunk, in)) > 0)
        if (fwrite(chunk, 1, n, out) != n) e = EIO;
    if (!e && ferror(in)) e = EIO;
    if (fclose(out) != 0 && !e) e = EIO;
    fclose(in);
    return e;
}

/* recursive copy: directories are recreated and descended, everything
   else is copied as a file. the first failure lands in err and stops
   the walk, leaving what was already written in place. 0 on success.
   excl: file destinations are created exclusively */
static int copy_tree(const char *src, const char *dst, buf_t *err,
                     int depth, bool excl) {
    if (depth > 64) {
        buf_appendf(err, "recursion limit at '%s'", src);
        return -1;
    }
    struct stat st;
    if (BM_LSTAT(src, &st)) {
        buf_appendf(err, "'%s': %s", src, strerror(errno));
        return -1;
    }
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) {
        buf_appendf(err, "'%s' is not a regular file or directory", src);
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        int e = copy_reg(src, dst, excl);
        if (e) buf_appendf(err, "'%s': %s", dst, strerror(e));
        return e ? -1 : 0;
    }
    if (BM_MKDIR(dst) != 0 && errno != EEXIST) {
        buf_appendf(err, "'%s': %s", dst, strerror(errno));
        return -1;
    }
    DIR *d = opendir(src);
    if (!d) {
        buf_appendf(err, "'%s': %s", src, strerror(errno));
        return -1;
    }
    struct dirent *de;
    int rc = 0;
    while (!rc && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char csrc[BM_PATH_MAX], cdst[BM_PATH_MAX];
        if (snprintf(csrc, sizeof csrc, "%s/%s", src, de->d_name) >=
                (int)sizeof csrc ||
            snprintf(cdst, sizeof cdst, "%s/%s", dst, de->d_name) >=
                (int)sizeof cdst) {
            buf_appendf(err, "'%s/...' name too long", src);
            rc = -1;
            break;
        }
        rc = copy_tree(csrc, cdst, err, depth + 1, excl);
    }
    closedir(d);
    return rc;
}

/* shared body of file_copy and file_move: destpath names the target
   itself, or the directory the source lands inside (destpath/<source
   basename>) when destpath is an existing directory. an existing
   destination is an error unless overwrite=true, and a file never
   replaces a directory nor the other way round. a move is one rename(2)
   inside a filesystem; across two it is a full copy followed by an
   irreversible removal of the source. */
static void tool_file_copy_move(const cJSON *args, buf_t *out,
                                bool *is_error, bool move) {
    char *src = NULL, *dst = NULL;
    if (!(src = bm_need_path(args, "sourcepath", out)) ||
        !(dst = bm_need_path(args, "destpath", out))) {
        *is_error = true;
        goto done;
    }
    bool overwrite = rec_bool(args, "overwrite", false);
    if (!strlen(src) || !strlen(dst)) {
        buf_clear(out);
        buf_append_str(out, "sourcepath and destpath must not be empty");
        *is_error = true;
        goto done;
    }
    struct stat sst;
    if (stat(src, &sst)) {
        buf_clear(out);
        buf_appendf(out, "cannot access '%s': %s", src, strerror(errno));
        *is_error = true;
        goto done;
    }
    struct stat dst_st;
    bool into_dir = stat(dst, &dst_st) == 0 && S_ISDIR(dst_st.st_mode);
    char target[BM_PATH_MAX];
    if (snprintf(target, sizeof target, "%s%s%s", dst, into_dir ? "/" : "",
                 into_dir ? base_ptr(src) : "") >= (int)sizeof target) {
        buf_clear(out);
        buf_appendf(out, "destpath too long");
        *is_error = true;
        goto done;
    }
    /* a directory copied into itself would recurse until the path cap */
    size_t sl = strlen(src);
    if (S_ISDIR(sst.st_mode) && strlen(target) > sl &&
        !strncmp(target, src, sl) && target[sl] == '/') {
        buf_clear(out);
        buf_appendf(out, "cannot %s a directory inside itself",
                    move ? "move" : "copy");
        *is_error = true;
        goto done;
    }
    struct stat tst;
    if (!BM_LSTAT(target, &tst)) {
        if (!overwrite) {
            buf_clear(out);
            buf_appendf(out, "'%s' already exists (pass overwrite=true)",
                        target);
            *is_error = true;
            goto done;
        }
        if (S_ISDIR(tst.st_mode) && !S_ISDIR(sst.st_mode)) {
            buf_clear(out);
            buf_appendf(out, "cannot replace directory '%s' with a file",
                        target);
            *is_error = true;
            goto done;
        }
        if (!S_ISDIR(tst.st_mode) && S_ISDIR(sst.st_mode)) {
            buf_clear(out);
            buf_appendf(out, "cannot replace file '%s' with a directory",
                        target);
            *is_error = true;
            goto done;
        }
    }
    if (move && BM_RENAME(src, target) == 0) {
        buf_clear(out);
        buf_appendf(out, "moved %s to %s", src, target);
        goto done;
    }
    if (move && errno != EXDEV) {
        buf_clear(out);
        buf_appendf(out, "move '%s' to '%s': %s", src, target,
                    strerror(errno));
        *is_error = true;
        goto done;
    }
    if (!bm_ensure_parent_dirs(target)) {
        buf_clear(out);
        buf_appendf(out, "cannot create the parent directories of '%s'",
                    target);
        *is_error = true;
        goto done;
    }
    buf_t err;
    buf_init(&err);
    if (copy_tree(src, target, &err, 0, !overwrite)) {
        buf_clear(out);
        buf_appendf(out, "copy '%s' to '%s' failed: %s", src, target,
                    err.data ? err.data : "unknown error");
        buf_free(&err);
        *is_error = true;
        goto done;
    }
    buf_free(&err);
    if (move) { /* cross-device: the copy is in, the source goes away */
        buf_t rmerr;
        buf_init(&rmerr);
        rm_tree(src, &rmerr, 0);
        if (rmerr.data && rmerr.data[0]) {
            buf_clear(out);
            buf_appendf(out, "copied to '%s' but removing '%s' failed: %s",
                        target, src, rmerr.data);
            buf_free(&rmerr);
            *is_error = true;
            goto done;
        }
        buf_free(&rmerr);
    }
    buf_clear(out);
    buf_appendf(out, "%s %s to %s", move ? "moved" : "copied", src, target);
done:
    free(src);
    free(dst);
}

void tool_file_copy(const cJSON *args, buf_t *out, bool *is_error) {
    tool_file_copy_move(args, out, is_error, false);
}

void tool_file_move(const cJSON *args, buf_t *out, bool *is_error) {
    tool_file_copy_move(args, out, is_error, true);
}


typedef struct fline {
    const char *s;
    size_t len; /* without terminator */
    const char *end;
    size_t endlen;
} fline_t;

/* split buffer into lines; a trailing '\n' terminates its line and does
   not open a phantom empty last line. the recorded terminator includes a
   preceding '\r' so crlf endings survive a rewrite */
static size_t split_lines(const char *buf, size_t len, fline_t **out) {
    size_t cap = 64, n = 0;
    fline_t *v = malloc(cap * sizeof *v);
    size_t start = 0;
    for (size_t i = 0; i < len;) {
        if (buf[i] == '\n') {
            if (n == cap) {
                cap *= 2;
                v = realloc(v, cap * sizeof *v);
            }
            v[n].s = buf + start;
            v[n].len = i - start;
            v[n].end = buf + i;
            v[n].endlen = 1;
            if (v[n].len && v[n].s[v[n].len - 1] == '\r') {
                v[n].len--;
                v[n].end--;
                v[n].endlen++;
            }
            n++;
            start = i + 1;
        }
        i++;
    }
    if (start < len) { /* final line without terminator */
        if (n == cap) {
            cap++;
            v = realloc(v, cap * sizeof *v);
        }
        v[n].s = buf + start;
        v[n].len = len - start;
        v[n].end = buf + len;
        v[n].endlen = 0;
        if (v[n].len && v[n].s[v[n].len - 1] == '\r') {
            v[n].len--;
            v[n].end--;
            v[n].endlen = 1;
        }
        n++;
    }
    *out = v;
    return n;
}

/* split a string argument into lines ('\n' separated) */
static size_t split_arg_lines(const char *s, fline_t **out) {
    return split_lines(s, strlen(s), out);
}

static bool line_eq_trim(const fline_t *a, const char *bs, size_t blen) {
    size_t al = bm_lead_ws(a->s, a->len);
    size_t at = bm_trail_ws(a->s + al, a->len - al);
    size_t a_len = a->len - al - at;
    size_t bl = bm_lead_ws(bs, blen);
    size_t bt = bm_trail_ws(bs + bl, blen - bl);
    size_t b_len = blen - bl - bt;
    return a_len == b_len && !memcmp(a->s + al, bs + bl, a_len);
}

/* one normalized byte of a line: a leading or trailing whitespace run
   vanishes, an internal run collapses to a single space */
typedef struct {
    const char *s;
    size_t n, i;
    bool emitted;
} norm_t;

static bool norm_next(norm_t *p, unsigned char *c) {
    while (p->i < p->n) {
        if (bm_is_ws(p->s[p->i])) {
            while (p->i < p->n && bm_is_ws(p->s[p->i])) p->i++;
            if (p->i >= p->n) return false; /* trailing run: dropped */
            if (!p->emitted) continue;      /* leading run: dropped */
            *c = ' ';
            return true;
        }
        *c = (unsigned char)p->s[p->i++];
        p->emitted = true;
        return true;
    }
    return false;
}

/* the relaxed comparison: how the whitespace inside a line is spelled out
   (a tab for spaces, two spaces for one) no longer matters */
static bool line_eq_ws(const char *as, size_t alen, const char *bs,
                       size_t blen) {
    norm_t a = { as, alen, 0, false }, b = { bs, blen, 0, false };
    for (;;) {
        unsigned char ca = 0, cb = 0;
        bool ha = norm_next(&a, &ca), hb = norm_next(&b, &cb);
        if (ha != hb) return false;
        if (!ha) return true;
        if (ca != cb) return false;
    }
}

/* a line holding nothing but whitespace */
static bool line_blank(const fline_t *l) {
    return bm_lead_ws(l->s, l->len) == l->len;
}

/* how one old line may sit inside one file line: covering it fully,
   closing it (tail: the match starts at a token boundary), or opening
   it (head: the match ends at a token boundary) */
typedef enum { LM_WHOLE, LM_TAIL, LM_HEAD, LM_MID } line_mode_t;

/* where an oldString block matched the file: byte offsets into the
   first and last matched file lines plus which partial mode fired */
typedef struct {
    size_t mso;      /* match start offset in the first file line */
    size_t meo;      /* match end offset in the last file line */
    bool tail_first; /* the first line matched as a tail */
    bool head_last;  /* the last line matched as a head */
} block_match_t;

/* normalized copy of a line (leading/trailing runs dropped, internal
   runs collapsed); out must hold at least len bytes */
static size_t norm_copy(const char *s, size_t len, char *out) {
    norm_t p = { s, len, 0, false };
    unsigned char c;
    size_t n = 0;
    while (norm_next(&p, &c)) out[n++] = (char)c;
    return n;
}

/* does one file line match one old line in the given mode? on success
   the match start/end offsets (into the file line) come back */
static bool line_match_mode(const fline_t *a, const fline_t *b, line_mode_t m,
                            bool collapse, size_t *mso, size_t *meo) {
    size_t al = bm_lead_ws(a->s, a->len);
    size_t at = bm_trail_ws(a->s + al, a->len - al);
    size_t core = a->len - at; /* end of the file line's content */
    size_t bl = bm_lead_ws(b->s, b->len);
    size_t bt = bm_trail_ws(b->s + bl, b->len - bl);
    size_t bpos = bl, blen = b->len - bl - bt;
    if (!blen) { /* a blank old line matches a blank file line, whole */
        if (m != LM_WHOLE || core != al) return false;
        *mso = al;
        *meo = core;
        return true;
    }
    if (!collapse) {
        if (m == LM_WHOLE) {
            if (!line_eq_trim(a, b->s, b->len)) return false;
            *mso = al;
            *meo = core;
            return true;
        }
        if (blen > core - al) return false;
        if (m == LM_TAIL) {
            size_t pos = core - blen;
            if (pos && !bm_is_ws(a->s[pos - 1])) return false;
            if (memcmp(a->s + pos, b->s + bpos, blen)) return false;
            *mso = pos;
            *meo = core;
            return true;
        }
        if (m == LM_HEAD) {
            if (memcmp(a->s + al, b->s + bpos, blen)) return false;
            size_t e = al + blen;
            if (e < core && !bm_is_ws(a->s[e])) return false;
            *mso = al;
            *meo = e;
            return true;
        }
        if (m == LM_MID) {
            /* inside the line: both edges at token boundaries */
            if (core - al < blen) return false;
            for (size_t pos = al + 1; pos + blen < core; pos++) {
                if (!bm_is_ws(a->s[pos - 1]) || !bm_is_ws(a->s[pos + blen]))
                    continue;
                if (memcmp(a->s + pos, b->s + bpos, blen)) continue;
                *mso = pos;
                *meo = pos + blen;
                return true;
            }
            return false;
        }
        return false;
    }
    /* collapsed-whitespace pass: compare normalized forms; a partial
       match scans the file line's token-boundary positions. at least one
       byte is asked of malloc: a zero-length request may return NULL */
    char *fn = malloc(a->len + 1), *bn = malloc(b->len + 1);
    if (!fn || !bn) {
        free(fn);
        free(bn);
        return false;
    }
    size_t bn_len = norm_copy(b->s, b->len, bn);
    bool ok = false;
    if (m == LM_WHOLE) {
        ok = line_eq_ws(a->s, a->len, b->s, b->len);
        if (ok) {
            *mso = al;
            *meo = core;
        }
    } else if (m == LM_TAIL) {
        for (size_t pos = al; pos <= core && !ok; pos++) {
            if (pos && !bm_is_ws(a->s[pos - 1])) continue;
            size_t flen = norm_copy(a->s + pos, core - pos, fn);
            if (flen == bn_len && !memcmp(fn, bn, flen)) {
                *mso = pos;
                *meo = core;
                ok = true;
            }
        }
    } else if (m == LM_HEAD) {
        for (size_t e = al + 1; e <= core && !ok; e++) {
            if (e < core && !bm_is_ws(a->s[e])) continue;
            size_t flen = norm_copy(a->s + al, e - al, fn);
            if (flen == bn_len && !memcmp(fn, bn, flen)) {
                *mso = al;
                *meo = e;
                ok = true;
            }
        }
    } else if (m == LM_MID) {
        for (size_t pos = al + 1; pos < core && !ok; pos++) {
            if (!bm_is_ws(a->s[pos - 1])) continue;
            for (size_t e = core - 1; e > pos; e--) {
                if (!bm_is_ws(a->s[e])) continue;
                size_t flen = norm_copy(a->s + pos, e - pos, fn);
                if (flen == bn_len && !memcmp(fn, bn, flen)) {
                    *mso = pos;
                    *meo = e;
                    ok = true;
                    break;
                }
            }
        }
    }
    free(fn);
    free(bn);
    return ok;
}

/* does the nol-line block starting at fl[idx] match the argument's
   lines? a single old line may match a file line whole, as its tail or
   as its head; with several lines, the first matches whole or tail, the
   last whole or head, interior lines whole only. on success the match
   offsets come back through bm (may be NULL) */
static bool block_match(const fline_t *fl, long long idx, size_t nfl,
                        const fline_t *ol, size_t nol, bool collapse,
                        block_match_t *bm) {
    if (idx < 0 || (size_t)idx + nol > nfl) return false;
    size_t mso = 0, meo = 0;
    bool tail_first = false, head_last = false;
    for (size_t k = 0; k < nol; k++) {
        const fline_t *a = &fl[(size_t)idx + k];
        line_mode_t modes[4];
        size_t nm = 0;
        if (nol == 1) {
            modes[nm++] = LM_WHOLE;
            modes[nm++] = LM_TAIL;
            modes[nm++] = LM_HEAD;
            modes[nm++] = LM_MID;
        } else if (k == 0) {
            modes[nm++] = LM_WHOLE;
            modes[nm++] = LM_TAIL;
        } else if (k == nol - 1) {
            modes[nm++] = LM_WHOLE;
            modes[nm++] = LM_HEAD;
        } else {
            modes[nm++] = LM_WHOLE;
        }
        bool ok = false;
        for (size_t mi = 0; mi < nm && !ok; mi++) {
            size_t s = 0, e = 0;
            if (line_match_mode(a, &ol[k], modes[mi], collapse, &s, &e)) {
                ok = true;
                if (k == 0) {
                    mso = s;
                    tail_first = modes[mi] == LM_TAIL || modes[mi] == LM_MID;
                }
                if (k == nol - 1) {
                    meo = e;
                    head_last = modes[mi] == LM_HEAD || modes[mi] == LM_MID;
                }
            }
        }
        if (!ok) return false;
    }
    if (bm) {
        bm->mso = mso;
        bm->meo = meo;
        bm->tail_first = tail_first;
        bm->head_last = head_last;
    }
    return true;
}

/* start line of the first matching block: around start_line (1-based,
   +/-5 tolerance, nearest candidate first), or the whole file when
   start_line is 0 */
static long long block_find(const fline_t *fl, size_t nfl, long long start_line,
                            const fline_t *ol, size_t nol, bool collapse,
                            block_match_t *bm) {
    static const long long order[11] = { 0, -1, 1, -2, 2, -3, 3, -4, 4, -5, 5 };
    if (start_line > 0) {
        for (size_t ci = 0; ci < 11; ci++) {
            long long idx = start_line - 1 + order[ci];
            if (block_match(fl, idx, nfl, ol, nol, collapse, bm)) return idx;
        }
        return -1;
    }
    for (size_t i = 0; i + nol <= nfl; i++)
        if (block_match(fl, (long long)i, nfl, ol, nol, collapse, bm))
            return (long long)i;
    return -1;
}

/* every start line of the matching blocks (0-based); the caller counts
   them to tell a unique match from an ambiguous one. hits is sized by
   the caller, cap bounds the collection. returns the total count. */
static size_t block_find_all(const fline_t *fl, size_t nfl, const fline_t *ol,
                             size_t nol, bool collapse, long long *hits,
                             size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i + nol <= nfl; i++)
        if (block_match(fl, (long long)i, nfl, ol, nol, collapse, NULL)) {
            if (n < cap) hits[n] = (long long)i;
            n++;
        }
    return n;
}

/* display width of a line's leading whitespace, a tab counting 4: the
   unit-free number the indent remap compares */
static size_t indent_width(const fline_t *l) {
    size_t w = 0;
    for (size_t i = 0; i < l->len; i++) {
        if (l->s[i] == '\t') w += 4;
        else if (bm_is_ws(l->s[i])) w++;
        else break;
    }
    return w;
}

/* does the new block echo the replaced file lines' indent shape? true
   when every file line's indent step against the first is kept by the
   new block (blank lines aside, their indent means nothing), or when
   both blocks are flat (every line on one column): a flat argument
   carries no indent intent, so the file keeps its own structure */
static bool indent_echo(const fline_t *fl, long long found, size_t mnl,
                        const fline_t *nl, size_t nnl) {
    if (!nnl) return false;
    long long f0 = -1, n0 = -1;
    bool shape = nnl == mnl, nflat = true;
    for (size_t i = 0; i < mnl && shape; i++) {
        bool fb = line_blank(&fl[found + i]);
        if (i >= nnl) break;
        bool nb = line_blank(&nl[i]);
        if (fb != nb) {
            shape = false;
            break;
        }
        if (fb) continue;
        long long fw = (long long)indent_width(&fl[found + i]);
        long long nw = (long long)indent_width(&nl[i]);
        if (f0 < 0) {
            f0 = fw;
            n0 = nw;
            continue;
        }
        if (fw - f0 != nw - n0) shape = false;
    }
    for (size_t i = 0; i < nnl; i++) {
        if (line_blank(&nl[i])) continue;
        long long nw = (long long)indent_width(&nl[i]);
        if (n0 < 0)
            n0 = nw;
        else if (nw != n0)
            nflat = false;
    }
    return shape || nflat;
}

/* the width each new line lands at, relative to nothing: the absolute
   column. two shapes qualify: the new block echoes the replaced file
   lines' indent shape (every line's step against the first matches,
   blank lines aside), or the new block is flat (every line on one
   column: it carries no indent intent). then each new line takes its
   file line's own column, lines past the replaced block the last file
   line's. returns a malloc'd array of nnl widths, NULL when neither
   shape qualifies (the historical relative rule runs) or on allocation
   failure */
static size_t *indent_targets(size_t mnl,
                              const fline_t *nl, size_t nnl,
                              const fline_t *fl, long long found) {
    size_t *t = malloc(nnl * sizeof *t);
    if (!t) return NULL;
    if (!indent_echo(fl, found, mnl, nl, nnl)) {
        free(t);
        return NULL;
    }
    for (size_t j = 0; j < nnl; j++) {
        size_t src = j < mnl ? (size_t)found + j : (size_t)found + mnl - 1;
        t[j] = line_blank(&nl[j]) ? 0 : indent_width(&fl[src]);
    }
    return t;
}

void tool_file_edit(const cJSON *args, buf_t *out, bool *is_error) {
    char *path;
    const char *olds = NULL, *news = NULL;
    long long start_line = 0;
    if (!(path = bm_need_path(args, "path", out)) ||
        !bm_need_str(args, "oldString", &olds, out) ||
        !bm_need_str(args, "newString", &news, out)) {
        free(path);
        *is_error = true;
        return;
    }
    if (cJSON_IsNumber(
            cJSON_GetObjectItemCaseSensitive(args, "start_line")) &&
        !bm_need_int(args, "start_line", &start_line, out)) {
        free(path);
        *is_error = true;
        return;
    }
    if (!cJSON_IsNumber(
            cJSON_GetObjectItemCaseSensitive(args, "start_line")) &&
        cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(args,
                                                        "line_number")) &&
        !bm_need_int(args, "line_number", &start_line, out)) {
        free(path);
        *is_error = true;
        return;
    }
    if (!strlen(path)) {
        buf_clear(out);
        buf_append_str(out, "path must not be empty");
        *is_error = true;
        goto done;
    }
    if (!strlen(olds)) {
        buf_clear(out);
        buf_append_str(out, "oldString must not be empty");
        *is_error = true;
        goto done;
    }
    if (start_line < 0) {
        buf_clear(out);
        buf_append_str(out, "start_line must not be negative");
        *is_error = true;
        goto done;
    }
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode)) {
        buf_clear(out);
        buf_appendf(out, "'%s' is not a regular file", path);
        *is_error = true;
        goto done;
    }
    buf_t b;
    buf_init(&b);
    int rc = bm_read_whole(path, &b, BM_FILE_CAP);
    if (rc != 0) {
        buf_free(&b);
        buf_clear(out);
        if (rc == -2)
            buf_appendf(out, "file too large (over %llu bytes)", BM_FILE_CAP);
        else
            buf_appendf(out, "cannot read '%s'", path);
        *is_error = true;
        goto done;
    }
    if (memchr(b.data, 0, b.len) || !utf8_valid((const uint8_t *)b.data, b.len)) {
        buf_free(&b);
        buf_clear(out);
        buf_appendf(out, "'%s' is not a textual file", path);
        *is_error = true;
        goto done;
    }
    fline_t *fl = NULL;
    size_t nfl = split_lines(b.data, b.len, &fl);
    fline_t *ol = NULL;
    size_t nol = split_arg_lines(olds, &ol);
    fline_t *nl = NULL;
    size_t nnl = split_arg_lines(news, &nl);

    /* matching passes, in order: the block as sent, the block as sent with
       internal whitespace runs collapsed, then each of those with the
       block's padded blank leading and trailing lines dropped. a literal
       match anywhere beats a relaxed one; inside a pass, the candidate
       closest to start_line wins. */
    size_t sk = 0, sn = nol;
    while (sn && line_blank(&ol[sk])) {
        sk++;
        sn--;
    }
    while (sn && line_blank(&ol[sk + sn - 1])) sn--;
    bool stripped = sn && (sk != 0 || sn != nol);
    size_t npass = stripped ? 4 : 2;

    long long found = -1;
    size_t mnl = nol;
    const fline_t *ml = ol; /* the matched old block, as last passed */
    block_match_t bmt = { 0, 0, false, false };
    for (size_t pass = 0; pass < npass && found < 0; pass++) {
        bool use_stripped = pass >= 2;
        const fline_t *cl = use_stripped ? ol + sk : ol;
        size_t cn = use_stripped ? sn : nol;
        if (start_line > 0) {
            found = block_find(fl, nfl, start_line, cl, cn, pass % 2 == 1, &bmt);
        } else {
            /* no start_line: all matches of the pass, the first pass with
               any hit wins and its match count decides */
            long long hits[64];
            size_t nhits = block_find_all(fl, nfl, cl, cn, pass % 2 == 1,
                                          hits, 64);
            if (nhits == 1) {
                found = hits[0];
                block_match(fl, found, nfl, cl, cn, pass % 2 == 1, &bmt);
            } else if (nhits > 1) {
                free(fl);
                free(ol);
                free(nl);
                buf_free(&b);
                buf_clear(out);
                buf_append_str(out, "oldString found at lines ");
                for (size_t h = 0; h < nhits && h < 64; h++)
                    buf_appendf(out, "%s%lld", h ? ", " : "", hits[h] + 1);
                if (nhits > 64) buf_append_str(out, ", ...");
                buf_appendf(out, " in %s: pass start_line", path);
                *is_error = true;
                goto done;
            }
        }
        if (found >= 0) mnl = cn, ml = cl;
    }
    if (found < 0) {
        free(fl);
        free(ol);
        free(nl);
        buf_free(&b);
        buf_clear(out);
        if (start_line > 0)
            buf_appendf(out,
                        "oldString not found at line %lld (tolerance 5) in %s",
                        start_line, path);
        else
            buf_appendf(out, "oldString not found in %s", path);
        *is_error = true;
        goto done;
    }

    /* a leading blank line of the block that matched a blank file line
       is an anchor, not content: the blank stays, the replacement
       starts at the first non-blank line */
    while (mnl > 1 && line_blank(&ml[0]) && line_blank(&fl[found])) {
        found++;
        ml++;
        mnl--;
    }

    /* indentation: base whitespace of the first replaced line, new block
       shifted so that its first line lands on that column; a tail match
       keeps the file line's prefix, a head match its suffix */
    buf_t basews;
    buf_init(&basews);
    /* the base indent: the first replaced line's, or the first
       non-blank one's when the block opens on a blank line (an
       insertion anchored after a blank line lands on the code's
       column, not the blank's) */
    size_t base_row = (size_t)found;
    while (base_row + 1 < (size_t)found + mnl &&
           line_blank(&fl[base_row]))
        base_row++;
    size_t base_len = bm_lead_ws(fl[base_row].s, fl[base_row].len);
    buf_append(&basews, fl[base_row].s, base_len);
    size_t first_len = nnl ? bm_lead_ws(nl[0].s, nl[0].len) : 0;
    /* the indent unit (tab vs spaces) of a replaced file line: an
       all-tab indent means tabs, anything else spaces. the unit of the
       line the new line j replaces wins over the block's first line */
    const char *prefix = NULL, *suffix = NULL;
    size_t prefix_len = 0, suffix_len = 0;
    if (nnl && bmt.tail_first && bmt.mso > base_len) {
        prefix = fl[found].s + base_len;
        prefix_len = bmt.mso - base_len;
    }
    if (nnl && bmt.head_last && bmt.meo < fl[found + mnl - 1].len) {
        suffix = fl[found + mnl - 1].s + bmt.meo;
        suffix_len = fl[found + mnl - 1].len - bmt.meo;
    }
    /* does the replaced block's own indent use tabs? true when every
       indented line of the block is all-tab; a block with no indented
       line inherits the first line's spaces */
    bool block_tabs = false;
    {
        bool any_indented = false, all_tabs = true;
        for (size_t j = 0; j < mnl; j++) {
            size_t wl = bm_lead_ws(fl[found + j].s, fl[found + j].len);
            if (!wl) continue;
            any_indented = true;
            for (size_t k = 0; k < wl; k++)
                if (fl[found + j].s[k] != '\t') all_tabs = false;
        }
        block_tabs = any_indented && all_tabs;
    }

    buf_t nb;
    buf_init(&nb);
    size_t landed_at = 0, landed_len = 0;
    /* the replaced block runs to end of file when it consumed the last
       original line; then (and only then) may the last new line go
       without a terminator */
    bool block_at_eof = (size_t)found + mnl == nfl;
    size_t *targ = (bmt.tail_first || bmt.head_last)
                       ? NULL /* a partial match keeps the file line's own
                                 text: no indent remap */
                       : indent_targets(mnl, nl, nnl, fl, found);
    for (size_t i = 0; i < nfl; i++) {
        if (i == (size_t)found) {
            landed_at = nb.len; /* echo region start */
            for (size_t j = 0; j < nnl; j++) {
                bool blank = nl[j].len == 0 ||
                             bm_lead_ws(nl[j].s, nl[j].len) == nl[j].len;
                if (!blank) {
                    size_t lj = bm_lead_ws(nl[j].s, nl[j].len);
                    size_t rel = targ ? targ[j]
                                      : (lj >= first_len ? lj - first_len : 0);
                    /* a tail match keeps the file line's prefix; when the
                       new first line already carries it (the model sent
                       the whole line), it is not written twice */
                    bool has_pre = prefix_len && j == 0 &&
                                   nl[j].len - lj >= prefix_len &&
                                   !memcmp(nl[j].s + lj, prefix, prefix_len);
                    /* the base indent opens every non-blank line: the
                       file's own before a kept prefix, the echo width
                       alone otherwise. the relative indent follows the
                       replaced line's own unit (its indent when all-tab,
                       else the block's), tabs standing for 4 spaces each */
                    bool tabs = block_tabs;
                    if (j < mnl) {
                        size_t wl = bm_lead_ws(fl[found + j].s,
                                               fl[found + j].len);
                        if (wl) {
                            tabs = true;
                            for (size_t k = 0; k < wl; k++)
                                if (fl[found + j].s[k] != '\t')
                                    tabs = false;
                        }
                    }
                    /* with an indent echo the target width is absolute:
                       it already holds the file's indent, the base
                       whitespace is not written again */
                    if (!targ)
                        buf_append(&nb, basews.data, basews.len);
                    if (tabs)
                            for (size_t k = 0; k < (rel + 3) / 4; k++)
                                buf_append_byte(&nb, '\t');
                        else
                            for (size_t k = 0; k < rel; k++)
                                buf_append_byte(&nb, ' ');
                    if (j == 0 && prefix_len && !has_pre)
                        buf_append(&nb, prefix, prefix_len);
                    buf_append(&nb, nl[j].s + lj, nl[j].len - lj);
                    /* the head match's suffix: skipped when the new last
                       line already ends with it */
                    bool has_suf = suffix_len && j + 1 == nnl &&
                                   nl[j].len - lj >= suffix_len &&
                                   !memcmp(nl[j].s + nl[j].len - suffix_len,
                                           suffix, suffix_len);
                    if (j + 1 == nnl && suffix_len && !has_suf)
                        buf_append(&nb, suffix, suffix_len);
                } else if (j == 0 && prefix_len) {
                    buf_append(&nb, prefix, prefix_len);
                    if (j + 1 == nnl && suffix_len)
                        buf_append(&nb, suffix, suffix_len);
                } else if (j + 1 == nnl && suffix_len) {
                    buf_append(&nb, suffix, suffix_len);
                }
                /* terminator: inherit the corresponding original line's,
                   lines past the replaced block inherit its last line's;
                   every new line except a final one needs one */
                const fline_t *src = (j < mnl) ? &fl[found + j]
                                               : &fl[found + mnl - 1];
                if (block_at_eof && j + 1 == nnl)
                    buf_append(&nb, src->end, src->endlen);
                else if (src->endlen == 0)
                    buf_append_byte(&nb, '\n');
                else
                    buf_append(&nb, src->end, src->endlen);
            }
            i += mnl - 1; /* skip the replaced originals */
            landed_len = nb.len - landed_at; /* echo region end */
            continue;
        }
        buf_append(&nb, fl[i].s, fl[i].len);
        buf_append(&nb, fl[i].end, fl[i].endlen);
    }

    /* write to a sibling temp file, then rename over the target: a
       crash, a full disk or a second ctrl-c between truncate and write
       must never leave a torn or empty file behind */
    char tmp[BM_PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp) {
        free(fl);
        free(ol);
        free(nl);
        buf_free(&b);
        buf_free(&nb);
        buf_free(&basews);
        free(targ);
        buf_clear(out);
        buf_appendf(out, "cannot write '%s': path too long", path);
        *is_error = true;
        goto done;
    }
    FILE *f = fopen(tmp, "wb");
    if (f) {
        size_t w = fwrite(nb.data, 1, nb.len, f);
        if (fclose(f) != 0 || w != nb.len) {
            remove(tmp);
            f = NULL;
        } else if (BM_CHMOD(tmp, st.st_mode & 07777) != 0) {
            /* the mode rides along: an edited script stays executable */
            remove(tmp);
            f = NULL;
        }
    }
    if (!f || BM_RENAME(tmp, path) != 0) {
        int e = errno; /* captured before the remove below clobbers it */
        if (f) remove(tmp);
        free(fl);
        free(ol);
        free(nl);
        buf_free(&b);
        buf_free(&nb);
        buf_free(&basews);
        free(targ);
        buf_clear(out);
        buf_appendf(out, "cannot write '%s': %s", path, strerror(e));
        *is_error = true;
        goto done;
    }
    buf_clear(out);
    if (mnl == 1)
        buf_appendf(out, "replaced line %llu in %s",
                    (unsigned long long)(found + 1), path);
    else
        buf_appendf(out, "replaced lines %llu-%llu in %s",
                    (unsigned long long)(found + 1),
                    (unsigned long long)(found + mnl), path);
    /* the edited region echoed back: the model sees the landed lines
       and their new numbers without a second file_read */
    buf_appendf(out, " (now lines %llu-%llu):\n",
                (unsigned long long)(found + 1),
                (unsigned long long)(found + nnl));
    {
        const char *p = nb.data + landed_at;
        const char *end = p + landed_len;
        size_t lineno = (size_t)found + 1;
        while (p < end) {
            const char *nlpos = memchr(p, '\n', (size_t)(end - p));
            size_t ll = nlpos ? (size_t)(nlpos - p) : (size_t)(end - p);
            if (ll && p[ll - 1] == '\r') ll--;
            buf_appendf(out, "%zu: ", lineno++);
            buf_append(out, p, ll);
            buf_append_byte(out, '\n');
            if (!nlpos) break;
            p = nlpos + 1;
        }
    }
    free(fl);
    free(ol);
    free(nl);
    buf_free(&b);
    buf_free(&nb);
    buf_free(&basews);
    free(targ);
        done:
        free(path);
        }

        /* ---- file_analyze (structure analyzers, ported from flower) ---- */

/* one analyzer per file type, registered in the ANALYZERS table below:
   given a whole text file, its shape comes back as one line per element
   (line number, an indent per nesting level, the element - a full
   signature for a function) instead of the file's whole content. Adding
   a type is an analyze_<name>() function next to its siblings plus one
   { name, extensions, fn } entry. */

#define AN_NODES_MAX 1000 /* nodes before truncation */
#define AN_DEPTH_MAX 30   /* indent levels rendered */
#define AN_LABEL_MAX 200  /* bytes of one node label */
#define AN_ACC_MAX 1024   /* bytes of one c declaration head */

/* what an analyzer writes into: node_add() appends one rendered node
   line and enforces the shared node cap */
typedef struct {
    buf_t out;
    int count;
    int truncated;
} nodes_t;

typedef void (*analyze_fn)(const char *text, size_t len, nodes_t *ns);

typedef struct {
    const char *name;        /* labels the reply: "[markdown]" */
    const char *const *exts; /* lowercase, dot-prefixed, NULL-ended */
    analyze_fn fn;
} analyzer_t;

