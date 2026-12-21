// Switch Store console service (switchd) - runs as a PS5 payload started by
// the console's elfldr (port 9021) or any payload loader. Everything is
// fetched on the console: romslab catalogue + covers + post links, console-side
// FileKeeper/Pixeldrain link resolution, direct HTTPS downloads and archive
// extraction into EglantinePS5's roms/updates folders. The normal path needs
// no kernel patching; the optional browser-capture fallback (capture.c) uses
// kernel R/W (kstuff) only when a locked file-host link is resolved on the
// console, so the service still runs on any jailbroken firmware.
//
// The native SDL app (PPSA99420) talks to this service over loopback:
//   http://127.0.0.1:34279/api/...
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "svc.h"
#include "vendor/cjson/cJSON.h"
#include <ctype.h>
#include "ca.h"
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define SVC_VERSION "2.4.9"
#define ROMSLAB "https://romslab.com"
/* nswvault.com (1Fichier) was dropped in 2.4.0: 1Fichier's free downloads
   are per-IP rate limited ("you must wait N minutes", 10-60+ min), which
   cannot be bypassed automatically on the console. Its old catalogue ids
   were 1000000 + postId and are purged when the catalogue is loaded. */
#define LEGACY_NSWVAULT_BASE 1000000
/* romslab only started publishing FileKeeper mirrors in the second half of
   April 2026; older posts are DataNodes-only and cannot be resolved on the
   console, so they are excluded without fetching every old post. */
#define ROMSLAB_CUTOFF_DATE "2026-04-18"
#define DETAIL_CACHE_V "5"
#define UA_CHROME "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"

/* ------------------------------------------------------------------ util */

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

static int spawn_thread_big(pthread_t* out, void* (*fn)(void*), void* arg, int detach) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    if (detach) pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t dummy;
    int rc = pthread_create(out ? out : &dummy, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;
}

long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void slog(const char* fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_lock);
    FILE* f = fopen(LOG_FILE, "a");
    if (f) {
        time_t t = time(NULL);
        struct tm* tm = localtime(&t);
        if (tm) fprintf(f, "[%02d:%02d:%02d] ", tm->tm_hour, tm->tm_min, tm->tm_sec);
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
    pthread_mutex_unlock(&g_log_lock);
}

void mkdir_p(const char* path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0777);
            *p = '/';
        }
    }
    mkdir(tmp, 0777);
}

int ends_ci(const char* s, const char* suf) {
    if (!s || !suf) return 0;
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    return strcasecmp(s + ls - lf, suf) == 0;
}

int contains_ci(const char* hay, const char* needle) {
    if (!hay || !needle) return 0;
    size_t nl = strlen(needle);
    if (!nl) return 1;
    for (const char* p = hay; *p; p++)
        if (!strncasecmp(p, needle, nl)) return 1;
    return 0;
}

static int is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

void url_decode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const char* p = in ? in : ""; *p && n + 1 < cap; p++) {
        if (*p == '%' && is_hex(p[1]) && is_hex(p[2])) {
            out[n++] = (char)(hexv(p[1]) * 16 + hexv(p[2]));
            p += 2;
        } else {
            out[n++] = *p;
        }
    }
    out[n] = 0;
}

void url_encode(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 4 < cap; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~')
            out[n++] = (char)c;
        else
            n += (size_t)snprintf(out + n, cap - n, "%%%02X", c);
    }
    out[n] = 0;
}

void safe_filename(const char* in, char* out, size_t cap) {
    const char* base = in ? in : "";
    const char* s1 = strrchr(base, '/');
    if (s1) base = s1 + 1;
    const char* s2 = strrchr(base, '\\');
    if (s2) base = s2 + 1;
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)base; *p && n + 1 < cap && n < 200; p++) {
        unsigned char c = *p;
        if (c < 32 || c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' ||
            c == '?' || c == '*')
            c = '_';
        out[n++] = (char)c;
    }
    out[n] = 0;
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '.')) out[--n] = 0;
    if (!out[0]) snprintf(out, cap, "file.bin");
}

void json_escape(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 8 < cap; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c == '\n') {
            out[n++] = '\\';
            out[n++] = 'n';
        } else if (c == '\r') {
            out[n++] = '\\';
            out[n++] = 'r';
        } else if (c == '\t') {
            out[n++] = '\\';
            out[n++] = 't';
        } else if (c < 0x20) {
            n += (size_t)snprintf(out + n, cap - n, "\\u%04x", c);
        } else {
            out[n++] = (char)c;
        }
    }
    out[n] = 0;
}

/* ------------------------------------------------------------------ http client (libcurl) */

typedef struct {
    char* data;
    size_t len;
    size_t cap;
    size_t max;
} membuf_t;

static size_t mem_write(char* d, size_t a, size_t b, void* u) {
    membuf_t* m = (membuf_t*)u;
    size_t n = a * b;
    if (m->len + n + 1 > m->max) return 0;
    if (m->len + n + 1 > m->cap) {
        size_t nc = m->cap ? m->cap * 2 : 16384;
        while (nc < m->len + n + 1) nc *= 2;
        if (nc > m->max) nc = m->max;
        char* nd = realloc(m->data, nc);
        if (!nd) return 0;
        m->data = nd;
        m->cap = nc;
    }
    memcpy(m->data + m->len, d, n);
    m->len += n;
    m->data[m->len] = 0;
    return n;
}

static void curl_common(CURL* c, int timeout) {
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, UA_CHROME);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)timeout);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
}

/* GET a URL into memory. Returns 0 on transport success (check *status). */
static int curl_get_mem(const char* url, char** out, size_t* outlen, long* status, int timeout, size_t maxbytes) {
    *out = NULL;
    if (outlen) *outlen = 0;
    if (status) *status = 0;
    CURL* c = curl_easy_init();
    if (!c) return -1;
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = maxbytes ? maxbytes : 32 * 1024 * 1024;
    m.data = malloc(16384);
    if (!m.data) { curl_easy_cleanup(c); return -1; }
    m.cap = 16384;
    m.data[0] = 0;
    curl_common(c, timeout);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    CURLcode rc = curl_easy_perform(c);
    long st = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
    curl_easy_cleanup(c);
    if (status) *status = st;
    if (rc != CURLE_OK) {
        free(m.data);
        return -1;
    }
    *out = m.data;
    if (outlen) *outlen = m.len;
    return 0;
}

/* Persistent fetch handle for the background verifier: one easy handle per
   worker keeps DNS + TLS connections alive between requests, which makes a
   big difference on the console's network stack. */
typedef struct {
    CURL* c;
    membuf_t m;
} vcurl_t;

static vcurl_t* vcurl_new(void) {
    vcurl_t* v = calloc(1, sizeof *v);
    if (!v) return NULL;
    v->c = curl_easy_init();
    if (!v->c) { free(v); return NULL; }
    struct curl_blob blob = {(void*)orbit_ca_pem, orbit_ca_pem_len, CURL_BLOB_COPY};
    curl_easy_setopt(v->c, CURLOPT_CAINFO_BLOB, &blob);
    curl_easy_setopt(v->c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(v->c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(v->c, CURLOPT_USERAGENT, UA_CHROME);
    curl_easy_setopt(v->c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(v->c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(v->c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(v->c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(v->c, CURLOPT_MAXREDIRS, 5L);
    v->m.max = 32 * 1024 * 1024;
    v->m.data = malloc(32768);
    if (!v->m.data) { curl_easy_cleanup(v->c); free(v); return NULL; }
    v->m.cap = 32768;
    v->m.data[0] = 0;
    curl_easy_setopt(v->c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(v->c, CURLOPT_WRITEDATA, &v->m);
    return v;
}

static void vcurl_free(vcurl_t* v) {
    if (!v) return;
    if (v->c) curl_easy_cleanup(v->c);
    free(v->m.data);
    free(v);
}

/* Like curl_get_mem, but over the persistent handle (falls back when NULL). */
static int vcurl_get(vcurl_t* v, const char* url, char** out, size_t* outlen, long* status, int timeout) {
    if (!v) return curl_get_mem(url, out, outlen, status, timeout, 16 * 1024 * 1024);
    *out = NULL;
    if (outlen) *outlen = 0;
    if (status) *status = 0;
    v->m.len = 0;
    v->m.data[0] = 0;
    curl_easy_setopt(v->c, CURLOPT_URL, url);
    curl_easy_setopt(v->c, CURLOPT_TIMEOUT, (long)timeout);
    CURLcode rc = curl_easy_perform(v->c);
    long st = 0;
    curl_easy_getinfo(v->c, CURLINFO_RESPONSE_CODE, &st);
    if (status) *status = st;
    if (rc != CURLE_OK) return -1;
    char* copy = malloc(v->m.len + 1);
    if (!copy) return -1;
    memcpy(copy, v->m.data, v->m.len + 1);
    *out = copy;
    if (outlen) *outlen = v->m.len;
    return 0;
}

static const char* js(cJSON* o, const char* k) {
    if (!o) return "";
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}
static int ji(cJSON* o, const char* k, int def) {
    if (!o) return def;
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsNumber(v)) ? v->valueint : def;
}

/* ------------------------------------------------------------------ catalogue */

typedef struct {
    int wp_id;
    int media_id;
    uint32_t catmask;
    char slug[170];
    char title[230];
    char date[16];
    char formats[24];
    char cover[320];
    int installed;
    unsigned char check; /* 0 unknown, 1 downloadable on console, 2 excluded, 3 verifying */
} game_t;

#define CAT_COUNT 12
static const struct { int id; const char* name; } g_cats[CAT_COUNT] = {
    {5, "Action & Adventure"}, {12, "Education"}, {18, "Fighting"}, {6, "First-Person Action"},
    {9, "Music & Fitness"}, {8, "Party"}, {4, "Puzzle & Strategy"}, {7, "RPG"},
    {11, "Simulation"}, {10, "Sports & Racing"}, {27, "Switch 2"}, {21, "Switch Games"}
};

static game_t* g_games = NULL;
static int g_ngames = 0, g_cap = 0;
static pthread_mutex_t g_cat_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_crawling = 0;
static volatile int g_crawl_page = 0, g_crawl_pages = 0, g_crawl_total = 0;
static char g_crawl_err[200] = {0};
static double g_free_bytes = 0, g_total_bytes = 0;

/* Optional PC link resolver: a line with the LAN address of the PC store
   server (e.g. http://192.168.1.5:8799) in /data/switchstore/resolver.conf.
   Links the console cannot pass alone (DataNodes' Turnstile, 1Fichier's
   cooldown, ...) are resolved there and the direct URL comes back. */
static char g_pc_resolver[300] = {0};
static void load_pc_resolver(void) {
    g_pc_resolver[0] = 0;
    FILE* f = fopen(DATA_ROOT "/resolver.conf", "r");
    if (!f) return;
    char line[300];
    if (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ' || line[n - 1] == '\t'))
            line[--n] = 0;
        size_t s = 0;
        while (line[s] == ' ' || line[s] == '\t') s++;
        if (n && line[n - 1] == '/') line[--n] = 0;
        if (n > s) snprintf(g_pc_resolver, sizeof g_pc_resolver, "%s", line + s);
    }
    fclose(f);
    if (g_pc_resolver[0]) slog("PC link resolver configured: %s", g_pc_resolver);
}

static void strip_url_ws(char* s) {
    if (!s) return;
    char* w = s;
    for (char* r = s; *r; r++)
        if ((unsigned char)*r > 0x20 && (unsigned char)*r != 0x7F) *w++ = *r;
    *w = 0;
}

static int count_dir_files(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (ends_ci(e->d_name, ".part") || ends_ci(e->d_name, ".tmp")) continue;
        char p[600];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) n++;
    }
    closedir(d);
    return n;
}

static void refresh_space(void) {
    struct statvfs vfs;
    if (statvfs(EGL_ROOT, &vfs) == 0) {
        g_free_bytes = (double)vfs.f_bavail * (double)vfs.f_frsize;
        g_total_bytes = (double)vfs.f_blocks * (double)vfs.f_frsize;
    }
}

static int cat_bit(int id) {
    for (int i = 0; i < CAT_COUNT; i++)
        if (g_cats[i].id == id) return i;
    return -1;
}

static void clean_title(const char* in, char* out, size_t cap) {
    snprintf(out, cap, "%s", in ? in : "");
    /* romslab titles sometimes use a UTF-8 non-breaking space before
       "Switch NSP"; normalise it so the format suffix cleanup below works */
    for (char* p = out; p[0] && p[1];) {
        if ((unsigned char)p[0] == 0xC2 && (unsigned char)p[1] == 0xA0) {
            p[0] = ' ';
            memmove(p + 1, p + 2, strlen(p + 2) + 1);
            p++;
        } else {
            p++;
        }
    }
    for (;;) {
        size_t n = strlen(out);
        while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t')) out[--n] = 0;
        if (ends_ci(out, "free download")) {
            n = strlen(out);
            if (n >= 13) out[n - 13] = 0;
            continue;
        }
        const char* last = NULL;
        const char* p = out;
        while ((p = strcasestr(p, " switch ")) != NULL) { last = p; p++; }
        if (last) {
            char tmp[80];
            snprintf(tmp, sizeof tmp, "%s", last + 8);
            char* save = NULL;
            int ok = 1, any = 0;
            for (char* tok = strtok_r(tmp, " ,/+", &save); tok; tok = strtok_r(NULL, " ,/+", &save)) {
                if (strcasecmp(tok, "nsp") && strcasecmp(tok, "xci") && strcasecmp(tok, "nsz") &&
                    strcasecmp(tok, "nup") && strcasecmp(tok, "nro")) {
                    ok = 0;
                    break;
                }
                any = 1;
            }
            if (ok && any) {
                ((char*)last)[0] = 0;
                continue;
            }
        }
        break;
    }
    size_t n = strlen(out);
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t')) out[--n] = 0;
}

static void formats_of(const char* slug, const char* title, char* out, size_t cap) {
    char low[600];
    snprintf(low, sizeof low, "%s %s", slug ? slug : "", title ? title : "");
    for (char* p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
    const char* fmts[] = {"nsp", "xci", "nsz", "nup"};
    out[0] = 0;
    for (int i = 0; i < 4; i++) {
        if (strstr(low, fmts[i])) {
            if (out[0]) strncat(out, " ", cap - strlen(out) - 1);
            strncat(out, fmts[i], cap - strlen(out) - 1);
            for (char* p = out; *p; p++) *p = (char)toupper((unsigned char)*p);
            /* re-upper only our appended token: simple approach - uppercase whole existing is fine (already upper) */
        }
    }
    if (!out[0]) snprintf(out, cap, "NSP");
}

static int is_switch_post(const char* slug, const char* title) {
    if (!slug) return 0;
    if (strcasestr(slug, "ps5") || strcasestr(slug, "ps4") || strcasestr(slug, "retro") || strcasestr(slug, "emulator"))
        return 0;
    if (strcasestr(slug, "pc-game") || strcasestr(slug, "pcgame") || strcasestr(slug, "pc-games")) return 0;
    if (!strcasestr(slug, "switch")) return 0;
    if (strcasestr(slug, "nsp") || strcasestr(slug, "xci") || strcasestr(slug, "nsz") || strcasestr(slug, "nup"))
        return 1;
    if (title && (contains_ci(title, "NSP") || contains_ci(title, "XCI") || contains_ci(title, "NSZ") ||
                  contains_ci(title, "NUP")))
        return 1;
    return 0;
}

static game_t* find_game_locked(int wp_id) {
    for (int i = 0; i < g_ngames; i++)
        if (g_games[i].wp_id == wp_id) return &g_games[i];
    return NULL;
}

static void sanitize_tsv(char* s) {
    for (; *s; s++)
        if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
}

static unsigned char initial_check(int wp_id, const char* date) {
    (void)wp_id;
    if (date && date[0] && strcmp(date, ROMSLAB_CUTOFF_DATE) < 0) return 2;
    return 0;
}

static void save_catalog_locked(void) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, CATALOG_FILE ".tmp");
    FILE* f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "SS4\t%d\n", g_ngames);
    for (int i = 0; i < g_ngames; i++) {
        game_t* g = &g_games[i];
        char title[230], slug[170], cover[320];
        snprintf(title, sizeof title, "%s", g->title);
        snprintf(slug, sizeof slug, "%s", g->slug);
        snprintf(cover, sizeof cover, "%s", g->cover);
        sanitize_tsv(title);
        sanitize_tsv(slug);
        sanitize_tsv(cover);
        fprintf(f, "%d\t%d\t%u\t%s\t%s\t%s\t%s\t%s\t%d\n", g->wp_id, g->media_id, g->catmask, g->date, g->formats,
                slug, title, cover, (int)g->check);
    }
    fclose(f);
    rename(tmp, CATALOG_FILE);
}

static void load_catalog(void) {
    FILE* f = fopen(CATALOG_FILE, "r");
    if (!f) return;
    char line[2048];
    if (!fgets(line, sizeof line, f) ||
        (strncmp(line, "SS2\t", 4) != 0 && strncmp(line, "SS3\t", 4) != 0 && strncmp(line, "SS4\t", 4) != 0)) {
        fclose(f);
        return;
    }
    int ss3 = strncmp(line, "SS2\t", 4) != 0;
    int ss4 = strncmp(line, "SS4\t", 4) == 0;
    int dropped = 0;
    while (fgets(line, sizeof line, f)) {
        char* nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!line[0]) continue;
        char* fields[9];
        int nf = 0;
        int want = ss3 ? 9 : 8;
        char* p = line;
        while (nf < want) {
            fields[nf++] = p;
            char* t = strchr(p, '\t');
            if (!t) break;
            *t = 0;
            p = t + 1;
        }
        if (nf < 8) continue;
        if (atoi(fields[0]) >= LEGACY_NSWVAULT_BASE) {
            dropped++;
            continue; /* removed 1Fichier / nswvault source */
        }
        if (g_ngames >= g_cap) {
            int nc = g_cap ? g_cap * 2 : 1024;
            game_t* ng = realloc(g_games, sizeof(game_t) * (size_t)nc);
            if (!ng) break;
            g_games = ng;
            g_cap = nc;
        }
        game_t* g = &g_games[g_ngames];
        memset(g, 0, sizeof *g);
        g->wp_id = atoi(fields[0]);
        g->media_id = atoi(fields[1]);
        g->catmask = (uint32_t)strtoul(fields[2], NULL, 10);
        snprintf(g->date, sizeof g->date, "%s", fields[3]);
        snprintf(g->formats, sizeof g->formats, "%s", fields[4]);
        snprintf(g->slug, sizeof g->slug, "%s", fields[5]);
        clean_title(fields[6], g->title, sizeof g->title);
        snprintf(g->cover, sizeof g->cover, "%s", fields[7]);
        if (ss3 && nf >= 9) {
            g->check = (unsigned char)atoi(fields[8]);
            if (g->check > 3) g->check = 0;
            if (g->check == 3) g->check = 0; /* interrupted verification */
        } else {
            g->check = initial_check(g->wp_id, g->date);
        }
        g_ngames++;
    }
    fclose(f);
    slog("catalogue loaded: %d games%s%s", g_ngames, ss4 ? "" : " (migrated)", dropped ? " - dropped nswvault entries" : "");
    if (dropped) slog("catalogue: purged %d removed nswvault/1Fichier entries", dropped);
    if (!ss4 || dropped) save_catalog_locked();
    /* One-time re-verify: 2.4.3 keeps every file host (PC-resolvable ones
       included), so games the old console-only parser excluded get another
       pass. The marker keeps this from repeating on every boot. */
    if (access(DATA_ROOT "/reverify_v5", F_OK) != 0) {
        int n = 0;
        for (int i = 0; i < g_ngames; i++)
            if (g_games[i].check == 2) { g_games[i].check = 0; n++; }
        FILE* mf = fopen(DATA_ROOT "/reverify_v5", "w");
        if (mf) fclose(mf);
        if (n) {
            slog("re-verify queued for %d previously excluded games", n);
            save_catalog_locked();
        }
    }
}

/* Insert or update a game. Caller holds g_cat_lock. Returns 1 if new. */
static int upsert_game_locked(int wp_id, int media_id, uint32_t catmask, const char* slug, const char* raw_title,
                              const char* date, const char* cover) {
    game_t* g = find_game_locked(wp_id);
    int isnew = 0;
    if (!g) {
        if (g_ngames >= g_cap) {
            int nc = g_cap ? g_cap * 2 : 1024;
            game_t* ng = realloc(g_games, sizeof(game_t) * (size_t)nc);
            if (!ng) return 0;
            g_games = ng;
            g_cap = nc;
        }
        g = &g_games[g_ngames++];
        memset(g, 0, sizeof *g);
        g->wp_id = wp_id;
        isnew = 1;
    }
    g->media_id = media_id > 0 ? media_id : g->media_id;
    g->catmask |= catmask;
    if (slug && *slug) snprintf(g->slug, sizeof g->slug, "%s", slug);
    char title[230];
    clean_title(raw_title, title, sizeof title);
    if (title[0]) snprintf(g->title, sizeof g->title, "%s", title);
    if (date && *date) snprintf(g->date, sizeof g->date, "%.10s", date);
    if (cover && *cover) snprintf(g->cover, sizeof g->cover, "%s", cover);
    formats_of(g->slug, g->title, g->formats, sizeof g->formats);
    if (isnew) g->check = initial_check(g->wp_id, g->date);
    return isnew;
}

static int fetch_media_covers(const int* ids, int n, int* out_ids, char out_covers[][320]) {
    if (n <= 0) return 0;
    char list[4096];
    size_t used = 0;
    list[0] = 0;
    for (int i = 0; i < n && used + 16 < sizeof list; i++)
        used += (size_t)snprintf(list + used, sizeof list - used, "%s%d", i ? "," : "", ids[i]);
    char url[4600];
    snprintf(url, sizeof url,
             ROMSLAB "/wp-json/wp/v2/media?include=%s&per_page=100&_fields=id,source_url,media_details", list);
    char* body = NULL;
    size_t len = 0;
    long st = 0;
    if (curl_get_mem(url, &body, &len, &st, 30, 16 * 1024 * 1024) != 0 || st != 200 || !body) {
        free(body);
        return 0;
    }
    cJSON* root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!root || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return 0;
    }
    int got = 0;
    cJSON* it = NULL;
    cJSON_ArrayForEach(it, root) {
        int id = ji(it, "id", 0);
        if (id <= 0) continue;
        const char* src = js(it, "source_url");
        cJSON* md = cJSON_GetObjectItemCaseSensitive(it, "media_details");
        cJSON* sizes = md ? cJSON_GetObjectItemCaseSensitive(md, "sizes") : NULL;
        const char* best = "";
        if (sizes) {
            const char* names[] = {"medium", "large", "thumbnail"};
            for (int k = 0; k < 3; k++) {
                cJSON* sz = cJSON_GetObjectItemCaseSensitive(sizes, names[k]);
                const char* u = js(sz, "source_url");
                if (u && *u) { best = u; break; }
            }
        }
        if (!*best) best = src;
        if (!*best) continue;
        int slot = got < n ? got : -1;
        if (slot >= 0) {
            out_ids[slot] = id;
            snprintf(out_covers[slot], 320, "%s", best);
            got++;
        }
    }
    cJSON_Delete(root);
    return got;
}

typedef struct {
    long total;
    long pages;
} wp_totals_t;

static size_t wp_totals_header(char* data, size_t size, size_t n, void* ud) {
    wp_totals_t* t = (wp_totals_t*)ud;
    size_t len = size * n;
    char line[256];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    char* colon = strchr(line, ':');
    if (colon) {
        *colon = 0;
        if (!strcasecmp(line, "X-WP-Total")) t->total = atol(colon + 1);
        else if (!strcasecmp(line, "X-WP-TotalPages")) t->pages = atol(colon + 1);
    }
    return len;
}

static void probe_wp_totals(wp_totals_t* t) {
    t->total = 0;
    t->pages = 0;
    CURL* c = curl_easy_init();
    if (!c) return;
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = 65536;
    m.data = malloc(8192);
    if (!m.data) { curl_easy_cleanup(c); return; }
    m.cap = 8192;
    curl_common(c, 30);
    curl_easy_setopt(c, CURLOPT_URL, ROMSLAB "/wp-json/wp/v2/posts?per_page=1&_fields=id");
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, wp_totals_header);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, t);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    curl_easy_perform(c);
    curl_easy_cleanup(c);
    free(m.data);
}

/* Crawl thread */
static void crawl_page(int page, int* pages_out, int* total_out, int* added_out, int quick) {
    char url[600];
    snprintf(url, sizeof url,
             ROMSLAB "/wp-json/wp/v2/posts?per_page=100&page=%d&orderby=date&order=desc&_fields=id,slug,link,title,date,featured_media,categories",
             page);
    char* body = NULL;
    size_t len = 0;
    long st = 0;
    *added_out = 0;
    if (curl_get_mem(url, &body, &len, &st, 40, 32 * 1024 * 1024) != 0 || !body) {
        snprintf(g_crawl_err, sizeof g_crawl_err, "network error page %d", page);
        free(body);
        return;
    }
    if (st == 400) { free(body); *pages_out = page - 1; return; }
    if (st != 200) {
        snprintf(g_crawl_err, sizeof g_crawl_err, "romslab HTTP %ld page %d", st, page);
        free(body);
        return;
    }
    cJSON* root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!root || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        snprintf(g_crawl_err, sizeof g_crawl_err, "bad JSON page %d", page);
        return;
    }
    typedef struct {
        int wp_id, media_id;
        uint32_t catmask;
        char slug[170], raw_title[230], date[16];
    } pend_t;
    pend_t* pend = calloc(100, sizeof(pend_t));
    int np = 0;
    cJSON* it = NULL;
    cJSON_ArrayForEach(it, root) {
        int id = ji(it, "id", 0);
        if (id <= 0 || np >= 100) continue;
        const char* slug = js(it, "slug");
        cJSON* tj = cJSON_GetObjectItemCaseSensitive(it, "title");
        const char* raw = js(tj, "rendered");
        if (!is_switch_post(slug, raw)) continue;
        pend[np].wp_id = id;
        pend[np].media_id = ji(it, "featured_media", 0);
        snprintf(pend[np].slug, sizeof pend[np].slug, "%s", slug);
        snprintf(pend[np].raw_title, sizeof pend[np].raw_title, "%s", raw);
        snprintf(pend[np].date, sizeof pend[np].date, "%.10s", js(it, "date"));
        uint32_t mask = 0;
        cJSON* cats = cJSON_GetObjectItemCaseSensitive(it, "categories");
        cJSON* cj = NULL;
        cJSON_ArrayForEach(cj, cats) {
            if (cJSON_IsNumber(cj)) {
                int b = cat_bit(cj->valueint);
                if (b >= 0) mask |= (1u << b);
            }
        }
        pend[np].catmask = mask;
        np++;
    }
    cJSON_Delete(root);
    if (np == 0) {
        free(pend);
        return;
    }
    int* mids = calloc((size_t)np, sizeof(int));
    int* oids = calloc((size_t)np, sizeof(int));
    char (*covers)[320] = calloc((size_t)np, 320);
    for (int i = 0; i < np; i++) mids[i] = pend[i].media_id;
    int nc = 0;
    if (np > 0) nc = fetch_media_covers(mids, np, oids, covers);
    pthread_mutex_lock(&g_cat_lock);
    /* quick refresh: if fewer than 25 new posts on this page we are caught up */
    for (int i = 0; i < np; i++) {
        const char* cov = "";
        for (int k = 0; k < nc; k++)
            if (oids[k] == pend[i].media_id) { cov = covers[k]; break; }
        if (upsert_game_locked(pend[i].wp_id, pend[i].media_id, pend[i].catmask, pend[i].slug,
                               pend[i].raw_title, pend[i].date, cov))
            (*added_out)++;
    }
    pthread_mutex_unlock(&g_cat_lock);
    free(pend);
    free(mids);
    free(oids);
    free(covers);
    (void)quick;
}

static void* crawl_thread(void* arg) {
    (void)arg;
    g_crawling = 1;
    g_crawl_err[0] = 0;
    int existing = 0;
    pthread_mutex_lock(&g_cat_lock);
    existing = g_ngames;
    pthread_mutex_unlock(&g_cat_lock);
    int quick = existing > 0;
    slog("crawl start (%s, %d cached)", quick ? "refresh" : "full", existing);
    int pages = 0, total = 0;
    wp_totals_t wt;
    probe_wp_totals(&wt);
    total = (int)wt.total;
    pages = total > 0 ? (int)((total + 99) / 100) : (quick ? 3 : 101);
    if (pages <= 0) pages = quick ? 3 : 101;
    g_crawl_pages = pages;
    g_crawl_total = total;
    int page = 1;
    int max_pages = quick ? 12 : (pages + 2);
    for (; page <= max_pages; page++) {
        int added = 0;
        int p = pages, t = total;
        crawl_page(page, &p, &t, &added, quick);
        if (p > 0 && p <= pages + 5) pages = p;
        if (t > 0) total = t;
        g_crawl_page = page;
        g_crawl_pages = pages ? pages : page;
        g_crawl_total = total;
        pthread_mutex_lock(&g_cat_lock);
        int count = g_ngames;
        if (page % 5 == 0) save_catalog_locked();
        pthread_mutex_unlock(&g_cat_lock);
        slog("crawl page %d/%d: +%d (total %d, %d games)", page, pages, added, total, count);
        if (g_crawl_err[0]) break;
        if (page >= pages && !quick) break;
        if (quick && added < 20) break;
        if (!quick && added == 0 && page > 1 && page > pages) break;
        usleep(120000);
    }
    pthread_mutex_lock(&g_cat_lock);
    save_catalog_locked();
    g_crawling = 0;
    pthread_mutex_unlock(&g_cat_lock);
    slog("crawl done: %d games", g_ngames);
    return NULL;
}

/* ------------------------------------------------------------------ installed library */

static int g_installed_ids[512];
static int g_ninstalled = 0;
static pthread_mutex_t g_lib_lock = PTHREAD_MUTEX_INITIALIZER;

static void load_library(void) {
    pthread_mutex_lock(&g_lib_lock);
    g_ninstalled = 0;
    FILE* f = fopen(LIB_FILE, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            int id = atoi(line);
            if (id > 0 && g_ninstalled < 512) g_installed_ids[g_ninstalled++] = id;
        }
        fclose(f);
    }
    pthread_mutex_unlock(&g_lib_lock);
    pthread_mutex_lock(&g_cat_lock);
    for (int i = 0; i < g_ngames; i++) {
        g_games[i].installed = 0;
        for (int k = 0; k < g_ninstalled; k++)
            if (g_installed_ids[k] == g_games[i].wp_id) g_games[i].installed = 1;
    }
    pthread_mutex_unlock(&g_cat_lock);
}

static void add_library_entry(int wp_id, const char* title) {
    pthread_mutex_lock(&g_lib_lock);
    for (int i = 0; i < g_ninstalled; i++)
        if (g_installed_ids[i] == wp_id) { pthread_mutex_unlock(&g_lib_lock); return; }
    if (g_ninstalled < 512) g_installed_ids[g_ninstalled++] = wp_id;
    FILE* f = fopen(LIB_FILE, "a");
    if (f) {
        char clean[200];
        snprintf(clean, sizeof clean, "%s", title ? title : "");
        sanitize_tsv(clean);
        fprintf(f, "%d\t%s\n", wp_id, clean);
        fclose(f);
    }
    pthread_mutex_unlock(&g_lib_lock);
    pthread_mutex_lock(&g_cat_lock);
    game_t* g = find_game_locked(wp_id);
    if (g) g->installed = 1;
    pthread_mutex_unlock(&g_cat_lock);
}

static int is_installed(int wp_id) {
    pthread_mutex_lock(&g_lib_lock);
    int yes = 0;
    for (int i = 0; i < g_ninstalled; i++)
        if (g_installed_ids[i] == wp_id) { yes = 1; break; }
    pthread_mutex_unlock(&g_lib_lock);
    return yes;
}

/* ------------------------------------------------------------------ covers */

static int find_cover_url(int media_id, char* out, size_t cap) {
    int found = 0;
    pthread_mutex_lock(&g_cat_lock);
    for (int i = 0; i < g_ngames; i++) {
        if (g_games[i].media_id == media_id && g_games[i].cover[0]) {
            snprintf(out, cap, "%s", g_games[i].cover);
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_cat_lock);
    return found;
}

static int fetch_cover_to_cache(int media_id, char* err, size_t errcap) {
    char path[512];
    snprintf(path, sizeof path, "%s/%d.img", COVERS_DIR, media_id);
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > 100) return 0;
    char url[340] = {0};
    if (!find_cover_url(media_id, url, sizeof url) || !url[0]) {
        snprintf(err, errcap, "unknown cover %d", media_id);
        return -1;
    }
    char* data = NULL;
    size_t len = 0;
    long status = 0;
    if (curl_get_mem(url, &data, &len, &status, 25, 6 * 1024 * 1024) != 0 || status != 200 || !data || len < 100) {
        snprintf(err, errcap, "cover fetch failed (HTTP %ld)", status);
        free(data);
        return -1;
    }
    char tmp[540];
    snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, (long)getpid());
    FILE* f = fopen(tmp, "wb");
    if (!f) { free(data); snprintf(err, errcap, "cannot write cover cache"); return -1; }
    fwrite(data, 1, len, f);
    fclose(f);
    free(data);
    rename(tmp, path);
    return 0;
}

/* ------------------------------------------------------------------ romslab post options */

static void html_unescape(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const char* p = in; *p && n + 2 < cap;) {
        if (*p == '&') {
            if (!strncmp(p, "&amp;", 5)) { out[n++] = '&'; p += 5; continue; }
            if (!strncmp(p, "&#038;", 6)) { out[n++] = '&'; p += 6; continue; }
            if (!strncmp(p, "&#38;", 5)) { out[n++] = '&'; p += 5; continue; }
            if (!strncmp(p, "&quot;", 6)) { out[n++] = '"'; p += 6; continue; }
            if (!strncmp(p, "&#039;", 6)) { out[n++] = '\''; p += 6; continue; }
            if (!strncmp(p, "&#8211;", 7)) { out[n++] = '-'; p += 7; continue; }
            if (!strncmp(p, "&#8217;", 7)) { out[n++] = '\''; p += 7; continue; }
            if (!strncmp(p, "&nbsp;", 6)) { out[n++] = ' '; p += 6; continue; }
            if (!strncmp(p, "&lt;", 4)) { out[n++] = '<'; p += 4; continue; }
            if (!strncmp(p, "&gt;", 4)) { out[n++] = '>'; p += 4; continue; }
        }
        out[n++] = *p++;
    }
    out[n] = 0;
}

static const char* host_classify(const char* url, char* host, size_t hostcap) {
    char low[1200];
    snprintf(low, sizeof low, "%.1100s", url);
    for (char* p = low; *p; p++) *p = (char)tolower((unsigned char)*p);
    const char* h = strstr(low, "://");
    h = h ? h + 3 : low;
    size_t hn = 0;
    while (h[hn] && h[hn] != '/' && h[hn] != '?' && hn + 1 < hostcap) hn++;
    memcpy(host, h, hn);
    host[hn] = 0;
    char* at = strchr(host, '@');
    if (at) memmove(host, at + 1, strlen(at) + 1);
    char* colon = strchr(host, ':');
    if (colon) *colon = 0;
    if (strstr(low, "datanodes.to")) return "datanodes";
    if (strstr(low, "filekeeper.net")) return "filekeeper";
    if (strstr(low, "vikingfile.") || strstr(low, "vik1ngf1le.") || strstr(low, "vik1ngfile.")) return "vikingfile";
    if (strstr(low, "akirabox.")) return "akirabox";
    if (strstr(low, "gofile.io")) return "gofile";
    if (strstr(low, "1fichier.com")) return "1fichier";
    if (strstr(low, "pixeldrain.com")) return "pixeldrain";
    if (strstr(low, "mediafire.com")) return "mediafire";
    if (strstr(low, "mega.nz")) return "mega";
    if (strstr(low, "terabox")) return "terabox";
    if (strstr(low, "sharer.sh")) return "sharer";
    if (strstr(low, "buzzheavier.com")) return "buzzheavier";
    if (strstr(low, "fileditch.com")) return "fileditch";
    if (strstr(low, "facebook.com") || strstr(low, "discord.gg") || strstr(low, "twitter.com") ||
        strstr(low, "romslab.com") || strstr(low, "pinterest") || strstr(low, "whatsapp") || strstr(low, "telegram"))
        return NULL;
    const char* q = strchr(low, '?');
    size_t plen = q ? (size_t)(q - low) : strlen(low);
    const char* exts[] = {".rar", ".zip", ".7z", ".nsp", ".xci", ".nsz", ".nup"};
    for (int i = 0; i < 7; i++) {
        size_t l = strlen(exts[i]);
        if (plen > l && !strncmp(low + plen - l, exts[i], l)) return "direct";
    }
    return NULL;
}

static void url_basename(const char* url, char* out, size_t cap) {
    out[0] = 0;
    const char* q = strchr(url, '?');
    const char* e = q ? q : url + strlen(url);
    const char* s = e;
    while (s > url && s[-1] != '/') s--;
    size_t n = (size_t)(e - s);
    if (!n || n >= cap) return;
    char tmp[512];
    if (n >= sizeof tmp) n = sizeof tmp - 1;
    memcpy(tmp, s, n);
    tmp[n] = 0;
    url_decode(tmp, out, cap);
    if (!strchr(out, '.')) out[0] = 0; /* only a filename when it has an extension */
}

/* Hosts switchd can turn into a direct file URL entirely on the console
   (plain HTTP, no browser, no captcha service). Everything else is dropped. */
static int host_console_ok(const char* hc) {
    /* 1Fichier is deliberately excluded: its free downloads enforce a
       per-IP cooldown of tens of minutes that cannot be resolved on
       the console. */
    return hc && (!strcmp(hc, "filekeeper") || !strcmp(hc, "pixeldrain") || !strcmp(hc, "direct"));
}

static cJSON* parse_post_options(const char* html) {
    cJSON* arr = cJSON_CreateArray();
    char (*seen)[1200] = calloc(24, 1200);
    int nseen = 0;
    const char* p = html;
    while ((p = strstr(p, "<a ")) != NULL && nseen < 24) {
        const char* end = strchr(p, '>');
        if (!end) break;
        const char* href = strstr(p, "href=");
        if (!href || href > end) { p = end; continue; }
        href += 5;
        char quote = *href;
        if (quote != '"' && quote != '\'') { p = end; continue; }
        href++;
        const char* he = strchr(href, quote);
        if (!he || he > end + 4000) { p = end; continue; }
        char rawurl[1100];
        size_t ul = (size_t)(he - href);
        if (ul >= sizeof rawurl || ul < 12) { p = end; continue; }
        memcpy(rawurl, href, ul);
        rawurl[ul] = 0;
        char url[1100];
        html_unescape(rawurl, url, sizeof url);
        /* romslab wraps some href values across lines; a stray newline or space
           inside the URL makes libcurl fail with CURLE_URL_MALFORMAT
           ("URL using bad/illegal format or missing URL"). Browsers ignore it,
           curl does not - strip every control character and whitespace. */
        {
            char* w = url;
            for (char* r = url; *r; r++)
                if ((unsigned char)*r > 0x20 && (unsigned char)*r != 0x7F) *w++ = *r;
            *w = 0;
        }
        if (!url[0]) { p = end; continue; }
        const char* label_s = end + 1;
        const char* label_e = strstr(label_s, "</a>");
        if (!label_e) label_e = label_s;
        char label_raw[400];
        size_t ll = (size_t)(label_e - label_s);
        if (ll >= sizeof label_raw) ll = sizeof label_raw - 1;
        /* strip tags inside the anchor text */
        size_t ln = 0;
        int intag = 0;
        for (size_t i = 0; i < ll && ln + 1 < sizeof label_raw; i++) {
            char c = label_s[i];
            if (c == '<') intag = 1;
            else if (c == '>') intag = 0;
            else if (!intag) label_raw[ln++] = c;
        }
        label_raw[ln] = 0;
        char label[400];
        html_unescape(label_raw, label, sizeof label);
        /* collapse spaces */
        char clean[400];
        size_t cn = 0, sp = 0;
        for (char* lp = label; *lp && cn + 1 < sizeof clean; lp++) {
            if (*lp == ' ' || *lp == '\t' || *lp == '\n' || *lp == '\r') {
                if (!sp && cn) clean[cn++] = ' ';
                sp = 1;
            } else {
                clean[cn++] = *lp;
                sp = 0;
            }
        }
        while (cn > 0 && clean[cn - 1] == ' ') cn--;
        clean[cn] = 0;
        char host[160];
        const char* hc = host_classify(url, host, sizeof host);
        p = end + 1;
        if (!hc) continue;
        int dup = 0;
        for (int i = 0; i < nseen; i++)
            if (!strcmp(seen[i], url)) { dup = 1; break; }
        if (dup) continue;
        snprintf(seen[nseen], sizeof seen[0], "%s", url);
        nseen++;
        char text[900];
        snprintf(text, sizeof text, "%s %s", clean, url);
        for (char* t = text; *t; t++) *t = (char)tolower((unsigned char)*t);
        const char* kind = "game";
        if (strstr(text, "dlc") || strstr(text, "add-on") || strstr(text, "addon")) kind = "dlc";
        else if (strstr(text, "update") || strstr(text, "patch") || strstr(text, " v1.") || strstr(text, "v1.") ||
                 strstr(text, " v2.") || strstr(text, "v2."))
            kind = "update";
        int mirror = strcasestr(clean, "mirror") || strcasestr(clean, "alternative") || strcasestr(clean, "part");
        char fname[256];
        url_basename(url, fname, sizeof fname);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "url", url);
        cJSON_AddStringToObject(o, "label", clean[0] ? clean : "Download");
        cJSON_AddStringToObject(o, "host", hc);
        cJSON_AddStringToObject(o, "hostName", host);
        cJSON_AddStringToObject(o, "kind", kind);
        cJSON_AddBoolToObject(o, "mirror", mirror);
        cJSON_AddStringToObject(o, "filename", fname);
        /* pc=1: the console cannot resolve this host alone; the PC store
           server (resolver.conf) resolves it and hands back a direct URL. */
        cJSON_AddBoolToObject(o, "pc", !host_console_ok(hc));
        cJSON_AddItemToArray(arr, o);
    }
    free(seen);
    return arr;
}

static int attr_in_tag(const char* tag, size_t taglen, const char* attr, char* out, size_t cap) {
    out[0] = 0;
    size_t al = strlen(attr);
    for (size_t i = 0; i + al < taglen; i++) {
        if (strncasecmp(tag + i, attr, al) != 0) continue;
        if (i > 0 && !isspace((unsigned char)tag[i - 1])) continue;
        size_t j = i + al;
        while (j < taglen && isspace((unsigned char)tag[j])) j++;
        if (j >= taglen || tag[j] != '=') continue;
        j++;
        while (j < taglen && isspace((unsigned char)tag[j])) j++;
        if (j >= taglen || (tag[j] != '"' && tag[j] != '\'')) continue;
        char q = tag[j++];
        size_t st = j;
        size_t e = st;
        while (e < taglen && tag[e] != q) e++;
        if (e >= taglen) break;
        size_t n = e - st;
        if (n >= cap) n = cap - 1;
        memcpy(out, tag + st, n);
        out[n] = 0;
        return 1;
    }
    return 0;
}

/* Visible text of a small HTML fragment (tags stripped, ends trimmed). */
static void text_of_range(const char* s, size_t n, char* out, size_t cap) {
    size_t o = 0;
    int intag = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        char c = s[i];
        if (c == '<') intag = 1;
        else if (c == '>') intag = 0;
        else if (!intag) out[o++] = c;
    }
    out[o] = 0;
    size_t a = 0;
    while (out[a] == ' ' || out[a] == '\t' || out[a] == '\n' || out[a] == '\r') a++;
    if (a) memmove(out, out + a, strlen(out + a) + 1);
    size_t l = strlen(out);
    while (l > 0 && (out[l - 1] == ' ' || out[l - 1] == '\t' || out[l - 1] == '\n' || out[l - 1] == '\r' ||
                     out[l - 1] == ':'))
        out[--l] = 0;
}

/* Read the cached detail JSON if it was produced by the current (filtered)
   parser; older caches that still list unusable hosts are ignored. */
static char* read_detail_cache(const char* cache_path) {
    struct stat st;
    if (stat(cache_path, &st) != 0 || st.st_size <= 20 || st.st_size > 4 * 1024 * 1024) return NULL;
    FILE* f = fopen(cache_path, "rb");
    if (!f) return NULL;
    char* cached = malloc((size_t)st.st_size + 1);
    if (!cached) { fclose(f); return NULL; }
    size_t clen = fread(cached, 1, (size_t)st.st_size, f);
    fclose(f);
    cached[clen] = 0;
    if (!strstr(cached, "\"cacheV\":" DETAIL_CACHE_V)) {
        free(cached);
        return NULL;
    }
    return cached;
}

static void write_detail_cache(const char* cache_path, const char* out) {
    FILE* f = fopen(cache_path, "wb");
    if (f) {
        fwrite(out, 1, strlen(out), f);
        fclose(f);
    }
}

/* ---- romslab post detail ---- */
static char* build_romslab_detail_json(int wp_id, int refresh, int* status_out, vcurl_t* vc) {
    char meta_title[230] = {0}, meta_slug[170] = {0}, meta_date[16] = {0}, meta_fmt[24] = {0}, meta_cover[320] = {0};
    int media_id = 0;
    {
        pthread_mutex_lock(&g_cat_lock);
        game_t* g = find_game_locked(wp_id);
        if (g) {
            snprintf(meta_title, sizeof meta_title, "%s", g->title);
            snprintf(meta_slug, sizeof meta_slug, "%s", g->slug);
            snprintf(meta_date, sizeof meta_date, "%s", g->date);
            snprintf(meta_fmt, sizeof meta_fmt, "%s", g->formats);
            snprintf(meta_cover, sizeof meta_cover, "%s", g->cover);
            media_id = g->media_id;
        }
        pthread_mutex_unlock(&g_cat_lock);
    }
    if (!media_id) { *status_out = 404; return NULL; }
    char cache_path[512];
    snprintf(cache_path, sizeof cache_path, POSTS_DIR "/%d.json", wp_id);
    if (!refresh) {
        char* cached = read_detail_cache(cache_path);
        if (cached) { *status_out = 200; return cached; }
    }
    char post_url[400];
    snprintf(post_url, sizeof post_url, ROMSLAB "/%s/", meta_slug);
    char* html = NULL;
    size_t hlen = 0;
    long hstatus = 0;
    if (vcurl_get(vc, post_url, &html, &hlen, &hstatus, 30) != 0 || hstatus != 200 || !html) {
        slog("detail: post fetch failed for %d (%ld)", wp_id, hstatus);
        free(html);
        *status_out = 502;
        return NULL;
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "id", wp_id);
    cJSON_AddNumberToObject(root, "media", media_id);
    cJSON_AddStringToObject(root, "title", meta_title);
    cJSON_AddStringToObject(root, "slug", meta_slug);
    cJSON_AddStringToObject(root, "date", meta_date);
    cJSON_AddStringToObject(root, "formats", meta_fmt);
    cJSON_AddStringToObject(root, "cover", meta_cover);
    cJSON_AddBoolToObject(root, "installed", is_installed(wp_id));
    cJSON_AddNumberToObject(root, "cacheV", atoi(DETAIL_CACHE_V));
    cJSON* opts = parse_post_options(html);
    cJSON_AddItemToObject(root, "options", opts);
    free(html);
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (out) write_detail_cache(cache_path, out);
    *status_out = 200;
    return out;
}

static char* build_game_detail_ex(int wp_id, int refresh, int* status_out, vcurl_t* vc) {
    return build_romslab_detail_json(wp_id, refresh, status_out, vc);
}

static char* build_game_detail_json(int wp_id, int refresh, int* status_out) {
    return build_game_detail_ex(wp_id, refresh, status_out, NULL);
}

/* Fetch a game's page, parse the options and refresh its cache. Returns 0 on
   success and stores the number of console-resolvable options. */
static int refresh_detail_cache(int wp_id, int* nopts_out, vcurl_t* vc) {
    int status = 0;
    char* json = build_game_detail_ex(wp_id, 1, &status, vc);
    if (!json) return -1;
    int n = 0;
    cJSON* root = cJSON_Parse(json);
    if (root) {
        cJSON* o = cJSON_GetObjectItemCaseSensitive(root, "options");
        if (o && cJSON_IsArray(o)) n = cJSON_GetArraySize(o);
        cJSON_Delete(root);
    }
    free(json);
    if (nopts_out) *nopts_out = n;
    return status == 200 ? 0 : -1;
}

/* ------------------------------------------------------------------ console link verifier
 * Every catalogue entry is checked once on the console: its page is fetched,
 * the console-resolvable links are parsed (and cached) and the game is only
 * shown when at least one link can actually be downloaded automatically.
 * Results persist in catalog.tsv, so this is a one-time pass per game. */

static volatile int g_verify_stop = 0;
static int g_verify_steps = 0;

static void* verify_thread_fn(void* arg) {
    (void)arg;
    vcurl_t* vc = vcurl_new();
    for (;;) {
        if (g_verify_stop) break;
        int wp_id = 0;
        pthread_mutex_lock(&g_cat_lock);
        int best = -1;
        for (int i = 0; i < g_ngames; i++) {
            if (g_games[i].check != 0) continue;
            if (best < 0 || (g_games[i].date[0] && strcmp(g_games[i].date, g_games[best].date) > 0)) best = i;
        }
        if (best >= 0) {
            g_games[best].check = 3; /* in progress */
            wp_id = g_games[best].wp_id;
        }
        pthread_mutex_unlock(&g_cat_lock);
        if (!wp_id) {
            usleep(700000);
            continue;
        }
        int nopts = 0;
        int rc = refresh_detail_cache(wp_id, &nopts, vc);
        pthread_mutex_lock(&g_cat_lock);
        game_t* g = find_game_locked(wp_id);
        if (g) {
            if (rc == 0) g->check = nopts > 0 ? 1 : 2;
            else g->check = 0; /* network error: retry later */
        }
        g_verify_steps++;
        if (g_verify_steps % 20 == 0) save_catalog_locked();
        pthread_mutex_unlock(&g_cat_lock);
        if (rc != 0) usleep(1500000);
        else usleep(120000);
    }
    vcurl_free(vc);
    return NULL;
}

/* ------------------------------------------------------------------ jobs */

enum { JS_NONE = 0, JS_BROWSER = 1, JS_DOWNLOADING = 3, JS_EXTRACTING = 4, JS_DONE = 5, JS_FAILED = 6, JS_CANCELLED = 7 };

typedef struct {
    int used;
    int id;
    int wp_id;
    char title[200];
    char option_url[1200];
    char host[40];
    char kind[12];
    char alts[3600]; /* JSON array of {url,host} fallbacks, "" when none */
    char browser_url[1200];
    char direct_url[2048];
    char expected_filename[260];
    volatile int state;
    volatile int dialog_opened;
    volatile long long got;
    volatile long long total;
    volatile int cancel;
    char message[256];
    char error[256];
    char saved_name[260];
    long long started_ms;
    pthread_t thread;
    int thread_started;
} job_t;

#define MAX_JOBS 12
static job_t g_jobs[MAX_JOBS];
static pthread_mutex_t g_jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_job_seq = 0;

static job_t* job_by_id_locked(int id) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (g_jobs[i].used && g_jobs[i].id == id) return &g_jobs[i];
    return NULL;
}

static void job_set_message(job_t* j, const char* msg) {
    pthread_mutex_lock(&g_jobs_lock);
    snprintf(j->message, sizeof j->message, "%s", msg);
    pthread_mutex_unlock(&g_jobs_lock);
}

static void job_fail(job_t* j, const char* err) {
    pthread_mutex_lock(&g_jobs_lock);
    snprintf(j->error, sizeof j->error, "%s", err ? err : "failed");
    j->state = j->cancel ? JS_CANCELLED : JS_FAILED;
    snprintf(j->message, sizeof j->message, "%s", j->cancel ? "Cancelled" : "Failed");
    pthread_mutex_unlock(&g_jobs_lock);
    slog("job %d: failed: %s", j->id, err ? err : "");
}

/* Ask the PC link resolver (switch-store server on the LAN) to pass
 * datanodes' Turnstile check and return the signed direct URL. */
static int resolver_cancel_cb(void* ud, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)a; (void)b; (void)c; (void)d;
    volatile int* cancel = (volatile int*)ud;
    return (cancel && *cancel) ? 1 : 0;
}

/* ---- FileKeeper automatic resolution (console-only, no browser) ----
 * Every romslab post publishes a FileKeeper mirror. FileKeeper's free flow is
 * plain HTTP with no bot check, so switchd can do it end to end:
 *   1. GET the share URL -> 302 to /download (file_code cookie) -> page with
 *      <div id="download-countdown" data-code data-referer data-rand
 *           data-method data-countdown data-has-captcha ...>
 *   2. wait out the countdown
 *   3. POST /download op=download2&id=..&rand=..&referer=..&method_free=..&down_direct=1
 *      -> 302 to https://fsN.filekeeper.net:8443/d/<token>/<name>
 * Then the normal single download runs against the signed direct URL. */

typedef struct {
    char location[2048];
} fk_hdr_t;

static size_t fk_header_cb(char* data, size_t size, size_t n, void* ud) {
    fk_hdr_t* h = (fk_hdr_t*)ud;
    size_t len = size * n;
    if (len > 10 && !strncasecmp(data, "location:", 9)) {
        size_t s = 9;
        while (s < len && (data[s] == ' ' || data[s] == '\t')) s++;
        size_t e = len;
        while (e > s && (data[e - 1] == '\r' || data[e - 1] == '\n' || data[e - 1] == ' ' || data[e - 1] == '\t')) e--;
        size_t c = e - s;
        if (c > 0 && c < sizeof h->location) {
            memcpy(h->location, data + s, c);
            h->location[c] = 0;
        }
    }
    return len;
}

static int fk_extract_attr(const char* tag, const char* name, char* out, size_t cap) {
    char key[64];
    snprintf(key, sizeof key, "data-%s=", name);
    out[0] = 0;
    const char* p = strstr(tag, key);
    if (!p) return 0;
    p += strlen(key);
    if (*p != '"' && *p != '\'') return 0;
    char q = *p++;
    const char* e = strchr(p, q);
    if (!e) return 0;
    size_t n = (size_t)(e - p);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = 0;
    return 1;
}

static int fk_find_url_in_body(const char* body, char* out, size_t cap) {
    /* fallback when the server answers 200 with a link instead of a 302 */
    const char* p = body;
    while ((p = strstr(p, "http")) != NULL) {
        if (!strncmp(p, "https://", 8) || !strncmp(p, "http://", 7)) {
            size_t n = 0;
            while (p[n] && p[n] != '"' && p[n] != '\'' && p[n] != '<' && p[n] != '>' && p[n] != ' ' &&
                   p[n] != '\r' && p[n] != '\n' && p[n] != '\\' && n + 1 < cap)
                n++;
            if (n > 16 && contains_ci(p, "filekeeper.net")) {
                memcpy(out, p, n);
                out[n] = 0;
                return 1;
            }
        }
        p += 4;
    }
    return 0;
}

static int resolve_filekeeper(const char* share_url, volatile int* cancel, char* out_url, size_t outcap,
                              char* err, size_t errcap) {
    out_url[0] = 0;
    int ret = -1;
    CURL* c = curl_easy_init();
    if (!c) { snprintf(err, errcap, "curl init failed"); return -1; }
    struct curl_slist* hdr = NULL;
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = 4 * 1024 * 1024;
    m.data = malloc(16384);
    char* enc = NULL;
    char* body = NULL;
    char* eff = NULL;
    char effective[1024] = {0};
    char tag[3000] = {0};
    char code[128] = {0}, referer[1024] = {0}, randv[128] = {0}, method[128] = {0};
    char cdv[32] = {0}, capv[16] = {0};
    fk_hdr_t hc;
    memset(&hc, 0, sizeof hc);
    if (!m.data) { snprintf(err, errcap, "out of memory"); goto done; }
    m.cap = 16384;
    m.data[0] = 0;

    curl_common(c, 45);
    curl_easy_setopt(c, CURLOPT_COOKIEFILE, ""); /* in-memory cookie jar */
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 6L);
    hdr = curl_slist_append(hdr, "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
    hdr = curl_slist_append(hdr, "Accept-Language: en-US,en;q=0.9");
    hdr = curl_slist_append(hdr, "Referer: https://romslab.com/");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    curl_easy_setopt(c, CURLOPT_URL, share_url);
    if (cancel) {
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, resolver_cancel_cb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, (void*)cancel);
    }
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    if (eff && *eff) snprintf(effective, sizeof effective, "%s", eff);
    if (rc == CURLE_ABORTED_BY_CALLBACK && cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }
    if (rc != CURLE_OK) { snprintf(err, errcap, "filekeeper page: %s", curl_easy_strerror(rc)); goto done; }
    if (status != 200 || !strstr(m.data, "download-countdown")) {
        snprintf(err, errcap, "filekeeper page unexpected (HTTP %ld)", status);
        goto done;
    }

    const char* idpos = strstr(m.data, "id=\"download-countdown\"");
    if (!idpos) idpos = strstr(m.data, "id='download-countdown'");
    if (!idpos) { snprintf(err, errcap, "filekeeper page missing countdown tag"); goto done; }
    const char* ts = idpos;
    while (ts > m.data && *ts != '<' && (size_t)(idpos - ts) < 4000) ts--;
    const char* te = strchr(idpos, '>');
    if (!te) { snprintf(err, errcap, "filekeeper page missing countdown tag"); goto done; }
    {
        size_t tn = (size_t)(te - ts + 1);
        if (tn >= sizeof tag) tn = sizeof tag - 1;
        memcpy(tag, ts, tn);
        tag[tn] = 0;
    }
    fk_extract_attr(tag, "code", code, sizeof code);
    fk_extract_attr(tag, "referer", referer, sizeof referer);
    fk_extract_attr(tag, "rand", randv, sizeof randv);
    fk_extract_attr(tag, "method", method, sizeof method);
    fk_extract_attr(tag, "countdown", cdv, sizeof cdv);
    fk_extract_attr(tag, "has-captcha", capv, sizeof capv);
    if (!strcasecmp(capv, "true")) { snprintf(err, errcap, "filekeeper wants a captcha for this link"); goto done; }
    if (!code[0]) { snprintf(err, errcap, "filekeeper page gave no file code"); goto done; }

    int wait_s = cdv[0] ? atoi(cdv) : 5;
    if (wait_s < 0) wait_s = 0;
    if (wait_s > 30) wait_s = 30;
    for (int i = 0; i <= wait_s; i++) {
        if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }
        usleep(1000000);
    }
    if (cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }

    if (!effective[0]) snprintf(effective, sizeof effective, "https://filekeeper.net/download");
    if (!method[0]) snprintf(method, sizeof method, "Free download");
    enc = malloc(4096);
    body = malloc(4096);
    if (!enc || !body) { snprintf(err, errcap, "out of memory"); goto done; }
    size_t bl = 0;
    url_encode(code, enc, 4096);
    bl += (size_t)snprintf(body + bl, 4096 - bl, "op=download2&id=%s", enc);
    url_encode(randv, enc, 4096);
    bl += (size_t)snprintf(body + bl, 4096 - bl, "&rand=%s", enc);
    url_encode(referer[0] ? referer : share_url, enc, 4096);
    bl += (size_t)snprintf(body + bl, 4096 - bl, "&referer=%s", enc);
    url_encode(method, enc, 4096);
    bl += (size_t)snprintf(body + bl, 4096 - bl, "&method_free=%s", enc);
    bl += (size_t)snprintf(body + bl, 4096 - bl, "&down_direct=1");

    curl_slist_free_all(hdr);
    hdr = NULL;
    hdr = curl_slist_append(hdr, "Content-Type: application/x-www-form-urlencoded");
    hdr = curl_slist_append(hdr, "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
    hdr = curl_slist_append(hdr, "Origin: https://filekeeper.net");
    {
        char refh[1200];
        snprintf(refh, sizeof refh, "Referer: %s", effective);
        hdr = curl_slist_append(hdr, refh);
    }
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(c, CURLOPT_URL, effective);
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)bl);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, fk_header_cb);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &hc);
    m.len = 0;
    m.data[0] = 0;
    rc = curl_easy_perform(c);
    status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    if (rc == CURLE_ABORTED_BY_CALLBACK && cancel && *cancel) { snprintf(err, errcap, "cancelled"); goto done; }
    if (rc != CURLE_OK) { snprintf(err, errcap, "filekeeper download step: %s", curl_easy_strerror(rc)); goto done; }
    if ((status == 301 || status == 302 || status == 303 || status == 307) && hc.location[0] &&
        (!strncasecmp(hc.location, "http://", 7) || !strncasecmp(hc.location, "https://", 8))) {
        snprintf(out_url, outcap, "%s", hc.location);
        ret = 0;
    } else if (status == 200 && fk_find_url_in_body(m.data, out_url, outcap)) {
        ret = 0;
    } else {
        snprintf(err, errcap, "filekeeper refused the download (HTTP %ld)", status);
    }

done:
    free(enc);
    free(body);
    free(m.data);
    if (hdr) curl_slist_free_all(hdr);
    curl_easy_cleanup(c);
    return ret;
}

/* ---- Pixeldrain: public API serves the file directly over HTTP ---- */
static int resolve_pixeldrain(const char* share_url, volatile int* cancel, char* out_url, size_t outcap,
                              char* err, size_t errcap) {
    (void)cancel;
    out_url[0] = 0;
    const char* p = strcasestr(share_url, "pixeldrain.com");
    if (!p) {
        snprintf(err, errcap, "bad pixeldrain link");
        return -1;
    }
    p += strlen("pixeldrain.com");
    if (!strncmp(p, "/u/", 3)) p += 3;
    else if (!strncmp(p, "/api/file/", 10)) p += 10;
    else if (!strncmp(p, "/file/", 6)) p += 6;
    else if (*p == '/') p++;
    char id[64];
    size_t n = 0;
    while (p[n] && (isalnum((unsigned char)p[n]) || p[n] == '-' || p[n] == '_') && n + 1 < sizeof id) {
        id[n] = p[n];
        n++;
    }
    id[n] = 0;
    if (n < 4) {
        snprintf(err, errcap, "bad pixeldrain link");
        return -1;
    }
    snprintf(out_url, outcap, "https://pixeldrain.com/api/file/%s?download", id);
    return 0;
}

/* ---- PC store-server resolver ----
 * DataNodes hides its free download behind a Cloudflare Turnstile check and
 * 1Fichier behind a per-IP cooldown; neither can be passed on the console.
 * The PC store server (SwitchStore.bat on the LAN) can: it drives a hidden
 * Edge/Chrome over CDP. POST {"url": ...} -> {"ok":true,"url":...}. */
static int resolve_via_pc(const char* share_url, char* out_url, size_t outcap, char* err, size_t errcap) {
    out_url[0] = 0;
    if (!g_pc_resolver[0]) {
        snprintf(err, errcap,
                 "this link needs the PC store server: put its address in /data/switchstore/resolver.conf (e.g. http://192.168.1.X:8799)");
        return -1;
    }
    char eurl[2400];
    json_escape(share_url, eurl, sizeof eurl);
    char body[2500];
    snprintf(body, sizeof body, "{\"url\":\"%s\"}", eurl);
    char endpoint[400];
    snprintf(endpoint, sizeof endpoint, "%s/api/resolve", g_pc_resolver);
    CURL* c = curl_easy_init();
    if (!c) { snprintf(err, errcap, "curl init failed"); return -1; }
    membuf_t m;
    memset(&m, 0, sizeof m);
    m.max = 64 * 1024;
    m.data = malloc(4096);
    if (!m.data) { curl_easy_cleanup(c); snprintf(err, errcap, "out of memory"); return -1; }
    m.cap = 4096;
    curl_common(c, 120);
    struct curl_slist* hdr = NULL;
    hdr = curl_slist_append(hdr, "Content-Type: application/json");
    hdr = curl_slist_append(hdr, "Accept: application/json");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
    curl_easy_setopt(c, CURLOPT_URL, endpoint);
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, mem_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &m);
    CURLcode rc = curl_easy_perform(c);
    long status = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(hdr);
    int ret = -1;
    if (rc == CURLE_OK && status == 200 && m.len > 0) {
        m.data[m.len] = 0;
        cJSON* root = cJSON_ParseWithLength(m.data, m.len);
        if (root) {
            cJSON* ok = cJSON_GetObjectItemCaseSensitive(root, "ok");
            const char* u = js(root, "url");
            if (ok && cJSON_IsBool(ok) && ok->type == cJSON_True && u && u[0]) {
                snprintf(out_url, outcap, "%s", u);
                ret = 0;
            } else {
                const char* e = js(root, "error");
                snprintf(err, errcap, "PC resolver: %s", e[0] ? e : "no url in the answer");
            }
            cJSON_Delete(root);
        } else {
            snprintf(err, errcap, "PC resolver sent invalid JSON");
        }
    } else {
        snprintf(err, errcap, "Needs PC server (%s) or use a FileKeeper mirror", g_pc_resolver);
    }
    free(m.data);
    curl_easy_cleanup(c);
    return ret;
}

/* ---- Console-side browser capture (Padrino / Orbit style) ----
 * When no PC resolver is configured (or it fails), locked links can still be
 * resolved on the console: the SDL app opens the in-app PS5 browser dialog
 * (sceWebBrowserDialog) on the file-host page, the user completes the check
 * once (Turnstile, countdown, ...) and presses the free-download button, and
 * the capture scanner pulls the signed download URL out of the browser's
 * network process memory (kernel R/W via kstuff). The job stays in
 * JS_BROWSER with browserUrl set until the link is captured. */
static int resolve_via_browser(job_t* j, const char* share_url, const char* provider_host,
                               char* out_url, size_t outcap, char* err, size_t errcap) {
    out_url[0] = 0;
    /* Wait for the app to open the dialog and report it (POST /opened). */
    long long deadline = now_ms() + 30000;
    while (!j->dialog_opened && !j->cancel && now_ms() < deadline) usleep(100 * 1000);
    if (j->cancel) return -1;
    if (!j->dialog_opened) {
        snprintf(err, errcap, "the browser window did not open");
        return -1;
    }
    capture_req_t cap;
    memset(&cap, 0, sizeof cap);
    cap.page_url = share_url;
    cap.provider_host = provider_host;
    cap.expected_filename = j->expected_filename[0] ? j->expected_filename : NULL;
    cap.cancel = &j->cancel;
    cap.timeout_sec = 240;
    if (capture_find_url(&cap) != 0 || !cap.out_url[0]) {
        snprintf(err, errcap, "no download link captured in the browser (complete the check and press Free Download)");
        return -1;
    }
    if (cap.out_filename[0]) {
        pthread_mutex_lock(&g_jobs_lock);
        snprintf(j->expected_filename, sizeof j->expected_filename, "%s", cap.out_filename);
        pthread_mutex_unlock(&g_jobs_lock);
    }
    snprintf(out_url, outcap, "%s", cap.out_url);
    return 0;
}

/* ---- Switch keys & content inspection for EglantinePS5 ----
 * EglantinePS5 reads:
 *   /data/eglantineps5/roms/     - base games (.nsp/.xci/.nsz/.nup)
 *   /data/eglantineps5/updates/  - updates & DLC (auto-matched by Title ID)
 *   /data/eglantineps5/keys/     - prod.keys & title.keys
 *     (mirrored to /data/eglantineps5/user/keys/ as well)
 * Override sources via /data/switchstore/keys.conf:
 *   "prod.keys <url>" / "title.keys <url>". */
#define EGL_KEYS EGL_ROOT "/keys"
#define EGL_USER_KEYS EGL_ROOT "/user/keys"
#define KEY_SRC_PROD ""
#define KEY_SRC_TITLE ""

#ifndef KEY_SRC_ZIP
#define KEY_SRC_ZIP "https://page-monitor-api.onrender.com/api/v1/latest"
#endif
#define FW_SRC_URL "https://page-monitor-api.onrender.com/api/v1/latest"
#define FW_DEFAULT_VER "19.0.1"
#define FW_VER_FILE DATA_ROOT "/firmware.ver"
#define FW_MIN_NCAS 50
#define KEYS_VER_FILE DATA_ROOT "/keys.ver"
#define KEYS_HASH_FILE DATA_ROOT "/keys.hash"
#define FW_HASH_FILE DATA_ROOT "/firmware.hash"
#ifndef FW_MIN_BYTES
#define FW_MIN_BYTES (10LL * 1024 * 1024)
#endif
#define KEYS_CONF_HEADER "# Switch Store — Keys & Firmware configuration (v1)"

typedef struct {
    char prod_keys[1024];
    char title_keys[1024];
    char keys_zip[1024];
    char firmware[1024];
    char firmware_ver[40];
    int fw_ver_explicit;
} keys_fw_urls_t;

typedef struct {
    int checked;
    int checking;
    long long checked_ms;
    char keys_ver[40];
    char keys_hash[96];
    int keys_has_href;
    char fw_ver[40];
    char fw_hash[96];
    int fw_has_href;
} kf_remote_t;

static pthread_mutex_t g_kf_check_lock = PTHREAD_MUTEX_INITIALIZER;
static kf_remote_t g_kf_remote;

static void kf_trim_ws(char* s) {
    if (!s) return;
    char* p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
}

static int kf_url_is_http(const char* s) {
    return s && (!strncasecmp(s, "http://", 7) || !strncasecmp(s, "https://", 8));
}

static void kf_clean_url(const char* in, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!in) return;
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)in; *p && n + 1 < cap; p++) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') continue;
        out[n++] = (char)*p;
    }
    out[n] = 0;
}

static int kf_file_exists_min(const char* path, long long min_bytes) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && (long long)st.st_size >= min_bytes;
}

static void kf_read_str(const char* path, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    FILE* f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)cap, f)) kf_trim_ws(out);
    fclose(f);
}

static void kf_write_str(const char* path, const char* val) {
    if (!path || !val || !val[0]) return;
    mkdir_p(DATA_ROOT);
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%s\n", val);
    fclose(f);
}

static void kf_parse_ver(const char* s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    if (!s) return;
    while (*s && !(*s >= '0' && *s <= '9')) s++;
    sscanf(s, "%d.%d.%d", &v[0], &v[1], &v[2]);
}

static int kf_ver_cmp(const char* a, const char* b) {
    int va[3] = {0, 0, 0}, vb[3] = {0, 0, 0};
    kf_parse_ver(a, va);
    kf_parse_ver(b, vb);
    for (int i = 0; i < 3; i++)
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    return 0;
}

static int kf_url_looks_binary(const char* url) {
    if (!url || !url[0]) return 0;
    return ends_ci(url, ".zip") || ends_ci(url, ".rar") || ends_ci(url, ".7z") ||
           ends_ci(url, ".keys") || ends_ci(url, ".tar") || ends_ci(url, ".gz");
}

static void kf_remote_record(int is_fw, const char* ver, const char* hash) {
    pthread_mutex_lock(&g_kf_check_lock);
    if (is_fw) {
        if (ver && ver[0]) snprintf(g_kf_remote.fw_ver, sizeof g_kf_remote.fw_ver, "%s", ver);
        if (hash && hash[0]) snprintf(g_kf_remote.fw_hash, sizeof g_kf_remote.fw_hash, "%s", hash);
        g_kf_remote.fw_has_href = 1;
    } else {
        if (ver && ver[0]) snprintf(g_kf_remote.keys_ver, sizeof g_kf_remote.keys_ver, "%s", ver);
        if (hash && hash[0]) snprintf(g_kf_remote.keys_hash, sizeof g_kf_remote.keys_hash, "%s", hash);
        g_kf_remote.keys_has_href = 1;
    }
    g_kf_remote.checked = 1;
    g_kf_remote.checked_ms = now_ms();
    pthread_mutex_unlock(&g_kf_check_lock);
}

static void kf_compare_state(int installed, const char* inst_ver, const char* inst_hash,
                             int rem_checked, int rem_has_href, const char* rem_ver, const char* rem_hash,
                             int* upd_avail, int* up_to_date) {
    if (!installed) {
        *upd_avail = 0;
        *up_to_date = 0;
        return;
    }
    if (!rem_checked || !rem_has_href) {
        *upd_avail = 0;
        *up_to_date = 1;
        return;
    }
    if (rem_ver && rem_ver[0] && inst_ver && inst_ver[0]) {
        int cmp = kf_ver_cmp(rem_ver, inst_ver);
        if (cmp > 0) {
            *upd_avail = 1;
            *up_to_date = 0;
        } else if (cmp < 0) {
            *upd_avail = 0;
            *up_to_date = 1;
        } else if (rem_hash && rem_hash[0] && inst_hash && inst_hash[0] && strcmp(rem_hash, inst_hash) != 0) {
            *upd_avail = 1;
            *up_to_date = 0;
        } else {
            *upd_avail = 0;
            *up_to_date = 1;
        }
        return;
    }
    if (rem_ver && rem_ver[0] && (!inst_ver || !inst_ver[0])) {
        if (rem_hash && rem_hash[0] && inst_hash && inst_hash[0]) {
            int diff = (strcmp(rem_hash, inst_hash) != 0);
            *upd_avail = diff;
            *up_to_date = !diff;
        } else {
            *upd_avail = 1;
            *up_to_date = 0;
        }
        return;
    }
    if (rem_hash && rem_hash[0] && inst_hash && inst_hash[0]) {
        int diff = (strcmp(rem_hash, inst_hash) != 0);
        *upd_avail = diff;
        *up_to_date = !diff;
        return;
    }
    *upd_avail = 0;
    *up_to_date = 1;
}

static void resolve_keys_fw_urls(const char* prod_in, const char* title_in, const char* zip_in,
                                 const char* fw_in, const char* ver_in, keys_fw_urls_t* u) {
    memset(u, 0, sizeof *u);
    /* 1. Compile-time macros. */
    if (kf_url_is_http(KEY_SRC_PROD)) snprintf(u->prod_keys, sizeof u->prod_keys, "%s", KEY_SRC_PROD);
    if (kf_url_is_http(KEY_SRC_TITLE)) snprintf(u->title_keys, sizeof u->title_keys, "%s", KEY_SRC_TITLE);
    if (kf_url_is_http(KEY_SRC_ZIP)) snprintf(u->keys_zip, sizeof u->keys_zip, "%s", KEY_SRC_ZIP);
    if (kf_url_is_http(FW_SRC_URL)) snprintf(u->firmware, sizeof u->firmware, "%s", FW_SRC_URL);
    snprintf(u->firmware_ver, sizeof u->firmware_ver, "19.0.1");
    u->fw_ver_explicit = 0;

    /* 2. /data/switchstore/keys.conf ("<name> <url>"). */
    FILE* cf = fopen(DATA_ROOT "/keys.conf", "r");
    if (cf) {
        char line[1200], name[80], val[1024];
        while (fgets(line, sizeof line, cf)) {
            kf_trim_ws(line);
            if (!line[0] || line[0] == '#') continue;
            if (sscanf(line, "%79s %1023s", name, val) == 2) {
                if (!strcmp(name, "prod.keys") && kf_url_is_http(val))
                    snprintf(u->prod_keys, sizeof u->prod_keys, "%s", val);
                else if (!strcmp(name, "title.keys") && kf_url_is_http(val))
                    snprintf(u->title_keys, sizeof u->title_keys, "%s", val);
                else if (!strcmp(name, "keys.zip") && kf_url_is_http(val))
                    snprintf(u->keys_zip, sizeof u->keys_zip, "%s", val);
                else if (!strcmp(name, "firmware") && kf_url_is_http(val))
                    snprintf(u->firmware, sizeof u->firmware, "%s", val);
                else if (!strcmp(name, "firmware_ver")) {
                    snprintf(u->firmware_ver, sizeof u->firmware_ver, "%s", val);
                    u->fw_ver_explicit = 1;
                }
            }
        }
        fclose(cf);
    }

    /* 3. Explicit API input parameters. */
    if (prod_in && prod_in[0] && kf_url_is_http(prod_in))
        snprintf(u->prod_keys, sizeof u->prod_keys, "%s", prod_in);
    if (title_in && title_in[0] && kf_url_is_http(title_in))
        snprintf(u->title_keys, sizeof u->title_keys, "%s", title_in);
    if (zip_in && zip_in[0] && kf_url_is_http(zip_in))
        snprintf(u->keys_zip, sizeof u->keys_zip, "%s", zip_in);
    if (fw_in && fw_in[0] && kf_url_is_http(fw_in))
        snprintf(u->firmware, sizeof u->firmware, "%s", fw_in);
    if (ver_in && ver_in[0]) {
        snprintf(u->firmware_ver, sizeof u->firmware_ver, "%s", ver_in);
        u->fw_ver_explicit = 1;
    }
}

static void ensure_keys_conf(void) {
    mkdir_p(DATA_ROOT);
    const char* path = DATA_ROOT "/keys.conf";
    const char* tmp = DATA_ROOT "/keys.conf.tmp";

    keys_fw_urls_t u;
    memset(&u, 0, sizeof u);
    char custom[4096];
    custom[0] = 0;
    size_t custom_len = 0;
    int existed = 0;

    FILE* rf = fopen(path, "r");
    if (rf) {
        existed = 1;
        char line[1200];
        int first = 1;
        while (fgets(line, sizeof line, rf)) {
            if (first) {
                first = 0;
                if (!strncmp(line, KEYS_CONF_HEADER, strlen(KEYS_CONF_HEADER))) {
                    fclose(rf);
                    return; /* already on v1 format; leave manual edits untouched */
                }
            }
            kf_trim_ws(line);
            if (!line[0] || line[0] == '#') continue;
            char name[80], val[1024];
            if (sscanf(line, "%79s %1023s", name, val) == 2) {
                if (!strcmp(name, "keys.zip") && kf_url_is_http(val)) {
                    snprintf(u.keys_zip, sizeof u.keys_zip, "%s", val);
                    continue;
                }
                if (!strcmp(name, "firmware") && kf_url_is_http(val)) {
                    snprintf(u.firmware, sizeof u.firmware, "%s", val);
                    continue;
                }
                if (!strcmp(name, "prod.keys") && kf_url_is_http(val)) {
                    snprintf(u.prod_keys, sizeof u.prod_keys, "%s", val);
                    continue;
                }
                if (!strcmp(name, "title.keys") && kf_url_is_http(val)) {
                    snprintf(u.title_keys, sizeof u.title_keys, "%s", val);
                    continue;
                }
                if (!strcmp(name, "firmware_ver")) {
                    snprintf(u.firmware_ver, sizeof u.firmware_ver, "%s", val);
                    u.fw_ver_explicit = 1;
                    continue;
                }
            }
            size_t llen = strlen(line);
            if (custom_len + llen + 2 < sizeof custom) {
                memcpy(custom + custom_len, line, llen);
                custom_len += llen;
                custom[custom_len++] = '\n';
                custom[custom_len] = 0;
            }
        }
        fclose(rf);
    }

    FILE* wf = fopen(tmp, "w");
    if (!wf) return;

    fprintf(wf,
        KEYS_CONF_HEADER "\n"
        "#\n"
        "# On PS5, created automatically on first launch at /data/switchstore/keys.conf.\n"
        "# Older configs without the (v1) header are migrated cleanly once, keeping\n"
        "# your existing values and commenting out unused options.\n"
        "#\n"
        "# Format: <name> <value> (one entry per line, separated by whitespace).\n"
        "# Lines starting with '#' and blank lines are ignored.\n"
        "# Re-read on every check/download — no rebuild or restart required.\n"
        "#\n"
        "# Uncomment and replace with your own URL(s):\n"
        "\n"
        "# Archive with prod.keys/title.keys, or JSON manifest with KEYS/DOWNLOAD link\n");
    if (u.keys_zip[0]) fprintf(wf, "keys.zip %s\n", u.keys_zip);
    else fputs("# keys.zip https://example.invalid/latest.json\n", wf);

    fputs("\n"
          "# Firmware ZIP, or JSON manifest with FIRMWARE/DOWNLOAD link\n"
          "# (When keys.zip and firmware share a URL, only one HTTP request is made.)\n", wf);
    if (u.firmware[0]) fprintf(wf, "firmware %s\n", u.firmware);
    else fputs("# firmware https://example.invalid/latest.json\n", wf);

    fputs("\n"
          "# Optional: direct separate URLs instead of keys.zip\n", wf);
    if (u.prod_keys[0]) fprintf(wf, "prod.keys %s\n", u.prod_keys);
    else fputs("# prod.keys https://example.invalid/prod.keys\n", wf);
    if (u.title_keys[0]) fprintf(wf, "title.keys %s\n", u.title_keys);
    else fputs("# title.keys https://example.invalid/title.keys\n", wf);

    fputs("\n"
          "# Optional: force a fixed firmware version string.\n"
          "# Leave commented out to detect dynamically from first_row.text.\n", wf);
    if (u.fw_ver_explicit && u.firmware_ver[0]) fprintf(wf, "firmware_ver %s\n", u.firmware_ver);
    else fputs("# firmware_ver 23.5.0\n", wf);

    fputs("\n"
          "# Expected JSON manifest structure (when using a manifest endpoint):\n"
          "# {\n"
          "#   \"available\": true,\n"
          "#   \"first_row\": {\n"
          "#     \"text\": \"v23.5.0 (Latest) DOWNLOAD\",\n"
          "#     \"links\": [\n"
          "#       { \"label\": \"KEYS\", \"href\": \"<url or base64 url>\" },\n"
          "#       { \"label\": \"FIRMWARE\", \"href\": \"<url or base64 url>\" }\n"
          "#     ]\n"
          "#   },\n"
          "#   \"content_hash\": \"<optional hash used for update detection>\"\n"
          "# }\n", wf);

    if (custom_len > 0) {
        fputs("\n# Preserved custom entries:\n", wf);
        fputs(custom, wf);
    }

    int err = ferror(wf);
    if (fclose(wf) != 0 || err) {
        unlink(tmp);
        return;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return;
    }
    slog("keys: %s %s", existed ? "migrated to v1 format" : "created template", path);
}

enum { SW_UNKNOWN = 0, SW_BASE = 1, SW_UPDATE = 2, SW_DLC = 3 };

typedef struct {
    int prod_ok;
    int has_header_key;
    long long prod_size;
    uint32_t master_mask;
    uint32_t titlekek_mask;
    int max_master_key;
    int title_ok;
    long long title_size;
    int nrights;
    int rights_cap;
    char (*rights)[33];
} keys_inv_t;

typedef struct {
    char title_id[17];
    char base_id[17];
    char rights_id[33];
    int content_type; /* SW_UNKNOWN / SW_BASE / SW_UPDATE / SW_DLC */
    int from_header;
    int has_ticket;
    int is_nup;
    int is_xci;
    int is_nsz;
    int key_gen;
    int has_version;
    uint32_t version;
    int keys_ok;
    char key_state[16];
    char key_reason[64];
} sw_info_t;

static pthread_mutex_t g_keys_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_keys_fetching = 0;
static int g_keys_last_ok = -1;
static char g_keys_msg[160] = {0};

static void lowercase_str(char* s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

static int parse_hex_bytes(const char* s, int nchars) {
    if (!s) return 0;
    for (int i = 0; i < nchars; i++)
        if (!is_hex(s[i])) return 0;
    return 1;
}

static void add_rights_id(keys_inv_t* inv, const char* rid32) {
    if (!parse_hex_bytes(rid32, 32)) return;
    char low[33];
    memcpy(low, rid32, 32);
    low[32] = 0;
    lowercase_str(low);
    for (int i = 0; i < inv->nrights; i++)
        if (!strcmp(inv->rights[i], low)) return;
    if (inv->nrights >= inv->rights_cap) {
        int nc = inv->rights_cap ? inv->rights_cap * 2 : 128;
        if (nc > 8192) return;
        char (*nr)[33] = realloc(inv->rights, (size_t)nc * sizeof(*inv->rights));
        if (!nr) return;
        inv->rights = nr;
        inv->rights_cap = nc;
    }
    memcpy(inv->rights[inv->nrights++], low, 33);
}

static void parse_title_keys_file(const char* path, keys_inv_t* inv, int* ok_flag, long long* sz_out) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) return;
    if (ok_flag) *ok_flag = 1;
    if (sz_out) *sz_out = (long long)st.st_size;
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '\r' || *p == '\n' || !*p) continue;
        char* eq = strchr(p, '=');
        if (!eq) continue;
        char* ke = eq;
        while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        if ((int)(ke - p) == 32) {
            char* v = eq + 1;
            while (*v == ' ' || *v == '\t') v++;
            if (parse_hex_bytes(v, 32)) add_rights_id(inv, p);
        }
    }
    fclose(f);
}

static void parse_prod_keys_file(const char* path, keys_inv_t* inv) {
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0) return;
    inv->prod_ok = 1;
    inv->prod_size = (long long)st.st_size;
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '\r' || *p == '\n' || !*p) continue;
        char* eq = strchr(p, '=');
        if (!eq) continue;
        char* ke = eq;
        while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        *ke = 0;
        char* v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        if (!strcasecmp(p, "header_key")) {
            if (parse_hex_bytes(v, 64)) inv->has_header_key = 1;
        } else if (!strncasecmp(p, "master_key_", 11) && strlen(p) == 13 && is_hex(p[11]) && is_hex(p[12])) {
            if (parse_hex_bytes(v, 32)) {
                int idx = hexv(p[11]) * 16 + hexv(p[12]);
                if (idx >= 0 && idx < 32) inv->master_mask |= (1u << idx);
                if (idx > inv->max_master_key) inv->max_master_key = idx;
            }
        } else if (!strncasecmp(p, "titlekek_", 9) && strlen(p) == 11 && is_hex(p[9]) && is_hex(p[10])) {
            if (parse_hex_bytes(v, 32)) {
                int idx = hexv(p[9]) * 16 + hexv(p[10]);
                if (idx >= 0 && idx < 32) inv->titlekek_mask |= (1u << idx);
            }
        }
    }
    fclose(f);
}

static void load_keys_inventory(keys_inv_t* inv) {
    memset(inv, 0, sizeof *inv);
    inv->max_master_key = -1;
    parse_prod_keys_file(EGL_KEYS "/prod.keys", inv);
    if (!inv->prod_ok) parse_prod_keys_file(EGL_USER_KEYS "/prod.keys", inv);
    parse_title_keys_file(EGL_KEYS "/title.keys", inv, &inv->title_ok, &inv->title_size);
    parse_title_keys_file(EGL_KEYS "/title.keys_autogenerated", inv, NULL, NULL);
    parse_title_keys_file(EGL_USER_KEYS "/title.keys", inv, &inv->title_ok, NULL);
    parse_title_keys_file(EGL_USER_KEYS "/title.keys_autogenerated", inv, NULL, NULL);
}

static void free_keys_inventory(keys_inv_t* inv) {
    if (!inv) return;
    free(inv->rights);
    inv->rights = NULL;
    inv->nrights = 0;
    inv->rights_cap = 0;
}

static int copy_small_file(const char* src, const char* dst) {
    FILE* in = fopen(src, "rb");
    if (!in) return -1;
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", dst);
    FILE* out = fopen(tmp, "wb");
    if (!out) { fclose(in); return -1; }
    char* buf = malloc(8192);
    if (!buf) { fclose(in); fclose(out); unlink(tmp); return -1; }
    size_t n;
    int err = 0;
    while ((n = fread(buf, 1, 8192, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { err = 1; break; }
    }
    free(buf);
    fclose(in);
    fclose(out);
    if (err) { unlink(tmp); return -1; }
    if (rename(tmp, dst) != 0) { unlink(tmp); return -1; }
    return 0;
}

static void merge_title_keys_files(const char* existing_path, const char* fetched_path, const char* out_path) {
    typedef struct { char line[128]; char rid[33]; } tk_line_t;
    int cap = 256, cnt = 0;
    tk_line_t* arr = calloc((size_t)cap, sizeof(tk_line_t));
    if (!arr) { copy_small_file(fetched_path, out_path); return; }
    const char* srcs[2] = {existing_path, fetched_path};
    for (int si = 0; si < 2; si++) {
        FILE* f = fopen(srcs[si], "r");
        if (!f) continue;
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char* p = line;
            while (*p == ' ' || *p == '\t') p++;
            char* eq = strchr(p, '=');
            if (!eq) continue;
            char* ke = eq;
            while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
            if ((int)(ke - p) != 32 || !parse_hex_bytes(p, 32)) continue;
            char* v = eq + 1;
            while (*v == ' ' || *v == '\t') v++;
            if (!parse_hex_bytes(v, 32)) continue;
            char rid[33], key32[33];
            memcpy(rid, p, 32); rid[32] = 0; lowercase_str(rid);
            memcpy(key32, v, 32); key32[32] = 0; lowercase_str(key32);
            int dup = 0;
            for (int i = 0; i < cnt; i++) {
                if (!strcmp(arr[i].rid, rid)) { dup = 1; break; }
            }
            if (dup) continue;
            if (cnt >= cap) {
                if (cap >= 8192) continue;
                tk_line_t* na = realloc(arr, (size_t)(cap * 2) * sizeof(tk_line_t));
                if (!na) break;
                arr = na;
                cap *= 2;
            }
            memcpy(arr[cnt].rid, rid, 33);
            snprintf(arr[cnt].line, sizeof arr[cnt].line, "%s = %s", rid, key32);
            cnt++;
        }
        fclose(f);
    }
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", out_path);
    FILE* out = fopen(tmp, "wb");
    if (out) {
        for (int i = 0; i < cnt; i++) fprintf(out, "%s\n", arr[i].line);
        fclose(out);
        if (rename(tmp, out_path) != 0) unlink(tmp);
    }
    free(arr);
}

static uint32_t rd_le32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void inspect_switch_file(const char* fullpath, const char* filename, const keys_inv_t* inv, sw_info_t* out) {
    memset(out, 0, sizeof *out);
    out->key_gen = -1;
    const char* fn = filename ? filename : fullpath;
    out->is_nup = ends_ci(fn, ".nup");
    out->is_xci = ends_ci(fn, ".xci");
    out->is_nsz = ends_ci(fn, ".nsz");

    /* Try parsing PFS0 header on .nsp / .nsz to extract embedded .tik / .cert Rights ID & key generation. */
    if (fullpath && !out->is_nup && !out->is_xci) {
        FILE* f = fopen(fullpath, "rb");
        if (f) {
            unsigned char* hdr = malloc(65536);
            size_t rd = hdr ? fread(hdr, 1, 65536, f) : 0;
            fclose(f);
            if (hdr && rd >= 16 && memcmp(hdr, "PFS0", 4) == 0) {
                uint32_t count = rd_le32(hdr + 4);
                uint32_t str_sz = rd_le32(hdr + 8);
                if (count > 0 && count <= 512 && str_sz > 0 && str_sz <= 49152 &&
                    16ULL + (uint64_t)count * 24ULL + (uint64_t)str_sz <= rd) {
                    size_t str_base = 16 + (size_t)count * 24;
                    for (uint32_t i = 0; i < count; i++) {
                        uint32_t soff = rd_le32(hdr + 16 + i * 24 + 16);
                        if (soff >= str_sz) continue;
                        const char* ename = (const char*)(hdr + str_base + soff);
                        size_t maxlen = str_sz - soff;
                        size_t elen = strnlen(ename, maxlen);
                        if (elen == maxlen) continue;
                        if (elen == 36 && !strcasecmp(ename + 32, ".tik") && parse_hex_bytes(ename, 32)) {
                            memcpy(out->rights_id, ename, 32);
                            out->rights_id[32] = 0;
                            lowercase_str(out->rights_id);
                            memcpy(out->title_id, out->rights_id, 16);
                            out->title_id[16] = 0;
                            out->key_gen = hexv(out->rights_id[30]) * 16 + hexv(out->rights_id[31]);
                            out->has_ticket = 1;
                            out->from_header = 1;
                            break;
                        }
                        if (!out->title_id[0] && elen == 37 && !strcasecmp(ename + 32, ".cert") &&
                            parse_hex_bytes(ename, 32)) {
                            memcpy(out->rights_id, ename, 32);
                            out->rights_id[32] = 0;
                            lowercase_str(out->rights_id);
                            memcpy(out->title_id, out->rights_id, 16);
                            out->title_id[16] = 0;
                            out->key_gen = hexv(out->rights_id[30]) * 16 + hexv(out->rights_id[31]);
                            out->from_header = 1;
                        }
                    }
                }
            }
            free(hdr);
        }
    }

    /* Filename fallback for Title ID (Switch 1 0100... or Switch 2 0400...) and Version ([v65536]). */
    if (!out->title_id[0] && fn) {
        for (const char* p = fn; *p; p++) {
            if ((!strncmp(p, "0100", 4) || !strncmp(p, "0400", 4)) && parse_hex_bytes(p, 16) &&
                (p == fn || !is_hex(p[-1])) && !is_hex(p[16])) {
                memcpy(out->title_id, p, 16);
                out->title_id[16] = 0;
                lowercase_str(out->title_id);
                break;
            }
        }
    }
    if (fn) {
        for (const char* p = fn; *p; p++) {
            if ((p[0] == '[' || p[0] == '(') && (p[1] == 'v' || p[1] == 'V') && isdigit((unsigned char)p[2])) {
                char* endp = NULL;
                unsigned long v = strtoul(p + 2, &endp, 10);
                if (endp && (*endp == ']' || *endp == ')')) {
                    out->version = (uint32_t)v;
                    out->has_version = 1;
                    break;
                }
            }
        }
    }

    /* Classify Base / Update / DLC and compute base_id from Title ID. */
    if (strlen(out->title_id) == 16) {
        uint64_t tid = strtoull(out->title_id, NULL, 16);
        uint64_t low = tid & 0xFFFULL;
        uint64_t btid = tid;
        if (low == 0x000ULL) {
            out->content_type = SW_BASE;
            btid = tid;
        } else if (low == 0x800ULL) {
            out->content_type = SW_UPDATE;
            btid = tid & ~0xFFFULL;
        } else {
            out->content_type = SW_DLC;
            btid = (tid >= 0x1000ULL) ? ((tid & ~0xFFFULL) - 0x1000ULL) : (tid & ~0xFFFULL);
        }
        snprintf(out->base_id, sizeof out->base_id, "%016llx", (unsigned long long)btid);
    } else if (fn) {
        if (strcasestr(fn, "[DLC]") || strcasestr(fn, " dlc")) out->content_type = SW_DLC;
        else if (strcasestr(fn, "[UPD]") || strcasestr(fn, "update")) out->content_type = SW_UPDATE;
        else if (out->is_xci || out->is_nup) out->content_type = SW_BASE;
    }

    /* Evaluate required decryption keys against inv. */
    if (inv) {
        if (out->is_nup) {
            out->keys_ok = 1;
            snprintf(out->key_state, sizeof out->key_state, "none");
            snprintf(out->key_reason, sizeof out->key_reason, "READY (.nup)");
        } else if (!inv->prod_ok || !inv->has_header_key) {
            out->keys_ok = 0;
            snprintf(out->key_state, sizeof out->key_state, "missing");
            snprintf(out->key_reason, sizeof out->key_reason, !inv->prod_ok ? "Missing prod.keys" : "Bad prod.keys");
        } else if (out->key_gen >= 0) {
            int ok = 0;
            if (out->key_gen < 32) {
                uint32_t bit = 1u << out->key_gen;
                ok = (inv->master_mask & bit) != 0 && (!out->has_ticket || (inv->titlekek_mask & bit) != 0);
            }
            if (ok) {
                out->keys_ok = 1;
                snprintf(out->key_state, sizeof out->key_state, "ok");
                snprintf(out->key_reason, sizeof out->key_reason, "OK (mk%02x)", out->key_gen);
            } else {
                out->keys_ok = 0;
                snprintf(out->key_state, sizeof out->key_state, "missing");
                snprintf(out->key_reason, sizeof out->key_reason, "Need key %02x", out->key_gen);
            }
        } else if (out->is_xci) {
            if (inv->master_mask != 0) {
                out->keys_ok = 1;
                snprintf(out->key_state, sizeof out->key_state, "ok");
                snprintf(out->key_reason, sizeof out->key_reason, "OK (prod.keys)");
            } else {
                out->keys_ok = 0;
                snprintf(out->key_state, sizeof out->key_state, "missing");
                snprintf(out->key_reason, sizeof out->key_reason, "Incomplete prod.keys");
            }
        } else {
            /* Ticketless NSP/NSZ: look up matching Title ID in title.keys if present. */
            const char* matched_rid = NULL;
            if (out->title_id[0]) {
                for (int i = 0; i < inv->nrights; i++) {
                    if (!strncmp(inv->rights[i], out->title_id, 16)) {
                        matched_rid = inv->rights[i];
                        break;
                    }
                }
            }
            if (matched_rid) {
                int kg = hexv(matched_rid[30]) * 16 + hexv(matched_rid[31]);
                out->key_gen = kg;
                if (kg < 32 && (inv->master_mask & (1u << kg))) {
                    out->keys_ok = 1;
                    snprintf(out->key_state, sizeof out->key_state, "ok");
                    snprintf(out->key_reason, sizeof out->key_reason, "OK (mk%02x + title)", kg);
                } else {
                    out->keys_ok = 0;
                    snprintf(out->key_state, sizeof out->key_state, "missing");
                    snprintf(out->key_reason, sizeof out->key_reason, "Need key %02x", kg);
                }
            } else if (inv->master_mask != 0) {
                out->keys_ok = 1;
                snprintf(out->key_state, sizeof out->key_state, "ok");
                snprintf(out->key_reason, sizeof out->key_reason, "OK (prod.keys)");
            } else {
                out->keys_ok = 0;
                snprintf(out->key_state, sizeof out->key_state, "missing");
                snprintf(out->key_reason, sizeof out->key_reason, "Missing keys");
            }
        }
    }
}

static int keys_file_is_archive(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char b[264];
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    if (n >= 4 && b[0] == 'P' && b[1] == 'K' &&
        (b[2] == 3 || b[2] == 5 || b[2] == 7) && (b[3] == 4 || b[3] == 6 || b[3] == 8)) return 1;
    if (n >= 6 && !memcmp(b, "7z\xBC\xAF\x27\x1C", 6)) return 1;
    if (n >= 4 && !memcmp(b, "Rar!", 4)) return 1;
    if (n >= 2 && b[0] == 0x1F && b[1] == 0x8B) return 1;
    if (n >= 6 && !memcmp(b, "\xFD\x37\x7A\x58\x5A\x00", 6)) return 1;
    if (n >= 4 && !memcmp(b, "\x28\xB5\x2F\xFD", 4)) return 1;
    if (n >= 262 && !memcmp(b + 257, "ustar", 5)) return 1;
    return 0;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static size_t b64_decode_str(const char* in, char* out, size_t cap) {
    if (!in || !out || cap < 2) return 0;
    unsigned int acc = 0;
    int bits = 0;
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)in; *p; p++) {
        unsigned char c = *p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') break;
        int v = b64_val(c);
        if (v < 0) { out[0] = 0; return 0; }
        acc = (acc << 6) | (unsigned int)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n + 1 >= cap) { out[0] = 0; return 0; }
            out[n++] = (char)((acc >> bits) & 0xFFu);
        }
    }
    out[n] = 0;
    return n;
}

static int extract_ver_from_text(const char* text, char* out, size_t cap) {
    if (!text || !out || cap < 4) return 0;
    out[0] = 0;
    for (const char* p = text; *p; p++) {
        if (p > text && isalnum((unsigned char)p[-1])) continue;
        const char* s = p;
        if (*s == 'v' || *s == 'V') s++;
        if (!isdigit((unsigned char)*s)) continue;
        const char* q = s;
        while (isdigit((unsigned char)*q)) q++;
        if (*q != '.' || !isdigit((unsigned char)q[1])) continue;
        q++;
        while (isdigit((unsigned char)*q)) q++;
        if (*q == '.' && isdigit((unsigned char)q[1])) {
            q++;
            while (isdigit((unsigned char)*q)) q++;
        }
        size_t len = (size_t)(q - s);
        if (len >= 3 && len < cap) {
            memcpy(out, s, len);
            out[len] = 0;
            return 1;
        }
    }
    return 0;
}

static int json_find_links_container(cJSON* node, int depth, cJSON** links_out, const char** text_out) {
    if (!node || depth > 6) return 0;
    if (cJSON_IsObject(node)) {
        cJSON* links = cJSON_GetObjectItemCaseSensitive(node, "links");
        if (links && cJSON_IsArray(links)) {
            if (links_out) *links_out = links;
            if (text_out) *text_out = js(node, "text");
            return 1;
        }
        for (cJSON* ch = node->child; ch; ch = ch->next) {
            if (json_find_links_container(ch, depth + 1, links_out, text_out)) return 1;
        }
    } else if (cJSON_IsArray(node)) {
        for (cJSON* ch = node->child; ch; ch = ch->next) {
            if (json_find_links_container(ch, depth + 1, links_out, text_out)) return 1;
        }
    }
    return 0;
}

static int json_extract_links_href(const char* buf, size_t len, const char* prefer_label,
                                   char* out, size_t cap, char* ver_out, size_t ver_cap,
                                   char* hash_out, size_t hash_cap) {
    if (!buf || !len || !out || cap < 16) return 0;
    out[0] = 0;
    if (ver_out && ver_cap > 0) ver_out[0] = 0;
    if (hash_out && hash_cap > 0) hash_out[0] = 0;
    size_t i = 0;
    while (i < len && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n')) i++;
    if (i >= len || (buf[i] != '{' && buf[i] != '[')) return 0;

    cJSON* root = cJSON_ParseWithLength(buf, len);
    if (!root) return 0;

    if (hash_out && hash_cap > 0 && cJSON_IsObject(root)) {
        const char* ch = js(root, "content_hash");
        if (ch && *ch) snprintf(hash_out, hash_cap, "%s", ch);
    }

    cJSON* links = NULL;
    const char* row_text = NULL;
    json_find_links_container(root, 0, &links, &row_text);
    if (ver_out && ver_cap > 0 && row_text && row_text[0])
        extract_ver_from_text(row_text, ver_out, ver_cap);

    const char* opp_label = NULL;
    if (prefer_label && !strcasecmp(prefer_label, "KEYS")) opp_label = "FIRMWARE";
    else if (prefer_label && !strcasecmp(prefer_label, "FIRMWARE")) opp_label = "KEYS";

    int found = 0;
    if (links && cJSON_IsArray(links)) {
        char dl_fallback[1024] = {0};
        char any_fallback[1024] = {0};
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, links) {
            if (!cJSON_IsObject(it)) continue;
            const char* href = js(it, "href");
            const char* label = js(it, "label");
            if (!href || !*href) continue;
            char cleaned[1024];
            kf_clean_url(href, cleaned, sizeof cleaned);
            if (!kf_url_is_http(cleaned)) {
                char decoded[1024];
                if (b64_decode_str(href, decoded, sizeof decoded) > 0)
                    kf_clean_url(decoded, cleaned, sizeof cleaned);
            }
            if (!cleaned[0] || !kf_url_is_http(cleaned)) continue;
            if (prefer_label && prefer_label[0] && label && !strcasecmp(label, prefer_label)) {
                snprintf(out, cap, "%s", cleaned);
                found = 1;
                break;
            }
            if (label && !strcasecmp(label, "DOWNLOAD")) {
                if (!dl_fallback[0]) snprintf(dl_fallback, sizeof dl_fallback, "%s", cleaned);
                continue;
            }
            if (opp_label && label && !strcasecmp(label, opp_label)) continue;
            if (!any_fallback[0]) snprintf(any_fallback, sizeof any_fallback, "%s", cleaned);
        }
        if (!found && dl_fallback[0]) {
            snprintf(out, cap, "%s", dl_fallback);
            found = 1;
        } else if (!found && any_fallback[0]) {
            snprintf(out, cap, "%s", any_fallback);
            found = 1;
        }
    }

    cJSON_Delete(root);
    return found;
}

static int fetch_keys_file_ex(const char* url, const char* dest, char* ver_out, size_t ver_cap,
                              char* hash_out, size_t hash_cap) {
    if (ver_out && ver_cap > 0) ver_out[0] = 0;
    if (hash_out && hash_cap > 0) hash_out[0] = 0;
    if (!url || !*url) return -1;
    char* buf = NULL;
    size_t len = 0;
    long st = 0;
    if (curl_get_mem(url, &buf, &len, &st, 60, 16 * 1024 * 1024) != 0 || st != 200 || !buf || len == 0) {
        free(buf);
        return -1;
    }
    char next_url[1024];
    if (json_extract_links_href(buf, len, "KEYS", next_url, sizeof next_url, ver_out, ver_cap, hash_out, hash_cap)) {
        slog("keys: resolved download href from JSON response");
        free(buf);
        buf = NULL;
        len = 0;
        st = 0;
        if (curl_get_mem(next_url, &buf, &len, &st, 60, 16 * 1024 * 1024) != 0 || st != 200 || !buf) {
            free(buf);
            return -1;
        }
    }
    if (len < 64) {
        free(buf);
        return -1;
    }
    FILE* f = fopen(dest, "wb");
    if (!f) { free(buf); return -1; }
    size_t w = fwrite(buf, 1, len, f);
    if (fclose(f) != 0) w = 0;
    free(buf);
    return w == len ? 0 : -1;
}

static int fetch_keys_file(const char* url, const char* dest) {
    return fetch_keys_file_ex(url, dest, NULL, 0, NULL, 0);
}

static void* kf_check_thread(void* arg) {
    (void)arg;
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    const char* keys_url = u.keys_zip[0] ? u.keys_zip : u.prod_keys;
    const char* fw_url = u.firmware;
    int do_keys = (keys_url[0] && !kf_url_looks_binary(keys_url));
    int do_fw = (fw_url[0] && !kf_url_looks_binary(fw_url));
    int same_url = (do_keys && do_fw && !strcmp(keys_url, fw_url));

    char k_ver[40] = {0}, k_hash[96] = {0}, k_href[1024] = {0};
    char f_ver[40] = {0}, f_hash[96] = {0}, f_href[1024] = {0};
    int k_ok = 0, f_ok = 0;
    int any_fetched = 0;

    if (do_keys) {
        char* buf = NULL;
        size_t len = 0;
        long st = 0;
        if (curl_get_mem(keys_url, &buf, &len, &st, 15, 256 * 1024) == 0 && st == 200 && buf && len > 0) {
            any_fetched = 1;
            k_ok = json_extract_links_href(buf, len, "KEYS", k_href, sizeof k_href,
                                           k_ver, sizeof k_ver, k_hash, sizeof k_hash);
            if (same_url) {
                f_ok = json_extract_links_href(buf, len, "FIRMWARE", f_href, sizeof f_href,
                                               f_ver, sizeof f_ver, f_hash, sizeof f_hash);
            }
        }
        free(buf);
    }

    if (do_fw && !same_url) {
        char* buf = NULL;
        size_t len = 0;
        long st = 0;
        if (curl_get_mem(fw_url, &buf, &len, &st, 15, 256 * 1024) == 0 && st == 200 && buf && len > 0) {
            any_fetched = 1;
            f_ok = json_extract_links_href(buf, len, "FIRMWARE", f_href, sizeof f_href,
                                           f_ver, sizeof f_ver, f_hash, sizeof f_hash);
        }
        free(buf);
    }

    pthread_mutex_lock(&g_kf_check_lock);
    if (any_fetched) {
        g_kf_remote.checked = 1;
        g_kf_remote.checked_ms = now_ms();
        if (do_keys) {
            g_kf_remote.keys_has_href = k_ok;
            snprintf(g_kf_remote.keys_ver, sizeof g_kf_remote.keys_ver, "%s", k_ver);
            snprintf(g_kf_remote.keys_hash, sizeof g_kf_remote.keys_hash, "%s", k_hash);
        }
        if (do_fw) {
            g_kf_remote.fw_has_href = f_ok;
            snprintf(g_kf_remote.fw_ver, sizeof g_kf_remote.fw_ver, "%s", f_ver);
            snprintf(g_kf_remote.fw_hash, sizeof g_kf_remote.fw_hash, "%s", f_hash);
        }
    }
    g_kf_remote.checking = 0;
    pthread_mutex_unlock(&g_kf_check_lock);
    if (any_fetched)
        slog("setup: remote check done (keys=%s fw=%s)", k_ver[0] ? k_ver : (k_ok ? "ok" : "none"),
             f_ver[0] ? f_ver : (f_ok ? "ok" : "none"));
    return NULL;
}

static int kf_check_async(int force) {
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    const char* keys_url = u.keys_zip[0] ? u.keys_zip : u.prod_keys;
    const char* fw_url = u.firmware;
    int can_check = (keys_url[0] && !kf_url_looks_binary(keys_url)) ||
                    (fw_url[0] && !kf_url_looks_binary(fw_url));
    if (!can_check) return 0;

    long long now = now_ms();
    pthread_mutex_lock(&g_kf_check_lock);
    if (g_kf_remote.checking) {
        pthread_mutex_unlock(&g_kf_check_lock);
        return 0;
    }
    if (!force && g_kf_remote.checked && (now - g_kf_remote.checked_ms) < 5 * 60 * 1000LL) {
        pthread_mutex_unlock(&g_kf_check_lock);
        return 0;
    }
    g_kf_remote.checking = 1;
    pthread_mutex_unlock(&g_kf_check_lock);

    if (spawn_thread_big(NULL, kf_check_thread, NULL, 1) != 0) {
        pthread_mutex_lock(&g_kf_check_lock);
        g_kf_remote.checking = 0;
        pthread_mutex_unlock(&g_kf_check_lock);
        return -1;
    }
    return 1;
}

static int install_prod_keys_tmp(const char* tmp_path) {
    keys_inv_t cur_inv, new_inv;
    memset(&cur_inv, 0, sizeof cur_inv); cur_inv.max_master_key = -1;
    memset(&new_inv, 0, sizeof new_inv); new_inv.max_master_key = -1;
    parse_prod_keys_file(EGL_KEYS "/prod.keys", &cur_inv);
    parse_prod_keys_file(tmp_path, &new_inv);
    int rc = 0;
    if (!new_inv.has_header_key) {
        rc = -1;
        unlink(tmp_path);
    } else if (!cur_inv.prod_ok || !cur_inv.has_header_key ||
               new_inv.max_master_key >= cur_inv.max_master_key) {
        if (rename(tmp_path, EGL_KEYS "/prod.keys") != 0) {
            rc = -1;
            unlink(tmp_path);
        }
    } else {
        /* Existing manual prod.keys covers newer master keys: keep it. */
        unlink(tmp_path);
    }
    free_keys_inventory(&cur_inv);
    free_keys_inventory(&new_inv);
    return rc;
}

typedef struct {
    keys_fw_urls_t urls;
    int force;
} keys_job_arg_t;

static void* fetch_keys_thread(void* arg) {
    keys_job_arg_t* job = (keys_job_arg_t*)arg;
    keys_fw_urls_t u;
    if (job) {
        u = job->urls;
        free(job);
    } else {
        resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    }

    pthread_mutex_lock(&g_keys_lock);
    g_keys_fetching = 1;
    snprintf(g_keys_msg, sizeof g_keys_msg, "Downloading keys...");
    mkdir_p(EGL_KEYS);
    mkdir_p(EGL_USER_KEYS);

    int okp = -1, okt = -1;
    char kver[40] = {0}, khash[96] = {0};
    const char* zip_tmp = EGL_KEYS "/keys.archive.tmp";
    const char* prod_tmp = EGL_KEYS "/prod.keys.tmp";
    const char* title_tmp = EGL_KEYS "/title.keys.tmp";
    unlink(zip_tmp);
    unlink(prod_tmp);
    unlink(title_tmp);

    if (u.keys_zip[0]) {
        char zerr[200] = {0};
        if (fetch_keys_file_ex(u.keys_zip, zip_tmp, kver, sizeof kver, khash, sizeof khash) == 0) {
            int got_p = 0, got_t = 0;
            if (keys_file_is_archive(zip_tmp) &&
                extract_keys_archive(zip_tmp, prod_tmp, title_tmp, &got_p, &got_t, zerr, sizeof zerr) == 0) {
                if (got_p) okp = install_prod_keys_tmp(prod_tmp);
                if (got_t) {
                    merge_title_keys_files(EGL_KEYS "/title.keys", title_tmp, EGL_KEYS "/title.keys");
                    unlink(title_tmp);
                    okt = 0;
                }
            } else {
                slog("keys: zip extract failed (%s)", zerr[0] ? zerr : "not an archive");
            }
            unlink(zip_tmp);
        }
    }

    if (okp != 0 && u.prod_keys[0]) {
        if (fetch_keys_file_ex(u.prod_keys, prod_tmp, kver, sizeof kver, khash, sizeof khash) == 0) {
            if (keys_file_is_archive(prod_tmp)) {
                char zerr[200] = {0};
                int got_p = 0, got_t = 0;
                if (extract_keys_archive(prod_tmp, zip_tmp, title_tmp, &got_p, &got_t, zerr, sizeof zerr) == 0) {
                    if (got_p) okp = install_prod_keys_tmp(zip_tmp);
                    if (got_t && okt != 0) {
                        merge_title_keys_files(EGL_KEYS "/title.keys", title_tmp, EGL_KEYS "/title.keys");
                        unlink(title_tmp);
                        okt = 0;
                    }
                }
                unlink(prod_tmp);
                unlink(zip_tmp);
            } else {
                okp = install_prod_keys_tmp(prod_tmp);
            }
        }
    }

    if (okt != 0 && u.title_keys[0]) {
        if (fetch_keys_file_ex(u.title_keys, title_tmp, kver[0] ? NULL : kver, kver[0] ? 0 : sizeof kver,
                               khash[0] ? NULL : khash, khash[0] ? 0 : sizeof khash) == 0) {
            if (keys_file_is_archive(title_tmp)) {
                char zerr[200] = {0};
                int got_p = 0, got_t = 0;
                if (extract_keys_archive(title_tmp, okp != 0 ? prod_tmp : NULL, zip_tmp, &got_p, &got_t, zerr, sizeof zerr) == 0) {
                    if (got_p && okp != 0) okp = install_prod_keys_tmp(prod_tmp);
                    if (got_t) {
                        merge_title_keys_files(EGL_KEYS "/title.keys", zip_tmp, EGL_KEYS "/title.keys");
                        unlink(zip_tmp);
                        okt = 0;
                    }
                }
                unlink(title_tmp);
                unlink(zip_tmp);
            } else {
                merge_title_keys_files(EGL_KEYS "/title.keys", title_tmp, EGL_KEYS "/title.keys");
                unlink(title_tmp);
                okt = 0;
            }
        }
    }

    /* Sync keys to /data/eglantineps5/user/keys as well. */
    copy_small_file(EGL_KEYS "/prod.keys", EGL_USER_KEYS "/prod.keys");
    copy_small_file(EGL_KEYS "/title.keys", EGL_USER_KEYS "/title.keys");

    keys_inv_t final_inv;
    load_keys_inventory(&final_inv);
    int any_ok = (okp == 0 || okt == 0);
    g_keys_last_ok = (okp == 0 && okt == 0) ? 1 : (final_inv.prod_ok ? 1 : 0);
    if (any_ok && final_inv.prod_ok && final_inv.max_master_key >= 0) {
        if (kver[0]) kf_write_str(KEYS_VER_FILE, kver);
        if (khash[0]) kf_write_str(KEYS_HASH_FILE, khash);
        if (kver[0] || khash[0]) kf_remote_record(0, kver, khash);
        snprintf(g_keys_msg, sizeof g_keys_msg, "Keys updated (mk00..%02x, %d title keys)",
                 final_inv.max_master_key, final_inv.nrights);
    } else if (final_inv.prod_ok && final_inv.max_master_key >= 0) {
        snprintf(g_keys_msg, sizeof g_keys_msg, "Using local keys (mk00..%02x, %d title keys)",
                 final_inv.max_master_key, final_inv.nrights);
    } else {
        snprintf(g_keys_msg, sizeof g_keys_msg, "Key download failed (%s/%s)",
                 okp == 0 ? "prod ok" : "prod err", okt == 0 ? "title ok" : "title err");
    }
    free_keys_inventory(&final_inv);
    slog("keys: prod.keys %s, title.keys %s (%s)", okp == 0 ? "ok" : "FAILED", okt == 0 ? "ok" : "FAILED", g_keys_msg);
    g_keys_fetching = 0;
    pthread_mutex_unlock(&g_keys_lock);
    return NULL;
}

static int keys_fetch_async_ex(const char* prod_in, const char* title_in, const char* zip_in,
                               int force, char* err, size_t errcap) {
    keys_fw_urls_t u;
    resolve_keys_fw_urls(prod_in, title_in, zip_in, NULL, NULL, &u);
    if (!u.prod_keys[0] && !u.title_keys[0] && !u.keys_zip[0]) {
        if (err && errcap) snprintf(err, errcap, "Set prod.keys / title.keys / keys.zip in %s/keys.conf", DATA_ROOT);
        return -1;
    }
    if (!force && kf_file_exists_min(EGL_KEYS "/prod.keys", 32) && kf_file_exists_min(EGL_KEYS "/title.keys", 32)) {
        char inst_ver[40] = {0}, inst_hash[96] = {0};
        kf_read_str(KEYS_VER_FILE, inst_ver, sizeof inst_ver);
        kf_read_str(KEYS_HASH_FILE, inst_hash, sizeof inst_hash);
        kf_remote_t r;
        pthread_mutex_lock(&g_kf_check_lock);
        r = g_kf_remote;
        pthread_mutex_unlock(&g_kf_check_lock);
        int upd_avail = 0, up_to_date = 0;
        kf_compare_state(1, inst_ver, inst_hash, r.checked, r.keys_has_href, r.keys_ver, r.keys_hash,
                         &upd_avail, &up_to_date);
        if (!upd_avail) return 0;
    }
    if (g_keys_fetching) return 0;
    keys_job_arg_t* job = calloc(1, sizeof *job);
    if (!job) return -1;
    job->urls = u;
    job->force = force;
    if (spawn_thread_big(NULL, fetch_keys_thread, job, 1) != 0) {
        free(job);
        slog("keys fetch thread failed");
        return -1;
    }
    return 1;
}

static void keys_fetch_async(void) {
    keys_fetch_async_ex(NULL, NULL, NULL, 0, NULL, 0);
}

/* ---- Switch firmware for EglantinePS5 ----
 * EglantinePS5 requires extracted firmware *.nca files in /data/eglantineps5/firmware/
 * (matched to prod.keys up to FW 19.0.x / master_key_12) before encrypted .nsp/.xci
 * games pass startup setup. Override source URL with "firmware <url>" in
 * /data/switchstore/keys.conf. */

static pthread_mutex_t g_fw_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_fw_fetching = 0;
static volatile long long g_fw_got = 0;
static volatile long long g_fw_total = 0;
static volatile int g_fw_extracted = 0;
static char g_fw_phase[24] = {0};
static char g_fw_msg[160] = {0};

static int count_firmware_ncas(void) {
    DIR* d = opendir(EGL_FW);
    if (!d) return 0;
    int n = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (!ends_ci(e->d_name, ".nca")) continue;
        char p[600];
        snprintf(p, sizeof p, "%s/%s", EGL_FW, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) n++;
    }
    closedir(d);
    return n;
}

static int has_encrypted_dir_files(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return 0;
    int found = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (ends_ci(e->d_name, ".part") || ends_ci(e->d_name, ".tmp")) continue;
        if (ends_ci(e->d_name, ".nsp") || ends_ci(e->d_name, ".xci") || ends_ci(e->d_name, ".nsz")) {
            found = 1;
            break;
        }
    }
    closedir(d);
    return found;
}

static int has_encrypted_installed_files(void) {
    return has_encrypted_dir_files(EGL_ROMS) || has_encrypted_dir_files(EGL_UPD);
}

static void read_fw_version(char* out, size_t cap) {
    out[0] = 0;
    FILE* f = fopen(FW_VER_FILE, "r");
    if (!f) return;
    if (fgets(out, (int)cap, f)) {
        char* nl = strpbrk(out, "\r\n");
        if (nl) *nl = 0;
    }
    fclose(f);
}

typedef struct {
    FILE* f;
    long long written;
} fw_dl_t;

static size_t fw_write_cb(void* ptr, size_t size, size_t nmemb, void* ud) {
    fw_dl_t* d = (fw_dl_t*)ud;
    size_t n = size * nmemb;
    if (!n) return 0;
    size_t w = fwrite(ptr, 1, n, d->f);
    d->written += (long long)w;
    g_fw_got = d->written;
    return w;
}

static int fw_xfer_cb(void* p, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)p; (void)ultotal; (void)ulnow;
    if (dltotal > 0) g_fw_total = (long long)dltotal;
    if (dlnow > 0) g_fw_got = (long long)dlnow;
    return 0;
}

static void fw_clean_dir(const char* dir) {
    DIR* d = opendir(dir);
    if (d) {
        struct dirent* e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char p[700];
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            unlink(p);
        }
        closedir(d);
    }
    rmdir(dir);
}

static CURLcode fw_download_to_file(const char* url, const char* dest, long* st_out) {
    if (st_out) *st_out = 0;
    CURLcode rc = CURLE_FAILED_INIT;
    long st = 0;
    g_fw_got = 0;
    g_fw_total = 0;
    FILE* out = fopen(dest, "wb");
    char* vbuf = malloc(256 * 1024);
    if (out) {
        if (vbuf) setvbuf(out, vbuf, _IOFBF, 256 * 1024);
        CURL* c = curl_easy_init();
        if (c) {
            fw_dl_t d = {out, 0};
            curl_common(c, 900);
            curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
            curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 10240L);
            curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 45L);
            curl_easy_setopt(c, CURLOPT_URL, url);
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, fw_write_cb);
            curl_easy_setopt(c, CURLOPT_WRITEDATA, &d);
            curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, fw_xfer_cb);
            rc = curl_easy_perform(c);
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &st);
            curl_easy_cleanup(c);
        }
        fclose(out);
    }
    free(vbuf);
    if (st_out) *st_out = st;
    return rc;
}

typedef struct {
    keys_fw_urls_t urls;
    int force;
} fw_job_arg_t;

static void* fetch_firmware_thread(void* arg) {
    fw_job_arg_t* job = (fw_job_arg_t*)arg;
    keys_fw_urls_t u;
    if (job) {
        u = job->urls;
        free(job);
    } else {
        resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    }
    char fw_url[1024], fw_ver[40], fw_hash[96] = {0};
    snprintf(fw_url, sizeof fw_url, "%s", u.firmware);
    snprintf(fw_ver, sizeof fw_ver, "%s", u.firmware_ver[0] ? u.firmware_ver : FW_DEFAULT_VER);

    pthread_mutex_lock(&g_fw_lock);
    g_fw_fetching = 1;
    g_fw_got = 0;
    g_fw_total = 0;
    g_fw_extracted = 0;
    snprintf(g_fw_phase, sizeof g_fw_phase, "downloading");
    snprintf(g_fw_msg, sizeof g_fw_msg, "Downloading firmware %s...", fw_ver);

    mkdir_p(DL_DIR);
    mkdir_p(EGL_FW);

    const char* zip_part = DL_DIR "/firmware.zip.part";
    const char* stage = EGL_FW ".staging";
    unlink(zip_part);
    fw_clean_dir(stage);

    /* If fw_url points to a JSON manifest, resolve the FIRMWARE href (and version/hash). */
    if (!kf_url_looks_binary(fw_url)) {
        char* mbuf = NULL;
        size_t mlen = 0;
        long mst = 0;
        if (curl_get_mem(fw_url, &mbuf, &mlen, &mst, 30, 256 * 1024) == 0 && mst == 200 && mbuf && mlen > 0) {
            size_t i = 0;
            while (i < mlen && (mbuf[i] == ' ' || mbuf[i] == '\t' || mbuf[i] == '\r' || mbuf[i] == '\n')) i++;
            int looks_json = (i < mlen && (mbuf[i] == '{' || mbuf[i] == '['));
            char next_url[1024], parsed_ver[40] = {0};
            if (looks_json) {
                if (!json_extract_links_href(mbuf, mlen, "FIRMWARE", next_url, sizeof next_url,
                                             parsed_ver, sizeof parsed_ver, fw_hash, sizeof fw_hash)) {
                    free(mbuf);
                    snprintf(g_fw_msg, sizeof g_fw_msg, "No FIRMWARE link in JSON manifest");
                    slog("firmware: JSON manifest had no FIRMWARE link");
                    g_fw_phase[0] = 0;
                    g_fw_fetching = 0;
                    pthread_mutex_unlock(&g_fw_lock);
                    return NULL;
                }
                snprintf(fw_url, sizeof fw_url, "%s", next_url);
                if (!u.fw_ver_explicit && parsed_ver[0]) {
                    snprintf(fw_ver, sizeof fw_ver, "%s", parsed_ver);
                    snprintf(g_fw_msg, sizeof g_fw_msg, "Downloading firmware %s...", fw_ver);
                }
                slog("firmware: resolved download href from JSON response (ver=%s)", fw_ver);
            }
        }
        free(mbuf);
    }

    long st = 0;
    slog("firmware: downloading %s", fw_url);
    CURLcode rc = fw_download_to_file(fw_url, zip_part, &st);

    struct stat fst;
    long long zsz = (stat(zip_part, &fst) == 0) ? (long long)fst.st_size : 0;
    if (rc != CURLE_OK || st != 200 || zsz < FW_MIN_BYTES) {
        snprintf(g_fw_msg, sizeof g_fw_msg, "Firmware download failed (%s HTTP %ld)",
                 curl_easy_strerror(rc), st);
        slog("firmware: download failed rc=%d (%s) http=%ld size=%lld",
             (int)rc, curl_easy_strerror(rc), st, zsz);
        unlink(zip_part);
        g_fw_phase[0] = 0;
        g_fw_fetching = 0;
        pthread_mutex_unlock(&g_fw_lock);
        return NULL;
    }

    snprintf(g_fw_phase, sizeof g_fw_phase, "extracting");
    snprintf(g_fw_msg, sizeof g_fw_msg, "Installing firmware NCAs...");
    slog("firmware: extracting %.1f MB archive", (double)zsz / (1024.0 * 1024.0));

    char err[200] = {0};
    int nca_cnt = extract_firmware_archive(zip_part, stage, &g_fw_extracted, err, sizeof err);
    unlink(zip_part);

    if (nca_cnt < FW_MIN_NCAS) {
        fw_clean_dir(stage);
        snprintf(g_fw_msg, sizeof g_fw_msg, "%s",
                 err[0] ? err : "Firmware archive did not contain enough NCAs");
        slog("firmware: extract failed (%s, count=%d)", g_fw_msg, nca_cnt);
        g_fw_phase[0] = 0;
        g_fw_fetching = 0;
        pthread_mutex_unlock(&g_fw_lock);
        return NULL;
    }

    /* Replace old NCAs with freshly staged NCAs atomically per directory. */
    DIR* oldd = opendir(EGL_FW);
    if (oldd) {
        struct dirent* e;
        while ((e = readdir(oldd))) {
            if (e->d_name[0] == '.' || !ends_ci(e->d_name, ".nca")) continue;
            char p[700];
            snprintf(p, sizeof p, "%s/%s", EGL_FW, e->d_name);
            unlink(p);
        }
        closedir(oldd);
    }

    int moved = 0;
    DIR* sd = opendir(stage);
    if (sd) {
        struct dirent* e;
        while ((e = readdir(sd))) {
            if (e->d_name[0] == '.' || !ends_ci(e->d_name, ".nca")) continue;
            char src[700], dst[700];
            snprintf(src, sizeof src, "%s/%s", stage, e->d_name);
            snprintf(dst, sizeof dst, "%s/%s", EGL_FW, e->d_name);
            if (rename(src, dst) == 0) moved++;
        }
        closedir(sd);
    }
    fw_clean_dir(stage);

    kf_write_str(FW_VER_FILE, fw_ver);
    if (fw_hash[0]) kf_write_str(FW_HASH_FILE, fw_hash);
    if (fw_ver[0] || fw_hash[0]) kf_remote_record(1, fw_ver, fw_hash);
    snprintf(g_fw_msg, sizeof g_fw_msg, "Firmware %s installed (%d NCAs)", fw_ver, moved);
    slog("firmware: installed %d NCAs into %s (version %s)", moved, EGL_FW, fw_ver);
    g_fw_phase[0] = 0;
    g_fw_fetching = 0;
    pthread_mutex_unlock(&g_fw_lock);
    return NULL;
}

static int firmware_fetch_async_ex(const char* fw_in, const char* ver_in, int force, char* err, size_t errcap) {
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, fw_in, ver_in, &u);
    if (!u.firmware[0]) {
        if (err && errcap) snprintf(err, errcap, "Set firmware in %s/keys.conf", DATA_ROOT);
        return -1;
    }
    if (!force && count_firmware_ncas() >= FW_MIN_NCAS) {
        char inst_ver[40] = {0}, inst_hash[96] = {0};
        read_fw_version(inst_ver, sizeof inst_ver);
        kf_read_str(FW_HASH_FILE, inst_hash, sizeof inst_hash);
        kf_remote_t r;
        pthread_mutex_lock(&g_kf_check_lock);
        r = g_kf_remote;
        pthread_mutex_unlock(&g_kf_check_lock);
        int upd_avail = 0, up_to_date = 0;
        kf_compare_state(1, inst_ver, inst_hash, r.checked, r.fw_has_href, r.fw_ver, r.fw_hash,
                         &upd_avail, &up_to_date);
        if (!upd_avail) return 0;
    }
    if (g_fw_fetching) return 0;
    fw_job_arg_t* job = calloc(1, sizeof *job);
    if (!job) return -1;
    job->urls = u;
    job->force = force;
    if (spawn_thread_big(NULL, fetch_firmware_thread, job, 1) != 0) {
        free(job);
        slog("firmware fetch thread failed");
        return -1;
    }
    return 1;
}

static void firmware_fetch_async(void) {
    firmware_fetch_async_ex(NULL, NULL, 0, NULL, 0);
}

/* ---- download with libcurl ---- */

#define DL_WBUF_SIZE (2 * 1024 * 1024)
#define DL_THREADS 4
#define DL_PARALLEL_MIN (8LL * 1024 * 1024)

static int dl_sockopt_cb(void* clientp, curl_socket_t curlfd, curlsocktype purpose) {
    (void)clientp;
    if (purpose == CURLSOCKTYPE_IPCXN) {
        int rcvbuf = 2 * 1024 * 1024;
        setsockopt(curlfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
        int one = 1;
        setsockopt(curlfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    return CURL_SOCKOPT_OK;
}

typedef struct {
    int fd;
    job_t* job;
    long long base;      /* bytes already in the part file */
    long long written;
    long long total;
    int truncate_on_200;
    int first_header_done;
    int restarted;
    char disposition[512];
    long status;
    char* wbuf;
    size_t wlen;
    size_t wcap;
} dl_t;

static int dl_flush(dl_t* d) {
    if (!d->wbuf || d->wlen == 0) return 0;
    size_t off = 0;
    while (off < d->wlen) {
        ssize_t w = write(d->fd, d->wbuf + off, d->wlen - off);
        if (w <= 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)w;
    }
    d->wlen = 0;
    return 0;
}

static size_t dl_header(char* data, size_t size, size_t n, void* ud) {
    dl_t* d = (dl_t*)ud;
    size_t len = size * n;
    char line[1024];
    size_t take = len < sizeof line - 1 ? len : sizeof line - 1;
    memcpy(line, data, take);
    line[take] = 0;
    if (!strncmp(line, "HTTP/", 5)) {
        char* sp = strchr(line, ' ');
        d->status = sp ? atol(sp + 1) : 0;
        d->first_header_done = 1;
        if (d->status == 200 && d->base > 0 && !d->restarted) d->truncate_on_200 = 1;
        return len;
    }
    char* colon = strchr(line, ':');
    if (colon) {
        *colon = 0;
        char* val = colon + 1;
        while (*val == ' ' || *val == '\t') val++;
        char* end = val + strlen(val);
        while (end > val && (end[-1] == '\r' || end[-1] == '\n' || end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (!strcasecmp(line, "Content-Disposition")) snprintf(d->disposition, sizeof d->disposition, "%s", val);
        else if (!strcasecmp(line, "Content-Range")) {
            const char* slash = strrchr(val, '/');
            if (slash && slash[1] && slash[1] != '*') {
                long long t = atoll(slash + 1);
                if (t > 0) { d->total = t; d->job->total = t; }
            }
        } else if (!strcasecmp(line, "Content-Length")) {
            long long cl = atoll(val);
            if (d->status == 200 && cl > 0 && d->total <= 0) { d->total = cl; d->job->total = cl; }
        }
    }
    return len;
}

static size_t dl_write(char* data, size_t size, size_t n, void* ud) {
    dl_t* d = (dl_t*)ud;
    size_t len = size * n;
    if (d->job->cancel) return 0;
    if (d->truncate_on_200 && !d->restarted) {
        d->wlen = 0;
        lseek(d->fd, 0, SEEK_SET);
        if (ftruncate(d->fd, 0) != 0) return 0;
        d->restarted = 1;
        d->base = 0;
        d->written = 0;
        d->job->got = 0;
    }
    if (d->wbuf && d->wcap > 0) {
        size_t pos = 0;
        while (pos < len) {
            size_t space = d->wcap - d->wlen;
            size_t chunk = (len - pos) < space ? (len - pos) : space;
            memcpy(d->wbuf + d->wlen, data + pos, chunk);
            d->wlen += chunk;
            pos += chunk;
            if (d->wlen >= d->wcap) {
                if (dl_flush(d) != 0) return 0;
            }
        }
    } else {
        size_t off = 0;
        while (off < len) {
            ssize_t w = write(d->fd, data + off, len - off);
            if (w <= 0) {
                if (errno == EINTR) continue;
                return 0;
            }
            off += (size_t)w;
        }
    }
    d->written += (long long)len;
    d->job->got = d->base + d->written;
    return len;
}

static int dl_progress_cb(void* ud, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt; (void)dn; (void)ut; (void)un;
    dl_t* d = (dl_t*)ud;
    return d->job->cancel ? 1 : 0;
}

typedef struct {
    int idx;
    int fd;
    job_t* job;
    const char* url;
    const char* referer;
    long long start;
    long long end;
    long long cur;
    volatile int* abort_flag;
    int ok;
    long status;
    char* wbuf;
    size_t wlen;
    size_t wcap;
    long long wpos;
} pdl_worker_t;

static int pdl_flush(pdl_worker_t* w) {
    if (!w->wbuf || w->wlen == 0) return 0;
    size_t off = 0;
    while (off < w->wlen) {
        ssize_t n = pwrite(w->fd, w->wbuf + off, w->wlen - off, (off_t)(w->wpos + (long long)off));
        if (n <= 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    w->wpos += (long long)w->wlen;
    w->wlen = 0;
    return 0;
}

static size_t pdl_header(char* data, size_t size, size_t n, void* ud) {
    pdl_worker_t* w = (pdl_worker_t*)ud;
    size_t len = size * n;
    if (len >= 9 && !strncmp(data, "HTTP/", 5)) {
        const char* sp = memchr(data, ' ', len);
        if (sp) w->status = atol(sp + 1);
    }
    return len;
}

static size_t pdl_write(char* data, size_t size, size_t n, void* ud) {
    pdl_worker_t* w = (pdl_worker_t*)ud;
    size_t len = size * n;
    if (w->job->cancel || *w->abort_flag) return 0;
    if (w->status != 206) {
        *w->abort_flag = 1;
        return 0;
    }
    long long remain = (w->end - w->cur) + 1;
    if (remain <= 0) return len;
    size_t take = (long long)len > remain ? (size_t)remain : len;
    if (w->wbuf && w->wcap > 0) {
        size_t pos = 0;
        while (pos < take) {
            size_t space = w->wcap - w->wlen;
            size_t chunk = (take - pos) < space ? (take - pos) : space;
            memcpy(w->wbuf + w->wlen, data + pos, chunk);
            w->wlen += chunk;
            pos += chunk;
            if (w->wlen >= w->wcap) {
                if (pdl_flush(w) != 0) { *w->abort_flag = 1; return 0; }
            }
        }
    } else {
        size_t off = 0;
        while (off < take) {
            ssize_t r = pwrite(w->fd, data + off, take - off, (off_t)(w->cur + (long long)off));
            if (r <= 0) {
                if (errno == EINTR) continue;
                *w->abort_flag = 1;
                return 0;
            }
            off += (size_t)r;
        }
        w->wpos += (long long)take;
    }
    w->cur += (long long)take;
    __sync_add_and_fetch(&w->job->got, (long long)take);
    return len;
}

static int pdl_progress_cb(void* ud, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt; (void)dn; (void)ut; (void)un;
    pdl_worker_t* w = (pdl_worker_t*)ud;
    return (w->job->cancel || *w->abort_flag) ? 1 : 0;
}

static void* pdl_thread_fn(void* arg) {
    pdl_worker_t* w = (pdl_worker_t*)arg;
    w->wcap = DL_WBUF_SIZE;
    w->wbuf = malloc(w->wcap);
    if (!w->wbuf) w->wcap = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (w->job->cancel || *w->abort_flag) break;
        if (w->cur > w->end) { w->ok = 1; break; }
        w->wlen = 0;
        w->wpos = w->cur;
        w->status = 0;
        CURL* c = curl_easy_init();
        if (!c) { *w->abort_flag = 1; break; }
        curl_common(c, 0);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 0L);
        curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 512L * 1024L);
        curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
        curl_easy_setopt(c, CURLOPT_TCP_NODELAY, 1L);
        curl_easy_setopt(c, CURLOPT_SOCKOPTFUNCTION, dl_sockopt_cb);
        curl_easy_setopt(c, CURLOPT_URL, w->url);
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, pdl_header);
        curl_easy_setopt(c, CURLOPT_HEADERDATA, w);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, pdl_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, w);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, pdl_progress_cb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, w);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 45L);
        char rng[64];
        snprintf(rng, sizeof rng, "%lld-%lld", w->cur, w->end);
        curl_easy_setopt(c, CURLOPT_RANGE, rng);
        char hdr[1500];
        struct curl_slist* headers = NULL;
        snprintf(hdr, sizeof hdr, "Referer: %s", w->referer);
        headers = curl_slist_append(headers, hdr);
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
        cookies_apply_browser(c, w->url);
        CURLcode rc = curl_easy_perform(c);
        curl_slist_free_all(headers);
        curl_easy_cleanup(c);
        if (pdl_flush(w) != 0) { *w->abort_flag = 1; break; }
        if (rc == CURLE_OK && w->status == 206 && w->cur > w->end) {
            w->ok = 1;
            break;
        }
        if (w->status == 403 || w->status == 429 || w->status == 503 || w->status == 200) {
            *w->abort_flag = 1;
            break;
        }
        usleep(400000);
    }
    if (!w->ok) *w->abort_flag = 1;
    free(w->wbuf);
    w->wbuf = NULL;
    return NULL;
}

static size_t probe_discard_cb(char* data, size_t size, size_t n, void* ud) {
    (void)data; (void)ud;
    return size * n;
}

static int probe_range_support(job_t* j, const char* url, const char* referer, long long* out_total,
                               char* out_disp, size_t disp_cap) {
    *out_total = -1;
    out_disp[0] = 0;
    CURL* c = curl_easy_init();
    if (!c) return 0;
    dl_t d;
    memset(&d, 0, sizeof d);
    d.job = j;
    d.total = -1;
    curl_common(c, 15);
    curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, dl_header);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &d);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, probe_discard_cb);
    char hdr[1500];
    struct curl_slist* headers = NULL;
    snprintf(hdr, sizeof hdr, "Referer: %s", referer);
    headers = curl_slist_append(headers, hdr);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    cookies_apply_browser(c, url);
    CURLcode rc = curl_easy_perform(c);
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
    if (rc == CURLE_OK && d.status == 206 && d.total >= DL_PARALLEL_MIN) {
        *out_total = d.total;
        if (d.disposition[0]) snprintf(out_disp, disp_cap, "%s", d.disposition);
        return 1;
    }
    return 0;
}

static int finish_downloaded_file(const char* part, const char* url, const char* disposition,
                                  const char* fallback_name, char* out_name, size_t out_cap,
                                  char* err, size_t errcap) {
    char name[260] = {0};
    if (disposition && disposition[0]) {
        const char* fn = strcasestr(disposition, "filename=");
        if (fn) {
            fn += 9;
            if (*fn == '"') {
                fn++;
                const char* q = strchr(fn, '"');
                size_t n = q ? (size_t)(q - fn) : strlen(fn);
                if (n >= sizeof name) n = sizeof name - 1;
                memcpy(name, fn, n);
                name[n] = 0;
            } else {
                size_t n = strcspn(fn, "; ");
                if (n >= sizeof name) n = sizeof name - 1;
                memcpy(name, fn, n);
                name[n] = 0;
            }
        }
    }
    if (!name[0]) url_basename(url, name, sizeof name);
    if (!name[0]) snprintf(name, sizeof name, "%s", fallback_name && fallback_name[0] ? fallback_name : "download.rar");
    char safe[260];
    safe_filename(name, safe, sizeof safe);
    snprintf(out_name, out_cap, "%s", safe);
    char final_path[620];
    snprintf(final_path, sizeof final_path, DL_DIR "/%s", safe);
    if (rename(part, final_path) != 0) {
        snprintf(err, errcap, "cannot move download into place (%d)", errno);
        return -1;
    }
    return 0;
}

/* Downloads url into DL_DIR/<filename>; on success fills saved_name and returns 0. */
static int download_to_file(job_t* j, const char* url, const char* fallback_name, long long known_total,
                            char* out_name, size_t out_cap, char* err, size_t errcap) {
    char part[600];
    snprintf(part, sizeof part, DL_DIR "/job%d.part", j->id);
    const char* referer = j->browser_url[0] ? j->browser_url : "https://romslab.com/";

    /* Fast path: 4-connection parallel range download when server supports HTTP 206 */
    struct stat st0;
    if (stat(part, &st0) != 0 || st0.st_size == 0) {
        long long ptotal = -1;
        char pdisp[512] = {0};
        if (!j->cancel && probe_range_support(j, url, referer, &ptotal, pdisp, sizeof pdisp)) {
            int pfd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
            if (pfd >= 0) {
                if (ftruncate(pfd, (off_t)ptotal) == 0) {
                    j->total = ptotal;
                    j->got = 0;
                    volatile int abort_flag = 0;
                    pdl_worker_t workers[DL_THREADS];
                    pthread_t tids[DL_THREADS];
                    int started[DL_THREADS] = {0};
                    long long chunk = ptotal / DL_THREADS;
                    slog("job %d: parallel download (%d streams, %lld bytes)", j->id, DL_THREADS, ptotal);
                    for (int i = 0; i < DL_THREADS; i++) {
                        memset(&workers[i], 0, sizeof workers[i]);
                        workers[i].idx = i;
                        workers[i].fd = pfd;
                        workers[i].job = j;
                        workers[i].url = url;
                        workers[i].referer = referer;
                        workers[i].start = (long long)i * chunk;
                        workers[i].end = (i == DL_THREADS - 1) ? (ptotal - 1) : ((long long)(i + 1) * chunk - 1);
                        workers[i].cur = workers[i].start;
                        workers[i].abort_flag = &abort_flag;
                        if (pthread_create(&tids[i], NULL, pdl_thread_fn, &workers[i]) == 0) {
                            started[i] = 1;
                        } else {
                            abort_flag = 1;
                        }
                    }
                    int all_ok = 1;
                    for (int i = 0; i < DL_THREADS; i++) {
                        if (started[i]) pthread_join(tids[i], NULL);
                        if (!workers[i].ok) all_ok = 0;
                    }
                    close(pfd);
                    if (j->cancel) { unlink(part); snprintf(err, errcap, "cancelled"); return -1; }
                    if (all_ok && !abort_flag) {
                        j->got = ptotal;
                        return finish_downloaded_file(part, url, pdisp, fallback_name, out_name, out_cap, err, errcap);
                    }
                    slog("job %d: parallel download fell back to single-stream", j->id);
                } else {
                    close(pfd);
                }
                unlink(part);
                j->got = 0;
            }
        }
    }

    int attempt;
    for (attempt = 0; attempt < 3; attempt++) {
        if (j->cancel) { snprintf(err, errcap, "cancelled"); return -1; }
        struct stat st;
        long long have = (stat(part, &st) == 0) ? (long long)st.st_size : 0;
        if (known_total > 0 && have == known_total) break;
        if (have > 0 && known_total > 0 && have > known_total) { unlink(part); have = 0; }
        int fd = open(part, have > 0 ? O_WRONLY | O_APPEND : O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) { snprintf(err, errcap, "cannot write download file"); return -1; }
        dl_t d;
        memset(&d, 0, sizeof d);
        d.fd = fd;
        d.job = j;
        d.base = have;
        d.total = known_total > 0 ? known_total : -1;
        d.wcap = DL_WBUF_SIZE;
        d.wbuf = malloc(d.wcap);
        if (!d.wbuf) d.wcap = 0;
        j->got = have;
        if (j->total <= 0 && d.total > 0) j->total = d.total;
        CURL* c = curl_easy_init();
        if (!c) { free(d.wbuf); close(fd); snprintf(err, errcap, "curl init failed"); return -1; }
        curl_common(c, 0);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 0L);
        curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 512L * 1024L);
        curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
        curl_easy_setopt(c, CURLOPT_TCP_NODELAY, 1L);
        curl_easy_setopt(c, CURLOPT_SOCKOPTFUNCTION, dl_sockopt_cb);
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, dl_header);
        curl_easy_setopt(c, CURLOPT_HEADERDATA, &d);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, dl_write);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &d);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, dl_progress_cb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &d);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 45L);
        char hdr[1500];
        struct curl_slist* headers = NULL;
        snprintf(hdr, sizeof hdr, "Referer: %s", referer);
        headers = curl_slist_append(headers, hdr);
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
        if (have > 0) {
            char rng[64];
            snprintf(rng, sizeof rng, "%lld-", have);
            curl_easy_setopt(c, CURLOPT_RANGE, rng);
        }
        cookies_apply_browser(c, url);
        CURLcode rc = curl_easy_perform(c);
        long status = d.status;
        curl_slist_free_all(headers);
        curl_easy_cleanup(c);
        if (dl_flush(&d) != 0 && rc == CURLE_OK) rc = CURLE_WRITE_ERROR;
        free(d.wbuf);
        close(fd);
        if (j->cancel) { unlink(part); snprintf(err, errcap, "cancelled"); return -1; }
        if (rc == CURLE_OK && (status == 200 || status == 206 || status == 416)) {
            long long size = 0;
            if (stat(part, &st) == 0) size = (long long)st.st_size;
            long long expect = d.total > 0 ? d.total : known_total;
            if (d.status == 416 && expect > 0 && size >= expect) { /* already complete */ }
            else if (expect > 0 && size != expect) {
                snprintf(err, errcap, "size mismatch (%lld / %lld)", size, expect);
                usleep(800000);
                continue;
            }
            if (d.total > 0) j->total = d.total;
            j->got = size ? size : j->got;
            return finish_downloaded_file(part, url, d.disposition, fallback_name, out_name, out_cap, err, errcap);
        }
        /* transient error: retry with resume */
        slog("job %d: download attempt %d failed rc=%d (%s) status=%ld", j->id, attempt + 1, (int)rc,
             curl_easy_strerror(rc), status);
        snprintf(err, errcap, "download failed: %s (HTTP %ld)", curl_easy_strerror(rc), status);
        usleep(1200000);
    }
    long long size = 0;
    struct stat st;
    if (stat(part, &st) == 0) size = (long long)st.st_size;
    if (known_total > 0 && size == known_total) {
        char safe[260];
        safe_filename(fallback_name && fallback_name[0] ? fallback_name : "download.rar", safe, sizeof safe);
        snprintf(out_name, out_cap, "%s", safe);
        char final_path[620];
        snprintf(final_path, sizeof final_path, DL_DIR "/%s", safe);
        if (rename(part, final_path) != 0) {
            snprintf(err, errcap, "cannot move download into place (%d)", errno);
            return -1;
        }
        return 0;
    }
    return -1;
}

static int is_rom_file(const char* name) {
    return ends_ci(name, ".nsp") || ends_ci(name, ".xci") || ends_ci(name, ".nsz") || ends_ci(name, ".nup");
}

static int is_archive_name(const char* name) {
    size_t n = strlen(name);
    if (ends_ci(name, ".rar") || ends_ci(name, ".zip") || ends_ci(name, ".7z") || ends_ci(name, ".part") ||
        ends_ci(name, ".tmp"))
        return 1;
    if (n >= 4 && name[n - 4] == '.' && (name[n - 3] == 'r' || name[n - 3] == 'R') && isdigit((unsigned char)name[n - 2]) &&
        isdigit((unsigned char)name[n - 1]))
        return 1;
    return 0;
}

/* Move a file across the same /data filesystem, with a copy fallback. */
static int move_file(const char* from, const char* to) {
    if (rename(from, to) == 0) return 0;
    int in = open(from, O_RDONLY);
    if (in < 0) return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) { close(in); return -1; }
    char* buf = malloc(256 * 1024);
    if (!buf) { close(in); close(out); unlink(to); return -1; }
    int rc = 0;
    for (;;) {
        ssize_t n = read(in, buf, 256 * 1024);
        if (n < 0) { rc = -1; break; }
        if (n == 0) break;
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { rc = -1; break; }
            off += w;
        }
        if (rc != 0) break;
    }
    free(buf);
    fsync(out);
    close(in);
    close(out);
    if (rc != 0) { unlink(to); return -1; }
    unlink(from);
    return 0;
}

/* Remove the job's download artefacts: the archive/ROM copy we downloaded and
 * any partial file. Only .nsp/.xci/.nsz/.nup files stay, and only in
 * /data/eglantineps5/roms or /data/eglantineps5/updates. */
static void cleanup_download_files(int job_id, const char* saved) {
    char p[700];
    if (saved && *saved) {
        snprintf(p, sizeof p, DL_DIR "/%s", saved);
        unlink(p);
    }
    snprintf(p, sizeof p, DL_DIR "/job%d.part", job_id);
    unlink(p);
}

/* Remove a staging directory and any files inside it. */
static void cleanup_stage_dir(const char* dir) {
    DIR* d = opendir(dir);
    if (d) {
        struct dirent* e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char p[700];
            snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
            unlink(p);
        }
        closedir(d);
    }
    rmdir(dir);
}

/* Persistent filename -> store game map, so the Library can open the exact
 * store page of a downloaded game (names inside files often differ). */
#define LIBMAP_FILE "/data/switchstore/libmap.tsv"
static __thread int tl_wp = 0;
static __thread char tl_title[230];
static pthread_mutex_t g_libmap_lock = PTHREAD_MUTEX_INITIALIZER;

static void libmap_set(const char* filename, int wp, const char* title) {
    if (!filename || !*filename || wp <= 0) return;
    pthread_mutex_lock(&g_libmap_lock);
    FILE* f = fopen(LIBMAP_FILE, "a");
    if (f) {
        fprintf(f, "%s\t%d\t%s\n", filename, wp, title ? title : "");
        fclose(f);
    }
    pthread_mutex_unlock(&g_libmap_lock);
}

static int libmap_get(const char* filename, char* out_title, size_t cap) {
    int wp = 0;
    pthread_mutex_lock(&g_libmap_lock);
    FILE* f = fopen(LIBMAP_FILE, "r");
    if (f) {
        char line[700];
        while (fgets(line, sizeof line, f)) {
            char* t1 = strchr(line, '\t');
            if (!t1) continue;
            *t1++ = 0;
            if (strcmp(line, filename) != 0) continue;
            char* t2 = strchr(t1, '\t');
            if (!t2) continue;
            *t2++ = 0;
            size_t n = strcspn(t2, "\r\n");
            t2[n] = 0;
            wp = atoi(t1);
            if (out_title && cap) snprintf(out_title, cap, "%s", t2);
        }
        fclose(f);
    }
    pthread_mutex_unlock(&g_libmap_lock);
    return wp;
}

/* Route a single unpacked/downloaded Switch file (.nsp/.xci/.nsz/.nup) into
 * /data/eglantineps5/roms (base games) or /data/eglantineps5/updates (updates
 * and DLC) based on its PFS0 header / Title ID, and remove superseded older
 * updates for the same update Title ID when a newer version is installed. */
static int install_routed_file(const char* src_path, const char* filename, const char* fallback_kind,
                               int* out_type, int* out_replaced_old, int* out_missing_keys) {
    sw_info_t info;
    keys_inv_t inv;
    /* Eglantine cannot read .nsz: rebuild it into a plain .nsp first. */
    char conv_path[800], conv_name[260];
    if (filename && ends_ci(filename, ".nsz")) {
        snprintf(conv_name, sizeof conv_name, "%s", filename);
        size_t cl = strlen(conv_name);
        memcpy(conv_name + cl - 4, ".nsp", 4);
        snprintf(conv_path, sizeof conv_path, "%s.nsp.part", src_path);
        char cerr[200] = {0};
        slog("nsz: converting %s -> %s", filename, conv_name);
        if (nsz_to_nsp(src_path, conv_path, NULL, NULL, cerr, sizeof cerr) != 0) {
            slog("nsz: conversion failed for %s: %s", filename, cerr);
            unlink(conv_path);
            return -1;
        }
        unlink(src_path);
        char final_path[800];
        snprintf(final_path, sizeof final_path, "%s", src_path);
        size_t fl = strlen(final_path);
        if (fl >= 4 && ends_ci(final_path, ".nsz")) memcpy(final_path + fl - 4, ".nsp", 4);
        else snprintf(final_path, sizeof final_path, "%s.nsp", src_path);
        if (rename(conv_path, final_path) != 0) { unlink(conv_path); return -1; }
        snprintf(conv_path, sizeof conv_path, "%s", final_path);
        src_path = conv_path;
        filename = conv_name;
        slog("nsz: converted OK -> %s", conv_name);
    }
    load_keys_inventory(&inv);
    inspect_switch_file(src_path, filename, &inv, &info);
    free_keys_inventory(&inv);

    int type = info.content_type;
    if (type == SW_UNKNOWN && fallback_kind) {
        if (!strcmp(fallback_kind, "dlc")) type = SW_DLC;
        else if (!strcmp(fallback_kind, "update")) type = SW_UPDATE;
        else type = SW_BASE;
    }
    const char* dest_dir = (type == SW_UPDATE || type == SW_DLC) ? EGL_UPD : EGL_ROMS;
    mkdir_p(dest_dir);

    char safe[260];
    safe_filename(filename && filename[0] ? filename : "game.nsp", safe, sizeof safe);
    char dest[760];
    snprintf(dest, sizeof dest, "%s/%s", dest_dir, safe);
    if (strcmp(src_path, dest) != 0) {
        if (move_file(src_path, dest) != 0) return -1;
    }

    if (out_type) *out_type = type;
    if (out_missing_keys && !info.keys_ok) *out_missing_keys = 1;

    /* Automatically supersede older update files for the exact same update Title ID
     * when both versions are explicitly known (e.g. [v65536] replacing [v0]). */
    if (type == SW_UPDATE && info.title_id[0] && info.has_version) {
        DIR* d = opendir(EGL_UPD);
        if (d) {
            struct dirent* e;
            while ((e = readdir(d))) {
                if (e->d_name[0] == '.' || !strcmp(e->d_name, safe) || !is_rom_file(e->d_name)) continue;
                char p[760];
                snprintf(p, sizeof p, "%s/%s", EGL_UPD, e->d_name);
                struct stat st;
                if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                sw_info_t old_info;
                inspect_switch_file(p, e->d_name, NULL, &old_info);
                if (old_info.content_type == SW_UPDATE && !strcmp(old_info.title_id, info.title_id) &&
                    old_info.has_version && old_info.version < info.version) {
                    if (unlink(p) == 0) {
                        slog("update auto-config: replaced older %s (v%u) with %s (v%u)",
                             e->d_name, old_info.version, safe, info.version);
                        if (out_replaced_old) (*out_replaced_old)++;
                    }
                }
            }
            closedir(d);
        }
    }

    if (tl_wp > 0) libmap_set(safe, tl_wp, tl_title);
    slog("routed: %s -> %s (tid=%s type=%d keysOk=%d %s)", safe, dest_dir,
         info.title_id[0] ? info.title_id : "-", type, info.keys_ok, info.key_reason);
    return 0;
}

/* Scan Eglantine's roms/ and updates/ folders and auto-correct any misplaced
 * files (e.g. an update unpacked into roms/ or a base game inside updates/). */
static int reorganize_eglantine_files(void) {
    int moved = 0;
    struct { const char* dir; int want_upd; } passes[2] = {
        {EGL_ROMS, 0},
        {EGL_UPD, 1}
    };
    for (int pi = 0; pi < 2; pi++) {
        DIR* d = opendir(passes[pi].dir);
        if (!d) continue;
        char (*names)[260] = calloc(128, 260);
        if (!names) { closedir(d); continue; }
        int nn = 0;
        struct dirent* e;
        while ((e = readdir(d)) && nn < 128) {
            if (e->d_name[0] == '.' || !is_rom_file(e->d_name)) continue;
            snprintf(names[nn++], 260, "%s", e->d_name);
        }
        closedir(d);
        for (int i = 0; i < nn; i++) {
            char full[760];
            snprintf(full, sizeof full, "%s/%s", passes[pi].dir, names[i]);
            struct stat st;
            if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            sw_info_t info;
            inspect_switch_file(full, names[i], NULL, &info);
            int should_be_upd = (info.content_type == SW_UPDATE || info.content_type == SW_DLC);
            int should_be_base = (info.content_type == SW_BASE);
            if (!passes[pi].want_upd && should_be_upd) {
                if (install_routed_file(full, names[i], "update", NULL, NULL, NULL) == 0) moved++;
            } else if (passes[pi].want_upd && should_be_base && info.from_header) {
                if (install_routed_file(full, names[i], "game", NULL, NULL, NULL) == 0) moved++;
            }
        }
        free(names);
    }
    if (moved > 0) slog("library auto-config: moved %d misplaced file(s)", moved);
    return moved;
}

/* Convert any .nsz already sitting in Eglantine's folders (older downloads). */
static void* nsz_sweep_thread(void* arg) {
    (void)arg;
    const char* dirs[2] = {EGL_ROMS, EGL_UPD};
    for (int di = 0; di < 2; di++) {
        for (int pass = 0; pass < 64; pass++) {
            char found[260] = {0};
            DIR* d = opendir(dirs[di]);
            if (!d) break;
            struct dirent* e;
            while ((e = readdir(d))) {
                if (e->d_name[0] != '.' && ends_ci(e->d_name, ".nsz")) {
                    snprintf(found, sizeof found, "%s", e->d_name);
                    break;
                }
            }
            closedir(d);
            if (!found[0]) break;
            char full[800];
            snprintf(full, sizeof full, "%s/%s", dirs[di], found);
            int t = 0, rep = 0, mk = 0;
            if (install_routed_file(full, found, di ? "update" : "game", &t, &rep, &mk) != 0) {
                slog("nsz sweep: could not convert %s, leaving it", found);
                break;
            }
        }
    }
    return NULL;
}

static void convert_existing_nsz_async(void) {
    pthread_t th;
    if (pthread_create(&th, NULL, nsz_sweep_thread, NULL) == 0) pthread_detach(th);
}

/* Startup sweep: nothing left in the work directory is needed after a restart. */
static void sweep_download_dir(void) {
    DIR* d = opendir(DL_DIR);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[700];
        snprintf(p, sizeof p, DL_DIR "/%s", e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode) && !strncmp(e->d_name, "stage_", 6)) {
            cleanup_stage_dir(p);
            slog("startup cleanup: removed stale staging %s", e->d_name);
        } else if (S_ISREG(st.st_mode)) {
            if (unlink(p) == 0) slog("startup cleanup: removed stale download %s", e->d_name);
        }
    }
    closedir(d);
    fw_clean_dir(EGL_FW ".staging");
}

/* Startup sweep of Eglantine's folders: an archive must never stay there,
 * only the unpacked .nsp/.xci/.nsz/.nup (plus whatever else the user put). */
static void sweep_archive_files(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (!is_archive_name(e->d_name)) continue;
        char p[700];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) {
            if (unlink(p) == 0) slog("startup cleanup: removed archive %s/%s", dir, e->d_name);
        }
    }
    closedir(d);
}

static void norm_game_name(const char* in, char* out, size_t cap) {
    size_t n = 0;
    int sp = 1;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 1 < cap; p++) {
        unsigned char c = *p;
        if (c == '[' || c == '(') break;
        if (c == '.' && (!strncasecmp((const char*)p, ".nsp", 4) || !strncasecmp((const char*)p, ".xci", 4) ||
                         !strncasecmp((const char*)p, ".nsz", 4) || !strncasecmp((const char*)p, ".nup", 4)))
            break;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            out[n++] = (char)c;
            sp = 0;
        } else if (!sp) {
            out[n++] = ' ';
            sp = 1;
        }
    }
    while (n > 0 && out[n - 1] == ' ') n--;
    out[n] = 0;
}

static int find_catalog_wp_id(const char* filename, int is_nup, char* out_title, size_t out_cap) {
    if (out_title && out_cap) out_title[0] = 0;
    {
        int mapped = libmap_get(filename, out_title, out_cap);
        if (mapped > 0) return mapped;
    }
    char fnorm[200];
    norm_game_name(filename, fnorm, sizeof fnorm);
    size_t flen = strlen(fnorm);
    if (flen < 3) return 0;

    /* Split filename into tokens (length >= 2) for fallback matching. */
    char tokbuf[200];
    snprintf(tokbuf, sizeof tokbuf, "%s", fnorm);
    const char* toks[16];
    int ntoks = 0;
    for (char* p = tokbuf; *p && ntoks < 16;) {
        while (*p == ' ') p++;
        if (!*p) break;
        char* s = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = 0;
        if (strlen(s) >= 2) toks[ntoks++] = s;
    }

    int best_id = 0;
    int best_score = 0;
    char best_title[230] = {0};

    pthread_mutex_lock(&g_cat_lock);
    for (int i = 0; i < g_ngames; i++) {
        game_t* g = &g_games[i];
        char cnorm[230];
        norm_game_name(g->title, cnorm, sizeof cnorm);
        size_t clen = strlen(cnorm);
        if (clen < 3) continue;

        int score = 0;
        int ldiff = (int)(clen > flen ? clen - flen : flen - clen);
        if (!strcmp(fnorm, cnorm)) {
            score = 1000;
        } else if (!strncmp(cnorm, fnorm, flen) && (cnorm[flen] == 0 || cnorm[flen] == ' ')) {
            score = 780 - ldiff * 2;
        } else if (!strncmp(fnorm, cnorm, clen) && (fnorm[clen] == 0 || fnorm[clen] == ' ')) {
            score = 720 - ldiff * 2;
        } else if (ntoks >= 2) {
            int hits = 0;
            for (int t = 0; t < ntoks; t++)
                if (strstr(cnorm, toks[t])) hits++;
            if (hits == ntoks) score = 560 - ldiff * 2;
        }
        if (score <= 0) continue;

        if (g->check == 1) score += 60;
        int is_sw2_entry = contains_ci(g->formats, "NUP") || contains_ci(g->title, "switch 2") ||
                           contains_ci(g->title, "nup");
        if (is_nup) {
            if (is_sw2_entry) score += 140;
        } else {
            if (is_sw2_entry) score -= 90;
        }
        if (score > best_score) {
            best_score = score;
            best_id = g->wp_id;
            snprintf(best_title, sizeof best_title, "%s", g->title);
        }
    }
    pthread_mutex_unlock(&g_cat_lock);

    if (best_score >= 450 && best_id > 0) {
        if (out_title && out_cap) snprintf(out_title, out_cap, "%s", best_title);
        return best_id;
    }
    return 0;
}

static void* job_thread(void* arg) {
    job_t* j = (job_t*)arg;
    int job_id = j->id;
    tl_wp = j->wp_id;
    snprintf(tl_title, sizeof tl_title, "%s", j->title);
    slog("job %d start: wp=%d kind=%s host=%s url=%.120s", job_id, j->wp_id, j->kind, j->host, j->option_url);

    /* Candidates: the option the user picked first, then the fallbacks the UI
       sent (other links for the same kind). The first one that resolves wins;
       a dead mirror is no longer the end of the job. */
    char cand_buf[4][1200];
    const char* cand_url[4] = {0};
    int ncand = 0;
    snprintf(cand_buf[0], sizeof cand_buf[0], "%s", j->option_url);
    strip_url_ws(cand_buf[0]);
    if (cand_buf[0][0]) cand_url[ncand++] = cand_buf[0];
    if (j->alts[0]) {
        cJSON* alt_arr = cJSON_Parse(j->alts);
        cJSON* it = NULL;
        if (alt_arr) cJSON_ArrayForEach(it, alt_arr) {
            if (ncand >= 4) break;
            const char* u = js(it, "url");
            if (u && u[0]) {
                snprintf(cand_buf[ncand], sizeof cand_buf[ncand], "%s", u);
                strip_url_ws(cand_buf[ncand]);
                if (cand_buf[ncand][0]) {
                    cand_url[ncand] = cand_buf[ncand];
                    ncand++;
                }
            }
        }
        cJSON_Delete(alt_arr);
    }

    char direct_url[2048] = {0};
    char rerr[300] = {0};
    char saved[260] = {0}, err[300] = {0};
    int dl_ok = 0;
    for (int ci = 0; ci < ncand && !dl_ok; ci++) {
        const char* u = cand_url[ci];
        if (!u || !u[0]) continue;
        rerr[0] = 0;
        direct_url[0] = 0;
        char hostn[160];
        const char* hc = host_classify(u, hostn, sizeof hostn);
        int is_direct = (!hc || !strcmp(hc, "direct")) &&
                        ((ci == 0 && !strcmp(j->host, "direct")) ||
                         ends_ci(u, ".rar") || ends_ci(u, ".zip") || ends_ci(u, ".7z") ||
                         ends_ci(u, ".nsp") || ends_ci(u, ".xci") || ends_ci(u, ".nsz") || ends_ci(u, ".nup"));
        if (!hc && !is_direct) {
            snprintf(rerr, sizeof rerr, "unrecognised link: %.80s", u);
            continue;
        }
        if (!hc) hc = "direct";
        pthread_mutex_lock(&g_jobs_lock);
        j->state = JS_BROWSER; /* "Resolving link..." in the UI, no dialog opened */
        j->browser_url[0] = 0;
        snprintf(j->message, sizeof j->message, "Resolving the %s link...", hc);
        j->dialog_opened = 0;
        pthread_mutex_unlock(&g_jobs_lock);
        int resolved = 0;
        if (!strcmp(hc, "filekeeper")) {
            int rr = resolve_filekeeper(u, &j->cancel, direct_url, sizeof direct_url, rerr, sizeof rerr);
            if (rr == 0 && direct_url[0]) resolved = 1;
        } else if (!strcmp(hc, "pixeldrain")) {
            int rr = resolve_pixeldrain(u, &j->cancel, direct_url, sizeof direct_url, rerr, sizeof rerr);
            if (rr == 0 && direct_url[0]) resolved = 1;
        } else if (!strcmp(hc, "direct") && is_direct) {
            snprintf(direct_url, sizeof direct_url, "%s", u);
            resolved = 1;
        } else {
            int rr = resolve_via_pc(u, direct_url, sizeof direct_url, rerr, sizeof rerr);
            if (rr == 0 && direct_url[0]) resolved = 1;
            if (!resolved && !j->cancel) {
                /* No PC resolver (or it failed): fall back to the in-app
                   browser dialog and capture the signed link from the
                   browser's network process memory. */
                pthread_mutex_lock(&g_jobs_lock);
                j->state = JS_BROWSER;
                snprintf(j->browser_url, sizeof j->browser_url, "%s", u);
                snprintf(j->message, sizeof j->message, "Complete the check in the browser window...");
                j->dialog_opened = 0;
                pthread_mutex_unlock(&g_jobs_lock);
                rr = resolve_via_browser(j, u, hostn, direct_url, sizeof direct_url, rerr, sizeof rerr);
                pthread_mutex_lock(&g_jobs_lock);
                j->browser_url[0] = 0;
                j->dialog_opened = 0;
                pthread_mutex_unlock(&g_jobs_lock);
                if (rr == 0 && direct_url[0]) resolved = 1;
            }
        }
        if (j->cancel) {
            job_fail(j, "cancelled");
            return NULL;
        }
        if (!resolved) {
            slog("job %d: option %d (%s) resolve failed: %s", job_id, ci, hc, rerr);
            continue;
        }
        slog("job %d: link resolved: %.140s", job_id, direct_url);
        pthread_mutex_lock(&g_jobs_lock);
        snprintf(j->direct_url, sizeof j->direct_url, "%s", direct_url);
        j->state = JS_DOWNLOADING;
        j->total = 0;
        j->got = 0;
        j->saved_name[0] = 0;
        snprintf(j->message, sizeof j->message, "Downloading...");
        j->dialog_opened = 0;
        pthread_mutex_unlock(&g_jobs_lock);

        saved[0] = 0;
        err[0] = 0;
        int rc = download_to_file(j, j->direct_url, j->expected_filename, j->total, saved, sizeof saved, err, sizeof err);
        if (rc == 0) {
            dl_ok = 1;
            break;
        }
        cleanup_download_files(job_id, NULL);
        if (j->cancel) {
            job_fail(j, "cancelled");
            return NULL;
        }
        snprintf(rerr, sizeof rerr, "%s", err[0] ? err : "download failed");
        slog("job %d: option %d (%s) download failed: %s", job_id, ci, hc, rerr);
    }
    if (!dl_ok) {
        job_fail(j, rerr[0] ? rerr : "could not download any link for this game");
        return NULL;
    }
    int rc = 0;
    char archive_path[700];
    snprintf(archive_path, sizeof archive_path, DL_DIR "/%s", saved);
    pthread_mutex_lock(&g_jobs_lock);
    snprintf(j->saved_name, sizeof j->saved_name, "%s", saved);
    j->state = JS_EXTRACTING;
    snprintf(j->message, sizeof j->message, "Unpacking & configuring %s...", saved);
    j->got = 0;
    {
        struct stat st;
        long long asize = (stat(archive_path, &st) == 0) ? (long long)st.st_size : 0;
        if (asize > 0) j->total = asize;
    }
    j->dialog_opened = 0;
    pthread_mutex_unlock(&g_jobs_lock);

    mkdir_p(EGL_ROMS);
    mkdir_p(EGL_UPD);
    int n_games = 0, n_upd = 0, n_dlc = 0, n_replaced = 0, any_missing_keys = 0, any_encrypted = 0;

    /* A direct .nsp/.xci/.nsz/.nup download is not an archive: inspect & route it. */
    if (is_rom_file(saved)) {
        if (!ends_ci(saved, ".nup")) any_encrypted = 1;
        int t = SW_UNKNOWN;
        if (install_routed_file(archive_path, saved, j->kind, &t, &n_replaced, &any_missing_keys) != 0) {
            cleanup_download_files(job_id, saved);
            job_fail(j, "could not move the file into its Eglantine folder");
            return NULL;
        }
        if (t == SW_UPDATE) n_upd++;
        else if (t == SW_DLC) n_dlc++;
        else n_games++;
        cleanup_download_files(job_id, saved);
        slog("job %d: routed %s (games=%d upd=%d dlc=%d)", job_id, saved, n_games, n_upd, n_dlc);
    } else {
        char stage_dir[640];
        snprintf(stage_dir, sizeof stage_dir, DL_DIR "/stage_%d", job_id);
        cleanup_stage_dir(stage_dir);
        mkdir_p(stage_dir);
        extract_req_t ex;
        memset(&ex, 0, sizeof ex);
        ex.archive_path = archive_path;
        ex.dest_dir = stage_dir;
        ex.cancel = &j->cancel;
        ex.done_bytes = &j->got;
        ex.total_bytes = &j->total;
        rc = extract_archive(&ex);
        /* No .nsp/.xci/.nsz/.nup inside: the archive may still be a bundle
           (emulator + tools + docs, e.g. a wrongly-labelled "update"). Extract
           everything to a bundle folder instead of failing. */
        if (rc != 0 && !j->cancel && ex.err[0] && contains_ci(ex.err, "did not contain")) {
            char safe_base[300];
            safe_filename(saved, safe_base, sizeof safe_base);
            char bundle_dir[700];
            snprintf(bundle_dir, sizeof bundle_dir, EGL_ROOT "/bundles/%s", safe_base);
            ex.err[0] = 0;
            ex.dest_dir = bundle_dir;
            ex.extract_all = 1;
            int rc2 = extract_archive(&ex);
            if (rc2 == 0) {
                cleanup_download_files(job_id, saved);
                j->dialog_opened = 0;
                pthread_mutex_lock(&g_jobs_lock);
                j->state = JS_DONE;
                j->got = j->total > 0 ? j->total : 0;
                snprintf(j->message, sizeof j->message,
                         "No ROM inside - bundle extracted to %s", bundle_dir);
                pthread_mutex_unlock(&g_jobs_lock);
                slog("job %d: bundle extracted to %s (%s)", job_id, bundle_dir, saved);
                return NULL;
            }
            slog("job %d: bundle fallback failed: %s", job_id, ex.err[0] ? ex.err : "no files");
        }
        /* Never keep the archive (or a partial file) after an unpack attempt. */
        cleanup_download_files(job_id, saved);
        j->dialog_opened = 0;
        if (rc != 0) {
            cleanup_stage_dir(stage_dir);
            if (j->cancel) job_fail(j, "cancelled");
            else job_fail(j, ex.err[0] ? ex.err : "extraction failed");
            return NULL;
        }
        DIR* sd = opendir(stage_dir);
        if (sd) {
            struct dirent* e;
            while ((e = readdir(sd))) {
                if (e->d_name[0] == '.' || !is_rom_file(e->d_name)) continue;
                char sp[760];
                snprintf(sp, sizeof sp, "%s/%s", stage_dir, e->d_name);
                struct stat st;
                if (stat(sp, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                if (!ends_ci(e->d_name, ".nup")) any_encrypted = 1;
                int t = SW_UNKNOWN;
                if (install_routed_file(sp, e->d_name, j->kind, &t, &n_replaced, &any_missing_keys) != 0) {
                    closedir(sd);
                    cleanup_stage_dir(stage_dir);
                    job_fail(j, "could not move unpacked files into Eglantine folders");
                    return NULL;
                }
                if (t == SW_UPDATE) n_upd++;
                else if (t == SW_DLC) n_dlc++;
                else n_games++;
            }
            closedir(sd);
        }
        cleanup_stage_dir(stage_dir);
        slog("job %d: unpacked & routed %s (games=%d upd=%d dlc=%d replaced=%d)",
             job_id, saved, n_games, n_upd, n_dlc, n_replaced);
    }
    if (any_missing_keys) keys_fetch_async();
    int triggered_fw = 0;
    if (any_encrypted && count_firmware_ncas() < FW_MIN_NCAS) {
        firmware_fetch_async();
        triggered_fw = 1;
    }
    add_library_entry(j->wp_id, j->title);
    pthread_mutex_lock(&g_jobs_lock);
    j->state = JS_DONE;
    j->got = j->total > 0 ? j->total : 0;
    if (triggered_fw)
        snprintf(j->message, sizeof j->message, "In Eglantine - installing firmware %s automatically", FW_DEFAULT_VER);
    else if ((n_upd + n_dlc) > 0 && n_games > 0)
        snprintf(j->message, sizeof j->message, "Game + %d update/DLC configured in EglantinePS5", n_upd + n_dlc);
    else if ((n_upd + n_dlc) > 0)
        snprintf(j->message, sizeof j->message, "Update/DLC configured in EglantinePS5 - reopen EglantinePS5");
    else
        snprintf(j->message, sizeof j->message, "In Eglantine - reopen EglantinePS5 and open its Library");
    pthread_mutex_unlock(&g_jobs_lock);
    slog("job %d: done (%s -> games=%d upd=%d dlc=%d)", job_id, saved, n_games, n_upd, n_dlc);
    return NULL;
}

static int create_job(int wp_id, const char* title, const char* url, const char* host, const char* kind,
                      const char* expected_filename, const char* alts, char* err, size_t errcap) {
    if (!url || !*url) { snprintf(err, errcap, "missing url"); return -1; }
    pthread_mutex_lock(&g_jobs_lock);
    /* only one download/capture session at a time: stop any older active job */
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_jobs[i].used) {
            int s = g_jobs[i].state;
            if (s != JS_DONE && s != JS_FAILED && s != JS_CANCELLED) {
                g_jobs[i].cancel = 1;
                if (s == JS_BROWSER) {
                    g_jobs[i].state = JS_CANCELLED;
                    snprintf(g_jobs[i].message, sizeof g_jobs[i].message, "Replaced by a new download");
                }
            }
        }
    }
    job_t* slot = NULL;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!g_jobs[i].used) { slot = &g_jobs[i]; break; }
    }
    if (!slot) {
        /* reuse an inactive finished slot */
        for (int i = 0; i < MAX_JOBS; i++) {
            int s = g_jobs[i].state;
            if (s == JS_DONE || s == JS_FAILED || s == JS_CANCELLED) {
                if (g_jobs[i].thread_started) pthread_join(g_jobs[i].thread, NULL);
                slot = &g_jobs[i];
                break;
            }
        }
    }
    if (!slot) { pthread_mutex_unlock(&g_jobs_lock); snprintf(err, errcap, "too many active downloads"); return -1; }
    memset(slot, 0, sizeof *slot);
    slot->used = 1;
    slot->id = ++g_job_seq;
    slot->wp_id = wp_id;
    snprintf(slot->title, sizeof slot->title, "%s", title ? title : "");
    snprintf(slot->option_url, sizeof slot->option_url, "%s", url);
    strip_url_ws(slot->option_url);
    snprintf(slot->host, sizeof slot->host, "%s", host ? host : "");
    snprintf(slot->kind, sizeof slot->kind, "%s", kind && *kind ? kind : "game");
    slot->alts[0] = 0;
    if (alts && alts[0] == '[') snprintf(slot->alts, sizeof slot->alts, "%s", alts);
    if (expected_filename && *expected_filename) {
        safe_filename(expected_filename, slot->expected_filename, sizeof slot->expected_filename);
        /* remove non-extension junk: only keep if it has an archive extension */
        if (!strchr(slot->expected_filename, '.')) slot->expected_filename[0] = 0;
    }
    slot->started_ms = now_ms();
    slot->state = JS_NONE;
    snprintf(slot->message, sizeof slot->message, "Queued");
    int id = slot->id;
    if (spawn_thread_big(&slot->thread, job_thread, slot, 0) != 0) {
        slot->used = 0;
        pthread_mutex_unlock(&g_jobs_lock);
        snprintf(err, errcap, "could not start download thread");
        return -1;
    }
    slot->thread_started = 1;
    pthread_mutex_unlock(&g_jobs_lock);
    return id;
}

static cJSON* job_json_locked(job_t* j) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", j->id);
    cJSON_AddNumberToObject(o, "wpId", j->wp_id);
    cJSON_AddStringToObject(o, "title", j->title);
    cJSON_AddStringToObject(o, "kind", j->kind);
    cJSON_AddStringToObject(o, "host", j->host);
    const char* st = "idle";
    int code = j->state;
    if (code == JS_BROWSER) st = "browser";
    else if (code == JS_DOWNLOADING) st = "downloading";
    else if (code == JS_EXTRACTING) st = "extracting";
    else if (code == JS_DONE) st = "done";
    else if (code == JS_FAILED) st = "failed";
    else if (code == JS_CANCELLED) st = "cancelled";
    cJSON_AddStringToObject(o, "state", st);
    cJSON_AddStringToObject(o, "browserUrl", j->browser_url);
    cJSON_AddStringToObject(o, "message", j->message);
    cJSON_AddStringToObject(o, "error", j->error);
    cJSON_AddNumberToObject(o, "got", (double)j->got);
    cJSON_AddNumberToObject(o, "total", (double)j->total);
    cJSON_AddStringToObject(o, "savedName", j->saved_name);
    cJSON_AddBoolToObject(o, "dialogOpened", j->dialog_opened != 0);
    cJSON_AddNumberToObject(o, "elapsedMs", (double)(now_ms() - j->started_ms));
    return o;
}

/* ------------------------------------------------------------------ HTTP server */

static int send_all_fd(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static void respond(int fd, int status, const char* ctype, const char* body, size_t len) {
    char head[512];
    int hl = snprintf(head, sizeof head,
                      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n",
                      status, status == 200 ? "OK" : status == 404 ? "Not Found" : status == 400 ? "Bad Request" : "Error",
                      ctype, len);
    send_all_fd(fd, head, (size_t)hl);
    if (len) send_all_fd(fd, body, len);
}

static void respond_json(int fd, int status, cJSON* root) {
    char* s = cJSON_PrintUnformatted(root);
    respond(fd, status, "application/json", s ? s : "{}", s ? strlen(s) : 2);
    free(s);
}

static void respond_err(int fd, int status, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "error", msg ? msg : "error");
    respond_json(fd, status, o);
    cJSON_Delete(o);
}

static char* query_param(const char* query, const char* key, char* out, size_t cap) {
    out[0] = 0;
    if (!query) return out;
    size_t kl = strlen(key);
    const char* p = query;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char* v = p + kl + 1;
            const char* e = strchr(v, '&');
            size_t n = e ? (size_t)(e - v) : strlen(v);
            if (n >= cap) n = cap - 1;
            memcpy(out, v, n);
            out[n] = 0;
            char dec[512];
            url_decode(out, dec, sizeof dec);
            snprintf(out, cap, "%s", dec);
            return out;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return out;
}

static cJSON* build_keys_json(const keys_inv_t* inv) {
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    int cfg = (u.prod_keys[0] != 0 || u.title_keys[0] != 0 || u.keys_zip[0] != 0);
    int installed = (inv->prod_ok && inv->title_ok);
    char inst_ver[40] = {0}, inst_hash[96] = {0};
    if (installed) {
        kf_read_str(KEYS_VER_FILE, inst_ver, sizeof inst_ver);
        kf_read_str(KEYS_HASH_FILE, inst_hash, sizeof inst_hash);
    }
    kf_remote_t r;
    pthread_mutex_lock(&g_kf_check_lock);
    r = g_kf_remote;
    pthread_mutex_unlock(&g_kf_check_lock);
    int upd_avail = 0, up_to_date = 0;
    kf_compare_state(installed, inst_ver, inst_hash, r.checked, r.keys_has_href, r.keys_ver, r.keys_hash,
                     &upd_avail, &up_to_date);
    int stale_keys = (!inv->prod_ok && !inv->title_ok && !g_keys_fetching);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "prodOk", inv->prod_ok && inv->has_header_key);
    cJSON_AddBoolToObject(o, "titleOk", inv->title_ok != 0);
    cJSON_AddBoolToObject(o, "hasHeaderKey", inv->has_header_key != 0);
    cJSON_AddNumberToObject(o, "maxMasterKey", inv->max_master_key);
    cJSON_AddNumberToObject(o, "titleKeyCount", inv->nrights);
    cJSON_AddNumberToObject(o, "prodSize", (double)inv->prod_size);
    cJSON_AddNumberToObject(o, "titleSize", (double)inv->title_size);
    cJSON_AddBoolToObject(o, "configured", cfg);
    cJSON_AddStringToObject(o, "configPath", DATA_ROOT "/keys.conf");
    cJSON_AddStringToObject(o, "version", inst_ver);
    cJSON_AddStringToObject(o, "remoteVersion", r.keys_ver);
    cJSON_AddBoolToObject(o, "checking", r.checking);
    cJSON_AddBoolToObject(o, "updateAvailable", upd_avail);
    cJSON_AddBoolToObject(o, "upToDate", up_to_date);
    cJSON_AddBoolToObject(o, "fetching", g_keys_fetching != 0);
    cJSON_AddStringToObject(o, "status", stale_keys ? "" : g_keys_msg);

    cJSON* pk = cJSON_CreateObject();
    cJSON_AddBoolToObject(pk, "exists", inv->prod_ok != 0);
    cJSON_AddNumberToObject(pk, "size", (double)inv->prod_size);
    cJSON_AddItemToObject(o, "prod.keys", pk);

    cJSON* tk = cJSON_CreateObject();
    cJSON_AddBoolToObject(tk, "exists", inv->title_ok != 0);
    cJSON_AddNumberToObject(tk, "size", (double)inv->title_size);
    cJSON_AddItemToObject(o, "title.keys", tk);
    return o;
}

static cJSON* build_firmware_json(int fw_ncas) {
    if (fw_ncas < 0) fw_ncas = count_firmware_ncas();
    keys_fw_urls_t u;
    resolve_keys_fw_urls(NULL, NULL, NULL, NULL, NULL, &u);
    int installed = (fw_ncas >= FW_MIN_NCAS);
    char ver[40] = {0}, inst_hash[96] = {0};
    if (fw_ncas > 0) {
        read_fw_version(ver, sizeof ver);
        kf_read_str(FW_HASH_FILE, inst_hash, sizeof inst_hash);
    }
    kf_remote_t r;
    pthread_mutex_lock(&g_kf_check_lock);
    r = g_kf_remote;
    pthread_mutex_unlock(&g_kf_check_lock);
    int upd_avail = 0, up_to_date = 0;
    kf_compare_state(installed, ver, inst_hash, r.checked, r.fw_has_href, r.fw_ver, r.fw_hash,
                     &upd_avail, &up_to_date);
    int stale_fw = (fw_ncas == 0 && !g_fw_fetching);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", installed);
    cJSON_AddNumberToObject(o, "ncaCount", fw_ncas);
    cJSON_AddStringToObject(o, "version", ver[0] ? ver : (installed ? FW_DEFAULT_VER : ""));
    cJSON_AddStringToObject(o, "remoteVersion", r.fw_ver);
    cJSON_AddBoolToObject(o, "checking", r.checking);
    cJSON_AddBoolToObject(o, "updateAvailable", upd_avail);
    cJSON_AddBoolToObject(o, "upToDate", up_to_date);
    cJSON_AddBoolToObject(o, "configured", u.firmware[0] != 0);
    cJSON_AddStringToObject(o, "configPath", DATA_ROOT "/keys.conf");
    cJSON_AddBoolToObject(o, "fetching", g_fw_fetching != 0);
    cJSON_AddStringToObject(o, "phase", g_fw_phase);
    cJSON_AddNumberToObject(o, "got", (double)g_fw_got);
    cJSON_AddNumberToObject(o, "total", (double)g_fw_total);
    cJSON_AddNumberToObject(o, "extracted", g_fw_extracted);
    cJSON_AddStringToObject(o, "status", stale_fw ? "" : g_fw_msg);
    return o;
}

static void handle_api(int fd, const char* method, const char* path, const char* query, const char* body, size_t bodylen) {
    if (!strcmp(path, "/api/jobs")) {
        cJSON* o = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        pthread_mutex_lock(&g_jobs_lock);
        for (int i = 0; i < MAX_JOBS; i++) {
            if (!g_jobs[i].used) continue;
            cJSON* jj = job_json_locked(&g_jobs[i]);
            cJSON_AddItemToArray(arr, jj);
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON_AddItemToObject(o, "jobs", arr);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/shutdown")) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        slog("shutdown requested");
        _exit(0);
    }
    if (!strcmp(path, "/api/status")) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "service", "switchd");
        cJSON_AddStringToObject(o, "version", SVC_VERSION);
        pthread_mutex_lock(&g_cat_lock);
        int count = 0, pending = 0, excluded = 0, total = g_ngames;
        for (int i = 0; i < g_ngames; i++) {
            if (g_games[i].check == 1) count++;
            else if (g_games[i].check == 0 || g_games[i].check == 3) pending++;
            else excluded++;
        }
        pthread_mutex_unlock(&g_cat_lock);
        cJSON_AddNumberToObject(o, "catalog", count);
        cJSON_AddNumberToObject(o, "catalogTotal", total);
        cJSON_AddNumberToObject(o, "verifyPending", pending);
        cJSON_AddNumberToObject(o, "verifyExcluded", excluded);
        cJSON_AddBoolToObject(o, "verifying", pending > 0);
        cJSON_AddBoolToObject(o, "crawling", g_crawling != 0);
        cJSON_AddNumberToObject(o, "crawlPage", g_crawl_page);
        cJSON_AddNumberToObject(o, "crawlPages", g_crawl_pages);
        cJSON_AddNumberToObject(o, "crawlTotal", g_crawl_total);
        cJSON_AddStringToObject(o, "crawlError", g_crawl_err);
        pthread_mutex_lock(&g_lib_lock);
        int inst = g_ninstalled;
        pthread_mutex_unlock(&g_lib_lock);
        int rom_count = count_dir_files(EGL_ROMS);
        if (rom_count > inst) inst = rom_count;
        cJSON_AddNumberToObject(o, "installed", inst);
        cJSON_AddNumberToObject(o, "freeBytes", g_free_bytes);
        cJSON_AddNumberToObject(o, "totalBytes", g_total_bytes);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/categories")) {
        cJSON* o = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        int counts[CAT_COUNT] = {0};
        int total = 0;
        pthread_mutex_lock(&g_cat_lock);
        for (int i = 0; i < g_ngames; i++) {
            if (g_games[i].check != 1) continue;
            total++;
            for (int b = 0; b < CAT_COUNT; b++)
                if (g_games[i].catmask & (1u << b)) counts[b]++;
        }
        pthread_mutex_unlock(&g_cat_lock);
        cJSON* all = cJSON_CreateObject();
        cJSON_AddNumberToObject(all, "id", 0);
        cJSON_AddStringToObject(all, "name", "All Games");
        cJSON_AddNumberToObject(all, "count", total);
        cJSON_AddItemToArray(arr, all);
        cJSON* recent = cJSON_CreateObject();
        cJSON_AddNumberToObject(recent, "id", -1);
        cJSON_AddStringToObject(recent, "name", "Recently Added");
        cJSON_AddNumberToObject(recent, "count", total);
        cJSON_AddItemToArray(arr, recent);
        for (int b = 0; b < CAT_COUNT; b++) {
            if (!counts[b]) continue;
            cJSON* c = cJSON_CreateObject();
            cJSON_AddNumberToObject(c, "id", g_cats[b].id);
            cJSON_AddStringToObject(c, "name", g_cats[b].name);
            cJSON_AddNumberToObject(c, "count", counts[b]);
            cJSON_AddItemToArray(arr, c);
        }
        cJSON_AddItemToObject(o, "items", arr);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/catalog")) {
        char cat_s[32], sort_s[16], off_s[16], lim_s[16], q[160];
        query_param(query, "cat", cat_s, sizeof cat_s);
        query_param(query, "sort", sort_s, sizeof sort_s);
        query_param(query, "offset", off_s, sizeof off_s);
        query_param(query, "limit", lim_s, sizeof lim_s);
        query_param(query, "q", q, sizeof q);
        int cat = cat_s[0] ? atoi(cat_s) : 0;
        int offset = off_s[0] ? atoi(off_s) : 0;
        int limit = lim_s[0] ? atoi(lim_s) : 60;
        if (limit <= 0 || limit > 120) limit = 60;
        if (offset < 0) offset = 0;
        int sortmode = 0; /* 0 az, 1 za, 2 new */
        if (!strcasecmp(sort_s, "za")) sortmode = 1;
        else if (!strcasecmp(sort_s, "new") || cat == -1) sortmode = 2;
        int bit = -1;
        if (cat > 0) bit = cat_bit(cat);
        int* idx = NULL;
        int nidx = 0;
        pthread_mutex_lock(&g_cat_lock);
        idx = malloc(sizeof(int) * (size_t)(g_ngames > 0 ? g_ngames : 1));
        if (idx) {
            for (int i = 0; i < g_ngames; i++) {
                if (g_games[i].check != 1) continue; /* only console-downloadable games */
                if (bit >= 0 && !(g_games[i].catmask & (1u << bit))) continue;
                if (q[0] && !strcasestr(g_games[i].title, q)) continue;
                idx[nidx++] = i;
            }
        }
        /* sort with a simple global pointer for qsort (single-threaded under lock) */
        extern game_t* g_sort_games;
        g_sort_games = g_games;
        int cmpmode = sortmode;
        /* nested comparator via qsort_r is not portable; use insertion? 9.6k qsort with static globals protected by lock */
        struct cmp_ctx { int mode; } ctx = {cmpmode};
        (void)ctx;
        /* define comparator as file-static using globals: */
        extern int catalog_cmp(const void* a, const void* b);
        extern int g_catalog_sort_mode;
        g_catalog_sort_mode = cmpmode;
        qsort(idx, (size_t)nidx, sizeof(int), catalog_cmp);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "total", nidx);
        cJSON_AddNumberToObject(o, "offset", offset);
        cJSON* items = cJSON_CreateArray();
        for (int k = offset; k < nidx && k < offset + limit; k++) {
            game_t* g = &g_games[idx[k]];
            cJSON* it = cJSON_CreateObject();
            cJSON_AddNumberToObject(it, "id", g->wp_id);
            cJSON_AddNumberToObject(it, "media", g->media_id);
            cJSON_AddStringToObject(it, "title", g->title);
            cJSON_AddStringToObject(it, "date", g->date);
            cJSON_AddStringToObject(it, "fmt", g->formats);
            cJSON_AddBoolToObject(it, "ready", g->installed != 0);
            cJSON_AddItemToArray(items, it);
        }
        cJSON_AddItemToObject(o, "items", items);
        pthread_mutex_unlock(&g_cat_lock);
        free(idx);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/cover/", 11)) {
        int media_id = atoi(path + 11);
        if (media_id <= 0) { respond_err(fd, 400, "bad cover id"); return; }
        char err[128] = {0};
        if (fetch_cover_to_cache(media_id, err, sizeof err) != 0) {
            respond_err(fd, 404, err);
            return;
        }
        char cpath[512];
        snprintf(cpath, sizeof cpath, "%s/%d.img", COVERS_DIR, media_id);
        FILE* f = fopen(cpath, "rb");
        if (!f) { respond_err(fd, 404, "cover missing"); return; }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz <= 0 || sz > 8 * 1024 * 1024) { fclose(f); respond_err(fd, 404, "bad cover file"); return; }
        char* buf = malloc((size_t)sz);
        size_t rd = buf ? fread(buf, 1, (size_t)sz, f) : 0;
        fclose(f);
        if (!buf || rd != (size_t)sz) { free(buf); respond_err(fd, 500, "read cover failed"); return; }
        const char* ct = "image/webp";
        if (sz > 4 && buf[0] == (char)0x89 && buf[1] == 'P') ct = "image/png";
        else if (sz > 3 && buf[0] == (char)0xFF && buf[1] == (char)0xD8) ct = "image/jpeg";
        respond(fd, 200, ct, buf, (size_t)sz);
        free(buf);
        return;
    }
    if (!strncmp(path, "/api/game/", 10)) {
        int wp_id = atoi(path + 10);
        if (wp_id <= 0) { respond_err(fd, 400, "bad game id"); return; }
        int refresh = query && strstr(query, "refresh=1") != NULL;
        int status = 200;
        char* out = build_game_detail_json(wp_id, refresh, &status);
        if (!out) { respond_err(fd, status, "post could not be loaded from romslab"); return; }
        cJSON* parsed = cJSON_ParseWithLength(out, strlen(out));
        free(out);
        if (parsed) {
            cJSON_DeleteItemFromObjectCaseSensitive(parsed, "installed");
            cJSON_AddBoolToObject(parsed, "installed", is_installed(wp_id));
            respond_json(fd, 200, parsed);
            cJSON_Delete(parsed);
        } else {
            respond_err(fd, 500, "bad detail json");
        }
        return;
    }
    if (!strcmp(path, "/api/download") && !strcmp(method, "POST")) {
        cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
        if (!root) { respond_err(fd, 400, "bad json"); return; }
        int wp_id = ji(root, "wpId", 0);
        const char* title = js(root, "title");
        const char* url = js(root, "url");
        const char* host = js(root, "host");
        const char* kind = js(root, "kind");
        const char* fname = js(root, "filename");
        cJSON* alt = cJSON_GetObjectItemCaseSensitive(root, "alt");
        char altjson[3600] = {0};
        if (alt && cJSON_IsArray(alt)) {
            char* s = cJSON_PrintUnformatted(alt);
            if (s) {
                snprintf(altjson, sizeof altjson, "%s", s);
                free(s);
            }
        }
        char err[200] = {0};
        int id = create_job(wp_id, title, url, host, kind, fname, altjson, err, sizeof err);
        cJSON_Delete(root);
        if (id < 0) { respond_err(fd, 409, err); return; }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", id);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/keys")) {
        keys_inv_t inv;
        load_keys_inventory(&inv);
        cJSON* o = build_keys_json(&inv);
        free_keys_inventory(&inv);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/keys/fetch") && !strcmp(method, "POST")) {
        char prod_in[1024] = {0}, title_in[1024] = {0}, zip_in[1024] = {0};
        int force = 1;
        if (body && bodylen) {
            cJSON* root = cJSON_ParseWithLength(body, bodylen);
            if (root) {
                const char* pv = js(root, "prodUrl");
                const char* tv = js(root, "titleUrl");
                const char* zv = js(root, "zipUrl");
                cJSON* fv = cJSON_GetObjectItemCaseSensitive(root, "force");
                if (pv && *pv) snprintf(prod_in, sizeof prod_in, "%s", pv);
                if (tv && *tv) snprintf(title_in, sizeof title_in, "%s", tv);
                if (zv && *zv) snprintf(zip_in, sizeof zip_in, "%s", zv);
                if (cJSON_IsBool(fv)) force = cJSON_IsTrue(fv);
                cJSON_Delete(root);
            }
        }
        char err[200] = {0};
        int rc = keys_fetch_async_ex(prod_in, title_in, zip_in, force, err, sizeof err);
        if (rc < 0) { respond_err(fd, 409, err[0] ? err : "keys fetch failed"); return; }
        keys_inv_t inv;
        load_keys_inventory(&inv);
        cJSON* o = build_keys_json(&inv);
        free_keys_inventory(&inv);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "started", rc > 0);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/firmware")) {
        cJSON* o = build_firmware_json(-1);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/firmware/fetch") && !strcmp(method, "POST")) {
        char fw_in[1024] = {0}, ver_in[40] = {0};
        int force = 1;
        if (body && bodylen) {
            cJSON* root = cJSON_ParseWithLength(body, bodylen);
            if (root) {
                const char* uv = js(root, "url");
                const char* vv = js(root, "version");
                cJSON* fv = cJSON_GetObjectItemCaseSensitive(root, "force");
                if (uv && *uv) snprintf(fw_in, sizeof fw_in, "%s", uv);
                if (vv && *vv) snprintf(ver_in, sizeof ver_in, "%s", vv);
                if (cJSON_IsBool(fv)) force = cJSON_IsTrue(fv);
                cJSON_Delete(root);
            }
        }
        char err[200] = {0};
        int rc = firmware_fetch_async_ex(fw_in, ver_in, force, err, sizeof err);
        if (rc < 0) { respond_err(fd, 409, err[0] ? err : "firmware fetch failed"); return; }
        cJSON* o = build_firmware_json(-1);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddBoolToObject(o, "started", rc > 0);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/setup/check") && !strcmp(method, "POST")) {
        int force = 0;
        if (body && bodylen) {
            cJSON* root = cJSON_ParseWithLength(body, bodylen);
            if (root) {
                cJSON* fv = cJSON_GetObjectItemCaseSensitive(root, "force");
                if (cJSON_IsBool(fv)) force = cJSON_IsTrue(fv);
                cJSON_Delete(root);
            }
        }
        int started = kf_check_async(force);
        keys_inv_t inv;
        load_keys_inventory(&inv);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", started >= 0);
        cJSON_AddBoolToObject(o, "started", started > 0);
        cJSON_AddItemToObject(o, "keys", build_keys_json(&inv));
        cJSON_AddItemToObject(o, "firmware", build_firmware_json(-1));
        free_keys_inventory(&inv);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/library/organize") && !strcmp(method, "POST")) {
        int moved = reorganize_eglantine_files();
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddNumberToObject(o, "moved", moved);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/test_capture") && !strcmp(method, "POST")) {
        cJSON* root = cJSON_ParseWithLength(body ? body : "", bodylen);
        if (!root) { respond_err(fd, 400, "bad json"); return; }
        const char* url = js(root, "url");
        const char* fname = js(root, "filename");
        char err[200] = {0};
        int id = create_job(900000, "Test capture", url, "test", "game", fname, NULL, err, sizeof err);
        cJSON_Delete(root);
        if (id < 0) { respond_err(fd, 409, err); return; }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", id);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/job/", 9)) {
        int id = atoi(path + 9);
        const char* sub = strchr(path + 9, '/');
        int opened = sub && !strcmp(sub, "/opened");
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (!j) { pthread_mutex_unlock(&g_jobs_lock); respond_err(fd, 404, "no such job"); return; }
        if (!strcmp(method, "POST") && opened) {
            j->dialog_opened = 1;
            pthread_mutex_unlock(&g_jobs_lock);
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            respond_json(fd, 200, o);
            cJSON_Delete(o);
            return;
        }
        cJSON* o = job_json_locked(j);
        pthread_mutex_unlock(&g_jobs_lock);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strncmp(path, "/api/cancel/", 12)) {
        int id = atoi(path + 12);
        pthread_mutex_lock(&g_jobs_lock);
        job_t* j = job_by_id_locked(id);
        if (j) {
            j->cancel = 1;
            if (j->state == JS_BROWSER) {
                j->state = JS_CANCELLED;
                snprintf(j->message, sizeof j->message, "Cancelled");
            }
        }
        pthread_mutex_unlock(&g_jobs_lock);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", j != NULL);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    if (!strcmp(path, "/api/library")) {
        char chk[12] = {0};
        query_param(query, "check", chk, sizeof chk);
        if (!strcmp(chk, "force") || !strcmp(chk, "2")) kf_check_async(1);
        else if (!strcmp(chk, "1")) kf_check_async(0);
        typedef struct {
            char name[220];
            long long size;
            int dir_upd;
            sw_info_t info;
            int upd_cnt;
            int dlc_cnt;
            int base_matched;
            int wp_id;
            char catalog_title[230];
        } lib_scan_item_t;

        keys_inv_t inv;
        load_keys_inventory(&inv);
        lib_scan_item_t* items = calloc(240, sizeof(lib_scan_item_t));
        int nitems = 0;
        const char* dirs[2] = {EGL_ROMS, EGL_UPD};
        for (int di = 0; di < 2 && items; di++) {
            DIR* d = opendir(dirs[di]);
            if (!d) continue;
            struct dirent* e;
            while ((e = readdir(d)) && nitems < 240) {
                if (e->d_name[0] == '.') continue;
                if (ends_ci(e->d_name, ".part") || ends_ci(e->d_name, ".tmp")) continue;
                char p[600];
                snprintf(p, sizeof p, "%s/%s", dirs[di], e->d_name);
                struct stat st;
                if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                lib_scan_item_t* it = &items[nitems++];
                snprintf(it->name, sizeof it->name, "%s", e->d_name);
                it->size = (long long)st.st_size;
                it->dir_upd = di;
                inspect_switch_file(p, e->d_name, &inv, &it->info);
            }
            closedir(d);
        }

        /* Cross-match base games in roms/ with updates & DLC in updates/. */
        for (int i = 0; i < nitems; i++) {
            if (items[i].dir_upd == 0)
                items[i].wp_id = find_catalog_wp_id(items[i].name, items[i].info.is_nup,
                                                    items[i].catalog_title, sizeof items[i].catalog_title);
        }
        for (int i = 0; i < nitems; i++) {
            if (items[i].dir_upd != 0 || !items[i].info.base_id[0]) continue;
            for (int j = 0; j < nitems; j++) {
                if (items[j].dir_upd != 1 || !items[j].info.base_id[0]) continue;
                /* DLC Title IDs may sit at base+0x1000..base+0x1FFF or share base & ~0xFFF. */
                int same = !strcmp(items[i].info.base_id, items[j].info.base_id);
                if (!same && items[j].info.content_type == SW_DLC && strlen(items[i].info.title_id) == 16 &&
                    strlen(items[j].info.title_id) == 16) {
                    uint64_t b = strtoull(items[i].info.title_id, NULL, 16) & ~0xFFFULL;
                    uint64_t d = strtoull(items[j].info.title_id, NULL, 16) & ~0xFFFULL;
                    if (d >= b && d - b <= 0xF000ULL) same = 1;
                }
                if (same) {
                    items[j].base_matched = 1;
                    if (items[j].wp_id <= 0 && items[i].wp_id > 0) {
                        items[j].wp_id = items[i].wp_id;
                        snprintf(items[j].catalog_title, sizeof items[j].catalog_title, "%s", items[i].catalog_title);
                    }
                    if (items[j].info.content_type == SW_DLC) items[i].dlc_cnt++;
                    else items[i].upd_cnt++;
                }
            }
        }
        for (int i = 0; i < nitems; i++) {
            if (items[i].dir_upd == 1 && items[i].wp_id <= 0)
                items[i].wp_id = find_catalog_wp_id(items[i].name, items[i].info.is_nup,
                                                    items[i].catalog_title, sizeof items[i].catalog_title);
        }

        int fw_ncas = count_firmware_ncas();
        int fw_ok = (fw_ncas >= FW_MIN_NCAS);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddItemToObject(o, "keys", build_keys_json(&inv));
        cJSON_AddItemToObject(o, "firmware", build_firmware_json(fw_ncas));
        cJSON* arr = cJSON_CreateArray();
        for (int i = 0; i < nitems; i++) {
            lib_scan_item_t* it = &items[i];
            const char* ct = "game";
            if (it->info.content_type == SW_UPDATE) ct = "update";
            else if (it->info.content_type == SW_DLC) ct = "dlc";
            else if (it->dir_upd) ct = "update";
            cJSON* f = cJSON_CreateObject();
            cJSON_AddStringToObject(f, "name", it->name);
            cJSON_AddNumberToObject(f, "size", (double)it->size);
            cJSON_AddStringToObject(f, "dir", it->dir_upd ? "updates" : "roms");
            cJSON_AddStringToObject(f, "titleId", it->info.title_id);
            cJSON_AddStringToObject(f, "baseId", it->info.base_id);
            cJSON_AddStringToObject(f, "contentType", ct);
            cJSON_AddNumberToObject(f, "version", (double)it->info.version);
            cJSON_AddBoolToObject(f, "hasTicket", it->info.has_ticket != 0);
            cJSON_AddNumberToObject(f, "keyGen", it->info.key_gen);
            cJSON_AddBoolToObject(f, "keysOk", it->info.keys_ok != 0);
            cJSON_AddStringToObject(f, "keyState", it->info.key_state[0] ? it->info.key_state : "unknown");
            cJSON_AddStringToObject(f, "keyReason", it->info.key_reason);
            cJSON_AddBoolToObject(f, "fwOk", it->info.is_nup || fw_ok);
            cJSON_AddNumberToObject(f, "updatesCount", it->upd_cnt);
            cJSON_AddNumberToObject(f, "dlcCount", it->dlc_cnt);
            cJSON_AddBoolToObject(f, "baseMatched", it->base_matched != 0);
            cJSON_AddNumberToObject(f, "wpId", it->wp_id);
            cJSON_AddStringToObject(f, "catalogTitle", it->catalog_title);
            cJSON_AddItemToArray(arr, f);
            slog("lib entry: [%s] %s tid=%s kg=%d keysOk=%d fwOk=%d wp=%d (%s)",
                 it->dir_upd ? "upd" : "rom", it->name,
                 it->info.title_id[0] ? it->info.title_id : "-",
                 it->info.key_gen, it->info.keys_ok, it->info.is_nup || fw_ok, it->wp_id, it->info.key_reason);
        }
        cJSON_AddItemToObject(o, "files", arr);
        slog("library scan: %d file(s), prodOk=%d maxMk=%d fwOk=%d fwNcas=%d",
             nitems, inv.prod_ok && inv.has_header_key, inv.max_master_key, fw_ok, fw_ncas);
        free(items);
        free_keys_inventory(&inv);
        respond_json(fd, 200, o);
        cJSON_Delete(o);
        return;
    }
    respond_err(fd, 404, "unknown endpoint");
}

/* comparators for catalogue sorting (protected by g_cat_lock) */
game_t* g_sort_games = NULL;
int g_catalog_sort_mode = 0;
int catalog_cmp(const void* pa, const void* pb) {
    int ia = *(const int*)pa, ib = *(const int*)pb;
    game_t* a = &g_sort_games[ia];
    game_t* b = &g_sort_games[ib];
    if (g_catalog_sort_mode == 2) {
        int c = strcmp(b->date, a->date);
        if (c) return c;
    } else {
        int c = strcasecmp(a->title, b->title);
        if (g_catalog_sort_mode == 1) c = -c;
        if (c) return c;
    }
    return strcmp(a->title, b->title);
}

static void* conn_thread(void* arg) {
    int fd = (int)(intptr_t)arg;
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    const size_t buf_cap = 256 * 1024;
    char* buf = malloc(buf_cap + 1);
    if (!buf) { close(fd); return NULL; }
    size_t got = 0;
    /* read headers */
    char* hdr_end = NULL;
    while (got < 64 * 1024) {
        ssize_t n = recv(fd, buf + got, 64 * 1024 - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
        buf[got] = 0;
        hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) { free(buf); close(fd); return NULL; }
    size_t header_len = (size_t)(hdr_end - buf) + 4;
    size_t content_len = 0;
    char* cl = strcasestr(buf, "Content-Length:");
    if (cl && cl < hdr_end) content_len = (size_t)atol(cl + 15);
    if (content_len > 1024 * 1024) content_len = 1024 * 1024;
    while (got < buf_cap && got < header_len + content_len) {
        size_t want = buf_cap - got;
        if (got < header_len + content_len && want > header_len + content_len - got)
            want = header_len + content_len - got;
        ssize_t n = recv(fd, buf + got, want, 0);
        if (n <= 0) break;
        got += (size_t)n;
        buf[got] = 0;
    }
    if (got > buf_cap) got = buf_cap;
    buf[got] = 0;
    char method[16] = {0}, target[2048] = {0};
    sscanf(buf, "%15s %2047s", method, target);
    char* q = strchr(target, '?');
    const char* query = NULL;
    if (q) { *q = 0; query = q + 1; }
    const char* body = (got > header_len) ? buf + header_len : "";
    size_t bodylen = got > header_len ? got - header_len : 0;
    if (bodylen > content_len && content_len > 0) bodylen = content_len;
    handle_api(fd, method, target, query, body, bodylen);
    free(buf);
    close(fd);
    return NULL;
}

/* ------------------------------------------------------------------ main */

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    mkdir_p(DATA_ROOT);
    mkdir_p(COVERS_DIR);
    mkdir_p(POSTS_DIR);
    mkdir_p(DL_DIR);
    mkdir_p(EGL_ROOT);
    mkdir_p(EGL_ROMS);
    mkdir_p(EGL_UPD);
    sweep_download_dir();
    sweep_archive_files(EGL_ROMS);
    sweep_archive_files(EGL_UPD);
    convert_existing_nsz_async();
    reorganize_eglantine_files();
    slog("switchd %s starting", SVC_VERSION);
    refresh_space();
    curl_global_init(CURL_GLOBAL_DEFAULT);
    load_catalog();
    load_library();
    load_pc_resolver();
    ensure_keys_conf();
    keys_fetch_async();
    if (has_encrypted_installed_files() && count_firmware_ncas() < FW_MIN_NCAS) {
        slog("firmware missing for encrypted games; auto-installing %s", FW_DEFAULT_VER);
        firmware_fetch_async();
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { slog("socket failed: %d", errno); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(SVC_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(srv, (struct sockaddr*)&sa, sizeof sa) != 0) {
        slog("bind 127.0.0.1:%d failed: %d (already running?)", SVC_PORT, errno);
        close(srv);
        return 0;
    }
    if (listen(srv, 32) != 0) { slog("listen failed: %d", errno); close(srv); return 1; }
    slog("listening on 127.0.0.1:%d", SVC_PORT);

    pthread_t crawler;
    if (pthread_create(&crawler, NULL, crawl_thread, NULL) != 0) slog("crawl thread failed");
    else pthread_detach(crawler);

    for (int i = 0; i < 6; i++) {
        pthread_t vt;
        if (pthread_create(&vt, NULL, verify_thread_fn, NULL) == 0) pthread_detach(vt);
        else slog("verify thread %d failed", i);
    }

    for (;;) {
        struct sockaddr_in ca;
        socklen_t cl = sizeof ca;
        int cfd = accept(srv, (struct sockaddr*)&ca, &cl);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            usleep(100000);
            continue;
        }
        if (spawn_thread_big(NULL, conn_thread, (void*)(intptr_t)cfd, 1) != 0) close(cfd);
    }
    return 0;
}
