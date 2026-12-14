/*
 * minipkg - small, parallel-downloading, libsolv-based .deb package manager
 *
 * Commands:
 *   refresh            downloads source lists (Packages.xz/gz) in parallel
 *   search <pattern>   searches package name / summary
 *   install <pkg..>    resolves dependencies, downloads .debs in parallel, runs dpkg -i
 *   remove <pkg..>     removes packages (dpkg --remove)
 *   purge <pkg..>      removes packages with configuration (dpkg --purge)
 *   upgrade            upgrades all installed packages
 *
 * Note: there is no "update"; use "refresh" instead.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <curl/curl.h>

#include <solv/chksum.h>
#include <solv/pool.h>
#include <solv/poolarch.h>
#include <solv/queue.h>
#include <solv/repo.h>
#include <solv/selection.h>
#include <solv/solver.h>
#include <solv/solv_xfopen.h>
#include <solv/transaction.h>
#include <solv/repo_deb.h>

#define VERSION "0.1.0"

/* ---- configuration ----------------------------------------------------- */

static const char *conf_file = NULL;   /* NULL = apt + minipkg defaults */
static const char *lists_dir = "/var/lib/minipkg/lists";
static const char *cache_dir = "/var/cache/minipkg/archives";
static char arch[32] = "amd64";
static int opt_yes = 0;
static int opt_jobs = 8;

static void init_paths(void)
{
    const char *e;
    if ((e = getenv("MINIPKG_SOURCES"))) conf_file = e;
    if ((e = getenv("MINIPKG_LISTS")))   lists_dir = e;
    if ((e = getenv("MINIPKG_CACHE")))   cache_dir = e;

    FILE *p = popen("dpkg --print-architecture 2>/dev/null", "r");
    if (p) {
        char b[32];
        if (fgets(b, sizeof b, p)) {
            b[strcspn(b, "\r\n")] = 0;
            if (b[0]) snprintf(arch, sizeof arch, "%s", b);
        }
        pclose(p);
    }
}

/* ---- helpers ----------------------------------------------------------- */

static char *xstrdup(const char *s)
{
    char *p = strdup(s);
    if (!p) { perror("strdup"); exit(1); }
    return p;
}

static char *fmt(const char *f, ...)
{
    va_list ap;
    char *r;
    va_start(ap, f);
    if (vasprintf(&r, f, ap) < 0) { perror("vasprintf"); exit(1); }
    va_end(ap);
    return r;
}

static int mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) && errno != EEXIST) return -1;
    return 0;
}

static char *sanitize(const char *s)
{
    char *r = xstrdup(s);
    for (char *p = r; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '.' && *p != '-') *p = '_';
    return r;
}

static int need_root(void)
{
    if (geteuid() != 0 && !getenv("MINIPKG_NOROOT")) {
        fprintf(stderr, "Root privileges are required for this command.\n");
        return 0;
    }
    return 1;
}

static int confirm(void)
{
    if (opt_yes) return 1;
    printf("Continue? [Y/n] ");
    fflush(stdout);
    char b[16];
    if (!fgets(b, sizeof b, stdin)) return 0;
    return b[0] == '\n' || b[0] == 'y' || b[0] == 'Y';
}

static int run_cmd(char **argv)
{
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return -1; }
    if (pid == 0) {
        execvp(argv[0], argv);
        perror(argv[0]);
        _exit(127);
    }
    int st;
    if (waitpid(pid, &st, 0) < 0) { perror("waitpid"); return -1; }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ---- parallel download (libcurl multi) --------------------------------- */

typedef struct Job {
    char *url[2];   /* URLs to try in order (e.g., .xz then .gz) */
    char *path[2];  /* target file for each URL */
    int n, cur, ok;
    char *label;
    FILE *fp;
} Job;

static size_t write_cb(void *p, size_t s, size_t n, void *u)
{
    return fwrite(p, s, n, ((Job *)u)->fp);
}

static int start_attempt(CURLM *m, Job *j)
{
    char *part = fmt("%s.part", j->path[j->cur]);
    j->fp = fopen(part, "wb");
    if (!j->fp) { perror(part); free(part); return -1; }
    free(part);

    CURL *h = curl_easy_init();
    curl_easy_setopt(h, CURLOPT_URL, j->url[j->cur]);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, j);
    curl_easy_setopt(h, CURLOPT_PRIVATE, j);
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "minipkg/" VERSION);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1000L);
    curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(h, CURLOPT_PIPEWAIT, 1L);
    curl_multi_add_handle(m, h);
    return 0;
}

/* Returns the number of failed jobs. */
static int download_all(Job *jobs, int n, int par)
{
    if (n == 0) return 0;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    CURLM *m = curl_multi_init();
    curl_multi_setopt(m, CURLMOPT_MAX_TOTAL_CONNECTIONS, (long)par);

    int next = 0, running = 0, fail = 0;
    while (next < n && running < par) {
        if (start_attempt(m, &jobs[next]) == 0) running++; else fail++;
        next++;
    }

    while (running > 0) {
        int still = 0;
        curl_multi_perform(m, &still);

        CURLMsg *msg;
        int left;
        while ((msg = curl_multi_info_read(m, &left))) {
            if (msg->msg != CURLMSG_DONE) continue;
            Job *j = NULL;
            curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, (char **)&j);
            CURLcode rc = msg->data.result;
            curl_multi_remove_handle(m, msg->easy_handle);
            curl_easy_cleanup(msg->easy_handle);
            fclose(j->fp);
            j->fp = NULL;

            char *part = fmt("%s.part", j->path[j->cur]);
            if (rc == CURLE_OK) {
                if (rename(part, j->path[j->cur]) == 0) {
                    j->ok = 1;
                    printf("  [done]  %s\n", j->label);
                } else {
                    perror(j->path[j->cur]);
                    fail++;
                }
                running--;
            } else {
                unlink(part);
                if (j->cur + 1 < j->n) {         /* try fallback URL */
                    j->cur++;
                    if (start_attempt(m, j) == 0) { free(part); continue; }
                }
                fprintf(stderr, "  [ERROR] %s: %s\n", j->label, curl_easy_strerror(rc));
                fail++;
                running--;
            }
            free(part);

            while (next < n && running < par) {
                if (start_attempt(m, &jobs[next]) == 0) running++; else fail++;
                next++;
            }
        }
        if (running > 0 && still > 0) curl_multi_poll(m, NULL, 0, 1000, NULL);
    }

    curl_multi_cleanup(m);
    curl_global_cleanup();
    return fail;
}

/* ---- sources ----------------------------------------------------------- */

typedef struct { char *base, *purl, *name; } Src;

static void add_src(Src **v, int *n, int *cap, char *base, char *purl, char *name)
{
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 8;
        *v = realloc(*v, *cap * sizeof **v);
        if (!*v) { perror("realloc"); exit(1); }
    }
    (*v)[*n].base = base;
    (*v)[*n].purl = purl;
    (*v)[*n].name = name;
    (*n)++;
}

/* ---- apt-compatible source reader --------------------------------------
 * Read paths (only that file/directory if MINIPKG_SOURCES is set):
 *   /etc/minipkg/sources.list
 *   /etc/apt/sources.list                 (one-line-style format)
 *   /etc/apt/sources.list.d/*.list        (one-line-style format)
 *   /etc/apt/sources.list.d/*.sources     (deb822 format)
 */

static int src_seen(Src *v, int n, const char *name)
{
    for (int i = 0; i < n; i++)
        if (!strcmp(v[i].name, name)) return 1;
    return 0;
}

static void push_src(Src **v, int *n, int *cap, char *base, char *purl, char *name)
{
    if (src_seen(*v, *n, name)) { free(base); free(purl); free(name); return; }
    add_src(v, n, cap, base, purl, name);
}

static int split_words(char *s, char **out, int max)
{
    int n = 0;
    char *sp, *t;
    for (t = strtok_r(s, " \t\r\n,", &sp); t && n < max; t = strtok_r(NULL, " \t\r\n,", &sp))
        out[n++] = t;
    return n;
}

/* Does a list like "amd64,i386" include our architecture? Empty list = yes. */
static int arch_ok(const char *list)
{
    if (!list || !*list) return 1;
    char *cp = xstrdup(list);
    char *w[32];
    int nw = split_words(cp, w, 32), ok = (nw == 0);
    for (int i = 0; i < nw; i++)
        if (!strcmp(w[i], arch) || !strcmp(w[i], "all")) ok = 1;
    free(cp);
    return ok;
}

static void add_entry(Src **v, int *n, int *cap, const char *url_in, const char *suite,
                      char **comps, int ncomps)
{
    char *url = xstrdup(url_in);
    size_t ul = strlen(url);
    while (ul > 1 && url[ul - 1] == '/') url[--ul] = 0;
    size_t sl = strlen(suite);
    if (sl == 0) { free(url); return; }

    if (suite[sl - 1] == '/') {                   /* flat repository */
        char *s2 = xstrdup(suite);
        s2[sl - 1] = 0;
        char *base = (s2[0] == 0 || !strcmp(s2, ".")) ? xstrdup(url) : fmt("%s/%s", url, s2);
        char *tmp = fmt("%s_%s", url, suite);
        push_src(v, n, cap, base, fmt("%s/Packages", base), sanitize(tmp));
        free(tmp);
        free(s2);
    } else {
        for (int i = 0; i < ncomps; i++) {
            char *tmp = fmt("%s_%s_%s_%s", url, suite, comps[i], arch);
            push_src(v, n, cap, xstrdup(url),
                     fmt("%s/dists/%s/%s/binary-%s/Packages", url, suite, comps[i], arch),
                     sanitize(tmp));
            free(tmp);
        }
    }
    free(url);
}

/* one-line-style format:  deb [options] URL suite comp...  */
static void parse_list_file(const char *path, Src **v, int *n, int *cap)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;

        char *tok[64];
        int nt = 0, in_opt = 0;
        const char *opt_arch = NULL;
        char *sp, *t;
        for (t = strtok_r(line, " \t\r\n", &sp); t && nt < 64;
             t = strtok_r(NULL, " \t\r\n", &sp)) {
            if (t[0] == '[' || in_opt) {
                char *o = (t[0] == '[') ? t + 1 : t;
                size_t l = strlen(o);
                in_opt = 1;
                if (l && o[l - 1] == ']') { o[l - 1] = 0; in_opt = 0; }
                if (!strncmp(o, "arch=", 5)) opt_arch = o + 5;
                continue;
            }
            tok[nt++] = t;
        }
        if (nt < 3 || strcmp(tok[0], "deb") != 0) continue;
        if (opt_arch && !arch_ok(opt_arch)) continue;
        add_entry(v, n, cap, tok[1], tok[2], tok + 3, nt - 3);
    }
    fclose(f);
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    size_t l = strlen(s);
    while (l && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' ' || s[l - 1] == '\t'))
        s[--l] = 0;
    return s;
}

typedef struct { char *types, *uris, *suites, *comps, *archs, *enabled; } Stanza;

static void stanza_flush(Stanza *z, Src **v, int *n, int *cap)
{
    int is_deb = 0;
    if (z->types) {
        char *cp = xstrdup(z->types), *w[16];
        int nw = split_words(cp, w, 16);
        for (int i = 0; i < nw; i++)
            if (!strcmp(w[i], "deb")) is_deb = 1;
        free(cp);
    }
    int disabled = z->enabled && !strcasecmp(trim(z->enabled), "no");

    if (is_deb && !disabled && z->uris && z->suites && arch_ok(z->archs)) {
        char *uris[32], *suites[32], *comps[64];
        int nu = split_words(z->uris, uris, 32);
        int ns = split_words(z->suites, suites, 32);
        int nc = z->comps ? split_words(z->comps, comps, 64) : 0;
        for (int u = 0; u < nu; u++)
            for (int s = 0; s < ns; s++)
                add_entry(v, n, cap, uris[u], suites[s], comps, nc);
    }
    free(z->types); free(z->uris); free(z->suites);
    free(z->comps); free(z->archs); free(z->enabled);
    memset(z, 0, sizeof *z);
}

/* deb822 format (*.sources) */
static void parse_deb822_file(const char *path, Src **v, int *n, int *cap)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    Stanza z;
    memset(&z, 0, sizeof z);
    char **cur = NULL;
    char line[8192];

    for (;;) {
        char *r = fgets(line, sizeof line, f);
        int blank = !r || line[strspn(line, " \t\r\n")] == 0;
        if (blank) {
            stanza_flush(&z, v, n, cap);
            cur = NULL;
            if (!r) break;
            continue;
        }
        if (line[0] == '#') continue;
        if (line[0] == ' ' || line[0] == '\t') {       /* continuation line */
            if (cur) {
                char *nv = fmt("%s %s", *cur ? *cur : "", trim(line));
                free(*cur);
                *cur = nv;
            }
            continue;
        }
        char *c = strchr(line, ':');
        if (!c) { cur = NULL; continue; }
        *c = 0;
        const char *key = line;
        char *val = trim(c + 1);

        cur = NULL;
        if      (!strcasecmp(key, "Types"))         cur = &z.types;
        else if (!strcasecmp(key, "URIs"))          cur = &z.uris;
        else if (!strcasecmp(key, "Suites"))        cur = &z.suites;
        else if (!strcasecmp(key, "Components"))    cur = &z.comps;
        else if (!strcasecmp(key, "Architectures")) cur = &z.archs;
        else if (!strcasecmp(key, "Enabled"))       cur = &z.enabled;
        if (cur) { free(*cur); *cur = xstrdup(val); }
    }
    fclose(f);
}

static int has_suffix(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}

static void parse_one(const char *path, Src **v, int *n, int *cap)
{
    if (has_suffix(path, ".sources")) parse_deb822_file(path, v, n, cap);
    else                              parse_list_file(path, v, n, cap);
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void parse_dir(const char *dir, Src **v, int *n, int *cap)
{
    DIR *d = opendir(dir);
    if (!d) return;
    char **names = NULL;
    int nn = 0, nc = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!has_suffix(e->d_name, ".list") && !has_suffix(e->d_name, ".sources")) continue;
        if (nn == nc) {
            nc = nc ? nc * 2 : 16;
            names = realloc(names, nc * sizeof *names);
            if (!names) { perror("realloc"); exit(1); }
        }
        names[nn++] = fmt("%s/%s", dir, e->d_name);
    }
    closedir(d);
    qsort(names, nn, sizeof *names, cmp_str);
    for (int i = 0; i < nn; i++) { parse_one(names[i], v, n, cap); free(names[i]); }
    free(names);
}

static void parse_any(const char *path, Src **v, int *n, int *cap)
{
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) parse_dir(path, v, n, cap);
    else                     parse_one(path, v, n, cap);
}

static int read_sources(Src **out)
{
    Src *v = NULL;
    int n = 0, cap = 0;
    if (conf_file) {
        parse_any(conf_file, &v, &n, &cap);
    } else {
        parse_any("/etc/minipkg/sources.list", &v, &n, &cap);
        parse_any("/etc/apt/sources.list", &v, &n, &cap);
        parse_any("/etc/apt/sources.list.d", &v, &n, &cap);
    }
    *out = v;
    return n;
}

static int cmd_refresh(void)
{
    if (!need_root()) return 1;
    Src *src;
    int n = read_sources(&src);
    if (n < 0) return 1;
    if (n == 0) {
        fprintf(stderr, "No 'deb' sources found (/etc/apt/sources.list, sources.list.d, /etc/minipkg).\n");
        return 1;
    }
    if (mkdir_p(lists_dir) < 0) { perror(lists_dir); return 1; }

    Job *jobs = calloc(n, sizeof *jobs);
    for (int i = 0; i < n; i++) {
        jobs[i].n = 2;
        jobs[i].url[0] = fmt("%s.xz", src[i].purl);
        jobs[i].url[1] = fmt("%s.gz", src[i].purl);
        jobs[i].path[0] = fmt("%s/%s.xz", lists_dir, src[i].name);
        jobs[i].path[1] = fmt("%s/%s.gz", lists_dir, src[i].name);
        jobs[i].label = xstrdup(src[i].purl);
    }

    printf("Refreshing %d lists (up to %d parallel downloads)...\n", n, opt_jobs);
    int fail = download_all(jobs, n, opt_jobs);

    for (int i = 0; i < n; i++)
        if (jobs[i].ok) unlink(jobs[i].path[1 - jobs[i].cur]);  /* remove previous extension */

    if (fail) fprintf(stderr, "%d list(s) could not be downloaded.\n", fail);
    else printf("All lists refreshed.\n");
    return fail ? 1 : 0;
}

/* ---- libsolv pool ------------------------------------------------------ */

static Pool *make_pool(void)
{
    Pool *pool = pool_create();
    pool_setdisttype(pool, DISTTYPE_DEB);
    char *pol = fmt("%s:all", arch);
    pool_setarchpolicy(pool, pol);
    free(pol);
    return pool;
}

/* Loads installed packages (and repositories if requested). Returns loaded repo count. */
static int load_repos(Pool *pool, int with_available)
{
    Repo *inst = repo_create(pool, "@System");
    repo_add_debdb(inst, 0);
    pool_set_installed(pool, inst);

    int loaded = 0;
    if (with_available) {
        Src *src;
        int n = read_sources(&src);
        if (n < 0) return -1;
        for (int i = 0; i < n; i++) {
            const char *ext[2] = { "xz", "gz" };
            FILE *fp = NULL;
            for (int e = 0; e < 2 && !fp; e++) {
                char *p = fmt("%s/%s.%s", lists_dir, src[i].name, ext[e]);
                fp = solv_xfopen(p, "r");
                free(p);
            }
            if (!fp) {
                fprintf(stderr, "Warning: no list for %s (run 'minipkg refresh' first).\n",
                        src[i].purl);
                continue;
            }
            Repo *r = repo_create(pool, src[i].base);  /* name = download base URL */
            repo_add_debpackages(r, fp, 0);
            fclose(fp);
            loaded++;
        }
    }
    pool_createwhatprovides(pool);
    return loaded;
}

/* Is there a twin copy of the same name+version in another repo? */
static int has_twin(Pool *pool, Solvable *s, int want_installed)
{
    Id p, pp;
    FOR_PROVIDES(p, pp, s->name) {
        Solvable *o = pool_id2solvable(pool, p);
        if (o == s || o->name != s->name || o->evr != s->evr) continue;
        if (want_installed ? (o->repo == pool->installed)
                           : (o->repo != pool->installed))
            return 1;
    }
    return 0;
}

static int cmd_search(Pool *pool, const char *pat)
{
    int found = 0;
    for (Id p = 1; p < pool->nsolvables; p++) {
        Solvable *s = pool_id2solvable(pool, p);
        if (!s->repo) continue;
        const char *name = pool_id2str(pool, s->name);
        const char *sum = solvable_lookup_str(s, SOLVABLE_SUMMARY);
        if (!strcasestr(name, pat) && !(sum && strcasestr(sum, pat))) continue;

        int is_inst = (s->repo == pool->installed);
        if (is_inst && has_twin(pool, s, 0)) continue;   /* repository copy is shown */
        if (!is_inst && !pool_installable(pool, s)) continue;

        int mark = is_inst || has_twin(pool, s, 1);
        printf("%s/%s%s  %s\n", name, pool_id2str(pool, s->evr),
               mark ? " [installed]" : "", sum ? sum : "");
        found++;
    }
    if (!found) printf("No matching packages.\n");
    return 0;
}

/* ---- checksum ---------------------------------------------------------- */

/* 1: matched, 0: mismatch, -1: no checksum in index */
static int check_sum(Solvable *s, const char *path)
{
    Id type = 0;
    const unsigned char *want = solvable_lookup_bin_checksum(s, SOLVABLE_CHECKSUM, &type);
    if (!want) return -1;

    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    Chksum *c = solv_chksum_create(type);
    unsigned char buf[65536];
    size_t r;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) solv_chksum_add(c, buf, (int)r);
    fclose(f);

    int len = 0;
    const unsigned char *got = solv_chksum_get(c, &len);
    int ok = (len == solv_chksum_len(type) && memcmp(got, want, len) == 0);
    solv_chksum_free(c, NULL);
    return ok;
}

/* ---- transaction (resolve, download, dpkg) ----------------------------- */

static int transact(Pool *pool, Queue *job, int purge)
{
    Solver *solv = solver_create(pool);
    if (solver_solve(solv, job) != 0) {
        int cnt = solver_problem_count(solv);
        fprintf(stderr, "Could not resolve dependencies (%d problem(s)):\n", cnt);
        for (Id pr = 1; pr <= cnt; pr++) {
            Id rid = solver_findproblemrule(solv, pr);
            Id from, to, dep;
            Id type = solver_ruleinfo(solv, rid, &from, &to, &dep);
            fprintf(stderr, "  - %s\n", solver_problemruleinfo2str(solv, type, from, to, dep));
        }
        solver_free(solv);
        return 1;
    }

    Transaction *trans = solver_create_transaction(solv);
    Queue ins, del;
    queue_init(&ins);
    queue_init(&del);
    for (int i = 0; i < trans->steps.count; i++) {
        Id p = trans->steps.elements[i];
        Id t = transaction_type(trans, p, SOLVER_TRANSACTION_SHOW_ACTIVE);
        if (t == SOLVER_TRANSACTION_ERASE) queue_push(&del, p);
        else if (t == SOLVER_TRANSACTION_INSTALL || t == SOLVER_TRANSACTION_UPGRADE ||
                 t == SOLVER_TRANSACTION_DOWNGRADE || t == SOLVER_TRANSACTION_REINSTALL ||
                 t == SOLVER_TRANSACTION_MULTIINSTALL)
            queue_push(&ins, p);
    }

    int rc = 0;
    if (!ins.count && !del.count) {
        printf("Nothing to do.\n");
        goto out;
    }

    unsigned long long total_k = 0;
    if (del.count) {
        printf("To be removed (%d):\n", del.count);
        for (int i = 0; i < del.count; i++)
            printf("  - %s\n", pool_solvid2str(pool, del.elements[i]));
    }
    if (ins.count) {
        printf("To be installed/upgraded (%d):\n", ins.count);
        for (int i = 0; i < ins.count; i++) {
            Solvable *s = pool_id2solvable(pool, ins.elements[i]);
            total_k += solvable_lookup_sizek(s, SOLVABLE_DOWNLOADSIZE, 0);
            printf("  + %s\n", pool_solvable2str(pool, s));
        }
        printf("Approximate download size: %llu KiB\n", total_k);
    }
    if (!confirm()) { printf("Aborted.\n"); goto out; }

    /* download .debs in parallel */
    char **files = calloc(ins.count + 1, sizeof *files);
    Job *jobs = calloc(ins.count + 1, sizeof *jobs);
    Solvable **jsolv = calloc(ins.count + 1, sizeof *jsolv);
    int nj = 0;

    if (ins.count && mkdir_p(cache_dir) < 0) { perror(cache_dir); rc = 1; goto out; }

    for (int i = 0; i < ins.count; i++) {
        Solvable *s = pool_id2solvable(pool, ins.elements[i]);
        const char *loc = solvable_lookup_location(s, NULL);
        if (!loc) {
            fprintf(stderr, "No Filename for %s.\n", pool_solvable2str(pool, s));
            rc = 1;
            goto out;
        }
        const char *bn = strrchr(loc, '/');
        bn = bn ? bn + 1 : loc;
        files[i] = fmt("%s/%s", cache_dir, bn);

        if (access(files[i], R_OK) == 0 && check_sum(s, files[i]) != 0) continue;  /* cached */

        Job *j = &jobs[nj];
        j->n = 1;
        j->url[0] = fmt("%s/%s", s->repo->name, loc);
        j->path[0] = xstrdup(files[i]);
        j->label = xstrdup(pool_solvable2str(pool, s));
        jsolv[nj] = s;
        nj++;
    }

    if (nj) {
        printf("Downloading %d package(s) (up to %d parallel)...\n", nj, opt_jobs);
        if (download_all(jobs, nj, opt_jobs)) {
            fprintf(stderr, "Download failed, aborting transaction.\n");
            rc = 1;
            goto out;
        }
        for (int i = 0; i < nj; i++) {
            if (check_sum(jsolv[i], jobs[i].path[0]) == 0) {
                fprintf(stderr, "Checksum mismatch: %s\n", jobs[i].label);
                unlink(jobs[i].path[0]);
                rc = 1;
                goto out;
            }
        }
    }

    /* removals first */
    if (del.count) {
        char **av = calloc(del.count + 3, sizeof *av);
        int k = 0;
        av[k++] = "dpkg";
        av[k++] = purge ? "--purge" : "--remove";
        for (int i = 0; i < del.count; i++)
            av[k++] = (char *)pool_id2str(pool, pool_id2solvable(pool, del.elements[i])->name);
        av[k] = NULL;
        if (run_cmd(av) != 0) { rc = 1; free(av); goto out; }
        free(av);
    }
    /* then all installs in a single dpkg -i call (dpkg handles ordering) */
    if (ins.count) {
        char **av = calloc(ins.count + 3, sizeof *av);
        int k = 0;
        av[k++] = "dpkg";
        av[k++] = "-i";
        for (int i = 0; i < ins.count; i++) av[k++] = files[i];
        av[k] = NULL;
        if (run_cmd(av) != 0) rc = 1;
        free(av);
    }

out:
    queue_free(&ins);
    queue_free(&del);
    transaction_free(trans);
    solver_free(solv);
    return rc;
}

/* ---- command line ------------------------------------------------------ */

static void usage(void)
{
    printf("minipkg %s - small parallel .deb package manager\n\n"
           "Usage: minipkg [-y] [-j N] <command> [arguments]\n\n"
           "  refresh            refresh source lists in parallel\n"
           "  search <pattern>   search packages\n"
           "  install <pkg..>    install packages\n"
           "  remove <pkg..>     remove packages\n"
           "  purge <pkg..>      remove packages with configuration\n"
           "  upgrade            upgrade all installed packages\n\n"
           "  -y   assume yes            -j N  parallel download count (default 8)\n"
           "Environment: MINIPKG_SOURCES, MINIPKG_LISTS, MINIPKG_CACHE, MINIPKG_NOROOT\n",
           VERSION);
}

static int add_selection(Pool *pool, Queue *job, const char *name, Id how, int flags)
{
    Queue sel;
    queue_init(&sel);
    selection_make(pool, &sel, name, flags);
    if (sel.count == 0) {
        fprintf(stderr, "Package not found: %s\n", name);
        queue_free(&sel);
        return -1;
    }
    for (int k = 0; k < sel.count; k += 2)
        queue_push2(job, sel.elements[k] | how, sel.elements[k + 1]);
    queue_free(&sel);
    return 0;
}

int main(int argc, char **argv)
{
    int c;
    while ((c = getopt(argc, argv, "+yj:h")) != -1) {
        switch (c) {
        case 'y': opt_yes = 1; break;
        case 'j': opt_jobs = atoi(optarg); if (opt_jobs < 1) opt_jobs = 1; break;
        default:  usage(); return c == 'h' ? 0 : 2;
        }
    }
    if (optind >= argc) { usage(); return 2; }

    const char *cmd = argv[optind++];
    int nargs = argc - optind;
    char **args = argv + optind;
    init_paths();

    if (!strcmp(cmd, "refresh")) return cmd_refresh();

    int is_search  = !strcmp(cmd, "search");
    int is_install = !strcmp(cmd, "install");
    int is_remove  = !strcmp(cmd, "remove") || !strcmp(cmd, "purge");
    int is_upgrade = !strcmp(cmd, "upgrade");
    if (!is_search && !is_install && !is_remove && !is_upgrade) {
        fprintf(stderr, "Unknown command: %s\n", cmd);
        usage();
        return 2;
    }
    if ((is_search || is_install || is_remove) && nargs < 1) {
        fprintf(stderr, "Argument required for '%s'.\n", cmd);
        return 2;
    }
    if (!is_search && !need_root()) return 1;

    Pool *pool = make_pool();
    int loaded = load_repos(pool, !is_remove);
    if (loaded < 0) return 1;
    if (!is_remove && loaded == 0) {
        fprintf(stderr, "No lists could be loaded. Run 'minipkg refresh' first.\n");
        return 1;
    }

    int rc = 0;
    if (is_search) {
        rc = cmd_search(pool, args[0]);
    } else {
        Queue job;
        queue_init(&job);
        if (is_upgrade) {
            queue_push2(&job, SOLVER_UPDATE | SOLVER_SOLVABLE_ALL, 0);
        } else {
            for (int i = 0; i < nargs; i++) {
                int r = is_install
                    ? add_selection(pool, &job, args[i], SOLVER_INSTALL,
                                    SELECTION_NAME | SELECTION_PROVIDES | SELECTION_CANON)
                    : add_selection(pool, &job, args[i], SOLVER_ERASE,
                                    SELECTION_NAME | SELECTION_INSTALLED_ONLY);
                if (r < 0) { rc = 1; break; }
            }
        }
        if (!rc) rc = transact(pool, &job, !strcmp(cmd, "purge"));
        queue_free(&job);
    }
    pool_free(pool);
    return rc;
}
