#include "internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>


/* ================= agent skills ================= */

/* a skill is a directory holding a SKILL.md (yaml frontmatter with at
   least name and description, then the body) or a flat <name>.md file.
   roots are scanned in order, first occurrence of an id wins:
   .agents/skills under the current directory, then under each parent
   up to and including the nearest ancestor holding a .git entry (no
   walk at all outside a git repository), and finally under the home
   directory. inside a root, skills are flat *.md files or SKILL.md
   files nested in grouping directories (up to 6 levels, hidden names
   and node_modules skipped); symlinked directories are followed for
   the top-level check and treated as leaves during the recursion. */

/* the walked skill roots, search order (caller frees with free());
   returns the count, *out malloc'd (NULL when 0) */
static size_t bm_skill_roots(char (**roots)[BM_PATH_MAX]) {
    char cwd[BM_PATH_MAX];
#ifdef _WIN32
    if (!_getcwd(cwd, sizeof cwd)) {
#else
    if (!getcwd(cwd, sizeof cwd)) {
#endif
        *roots = NULL;
        return 0;
    }
    char (*rs)[BM_PATH_MAX] = NULL;
    size_t n = 0, cap = 0;
    /* append a root unless the exact string was seen before */
#define BM_PUSH_ROOT(buf)                                        \
    do {                                                         \
        int dup = 0;                                             \
        for (size_t q = 0; q < n && !dup; q++)                   \
            if (!strcmp(rs[q], (buf))) dup = 1;                  \
        if (!dup) {                                              \
            if (n == cap) {                                      \
                cap = cap ? cap * 2 : 8;                         \
                char (*grown)[BM_PATH_MAX] =                     \
                    realloc(rs, cap * sizeof *rs);               \
                if (!grown) break;                               \
                rs = grown;                                      \
            }                                                    \
            memcpy(rs[n], (buf), BM_PATH_MAX);                   \
            n++;                                                 \
        }                                                        \
    } while (0)
    char r[BM_PATH_MAX];
    if (snprintf(r, sizeof r, "%s/.agents/skills", cwd) < (int)sizeof r)
        BM_PUSH_ROOT(r);
    /* parents up to and including the nearest ancestor with a .git
       entry; when cwd is not inside a git repository, do not walk */
    char dir[BM_PATH_MAX];
    snprintf(dir, sizeof dir, "%s", cwd);
    char git[BM_PATH_MAX];
    for (;;) {
        if (snprintf(git, sizeof git, "%s/.git", dir) >= (int)sizeof git)
            break;
        struct stat st;
        int has_git = !BM_LSTAT(git, &st);
        if (snprintf(r, sizeof r, "%s/.agents/skills", dir) <
            (int)sizeof r)
            BM_PUSH_ROOT(r);
        if (has_git) break;
        char *slash = strrchr(dir, '/');
#ifdef _WIN32
        char *bslash = strrchr(dir, '\\');
        if (bslash && (!slash || bslash > slash)) slash = bslash;
#endif
        if (!slash || slash == dir) break; /* walked past the top */
        if (slash == dir + (strlen(dir) - 1)) break;
        *slash = '\0';
        if (!dir[0]) break;
    }
#ifndef _WIN32
    const char *home = getenv("HOME");
#else
    const char *home = getenv("USERPROFILE");
#endif
    if (home && *home &&
        snprintf(r, sizeof r, "%s/.agents/skills", home) < (int)sizeof r)
        BM_PUSH_ROOT(r);
#undef BM_PUSH_ROOT
    /* keep only existing directories */
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
        struct stat st;
        if (!stat(rs[i], &st) && S_ISDIR(st.st_mode)) {
            if (w != i) memcpy(rs[w], rs[i], BM_PATH_MAX);
            w++;
        }
    }
    *roots = n ? rs : NULL;
    if (!n && rs) free(rs);
    return w;
}

void bm_dir_names_free(char **names, size_t n) {
    for (size_t i = 0; i < n; i++) free(names[i]);
    free(names);
}

/* strcmp for qsort of names lives in util.c as bm_cmp_names */

/* sorted entry names of a directory (not "." / ".."); free with
   bm_dir_names_free */
char **bm_dir_names(const char *path, size_t *nout) {
    *nout = 0;
    DIR *d = opendir(path);
    if (!d) return NULL;
    char **names = NULL;
    size_t n = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            char **grown = realloc(names, cap * sizeof *names);
            if (!grown) {
                bm_dir_names_free(names, n);
                closedir(d);
                return NULL;
            }
            names = grown;
        }
        names[n] = strdup(de->d_name);
        if (!names[n]) {
            bm_dir_names_free(names, n);
            closedir(d);
            return NULL;
        }
        n++;
    }
    closedir(d);
    qsort(names, n, sizeof *names, bm_cmp_names);
    *nout = n;
    return names;
}

/* the line starting at *i in s (len bytes): *ls and *ll point at it (cr
   stripped), *i moves past the newline; false at end of input */
bool bm_next_line(const char *s, size_t len, size_t *i, const char **ls,
                      size_t *ll) {
    if (*i >= len) return false;
    const char *p = s + *i;
    const char *nl = memchr(p, '\n', len - *i);
    *ll = nl ? (size_t)(nl - p) : len - *i;
    if (*ll && p[*ll - 1] == '\r') (*ll)--;
    *ls = p;
    *i += nl ? (size_t)(nl - p) + 1 : len - *i;
    return true;
}

/* the value of a top-level "key:" line inside a yaml frontmatter block
   (first line "---", closed by a second "---"). folded block scalars
   ("|" / ">") join their indented lines with spaces, so the result
   never holds a newline. malloc'd, or NULL when the block or key is
   missing. */
char *bm_fm_value(const char *text, size_t len, const char *key) {
    size_t i = 0;
    const char *ls;
    size_t ll;
    if (!bm_next_line(text, len, &i, &ls, &ll)) return NULL;
    if (ll != 3 || strncmp(ls, "---", 3)) return NULL;
    size_t kl = strlen(key);
    for (;;) {
        if (!bm_next_line(text, len, &i, &ls, &ll)) return NULL;
        if (ll == 3 && !strncmp(ls, "---", 3)) return NULL; /* block closed */
        if (ll > kl && !strncmp(ls, key, kl) && ls[kl] == ':') {
            size_t v = kl + 1;
            while (v < ll && bm_is_ws(ls[v])) v++;
            buf_t b;
            buf_init(&b);
            if (v >= ll || ls[v] == '|' || ls[v] == '>') {
                /* block scalar: the following indented lines, folded */
                while (bm_next_line(text, len, &i, &ls, &ll)) {
                    if (ll == 3 && !strncmp(ls, "---", 3)) break;
                    if (!ll) continue; /* blank lines fold away */
                    if (!bm_is_ws(ls[0])) break; /* dedent: scalar ended */
                    size_t a = 0;
                    while (a < ll && bm_is_ws(ls[a])) a++;
                    if (b.len) buf_append_byte(&b, ' ');
                    buf_append(&b, ls + a, ll - a);
                }
            } else {
                size_t e = ll;
                while (e > v && bm_is_ws(ls[e - 1])) e--;
                buf_append(&b, ls + v, e - v);
            }
            return buf_steal(&b, NULL);
        }
    }
}

/* append one discovered skill to the list (id is a lookup key: the
   grouping dir name, or the flat file name minus .md); ids longer than
   127 bytes and duplicates are dropped (first occurrence wins) */
static void bm_skill_push(bm_skill_t **list, size_t *n, size_t *cap,
                          const char *id, const char *path) {
    if (strlen(id) >= 128) return;
    for (size_t i = 0; i < *n; i++)
        if (!strcmp((*list)[i].id, id)) return;
    if (*n == *cap) {
        size_t ncap = *cap ? *cap * 2 : 16;
        bm_skill_t *grown = realloc(*list, ncap * sizeof *grown);
        if (!grown) return;
        *list = grown;
        *cap = ncap;
    }
    bm_skill_t *sk = &(*list)[*n];
    snprintf(sk->id, sizeof sk->id, "%s", id);
    if (snprintf(sk->path, sizeof sk->path, "%s", path) >=
        (int)sizeof sk->path)
        return;
    (*n)++;
}

/* grouping-dir recursion: find SKILL.md in dir itself (already checked
   by the caller) or in its subdirectories, depth levels below the
   root; a dir directly holding SKILL.md is recorded and not descended
   into; lstat classifies entries so symlinked dirs stay leaves */
static void bm_skill_scan_group(const char *dir, int depth,
                                bm_skill_t **list, size_t *n,
                                size_t *cap) {
    if (depth > 6) return;
    size_t nn = 0;
    char **names = bm_dir_names(dir, &nn);
    for (size_t e = 0; names && e < nn; e++) {
        if (names[e][0] == '.' || !strcmp(names[e], "node_modules")) continue;
        char sub[BM_PATH_MAX];
        if (snprintf(sub, sizeof sub, "%s/%s", dir, names[e]) >=
            (int)sizeof sub)
            continue;
        struct stat st;
        if (BM_LSTAT(sub, &st) || !S_ISDIR(st.st_mode)) continue;
        char sk[BM_PATH_MAX];
        if (snprintf(sk, sizeof sk, "%s/SKILL.md", sub) >= (int)sizeof sk)
            continue;
        if (!stat(sk, &st) && S_ISREG(st.st_mode)) {
            bm_skill_push(list, n, cap, names[e], sk);
            continue; /* skill dir: do not descend */
        }
        bm_skill_scan_group(sub, depth + 1, list, n, cap);
    }
    bm_dir_names_free(names, nn);
}

/* one root: flat <name>.md files plus SKILL.md in grouping dirs */
static void bm_skill_scan_root(const char *root, bm_skill_t **list,
                               size_t *n, size_t *cap) {
    size_t nn = 0;
    char **names = bm_dir_names(root, &nn);
    for (size_t e = 0; names && e < nn; e++) {
        char p[BM_PATH_MAX];
        if (snprintf(p, sizeof p, "%s/%s", root, names[e]) >=
            (int)sizeof p)
            continue;
        struct stat st;
        size_t nl = strlen(names[e]);
        /* flat skill file: regular <name>.md (case-sensitive suffix) */
        if (nl > 3 && !strcmp(names[e] + nl - 3, ".md") &&
            !stat(p, &st) && S_ISREG(st.st_mode)) {
            char id[128];
            if (nl - 3 >= sizeof id) continue;
            memcpy(id, names[e], nl - 3);
            id[nl - 3] = '\0';
            bm_skill_push(list, n, cap, id, p);
            continue;
        }
        /* directory (stat follows symlinks): <dir>/SKILL.md, or a
           grouping dir recursed into */
        if (stat(p, &st) || !S_ISDIR(st.st_mode)) continue;
        char sk[BM_PATH_MAX];
        if (snprintf(sk, sizeof sk, "%s/SKILL.md", p) >= (int)sizeof sk)
            continue;
        if (!stat(sk, &st) && S_ISREG(st.st_mode)) {
            bm_skill_push(list, n, cap, names[e], sk);
            continue;
        }
        bm_skill_scan_group(p, 1, list, n, cap);
    }
    bm_dir_names_free(names, nn);
}

/* the discovered skills, in scan order (first occurrence of an id
   wins); returns the count, *out malloc'd (NULL when 0); free with
   bm_skill_list_free */
size_t bm_skill_list(bm_skill_t **out) {
    *out = NULL;
    char (*roots)[BM_PATH_MAX] = NULL;
    size_t nroots = bm_skill_roots(&roots);
    bm_skill_t *list = NULL;
    size_t n = 0, cap = 0;
    for (size_t r = 0; r < nroots; r++)
        bm_skill_scan_root(roots[r], &list, &n, &cap);
    free(roots);
    if (!n) {
        free(list);
        return 0;
    }
    *out = list;
    return n;
}

void bm_skill_list_free(bm_skill_t *l) {
    free(l);
}

/* the installed skills as the /skills picker lists them: one json object
   per skill in discovery order - id (the lookup key), name (the
   frontmatter's, the id when absent) and description ("" when absent).
   the frontmatter of every skill file is read for it; an unreadable file
   still lists with its id. NULL when none is installed or on allocation
   failure. free with cJSON_Delete */
cJSON *builtin_skills_catalog(void) {
    bm_skill_t *skills = NULL;
    size_t n = bm_skill_list(&skills);
    cJSON *arr = cJSON_CreateArray();
    if (!arr) {
        bm_skill_list_free(skills);
        return NULL;
    }
    for (size_t i = 0; i < n; i++) {
        char *nm = NULL, *ds = NULL;
        buf_t b;
        buf_init(&b);
        if (bm_read_whole(skills[i].path, &b, BM_FILE_CAP) == 0 &&
            !memchr(b.data ? b.data : "", 0, b.len)) {
            nm = bm_fm_value(b.data, b.len, "name");
            ds = bm_fm_value(b.data, b.len, "description");
        }
        buf_free(&b);
        cJSON *it = cJSON_CreateObject();
        if (!it) {
            free(nm);
            free(ds);
            cJSON_Delete(arr);
            bm_skill_list_free(skills);
            return NULL;
        }
        cJSON_AddStringToObject(it, "id", skills[i].id);
        cJSON_AddStringToObject(it, "name", nm && *nm ? nm : skills[i].id);
        cJSON_AddStringToObject(it, "description", ds ? ds : "");
        free(nm);
        free(ds);
        cJSON_AddItemToArray(arr, it);
    }
    bm_skill_list_free(skills);
    return arr;
}

/* case-insensitive non-overlapping occurrence count of needle in a
   byte range (ascii case folding, like bm_ci_contains) */
static unsigned long long ci_count(const char *hay, size_t haylen,
                                   const char *needle) {
    size_t nl = strlen(needle);
    if (!nl || nl > haylen) return 0;
    unsigned long long n = 0;
    for (size_t i = 0; i + nl <= haylen; i++) {
        size_t k = 0;
        while (k < nl && tolower((unsigned char)hay[i + k]) ==
                             tolower((unsigned char)needle[k]))
            k++;
        if (k == nl) {
            n++;
            i += nl - 1;
        }
    }
    return n;
}

/* split on whitespace, in place; at most max pointers */
static size_t split_kw(char *s, char **out, size_t max) {
    size_t n = 0;
    char *p = s;
    while (*p && n < max) {
        while (*p && bm_is_ws(*p)) p++;
        if (!*p) break;
        out[n++] = p;
        while (*p && !bm_is_ws(*p)) p++;
        if (*p) *p++ = '\0';
    }
    return n;
}

/* ---- skills tools ---- */

typedef struct skill_hit {
    char *name, *desc;
    unsigned long long count;
    size_t seq;
} skill_hit_t;

static int cmp_hits(const void *a, const void *b) {
    const skill_hit_t *x = a, *y = b;
    if (x->count != y->count) return x->count > y->count ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

void tool_skills_search(const cJSON *args, buf_t *out, bool *is_error) {
    const char *keywords = NULL;
    if (!bm_need_str(args, "keywords", &keywords, out)) {
        *is_error = true;
        return;
    }
    char *kcopy = strdup(keywords);
    char *kws[64];
    size_t nkws = kcopy ? split_kw(kcopy, kws, 64) : 0;
    if (!nkws) {
        free(kcopy);
        buf_clear(out);
        buf_append_str(out, "keywords must not be empty");
        *is_error = true;
        return;
    }
    bm_skill_t *skills = NULL;
    size_t nskills = bm_skill_list(&skills);
    if (!nskills) {
        free(kcopy);
        buf_clear(out);
        buf_append_str(out, "no skills directory found (looked in "
                            ".agents/skills from the current directory up "
                            "to the repository root, and ~/.agents/skills)");
        *is_error = true;
        return;
    }
    skill_hit_t *hits = NULL;
    size_t nh = 0, caph = 0, seq = 0;
    for (size_t s = 0; s < nskills; s++) {
        buf_t b;
        buf_init(&b);
        if (bm_read_whole(skills[s].path, &b, BM_SEARCH_CAP) == 0 &&
            !memchr(b.data ? b.data : "", 0, b.len)) {
            unsigned long long total = 0;
            for (size_t k = 0; k < nkws; k++)
                total += ci_count(b.data ? b.data : "", b.len, kws[k]);
            if (total) {
                char *nm = bm_fm_value(b.data, b.len, "name");
                char *ds = bm_fm_value(b.data, b.len, "description");
                if (!nm) nm = strdup(skills[s].id);
                if (!ds) ds = strdup("");
                if (nh == caph) {
                    size_t ncaph = caph ? caph * 2 : 16;
                    skill_hit_t *grown = realloc(hits, ncaph * sizeof *hits);
                    if (grown) {
                        hits = grown;
                        caph = ncaph;
                    }
                }
                if (nh < caph) {
                    hits[nh].name = nm;
                    hits[nh].desc = ds;
                    hits[nh].count = total;
                    hits[nh].seq = seq++;
                    nh++;
                } else {
                    free(nm);
                    free(ds);
                }
            }
        }
        buf_free(&b);
    }
    free(kcopy);
    bm_skill_list_free(skills);
    qsort(hits, nh, sizeof *hits, cmp_hits);
    for (size_t i = 0; i < nh; i++) {
        if (i) buf_append_byte(out, '\n');
        buf_appendf(out, "name: %s\ndescription: %s\n", hits[i].name,
                    hits[i].desc);
        free(hits[i].name);
        free(hits[i].desc);
    }
    free(hits);
    if (!nh) buf_append_str(out, "no matching skills");
    bm_sanitize_utf8(out);
}

void tool_skills_read(const cJSON *args, buf_t *out, bool *is_error) {
    const char *name = NULL;
    if (!bm_need_str(args, "name", &name, out)) {
        *is_error = true;
        return;
    }
    if (!strlen(name)) {
        buf_clear(out);
        buf_append_str(out, "name must not be empty");
        *is_error = true;
        return;
    }
    bm_skill_t *skills = NULL;
    size_t nskills = bm_skill_list(&skills);
    char path[BM_PATH_MAX] = "";
    for (size_t s = 0; s < nskills && !path[0]; s++) {
        if (!strcmp(skills[s].id, name)) {
            snprintf(path, sizeof path, "%s", skills[s].path);
        } else {
            /* no id match: the frontmatter name decides */
            buf_t fb;
            buf_init(&fb);
            if (bm_read_whole(skills[s].path, &fb, BM_SEARCH_CAP) == 0) {
                char *nm = bm_fm_value(fb.data, fb.len, "name");
                if (nm && !strcmp(nm, name))
                    snprintf(path, sizeof path, "%s", skills[s].path);
                free(nm);
            }
            buf_free(&fb);
        }
    }
    bm_skill_list_free(skills);
    if (!path[0]) {
        buf_clear(out);
        buf_appendf(out, "no skill named '%s'", name);
        *is_error = true;
        return;
    }
    buf_t b;
    buf_init(&b);
    int rc = bm_read_whole(path, &b, BM_FILE_CAP);
    if (rc != 0 || memchr(b.data ? b.data : "", 0, b.len) ||
        !utf8_valid((const uint8_t *)(b.data ? b.data : ""), b.len)) {
        buf_free(&b);
        buf_clear(out);
        if (rc == -2)
            buf_appendf(out, "skill '%s' is too large", name);
        else if (rc == -1)
            buf_appendf(out, "cannot read skill '%s'", name);
        else
            buf_append_str(out, "the skill file is not textual");
        *is_error = true;
        return;
    }
    buf_clear(out);
    buf_append(out, b.data, b.len);
    buf_free(&b);
    bm_sanitize_utf8(out);
}
