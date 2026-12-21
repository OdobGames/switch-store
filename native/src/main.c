// Switch Store - native PS5 app (PPSA99420)
//
// A console-only storefront for Switch games: the bundled service payload
// (switchd.elf, started through the console's ELF loader) fetches the romslab
// catalogue, covers, download pages and games directly on the console. This
// app is the TV interface: category sidebar, cover grid, game details and
// download progress. Every download is unpacked on the console: games into
// /data/eglantineps5/roms, updates into /data/eglantineps5/updates, and the
// archive is deleted afterwards.
#define _GNU_SOURCE
#include <SDL2/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <dirent.h>
#include <ctype.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <time.h>
#include <errno.h>

#include "ui.h"
#include "net.h"
#include "json.h"
#include "browser_dialog.h"

#define APP_VERSION "2.4.9"
#define SERVICE_BASE "http://127.0.0.1:34279"
#define SERVICE_ELF_1 "/data/homebrew/PPSA99420/switchd.elf"
#define SERVICE_ELF_2 "/data/switchstore/switchd.elf"
#define SERVICE_ELF_3 "/mnt/ext1/homebrew/PPSA99420/switchd.elf"
#define SERVICE_ELF_4 "/mnt/usb0/homebrew/PPSA99420/switchd.elf"
#define CONF_FILE "/data/switchstore.conf"
#define LOG_FILE "/data/eglantineps5/switchstore.log"
#define EGL_ROOT "/data/eglantineps5"
#define EGL_ROMS "/data/eglantineps5/roms"
#define EGL_UPD "/data/eglantineps5/updates"

#define COLS 6
#define VIS_ROWS 2
#define PAGE_SIZE 60
#define MAX_ITEMS_CAP 16384
#define CAT_PAGE_MAX 64
#define MAX_OPTIONS 16
#define COVER_CACHE 96

/* ------------------------------------------------------------------ colors
   Orbit Store-like palette: black layers, white type, tonal fields and
   coloured DualSense face symbols. */
#define C_BG0     0xFF050506u
#define C_BG1     0xFF0C0C10u
#define C_PANEL   0xFF151518u
#define C_PANEL2  0xFF1F1F24u
#define C_LINE    0x24FFFFFFu
#define C_LINE2   0x14FFFFFFu
#define C_TEXT    0xFFFFFFFFu
#define C_TEXT2   0xFFD0D0D0u
#define C_TEXT3   0xFFA1A1A1u
#define C_SOFT    0xFFC7CEDBu
#define C_MUTED   0xFF6C6C76u
#define C_FIELD   0x14FFFFFFu
#define C_FIELD_OPEN 0x24FFFFFFu
#define C_WHITE   0xFFF4F4F4u
#define C_DARK    0xFF080808u
#define C_RED     0xFFE60012u
#define C_RED2    0xFFFF6B7Du
#define C_GREEN   0xFF46D6B0u
#define C_AMBER   0xFFF5C451u
#define C_BLUE    0xFF7FA7FFu
#define C_PURPLE  0xFFE98FD8u

#define HINT_CROSS    C_BLUE
#define HINT_CIRCLE   C_RED2
#define HINT_SQUARE   C_PURPLE
#define HINT_TRIANGLE C_GREEN

/* ------------------------------------------------------------------ types */

typedef struct {
    int id, media;
    char title[230];
    char date[16];
    char fmt[24];
    int ready;
} cat_item_t;

typedef struct {
    char url[1100];
    char label[200];
    char host[40];
    char kind[12];
    char filename[200];
    int mirror;
    int pc;
} option_t;

typedef struct {
    int id, media, installed;
    char title[230], date[16], formats[32], cover[320];
    option_t opts[MAX_OPTIONS];
    int nopts;
    char err[200];
} detail_t;

typedef struct {
    int id;
    char name[64];
    int count;
} category_t;

typedef struct {
    int media;
    void* tex;
    int w, h;
    unsigned int last_used;
} cover_entry_t;

typedef struct {
    int id, wp;
    char title[200];
    char kind[12];
    char host[40];
    char state[24];
    char message[260];
    char error[260];
    char saved[240];
    double got, total, elapsed;
    double prev_got;
    unsigned int prev_ms;
    double speed;
} dl_item_t;

typedef struct {
    char name[200];
    long long size;
    char title_id[20];
    char base_id[20];
    char content_type[12];
    int key_gen;
    int keys_ok;
    char key_state[16];
    char key_reason[64];
    int updates_count;
    int dlc_count;
    int base_matched;
    int fw_ok;
    int wp_id;
    char catalog_title[180];
} egl_entry_t;
static egl_entry_t g_egl_roms[120];
static int g_egl_roms_n;
static egl_entry_t g_egl_upd[120];
static int g_egl_upd_n;

typedef enum {
    J_NONE = 0, J_STATUS, J_CATS, J_CATALOG, J_COVER, J_DETAIL, J_START_DL, J_START_TEST, J_JOB, J_JOBS, J_CANCEL, J_OPENED, J_START_SVC, J_LIBRARY, J_FETCH_KEYS, J_FETCH_FW, J_KF_CHECK
} jkind_t;

typedef struct job {
    int kind;
    /* params */
    int a, b, c;
    char s1[4096], s2[256], s3[300];
    int gen, append, offset;

    /* results */
    volatile int done;
    int ok;
    char err[256];

    /* status */
    int s_catalog, s_crawling, s_cpage, s_cpages, s_ctotal, s_installed;
    int s_verifying, s_vpending, s_cattotal;
    double s_free, s_total;
    char s_cerr[200];
    char s_version[32];

    /* library */
    egl_entry_t* lib_roms;
    int lib_roms_n;
    egl_entry_t* lib_upd;
    int lib_upd_n;
    int k_prod_ok, k_title_ok, k_has_header, k_max_mk, k_title_count, k_fetching;
    int k_cfg, k_upd, k_utd;
    char k_ver[40], k_rver[40], k_status[160];
    int f_ok, f_ncas, f_fetching, f_cfg, f_upd, f_utd, kf_checking;
    double f_got, f_total;
    char f_ver[32], f_rver[40], f_phase[24], f_status[160];

    /* categories */
    category_t c_cats[20];
    int c_n;

    /* catalog */
    int cat_total, cat_n;
    cat_item_t cat_items[CAT_PAGE_MAX];

    /* cover */
    int cover_media;
    unsigned char* cover_buf;
    size_t cover_len;

    /* detail */
    detail_t detail;

    /* start/download job response */
    int new_job_id;

    /* job poll */
    char r_state[24], r_msg[260], r_err[260], r_browser[1200], r_saved[260];
    double r_got, r_total;
    int r_state_code;
    int r_dialog_opened;

    /* jobs list */
    dl_item_t jobs[12];
    int jobs_n;
} job_t;

enum { SCR_CATALOG = 0, SCR_DETAIL = 1, SCR_LIBRARY = 2, SCR_DOWNLOADS = 3 };

typedef struct {
    int screen;
    int online;
    int status_fails;
    char conn_err[200];
    char svc_msg[200];
    unsigned int last_status_try, last_svc_try;

    /* status */
    int catalog_count, crawling, crawl_page, crawl_pages, crawl_total, installed_count;
    int verifying, verify_pending, catalog_total;
    double free_bytes, total_bytes;
    int free_known;

    /* categories */
    category_t cats[20];
    int ncats;
    int cats_loaded;
    int cat_sel; /* index into cats */

    /* catalogue */
    int sort_idx; /* 0 az, 1 za, 2 new */
    int gen, gen_loaded;
    int total, offset, n;
    cat_item_t* items;
    int items_cap;
    int cat_eof;
    int sel, top_row;
    int cat_pending, cat_pending_offset, cat_pending_append;
    char cat_err[200];

    /* search */
    char search_query[96];
    char search_buf[96];
    int search_focus;
    int search_open;
    int osk_row, osk_col;

    /* covers */
    cover_entry_t covers[COVER_CACHE];
    unsigned int cover_tick;
    int cover_pending_media;

    /* detail */
    detail_t d;
    int detail_pending;
    int detail_need;
    int detail_id;
    int detail_return_screen;

    /* active download job */
    int job_id;
    int job_wp;
    char job_state[24];
    char job_msg[260];
    char job_err[260];
    char job_browser[1200];
    char job_saved[240];
    double job_got, job_total;
    double job_speed;
    double job_prev_got;
    unsigned int job_prev_ms;
    unsigned int job_last_poll;
    int job_dialog_attempted;
    int dialog_cancel_sent;
    int dialog_active;
    int dialog_running;
    int dialog_close_requested;
    int dialog_close_attempts;
    unsigned int dialog_opened_ms;
    unsigned int dialog_close_next_ms;
    int dialog_failed;
    int job_post_pending;

    /* options */
    int opt_sel;

    /* library */
    int lib_panel;
    int lib_sel[2];
    int lib_top[2];
    int lib_need;
    int lib_pending;
    int lib_loaded;
    int keys_prod_ok;
    int keys_title_ok;
    int keys_has_header;
    int keys_max_mk;
    int keys_title_count;
    int keys_fetching;
    int keys_cfg, keys_upd, keys_utd;
    char keys_ver[40], keys_rver[40];
    int keys_fetch_need;
    int keys_fetch_force;
    int keys_fetch_pending;
    unsigned int keys_poll_ms;
    char keys_status[160];
    int fw_ok;
    int fw_ncas;
    int fw_fetching;
    int fw_cfg, fw_upd, fw_utd, kf_checking;
    int kf_check_pending, kf_check_need;
    int kf_confirm, kf_confirm_sel; /* 0 none, 1 keys up-to-date modal, 2 fw up-to-date modal */
    int fw_fetch_need;
    int fw_fetch_force;
    int fw_fetch_pending;
    double fw_got;
    double fw_total;
    char fw_ver[32];
    char fw_rver[40];
    char fw_phase[24];
    char fw_status[160];

    /* downloads window (all service jobs) */
    dl_item_t dl[12];
    int ndl;
    int ndl_active;
    int dl_sel;
    int dl_top;
    int dl_hidden_ids[64];
    int dl_nhidden;
    int dl_pending;
    unsigned int dl_last_poll;

    /* autotest */
    char autotest_url[300];
    char autotest_file[140];
    int autotest_started;
    int autotest_mode;

    /* cover/detail for selected */
    unsigned int last_cover_req_ms;
} app_t;

static app_t app;
static job_t* g_job = NULL;
static volatile int g_running = 1;
static int g_catalog_shown = -1; /* total reported by the last loaded catalogue page */

/* ------------------------------------------------------------------ logging */

static SDL_SpinLock g_log_spin = 0;

void logmsg(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    SDL_AtomicLock(&g_log_spin);
    FILE* f = fopen(LOG_FILE, "a");
    if (f) {
        time_t t = time(NULL);
        struct tm* tmv = localtime(&t);
        if (tmv) fprintf(f, "[%02d:%02d:%02d] ", tmv->tm_hour, tmv->tm_min, tmv->tm_sec);
        fputs(line, f);
        fputc('\n', f);
        fclose(f);
    }
    SDL_AtomicUnlock(&g_log_spin);
}

/* ------------------------------------------------------------------ helpers */

static void fmt_bytes(double b, char* out, size_t cap) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int i = 0;
    while (b >= 1024.0 && i < 4) { b /= 1024.0; i++; }
    if (i == 0) snprintf(out, cap, "%.0f %s", b, units[i]);
    else if (b >= 100.0) snprintf(out, cap, "%.0f %s", b, units[i]);
    else snprintf(out, cap, "%.1f %s", b, units[i]);
}

static const char* MONTHS[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
static void pretty_date(const char* iso, char* out, size_t cap) {
    int y = 0, m = 0, d = 0;
    if (iso && sscanf(iso, "%d-%d-%d", &y, &m, &d) == 3 && m >= 1 && m <= 12)
        snprintf(out, cap, "%d %s %d", d, MONTHS[m - 1], y);
    else snprintf(out, cap, "%s", iso ? iso : "");
}

static int str_ends_ci(const char* s, const char* suf) {
    size_t ls = strlen(s), lf = strlen(suf);
    if (ls < lf) return 0;
    return strcasecmp(s + ls - lf, suf) == 0;
}

static void json_escape_str(const char* in, char* out, size_t cap) {
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 8 < cap; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') { out[n++] = '\\'; out[n++] = (char)c; }
        else if (c == '\n') { out[n++] = '\\'; out[n++] = 'n'; }
        else if (c == '\r') { out[n++] = '\\'; out[n++] = 'r'; }
        else if (c == '\t') { out[n++] = '\\'; out[n++] = 't'; }
        else if (c < 0x20) n += (size_t)snprintf(out + n, cap - n, "\\u%04x", c);
        else out[n++] = (char)c;
    }
    out[n] = 0;
}

static void mkdir_p_simple(const char* path) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0777); *p = '/'; }
    }
    mkdir(tmp, 0777);
}

static void load_conf(void) {
    FILE* f = fopen(CONF_FILE, "r");
    if (!f) return;
    char line[400];
    while (fgets(line, sizeof line, f)) {
        char* nl = strpbrk(line, "\r\n");
        if (nl) *nl = 0;
        if (!strncmp(line, "autotest=", 9)) {
            char* sep = strchr(line + 9, '|');
            if (sep) {
                *sep = 0;
                snprintf(app.autotest_url, sizeof app.autotest_url, "%s", line + 9);
                snprintf(app.autotest_file, sizeof app.autotest_file, "%s", sep + 1);
            } else {
                snprintf(app.autotest_url, sizeof app.autotest_url, "%s", line + 9);
            }
        }
    }
    fclose(f);
}

/* read remaining child output after writing all data (elfldr closes its side) */
static void drain_socket(int fd) {
    char tmp[256];
    struct timeval tv = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (recv(fd, tmp, sizeof tmp, 0) > 0) {
    }
}

static __attribute__((noinline)) int stream_file_to_loader(const char* path, char* err, size_t errcap) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { snprintf(err, errcap, "socket failed"); return -1; }
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(9021);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&sa, sizeof sa) != 0) {
        snprintf(err, errcap, "no ELF loader on port 9021 (jailbreak elfldr not running?)");
        close(fd);
        return -1;
    }
    FILE* f = fopen(path, "rb");
    if (!f) { snprintf(err, errcap, "service file missing: %s", path); close(fd); return -1; }
    char* buf = malloc(65536);
    if (!buf) { fclose(f); close(fd); snprintf(err, errcap, "out of memory"); return -1; }
    size_t n;
    int bad = 0;
    while ((n = fread(buf, 1, 65536, f)) > 0) {
        size_t off = 0;
        while (off < n) {
            ssize_t w = send(fd, buf + off, n - off, 0);
            if (w <= 0) { bad = 1; break; }
            off += (size_t)w;
        }
        if (bad) break;
    }
    free(buf);
    fclose(f);
    if (bad) { snprintf(err, errcap, "ELF loader stopped taking the service"); close(fd); return -1; }
    shutdown(fd, SHUT_WR);
    drain_socket(fd);
    close(fd);
    return 0;
}

static const char* job_state_of(int code) {
    switch (code) {
        case 1: return "browser";
        case 3: return "downloading";
        case 4: return "extracting";
        case 5: return "done";
        case 6: return "failed";
        case 7: return "cancelled";
        default: return "idle";
    }
}
static int state_code(const char* s) {
    if (!s) return 0;
    if (!strcmp(s, "browser")) return 1;
    if (!strcmp(s, "downloading")) return 3;
    if (!strcmp(s, "extracting")) return 4;
    if (!strcmp(s, "done")) return 5;
    if (!strcmp(s, "failed")) return 6;
    if (!strcmp(s, "cancelled")) return 7;
    return 0;
}
static int job_terminal(const char* s) {
    return !strcmp(s, "done") || !strcmp(s, "failed") || !strcmp(s, "cancelled");
}
static int job_active_now(void) { return app.job_id > 0 && app.job_state[0] && !job_terminal(app.job_state); }

/* ------------------------------------------------------------------ cover cache */

static cover_entry_t* cover_find(int media) {
    for (int i = 0; i < COVER_CACHE; i++)
        if (app.covers[i].tex && app.covers[i].media == media) {
            app.covers[i].last_used = ++app.cover_tick;
            return &app.covers[i];
        }
    return NULL;
}

static void cover_put(int media, void* tex, int w, int h) {
    int slot = -1, oldest = 0;
    unsigned int oldest_used = 0xFFFFFFFFu;
    for (int i = 0; i < COVER_CACHE; i++) {
        if (!app.covers[i].tex) { slot = i; break; }
        if (app.covers[i].last_used < oldest_used) { oldest_used = app.covers[i].last_used; oldest = i; }
    }
    if (slot < 0) {
        slot = oldest;
        if (app.covers[slot].tex) ui_img_free(app.covers[slot].tex);
    }
    app.covers[slot].media = media;
    app.covers[slot].tex = tex;
    app.covers[slot].w = w;
    app.covers[slot].h = h;
    app.covers[slot].last_used = ++app.cover_tick;
}

static void cover_clear_all(void) {
    for (int i = 0; i < COVER_CACHE; i++) {
        if (app.covers[i].tex) ui_img_free(app.covers[i].tex);
        app.covers[i].tex = NULL;
        app.covers[i].media = 0;
    }
}

/* ------------------------------------------------------------------ workers */

static void url_encode_query(const char* in, char* out, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && n + 4 < cap; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out[n++] = (char)c;
        } else {
            out[n++] = '%';
            out[n++] = hex[(c >> 4) & 0xF];
            out[n++] = hex[c & 0xF];
        }
    }
    out[n] = 0;
}

static int ensure_items_cap(int need) {
    if (need <= app.items_cap) return 1;
    if (need > MAX_ITEMS_CAP) need = MAX_ITEMS_CAP;
    int cap = app.items_cap > 0 ? app.items_cap : 256;
    while (cap < need && cap < MAX_ITEMS_CAP) cap *= 2;
    if (cap > MAX_ITEMS_CAP) cap = MAX_ITEMS_CAP;
    cat_item_t* next = realloc(app.items, sizeof(cat_item_t) * (size_t)cap);
    if (!next) return 0;
    app.items = next;
    app.items_cap = cap;
    return 1;
}

static int start_job(job_t* j);

static int thread_main(void* arg) {
    job_t* j = (job_t*)arg;
    char url[1800], err[256] = {0};
    http_resp r;

    if (j->kind == J_STATUS) {
        snprintf(url, sizeof url, "%s/api/status", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "service HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad status JSON");
            else {
                j->s_catalog = jint(jget(root, "catalog"), 0);
                j->s_crawling = jbool(jget(root, "crawling"), 0);
                j->s_cpage = jint(jget(root, "crawlPage"), 0);
                j->s_cpages = jint(jget(root, "crawlPages"), 0);
                j->s_ctotal = jint(jget(root, "crawlTotal"), 0);
                j->s_installed = jint(jget(root, "installed"), 0);
                j->s_verifying = jbool(jget(root, "verifying"), 0);
                j->s_vpending = jint(jget(root, "verifyPending"), 0);
                j->s_cattotal = jint(jget(root, "catalogTotal"), 0);
                j->s_free = jnum(jget(root, "freeBytes"), 0);
                j->s_total = jnum(jget(root, "totalBytes"), 0);
                snprintf(j->s_cerr, sizeof j->s_cerr, "%s", jstr(jget(root, "crawlError"), ""));
                snprintf(j->s_version, sizeof j->s_version, "%s", jstr(jget(root, "version"), ""));
                json_free(root);
                static int svc_upgrade_tried = 0;
                if (!svc_upgrade_tried && j->s_version[0] && strcmp(j->s_version, APP_VERSION) != 0) {
                    svc_upgrade_tried = 1;
                    logmsg("service version %s != %s, requesting shutdown to reload switchd.elf",
                           j->s_version, APP_VERSION);
                    http_resp sr;
                    if (http_request("GET", SERVICE_BASE "/api/shutdown", NULL, NULL, &sr, err, sizeof err) == 0)
                        http_resp_free(&sr);
                    SDL_Delay(600);
                    snprintf(j->err, sizeof j->err, "restarting service %s -> %s", j->s_version, APP_VERSION);
                } else {
                    j->ok = 1;
                }
            }
        }
    } else if (j->kind == J_CATS) {
        snprintf(url, sizeof url, "%s/api/categories", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad categories JSON");
            else {
                jval* items = jget(root, "items");
                int n = jlen(items);
                j->c_n = 0;
                for (int i = 0; i < n && j->c_n < 20; i++) {
                    jval* it = jat(items, i);
                    category_t* c = &j->c_cats[j->c_n];
                    c->id = jint(jget(it, "id"), 0);
                    snprintf(c->name, sizeof c->name, "%s", jstr(jget(it, "name"), "?"));
                    c->count = jint(jget(it, "count"), 0);
                    j->c_n++;
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_CATALOG) {
        const char* sorts[] = {"az", "za", "new"};
        if (j->s2[0]) {
            char enc[320];
            url_encode_query(j->s2, enc, sizeof enc);
            snprintf(url, sizeof url, "%s/api/catalog?cat=%d&sort=%s&offset=%d&limit=%d&q=%s",
                     SERVICE_BASE, j->a, sorts[j->b % 3], j->offset, PAGE_SIZE, enc);
        } else {
            snprintf(url, sizeof url, "%s/api/catalog?cat=%d&sort=%s&offset=%d&limit=%d",
                     SERVICE_BASE, j->a, sorts[j->b % 3], j->offset, PAGE_SIZE);
        }
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad catalog JSON");
            else {
                j->cat_total = jint(jget(root, "total"), 0);
                jval* items = jget(root, "items");
                int n = jlen(items);
                if (n > CAT_PAGE_MAX) n = CAT_PAGE_MAX;
                for (int i = 0; i < n; i++) {
                    jval* it = jat(items, i);
                    cat_item_t* c = &j->cat_items[i];
                    memset(c, 0, sizeof *c);
                    c->id = jint(jget(it, "id"), 0);
                    c->media = jint(jget(it, "media"), 0);
                    snprintf(c->title, sizeof c->title, "%s", jstr(jget(it, "title"), ""));
                    snprintf(c->date, sizeof c->date, "%.10s", jstr(jget(it, "date"), ""));
                    snprintf(c->fmt, sizeof c->fmt, "%s", jstr(jget(it, "fmt"), "NSP"));
                    c->ready = jbool(jget(it, "ready"), 0);
                }
                j->cat_n = n;
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_COVER) {
        snprintf(url, sizeof url, "%s/api/cover/%d", SERVICE_BASE, j->a);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body || r.len < 64) { snprintf(j->err, sizeof j->err, "cover HTTP %d", r.status); http_resp_free(&r); }
        else {
            j->cover_media = j->a;
            j->cover_buf = (unsigned char*)r.body;
            j->cover_len = r.len;
            r.body = NULL;
            j->ok = 1;
        }
    } else if (j->kind == J_DETAIL) {
        snprintf(url, sizeof url, "%s/api/game/%d", SERVICE_BASE, j->a);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad detail JSON");
            else {
                detail_t* d = &j->detail;
                memset(d, 0, sizeof *d);
                d->id = jint(jget(root, "id"), j->a);
                d->media = jint(jget(root, "media"), 0);
                d->installed = jbool(jget(root, "installed"), 0);
                snprintf(d->title, sizeof d->title, "%s", jstr(jget(root, "title"), ""));
                snprintf(d->date, sizeof d->date, "%.10s", jstr(jget(root, "date"), ""));
                snprintf(d->formats, sizeof d->formats, "%s", jstr(jget(root, "formats"), "NSP"));
                snprintf(d->cover, sizeof d->cover, "%s", jstr(jget(root, "cover"), ""));
                jval* opts = jget(root, "options");
                int n = jlen(opts);
                for (int i = 0; i < n && d->nopts < MAX_OPTIONS; i++) {
                    jval* o = jat(opts, i);
                    option_t* op = &d->opts[d->nopts++];
                    memset(op, 0, sizeof *op);
                    snprintf(op->url, sizeof op->url, "%s", jstr(jget(o, "url"), ""));
                    snprintf(op->label, sizeof op->label, "%s", jstr(jget(o, "label"), "Download"));
                    snprintf(op->host, sizeof op->host, "%s", jstr(jget(o, "host"), ""));
                    snprintf(op->kind, sizeof op->kind, "%s", jstr(jget(o, "kind"), "game"));
                    snprintf(op->filename, sizeof op->filename, "%s", jstr(jget(o, "filename"), ""));
                    op->mirror = jbool(jget(o, "mirror"), 0);
                    op->pc = jbool(jget(o, "pc"), 0);
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_START_DL || j->kind == J_START_TEST) {
        snprintf(url, sizeof url, "%s/api/%s", SERVICE_BASE, j->kind == J_START_DL ? "download" : "test_capture");
        if (http_request("POST", url, NULL, j->s1, &r, err, sizeof err) != 0) {
            snprintf(j->err, sizeof j->err, "%s", err);
        } else if (r.status != 200 || !r.body) {
            if (r.body) {
                jval* root = json_parse(r.body);
                snprintf(j->err, sizeof j->err, "%s", root ? jstr(jget(root, "error"), "service refused the download") : "service refused the download");
                if (root) json_free(root);
            } else snprintf(j->err, sizeof j->err, "HTTP %d", r.status);
            http_resp_free(&r);
        } else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad start JSON");
            else {
                j->new_job_id = jint(jget(root, "id"), 0);
                json_free(root);
                j->ok = j->new_job_id > 0;
                if (!j->ok) snprintf(j->err, sizeof j->err, "service returned no job id");
            }
        }
    } else if (j->kind == J_JOB) {
        snprintf(url, sizeof url, "%s/api/job/%d", SERVICE_BASE, j->a);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad job JSON");
            else {
                snprintf(j->r_state, sizeof j->r_state, "%s", jstr(jget(root, "state"), "idle"));
                snprintf(j->r_msg, sizeof j->r_msg, "%s", jstr(jget(root, "message"), ""));
                snprintf(j->r_err, sizeof j->r_err, "%s", jstr(jget(root, "error"), ""));
                snprintf(j->r_browser, sizeof j->r_browser, "%s", jstr(jget(root, "browserUrl"), ""));
                snprintf(j->r_saved, sizeof j->r_saved, "%s", jstr(jget(root, "savedName"), ""));
                j->r_got = jnum(jget(root, "got"), 0);
                j->r_total = jnum(jget(root, "total"), 0);
                j->r_dialog_opened = jbool(jget(root, "dialogOpened"), 0);
                j->r_state_code = 0;
                if (!strcmp(j->r_state, "browser")) j->r_state_code = 1;
                else if (!strcmp(j->r_state, "downloading")) j->r_state_code = 3;
                else if (!strcmp(j->r_state, "extracting")) j->r_state_code = 4;
                else if (!strcmp(j->r_state, "done")) j->r_state_code = 5;
                else if (!strcmp(j->r_state, "failed")) j->r_state_code = 6;
                else if (!strcmp(j->r_state, "cancelled")) j->r_state_code = 7;
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_JOBS) {
        snprintf(url, sizeof url, "%s/api/jobs", SERVICE_BASE);
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad jobs JSON");
            else {
                jval* arr = jget(root, "jobs");
                int n = jlen(arr);
                j->jobs_n = 0;
                for (int i = 0; i < n && j->jobs_n < 12; i++) {
                    jval* it = jat(arr, i);
                    dl_item_t* d = &j->jobs[j->jobs_n++];
                    memset(d, 0, sizeof *d);
                    d->id = jint(jget(it, "id"), 0);
                    d->wp = jint(jget(it, "wpId"), 0);
                    snprintf(d->title, sizeof d->title, "%s", jstr(jget(it, "title"), ""));
                    snprintf(d->kind, sizeof d->kind, "%s", jstr(jget(it, "kind"), "game"));
                    snprintf(d->host, sizeof d->host, "%s", jstr(jget(it, "host"), ""));
                    snprintf(d->state, sizeof d->state, "%s", jstr(jget(it, "state"), "idle"));
                    snprintf(d->message, sizeof d->message, "%s", jstr(jget(it, "message"), ""));
                    snprintf(d->error, sizeof d->error, "%s", jstr(jget(it, "error"), ""));
                    snprintf(d->saved, sizeof d->saved, "%s", jstr(jget(it, "savedName"), ""));
                    d->got = jnum(jget(it, "got"), 0);
                    d->total = jnum(jget(it, "total"), 0);
                    d->elapsed = jnum(jget(it, "elapsedMs"), 0);
                }
                json_free(root);
                j->ok = 1;
            }
        }
    } else if (j->kind == J_OPENED) {
        snprintf(url, sizeof url, "%s/api/job/%d/opened", SERVICE_BASE, j->a);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else { http_resp_free(&r); j->ok = 1; }
    } else if (j->kind == J_CANCEL) {
        snprintf(url, sizeof url, "%s/api/cancel/%d", SERVICE_BASE, j->a);
        if (http_request("POST", url, NULL, "{}", &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else { http_resp_free(&r); j->ok = 1; }
    } else if (j->kind == J_LIBRARY) {
        snprintf(url, sizeof url, "%s/api/library%s", SERVICE_BASE,
                 j->a == 2 ? "?check=force" : (j->a == 1 ? "?check=1" : ""));
        if (http_request("GET", url, NULL, NULL, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else {
            jval* root = json_parse(r.body);
            http_resp_free(&r);
            if (!root) snprintf(j->err, sizeof j->err, "bad library JSON");
            else {
                jval* ks = jget(root, "keys");
                j->k_max_mk = -1;
                if (ks) {
                    j->k_prod_ok = jbool(jget(ks, "prodOk"), 0);
                    j->k_title_ok = jbool(jget(ks, "titleOk"), 0);
                    j->k_has_header = jbool(jget(ks, "hasHeaderKey"), 0);
                    j->k_max_mk = jint(jget(ks, "maxMasterKey"), -1);
                    j->k_title_count = jint(jget(ks, "titleKeyCount"), 0);
                    j->k_cfg = jbool(jget(ks, "configured"), 0);
                    j->k_upd = jbool(jget(ks, "updateAvailable"), 0);
                    j->k_utd = jbool(jget(ks, "upToDate"), 0);
                    if (jbool(jget(ks, "checking"), 0)) j->kf_checking = 1;
                    snprintf(j->k_ver, sizeof j->k_ver, "%s", jstr(jget(ks, "version"), ""));
                    snprintf(j->k_rver, sizeof j->k_rver, "%s", jstr(jget(ks, "remoteVersion"), ""));
                    j->k_fetching = jbool(jget(ks, "fetching"), 0);
                    snprintf(j->k_status, sizeof j->k_status, "%s", jstr(jget(ks, "status"), ""));
                }
                jval* fw = jget(root, "firmware");
                if (fw) {
                    j->f_ok = jbool(jget(fw, "ok"), 0);
                    j->f_ncas = jint(jget(fw, "ncaCount"), 0);
                    j->f_cfg = jbool(jget(fw, "configured"), 0);
                    j->f_upd = jbool(jget(fw, "updateAvailable"), 0);
                    j->f_utd = jbool(jget(fw, "upToDate"), 0);
                    if (jbool(jget(fw, "checking"), 0)) j->kf_checking = 1;
                    j->f_fetching = jbool(jget(fw, "fetching"), 0);
                    j->f_got = jnum(jget(fw, "got"), 0);
                    j->f_total = jnum(jget(fw, "total"), 0);
                    snprintf(j->f_ver, sizeof j->f_ver, "%s", jstr(jget(fw, "version"), ""));
                    snprintf(j->f_rver, sizeof j->f_rver, "%s", jstr(jget(fw, "remoteVersion"), ""));
                    snprintf(j->f_phase, sizeof j->f_phase, "%s", jstr(jget(fw, "phase"), ""));
                    snprintf(j->f_status, sizeof j->f_status, "%s", jstr(jget(fw, "status"), ""));
                }
                j->lib_roms = calloc(120, sizeof(egl_entry_t));
                j->lib_upd = calloc(120, sizeof(egl_entry_t));
                if (j->lib_roms && j->lib_upd) {
                    jval* files = jget(root, "files");
                    int n = jlen(files);
                    for (int i = 0; i < n; i++) {
                        jval* it = jat(files, i);
                        const char* name = jstr(jget(it, "name"), "");
                        const char* dir = jstr(jget(it, "dir"), "roms");
                        long long sz = (long long)jnum(jget(it, "size"), 0);
                        if (!name[0]) continue;
                        egl_entry_t* dst = NULL;
                        if (!strcmp(dir, "updates")) {
                            if (j->lib_upd_n < 120) dst = &j->lib_upd[j->lib_upd_n++];
                        } else {
                            if (j->lib_roms_n < 120) dst = &j->lib_roms[j->lib_roms_n++];
                        }
                        if (!dst) continue;
                        memset(dst, 0, sizeof *dst);
                        snprintf(dst->name, sizeof dst->name, "%s", name);
                        dst->size = sz;
                        snprintf(dst->title_id, sizeof dst->title_id, "%s", jstr(jget(it, "titleId"), ""));
                        snprintf(dst->base_id, sizeof dst->base_id, "%s", jstr(jget(it, "baseId"), ""));
                        snprintf(dst->content_type, sizeof dst->content_type, "%s", jstr(jget(it, "contentType"), ""));
                        dst->key_gen = jint(jget(it, "keyGen"), -1);
                        dst->keys_ok = jbool(jget(it, "keysOk"), 0);
                        snprintf(dst->key_state, sizeof dst->key_state, "%s", jstr(jget(it, "keyState"), ""));
                        snprintf(dst->key_reason, sizeof dst->key_reason, "%s", jstr(jget(it, "keyReason"), ""));
                        dst->updates_count = jint(jget(it, "updatesCount"), 0);
                        dst->dlc_count = jint(jget(it, "dlcCount"), 0);
                        dst->base_matched = jbool(jget(it, "baseMatched"), 0);
                        dst->fw_ok = jbool(jget(it, "fwOk"), 1);
                        dst->wp_id = jint(jget(it, "wpId"), 0);
                        snprintf(dst->catalog_title, sizeof dst->catalog_title, "%s", jstr(jget(it, "catalogTitle"), ""));
                    }
                    for (int i = 1; i < j->lib_roms_n; i++) {
                        egl_entry_t key = j->lib_roms[i];
                        int k = i - 1;
                        while (k >= 0 && strcasecmp(j->lib_roms[k].name, key.name) > 0) { j->lib_roms[k + 1] = j->lib_roms[k]; k--; }
                        j->lib_roms[k + 1] = key;
                    }
                    for (int i = 1; i < j->lib_upd_n; i++) {
                        egl_entry_t key = j->lib_upd[i];
                        int k = i - 1;
                        while (k >= 0 && strcasecmp(j->lib_upd[k].name, key.name) > 0) { j->lib_upd[k + 1] = j->lib_upd[k]; k--; }
                        j->lib_upd[k + 1] = key;
                    }
                    j->ok = 1;
                } else {
                    snprintf(j->err, sizeof j->err, "out of memory");
                }
                json_free(root);
            }
        }
    } else if (j->kind == J_FETCH_KEYS) {
        snprintf(url, sizeof url, "%s/api/keys/fetch", SERVICE_BASE);
        const char* body = j->a ? "{\"force\":true}" : "{\"force\":false}";
        if (http_request("POST", url, NULL, body, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else { http_resp_free(&r); j->ok = 1; }
    } else if (j->kind == J_FETCH_FW) {
        snprintf(url, sizeof url, "%s/api/firmware/fetch", SERVICE_BASE);
        const char* body = j->a ? "{\"force\":true}" : "{\"force\":false}";
        if (http_request("POST", url, NULL, body, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else { http_resp_free(&r); j->ok = 1; }
    } else if (j->kind == J_KF_CHECK) {
        snprintf(url, sizeof url, "%s/api/setup/check", SERVICE_BASE);
        const char* body = j->a ? "{\"force\":true}" : "{}";
        if (http_request("POST", url, NULL, body, &r, err, sizeof err) != 0) snprintf(j->err, sizeof j->err, "%s", err);
        else if (r.status != 200 || !r.body) { snprintf(j->err, sizeof j->err, "HTTP %d", r.status); http_resp_free(&r); }
        else { http_resp_free(&r); j->ok = 1; }
    } else if (j->kind == J_START_SVC) {
        char e[200] = {0};
        const char* paths[4] = {SERVICE_ELF_1, SERVICE_ELF_2, SERVICE_ELF_3, SERVICE_ELF_4};
        int rc = -1;
        for (int i = 0; i < 4 && rc != 0; i++) {
            struct stat st;
            if (stat(paths[i], &st) != 0 || st.st_size < 1000) continue;
            rc = stream_file_to_loader(paths[i], e, sizeof e);
            if (rc == 0) snprintf(j->s1, sizeof j->s1, "%s", paths[i]);
        }
        if (rc == 0) {
            j->ok = 1;
            /* give elfldr a moment to spawn and bind the service port */
            SDL_Delay(1200);
        } else {
            snprintf(j->err, sizeof j->err, "%s", e[0] ? e : "could not start the service");
        }
    }
    __sync_synchronize();
    j->done = 1;
    return 0;
}

static int start_job(job_t* j) {
    if (g_job) { free(j); return 0; }
    j->done = 0;
    g_job = j;
    SDL_Thread* th = SDL_CreateThreadWithStackSize(thread_main, "job", 512 * 1024, j);
    if (!th) { logmsg("SDL_CreateThread failed"); g_job = NULL; free(j); return 0; }
    /* Threads are joinable by default; without detaching, every request leaks
       a thread handle and after enough requests SDL_CreateThread fails for
       good (the app froze after a few minutes of catalogue/cover requests). */
    SDL_DetachThread(th);
    return 1;
}

/* ------------------------------------------------------------------ input */

enum {
    PB_A = 0, PB_B, PB_X, PB_Y,
    PB_UP, PB_DOWN, PB_LEFT, PB_RIGHT,
    PB_L1, PB_R1, PB_L2, PB_R2, PB_START,
    PB_L3, PB_R3, PB_TOUCHPAD,
    PB_COUNT
};

static SDL_GameController* g_pad = NULL;
static int g_prev[PB_COUNT];
static Uint32 g_hold_start[PB_COUNT];
static Uint32 g_last_rep[PB_COUNT];
static int g_hits[PB_COUNT];

static int pad_raw(int b) {
    if (!g_pad) return 0;
    switch (b) {
        case PB_A: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_A);
        case PB_B: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_B);
        case PB_X: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_X);
        case PB_Y: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_Y);
        case PB_UP: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_UP);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY) < -14000;
            return d || a;
        }
        case PB_DOWN: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTY) > 14000;
            return d || a;
        }
        case PB_LEFT: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX) < -14000;
            return d || a;
        }
        case PB_RIGHT: {
            int d = SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
            int a = SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_LEFTX) > 14000;
            return d || a;
        }
        case PB_L1: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
        case PB_R1: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
        case PB_L2: return SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8000;
        case PB_R2: return SDL_GameControllerGetAxis(g_pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8000;
        case PB_START: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_START);
        case PB_L3: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_LEFTSTICK);
        case PB_R3: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_RIGHTSTICK);
        case PB_TOUCHPAD: return SDL_GameControllerGetButton(g_pad, SDL_CONTROLLER_BUTTON_TOUCHPAD);
    }
    return 0;
}

static void pad_open(void) {
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; i++) {
        if (!g_pad && SDL_IsGameController(i)) g_pad = SDL_GameControllerOpen(i);
    }
    if (g_pad) logmsg("pad opened: %s", SDL_GameControllerName(g_pad));
    else logmsg("no game controller opened");
}

static void input_update(Uint32 now) {
    SDL_GameControllerUpdate();
    for (int b = 0; b < PB_COUNT; b++) {
        int v = pad_raw(b);
        if (v && !g_prev[b]) {
            g_hits[b] = 1;
            g_hold_start[b] = now;
            g_last_rep[b] = now;
        } else if (v && g_prev[b] && (b == PB_UP || b == PB_DOWN || b == PB_LEFT || b == PB_RIGHT)) {
            if (now - g_hold_start[b] > 420 && now - g_last_rep[b] > 105) {
                g_hits[b] = 1;
                g_last_rep[b] = now;
            }
        }
        g_prev[b] = v;
    }
}

static void pump_events(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) g_running = 0;
        if (e.type == SDL_CONTROLLERDEVICEADDED && !g_pad) g_pad = SDL_GameControllerOpen(e.cdevice.which);
        if (e.type == SDL_CONTROLLERDEVICEREMOVED && g_pad) { SDL_GameControllerClose(g_pad); g_pad = NULL; }
        if (e.type == SDL_KEYDOWN && !e.key.repeat) {
            if (app.search_open) {
                SDL_Keycode sym = e.key.keysym.sym;
                if (sym == SDLK_RETURN) { g_hits[PB_START] = 1; continue; }
                if (sym == SDLK_ESCAPE) { g_hits[PB_B] = 1; continue; }
                if (sym == SDLK_BACKSPACE) { g_hits[PB_X] = 1; continue; }
                if (sym >= 32 && sym <= 126) {
                    size_t len = strlen(app.search_buf);
                    if (len + 1 < sizeof app.search_buf) {
                        app.search_buf[len] = (char)sym;
                        app.search_buf[len + 1] = 0;
                    }
                    continue;
                }
            }
            switch (e.key.keysym.sym) {
                case SDLK_UP: g_hits[PB_UP] = 1; break;
                case SDLK_DOWN: g_hits[PB_DOWN] = 1; break;
                case SDLK_LEFT: g_hits[PB_LEFT] = 1; break;
                case SDLK_RIGHT: g_hits[PB_RIGHT] = 1; break;
                case SDLK_RETURN: g_hits[PB_A] = 1; break;
                case SDLK_BACKSPACE:
                case SDLK_ESCAPE: g_hits[PB_B] = 1; break;
                case SDLK_x: g_hits[PB_X] = 1; break;
                case SDLK_y: g_hits[PB_Y] = 1; break;
                case SDLK_q: g_hits[PB_L1] = 1; break;
                case SDLK_e: g_hits[PB_R1] = 1; break;
                case SDLK_TAB: g_hits[PB_START] = 1; break;
                case SDLK_SLASH:
                case SDLK_f: g_hits[PB_R3] = 1; break;
            }
        }
    }
}

/* ------------------------------------------------------------------ requests */

static void trigger_catalog_reload(void) {
    app.gen++;
    app.n = 0;
    app.total = 0;
    app.offset = 0;
    app.cat_eof = 0;
    app.sel = 0;
    app.top_row = 0;
    app.cat_err[0] = 0;
    app.gen_loaded = 0;
}

static void request_status(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_STATUS;
    app.last_status_try = SDL_GetTicks();
    start_job(j);
}

static void request_categories(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_CATS;
    start_job(j);
}

static void request_catalog(int offset, int append) {
    if (!app.online || app.cat_pending || g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_CATALOG;
    j->gen = app.gen;
    j->a = (app.cat_sel >= 0 && app.cat_sel < app.ncats) ? app.cats[app.cat_sel].id : 0;
    j->b = app.sort_idx;
    j->offset = offset;
    j->append = append;
    snprintf(j->s2, sizeof j->s2, "%s", app.search_query);
    app.cat_pending = 1;
    app.cat_pending_offset = offset;
    app.cat_pending_append = append;
    if (!start_job(j)) app.cat_pending = 0;
}

static void request_cover(int media) {
    if (g_job || media <= 0 || app.cover_pending_media) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_COVER;
    j->a = media;
    app.cover_pending_media = media;
    if (!start_job(j)) app.cover_pending_media = 0;
}

static void request_detail(int wp_id) {
    if (wp_id <= 0) return;
    if (g_job || app.detail_pending) { app.detail_need = wp_id; return; }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_DETAIL;
    j->a = wp_id;
    app.detail_pending = wp_id;
    app.detail_need = 0;
    if (!start_job(j)) { app.detail_pending = 0; app.detail_need = wp_id; }
}

static void send_start_download(void) {
    if (g_job || app.job_post_pending) return;
    detail_t* d = &app.d;
    int wp = app.autotest_mode ? 900000 : d->id;
    if (!app.autotest_mode) {
        if (app.opt_sel < 0 || app.opt_sel >= d->nopts) return;
    }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    /* Build request body into s1, then add a dedicated flag via kind. We use a small
       trick: J_START_DL handler reads the body from s1 verbatim. */
    char e_url[1300], e_title[320], e_host[80], e_kind[40], e_fn[300], body[8192];
    if (app.autotest_mode) {
        json_escape_str(app.autotest_url, e_url, sizeof e_url);
        snprintf(e_title, sizeof e_title, "Capture Test");
        snprintf(e_host, sizeof e_host, "test");
        snprintf(e_kind, sizeof e_kind, "game");
        e_fn[0] = 0;
        j->kind = J_START_TEST;
        if (app.autotest_file[0]) {
            char e_fn2[180];
            json_escape_str(app.autotest_file, e_fn2, sizeof e_fn2);
            snprintf(j->s1, sizeof j->s1, "{\"url\":\"%s\",\"filename\":\"%s\"}", e_url, e_fn2);
        } else {
            snprintf(j->s1, sizeof j->s1, "{\"url\":\"%s\"}", e_url);
        }
    } else {
        option_t* o = &d->opts[app.opt_sel];
        if (!o->url[0]) return;
        json_escape_str(o->url, e_url, sizeof e_url);
        json_escape_str(d->title, e_title, sizeof e_title);
        json_escape_str(o->host, e_host, sizeof e_host);
        json_escape_str(o->kind, e_kind, sizeof e_kind);
        json_escape_str(o->filename, e_fn, sizeof e_fn);
        /* Fallbacks: up to 3 other options of the same kind. The service tries
           them in order when the picked link fails to resolve, so one dead
           mirror no longer kills the download. */
        char altbuf[3200];
        size_t alen = 0;
        int nalt = 0;
        alen += (size_t)snprintf(altbuf, sizeof altbuf, "[");
        for (int i = 0; i < d->nopts && nalt < 3; i++) {
            if (i == app.opt_sel) continue;
            option_t* f = &d->opts[i];
            if (!f->url[0] || strcmp(f->kind, o->kind)) continue;
            char eu[1300], eh[80];
            json_escape_str(f->url, eu, sizeof eu);
            json_escape_str(f->host, eh, sizeof eh);
            int w = snprintf(altbuf + alen, sizeof altbuf - alen, "%s{\"url\":\"%s\",\"host\":\"%s\"}",
                             nalt ? "," : "", eu, eh);
            if (w <= 0 || (size_t)w >= sizeof altbuf - alen) break;
            alen += (size_t)w;
            nalt++;
        }
        if (nalt) alen += (size_t)snprintf(altbuf + alen, sizeof altbuf - alen, "]");
        else altbuf[0] = 0;
        if (nalt)
            snprintf(body, sizeof body,
                     "{\"wpId\":%d,\"title\":\"%s\",\"url\":\"%s\",\"host\":\"%s\",\"kind\":\"%s\",\"filename\":\"%s\",\"alt\":%s}",
                     wp, e_title, e_url, e_host, e_kind, e_fn, altbuf);
        else
            snprintf(body, sizeof body,
                     "{\"wpId\":%d,\"title\":\"%s\",\"url\":\"%s\",\"host\":\"%s\",\"kind\":\"%s\",\"filename\":\"%s\"}",
                     wp, e_title, e_url, e_host, e_kind, e_fn);
        j->kind = J_START_DL;
        snprintf(j->s1, sizeof j->s1, "%s", body);
    }
    app.job_post_pending = 1;
    if (!start_job(j)) app.job_post_pending = 0;
}

static void request_job_poll(void) {
    if (g_job || app.job_id <= 0) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_JOB;
    j->a = app.job_id;
    start_job(j);
}

static void request_cancel_job_id(int job_id) {
    if (job_id <= 0 || g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_CANCEL;
    j->a = job_id;
    start_job(j);
}

static void request_cancel_job(void) {
    request_cancel_job_id(app.job_id);
}

static int dl_is_hidden(int id) {
    for (int i = 0; i < app.dl_nhidden; i++)
        if (app.dl_hidden_ids[i] == id) return 1;
    return 0;
}

static void dl_hide_id(int id) {
    if (id <= 0 || dl_is_hidden(id)) return;
    if (app.dl_nhidden < 64) {
        app.dl_hidden_ids[app.dl_nhidden++] = id;
    } else {
        memmove(app.dl_hidden_ids, app.dl_hidden_ids + 1, sizeof(int) * 63);
        app.dl_hidden_ids[63] = id;
    }
}

static void request_opened(int job_id) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_OPENED;
    j->a = job_id;
    start_job(j);
}

static void request_jobs(void) {
    if (g_job || app.dl_pending) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_JOBS;
    app.dl_pending = 1;
    app.dl_last_poll = SDL_GetTicks();
    if (!start_job(j)) app.dl_pending = 0;
}

static void request_start_service(void) {
    if (g_job) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_START_SVC;
    app.last_svc_try = SDL_GetTicks();
    start_job(j);
}

static void request_library(void) {
    if (!app.online || g_job || app.lib_pending) return;
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    int force_check = (app.screen == SCR_LIBRARY && app.kf_check_pending) ? 1 : 0;
    j->kind = J_LIBRARY;
    j->a = force_check ? 2 : 0;
    app.lib_pending = 1;
    app.lib_need = 0;
    if (!start_job(j)) app.lib_pending = 0;
    else if (force_check) app.kf_check_pending = 0;
}

static void request_kf_check(int force) {
    if (!app.online) return;
    if (g_job) { app.kf_check_need = 1; return; }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_KF_CHECK;
    j->a = force ? 1 : 0;
    app.kf_check_need = 0;
    app.kf_checking = 1;
    app.keys_poll_ms = SDL_GetTicks();
    if (!start_job(j)) app.kf_checking = 0;
}

static void request_fetch_keys(int force) {
    if (!app.online || app.keys_fetch_pending) return;
    if (g_job) { app.keys_fetch_need = 1; app.keys_fetch_force = force ? 1 : 0; return; }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_FETCH_KEYS;
    j->a = force ? 1 : 0;
    app.keys_fetch_pending = 1;
    app.keys_fetch_need = 0;
    if (!start_job(j)) app.keys_fetch_pending = 0;
}

static void request_fetch_fw(int force) {
    if (!app.online || app.fw_fetch_pending) return;
    if (g_job) { app.fw_fetch_need = 1; app.fw_fetch_force = force ? 1 : 0; return; }
    job_t* j = calloc(1, sizeof(job_t));
    if (!j) return;
    j->kind = J_FETCH_FW;
    j->a = force ? 1 : 0;
    app.fw_fetch_pending = 1;
    app.fw_fetch_need = 0;
    if (!start_job(j)) app.fw_fetch_pending = 0;
}

/* ------------------------------------------------------------------ consume */

static void show_brief_error(const char* msg) {
    if (msg && *msg) logmsg("ui: %s", msg);
}

static void consume_job(job_t* j) {
    if (j->kind == J_STATUS) {
        if (j->ok) {
            if (!app.online) logmsg("service online: catalog=%d crawling=%d", j->s_catalog, j->s_crawling);
            app.online = 1;
            app.status_fails = 0;
            app.conn_err[0] = 0;
            app.catalog_count = j->s_catalog;
            app.crawling = j->s_crawling;
            app.crawl_page = j->s_cpage;
            app.crawl_pages = j->s_cpages;
            app.crawl_total = j->s_ctotal;
            app.installed_count = j->s_installed;
            app.verifying = j->s_verifying;
            app.verify_pending = j->s_vpending;
            app.catalog_total = j->s_cattotal;
            /* When the playable count differs from whatever the loaded grid
               was built with (verification / crawl added games), refresh the
               sidebar counts and grid. Compared against the last *loaded*
               total, not the previous poll, so a change inside the throttle
               window is not lost. */
            if (app.cats_loaded && app.screen == SCR_CATALOG && !g_job && !job_active_now() &&
                !app.cat_pending && !app.search_open && g_catalog_shown >= 0 && app.catalog_count != g_catalog_shown) {
                static unsigned int last_auto_cat_ms = 0;
                unsigned int now_ms = SDL_GetTicks();
                if (last_auto_cat_ms == 0 || now_ms - last_auto_cat_ms > 15000) {
                    last_auto_cat_ms = now_ms;
                    request_categories();
                }
            }
            if (j->s_free > 0) {
                app.free_bytes = j->s_free;
                app.total_bytes = j->s_total;
                app.free_known = 1;
            }
            if (j->s_cerr[0]) logmsg("crawl error: %s", j->s_cerr);
            if (!app.cats_loaded) request_categories();
        } else {
            app.status_fails++;
            if (app.online || app.status_fails <= 2) logmsg("status failed (%d): %s", app.status_fails, j->err);
            app.online = 0;
            snprintf(app.conn_err, sizeof app.conn_err, "%s", j->err);
        }
    } else if (j->kind == J_START_SVC) {
        if (j->ok) {
            snprintf(app.svc_msg, sizeof app.svc_msg, "Service sent to the console's ELF loader");
            logmsg("service started from %s", j->s1);
        } else {
            snprintf(app.conn_err, sizeof app.conn_err, "%s", j->err);
            logmsg("service start failed: %s", j->err);
        }
    } else if (j->kind == J_CATS) {
        if (j->ok) {
            int first_load = !app.cats_loaded;
            app.ncats = j->c_n;
            memcpy(app.cats, j->c_cats, sizeof(category_t) * (size_t)j->c_n);
            app.cats_loaded = 1;
            g_catalog_shown = app.catalog_count;
            if (app.cat_sel >= app.ncats) app.cat_sel = 0;
            /* Only reset/reload the grid on first load or when the user is idle at the top without search */
            if (first_load || (app.n == 0 && !app.search_query[0])) {
                trigger_catalog_reload();
            }
            logmsg("categories loaded: %d (global=%d)", app.ncats, g_catalog_shown);
        }
    } else if (j->kind == J_CATALOG) {
        app.cat_pending = 0;
        if (j->gen == app.gen) {
            if (j->ok) {
                app.cat_err[0] = 0;
                if (!j->append) {
                    ensure_items_cap(j->cat_n);
                    int add = j->cat_n <= app.items_cap ? j->cat_n : app.items_cap;
                    if (add > 0) memcpy(app.items, j->cat_items, sizeof(cat_item_t) * (size_t)add);
                    app.n = add;
                    app.total = j->cat_total;
                    app.offset = 0;
                    app.gen_loaded = j->gen;
                    app.cat_eof = (j->cat_n == 0 || app.n >= app.total || app.n >= MAX_ITEMS_CAP);
                    if (app.sel >= app.n) app.sel = app.n > 0 ? app.n - 1 : 0;
                    if (app.sel < 0) app.sel = 0;
                    app.top_row = app.sel / COLS;
                } else {
                    if (j->cat_n <= 0) {
                        app.cat_eof = 1;
                    } else {
                        ensure_items_cap(app.n + j->cat_n);
                        int room = app.items_cap - app.n;
                        int add = j->cat_n < room ? j->cat_n : room;
                        if (add > 0) memcpy(app.items + app.n, j->cat_items, sizeof(cat_item_t) * (size_t)add);
                        app.n += add;
                        app.total = j->cat_total;
                        if (add <= 0 || app.n >= app.total || app.n >= MAX_ITEMS_CAP) app.cat_eof = 1;
                    }
                }
                logmsg("catalog: n=%d total=%d cat=%d eof=%d q='%s'", app.n, app.total, app.cat_sel, app.cat_eof, app.search_query);
            } else {
                snprintf(app.cat_err, sizeof app.cat_err, "%s", j->err);
                if (j->append) app.cat_eof = 1;
            }
        }
    } else if (j->kind == J_COVER) {
        if (j->cover_media && j->cover_buf) {
            int w = 0, h = 0;
            void* tex = ui_img_load(j->cover_buf, j->cover_len, &w, &h);
            if (tex) cover_put(j->cover_media, tex, w, h);
        }
        free(j->cover_buf);
        j->cover_buf = NULL;
        if (app.cover_pending_media == j->a) app.cover_pending_media = 0;
    } else if (j->kind == J_DETAIL) {
        app.detail_pending = 0;
        if (app.detail_need == j->a) app.detail_need = 0;
        if (j->a == app.detail_id) {
            if (j->ok) {
                app.d = j->detail;
                app.opt_sel = 0;
                logmsg("detail loaded: id=%d opts=%d", app.d.id, app.d.nopts);
                /* show game cover in the detail view too */
                if (!cover_find(app.d.media) && app.d.media > 0) request_cover(app.d.media);
            } else {
                app.d.err[0] = 0;
                snprintf(app.d.err, sizeof app.d.err, "%s", j->err);
                app.d.nopts = 0;
            }
        }
    } else if (j->kind == J_START_DL || j->kind == J_START_TEST) {
        app.job_post_pending = 0;
        if (j->ok && j->new_job_id > 0) {
            app.job_id = j->new_job_id;
            snprintf(app.job_state, sizeof app.job_state, "browser");
            snprintf(app.job_msg, sizeof app.job_msg, "Starting…");
            app.job_err[0] = 0;
            app.job_browser[0] = 0;
            app.job_saved[0] = 0;
            app.job_got = 0;
            app.job_total = 0;
            app.job_speed = 0;
            app.job_prev_got = 0;
            app.job_prev_ms = SDL_GetTicks();
            app.job_last_poll = 0;
            app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            app.job_wp = app.autotest_mode ? 900000 : app.d.id;
            app.dl_last_poll = 0;
            logmsg("download job %d started (wp=%d)", app.job_id, app.job_wp);
        } else {
            if (app.autotest_mode) app.autotest_started = 0;
            else snprintf(app.d.err, sizeof app.d.err, "%s", j->err);
            logmsg("download start failed: %s", j->err);
        }
    } else if (j->kind == J_JOB) {
        if (j->ok && j->a == app.job_id) {
            snprintf(app.job_state, sizeof app.job_state, "%s", j->r_state);
            snprintf(app.job_msg, sizeof app.job_msg, "%s", j->r_msg);
            snprintf(app.job_err, sizeof app.job_err, "%s", j->r_err);
            if (j->r_browser[0]) snprintf(app.job_browser, sizeof app.job_browser, "%s", j->r_browser);
            if (j->r_saved[0]) snprintf(app.job_saved, sizeof app.job_saved, "%s", j->r_saved);
            unsigned int now = SDL_GetTicks();
            if (j->r_state_code == 3) {
                double dt = (now - app.job_prev_ms) / 1000.0;
                if (dt > 0.2) {
                    double speed = (j->r_got - app.job_prev_got) / dt;
                    if (speed < 0) speed = 0;
                    app.job_speed = app.job_speed > 0 ? (app.job_speed * 0.6 + speed * 0.4) : speed;
                    app.job_prev_got = j->r_got;
                    app.job_prev_ms = now;
                }
            }
            app.job_got = j->r_got;
            app.job_total = j->r_total;
            if (job_terminal(app.job_state)) {
                logmsg("job %d %s: %s %s", app.job_id, app.job_state, app.job_msg, app.job_err);
                if (!strcmp(app.job_state, "done") && app.job_wp > 0 && app.job_wp != 900000) {
                    for (int i = 0; i < app.n; i++)
                        if (app.items[i].id == app.job_wp) app.items[i].ready = 1;
                    app.d.installed = 1;
                    app.lib_need = 1;
                }
            }
        }
    } else if (j->kind == J_JOBS) {
        app.dl_pending = 0;
        if (j->ok) {
            unsigned int now = SDL_GetTicks();
            int n = j->jobs_n;
            for (int i = 1; i < n; i++) {
                dl_item_t key = j->jobs[i];
                int k = i - 1;
                while (k >= 0 && j->jobs[k].id < key.id) { j->jobs[k + 1] = j->jobs[k]; k--; }
                j->jobs[k + 1] = key;
            }
            int active = 0;
            int out_n = 0;
            for (int i = 0; i < n; i++) {
                dl_item_t* src = &j->jobs[i];
                int term = job_terminal(src->state);
                if (term && dl_is_hidden(src->id)) continue;
                dl_item_t* old = NULL;
                for (int k = 0; k < app.ndl; k++)
                    if (app.dl[k].id == src->id) { old = &app.dl[k]; break; }
                if (old) {
                    src->prev_got = old->prev_got;
                    src->prev_ms = old->prev_ms;
                    src->speed = old->speed;
                    if (!strcmp(src->state, "downloading")) {
                        double dt = (now - src->prev_ms) / 1000.0;
                        if (dt > 0.2) {
                            double sp = (src->got - src->prev_got) / dt;
                            if (sp < 0) sp = 0;
                            src->speed = src->speed > 0 ? (src->speed * 0.55 + sp * 0.45) : sp;
                            src->prev_got = src->got;
                            src->prev_ms = now;
                        }
                    } else {
                        src->speed = 0;
                        src->prev_ms = now;
                        src->prev_got = src->got;
                    }
                } else {
                    src->prev_got = src->got;
                    src->prev_ms = now;
                    src->speed = 0;
                }
                if (!term) active++;
                app.dl[out_n++] = *src;
            }
            app.ndl = out_n;
            app.ndl_active = active;
            if (app.dl_sel >= app.ndl) app.dl_sel = app.ndl > 0 ? app.ndl - 1 : 0;
            if (app.dl_sel < 0) app.dl_sel = 0;
        }
    } else if (j->kind == J_OPENED) {
        logmsg("dialog opened reported for job %d", j->a);
    } else if (j->kind == J_CANCEL) {
        logmsg("cancel sent for job %d", j->a);
        app.dl_last_poll = 0;
    } else if (j->kind == J_LIBRARY) {
        app.lib_pending = 0;
        if (j->ok) {
            if (j->lib_roms && j->lib_roms_n > 0)
                memcpy(g_egl_roms, j->lib_roms, sizeof(egl_entry_t) * (size_t)j->lib_roms_n);
            g_egl_roms_n = j->lib_roms_n;
            if (j->lib_upd && j->lib_upd_n > 0)
                memcpy(g_egl_upd, j->lib_upd, sizeof(egl_entry_t) * (size_t)j->lib_upd_n);
            g_egl_upd_n = j->lib_upd_n;
            app.keys_prod_ok = j->k_prod_ok;
            app.keys_title_ok = j->k_title_ok;
            app.keys_has_header = j->k_has_header;
            app.keys_max_mk = j->k_max_mk;
            app.keys_title_count = j->k_title_count;
            app.keys_cfg = j->k_cfg;
            app.keys_upd = j->k_upd;
            app.keys_utd = j->k_utd;
            snprintf(app.keys_ver, sizeof app.keys_ver, "%s", j->k_ver);
            snprintf(app.keys_rver, sizeof app.keys_rver, "%s", j->k_rver);
            app.keys_fetching = j->k_fetching;
            snprintf(app.keys_status, sizeof app.keys_status, "%s", j->k_status);
            app.fw_ok = j->f_ok;
            app.fw_ncas = j->f_ncas;
            app.fw_cfg = j->f_cfg;
            app.fw_upd = j->f_upd;
            app.fw_utd = j->f_utd;
            app.kf_checking = j->kf_checking;
            app.fw_fetching = j->f_fetching;
            app.fw_got = j->f_got;
            app.fw_total = j->f_total;
            snprintf(app.fw_ver, sizeof app.fw_ver, "%s", j->f_ver);
            snprintf(app.fw_rver, sizeof app.fw_rver, "%s", j->f_rver);
            snprintf(app.fw_phase, sizeof app.fw_phase, "%s", j->f_phase);
            snprintf(app.fw_status, sizeof app.fw_status, "%s", j->f_status);
            if (app.lib_sel[0] >= g_egl_roms_n) app.lib_sel[0] = g_egl_roms_n > 0 ? g_egl_roms_n - 1 : 0;
            if (app.lib_sel[1] >= g_egl_upd_n) app.lib_sel[1] = g_egl_upd_n > 0 ? g_egl_upd_n - 1 : 0;
            app.lib_loaded = 1;
            if (g_egl_roms_n > app.installed_count) app.installed_count = g_egl_roms_n;
            logmsg("library loaded: roms=%d upd=%d prodOk=%d maxMk=%d fwOk=%d fwNcas=%d fetching=%d",
                   g_egl_roms_n, g_egl_upd_n, app.keys_prod_ok, app.keys_max_mk, app.fw_ok, app.fw_ncas,
                   app.keys_fetching || app.fw_fetching);
        } else {
            logmsg("library load failed: %s", j->err);
        }
        free(j->lib_roms);
        free(j->lib_upd);
        j->lib_roms = NULL;
        j->lib_upd = NULL;
    } else if (j->kind == J_FETCH_KEYS) {
        app.keys_fetch_pending = 0;
        if (j->ok) {
            app.keys_fetching = 1;
            app.keys_poll_ms = SDL_GetTicks();
            snprintf(app.keys_status, sizeof app.keys_status, "Downloading keys...");
            app.lib_need = 1;
            logmsg("keys fetch started from library");
        } else {
            snprintf(app.keys_status, sizeof app.keys_status, "Keys fetch failed: %s", j->err[0] ? j->err : "error");
            logmsg("keys fetch failed: %s", j->err);
        }
    } else if (j->kind == J_FETCH_FW) {
        app.fw_fetch_pending = 0;
        if (j->ok) {
            app.fw_fetching = 1;
            app.keys_poll_ms = SDL_GetTicks();
            snprintf(app.fw_status, sizeof app.fw_status, "Downloading firmware...");
            app.lib_need = 1;
            logmsg("firmware fetch started from library");
        } else {
            snprintf(app.fw_status, sizeof app.fw_status, "Firmware fetch failed: %s", j->err[0] ? j->err : "error");
            logmsg("firmware fetch failed: %s", j->err);
        }
    } else if (j->kind == J_KF_CHECK) {
        app.kf_checking = j->ok ? 1 : 0;
        app.keys_poll_ms = SDL_GetTicks();
        app.lib_need = 1;
    }
}

/* ------------------------------------------------------------------ drawing helpers */

static void fmt_int_commas(long long n, char* out, size_t cap) {
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", n < 0 ? -n : n);
    int len = (int)strlen(tmp);
    size_t o = 0;
    if (n < 0 && o + 1 < cap) out[o++] = '-';
    for (int i = 0; i < len && o + 1 < cap; i++) {
        if (i > 0 && (len - i) % 3 == 0 && o + 1 < cap) out[o++] = ',';
        out[o++] = tmp[i];
    }
    out[o] = 0;
}

static double now_sec(void) { return (double)SDL_GetTicks() / 1000.0; }

static void draw_background(void) {
    ui_gradient_v(0, 0, 1920, 1080, C_BG1, C_BG0);
    /* faint top sheen + whisper of Switch red in the corner */
    ui_gradient_v(0, 0, 1920, 240, 0x0DFFFFFF, 0x00FFFFFF);
    ui_gradient_h(1360, 0, 560, 260, 0x00E60012, 0x0FE60012);
}

static void draw_cover_placeholder(int x, int y, int w, int h, const char* title) {
    ui_round_rect_grad(x, y, w, h, 10, 0xFF25252Au, 0xFF141416u);
    char initial[8];
    initial[0] = 0;
    const char* p = title ? title : "";
    while (*p == ' ') p++;
    if (*p) {
        unsigned char c = (unsigned char)*p;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        initial[0] = (char)c;
        initial[1] = 0;
    }
    if (initial[0]) {
        int tw = ui_text_w(F_LIGHT, initial);
        int th = ui_text_h(F_LIGHT);
        ui_text(F_LIGHT, x + (w - tw) / 2, y + (h - th) / 2 - 4, initial, 0x30FFFFFFu);
    }
}

static void draw_focus_glow(int x, int y, int w, int h, int r) {
    ui_round_rect_outline(x - 16, y - 16, w + 32, h + 32, r + 12, 10, 0x0BFFFFFFu);
    ui_round_rect_outline(x - 10, y - 10, w + 20, h + 20, r + 7, 6, 0x16FFFFFFu);
}

static void draw_focus_ring(int x, int y, int w, int h, int r) {
    ui_round_rect_outline(x - 3, y - 3, w + 6, h + 6, r + 3, 3, 0xFFFFFFFFu);
}

static void draw_progress_pill(int x, int y, int w, int h, double frac, uint32_t col) {
    if (w <= 0 || h <= 0) return;
    if (frac < 0) frac = 0;
    if (frac > 1) frac = 1;
    ui_round_rect(x, y, w, h, h / 2, 0x24FFFFFFu);
    int fw = (int)((double)w * frac + 0.5);
    if (fw > 0) {
        if (fw < h) fw = h;
        if (fw > w) fw = w;
        ui_round_rect(x, y, fw, h, h / 2, col);
    }
}

/* ------------------------------------------------------------------ controller glyphs + hints */

enum {
    BTN_NONE = 0, BTN_CROSS, BTN_CIRCLE, BTN_SQUARE, BTN_TRIANGLE,
    BTN_L1, BTN_R1, BTN_L2, BTN_R2, BTN_OPTIONS, BTN_DPAD,
    BTN_LSTICK, BTN_RSTICK
};

typedef struct {
    int btn;
    int second;
    const char* label;
} hint_t;

static float button_width(int b, float size) {
    switch (b) {
        case BTN_L1: case BTN_R1: return size * 1.45f;
        case BTN_L2: case BTN_R2: return size * 1.30f;
        case BTN_OPTIONS: return size * 1.05f;
        case BTN_NONE: return 0.0f;
        default: return size;
    }
}

static void glyph_text_center(int style, float cx, float cy, const char* s, uint32_t col) {
    int tw = ui_text_w(style, s);
    int th = ui_text_h(style);
    ui_text(style, (int)lroundf(cx - tw * 0.5f), (int)lroundf(cy - th * 0.5f) - 1, s, col);
}

static void draw_glyph(int b, float x, float cy, float size) {
    if (b == BTN_NONE) return;
    const uint32_t body = 0xF011131Fu;
    const uint32_t edge = 0x5C6C7196u;
    const uint32_t ink = 0xFFE4E3F5u;
    const float w = button_width(b, size);
    const float cx = x + w * 0.5f;
    if (b == BTN_CROSS || b == BTN_CIRCLE || b == BTN_SQUARE || b == BTN_TRIANGLE || b == BTN_DPAD) {
        ui_circle(cx, cy, size * 0.5f, body);
        ui_ring(cx, cy, size * 0.5f - 0.75f, 1.5f, edge);
        const float inner = size * 0.5f * 0.52f;
        const float stroke = size * 0.11f;
        uint32_t col = ink;
        switch (b) {
            case BTN_CROSS:
                col = HINT_CROSS;
                ui_line(cx - inner, cy - inner, cx + inner, cy + inner, stroke, col);
                ui_line(cx - inner, cy + inner, cx + inner, cy - inner, stroke, col);
                break;
            case BTN_CIRCLE:
                col = HINT_CIRCLE;
                ui_ring(cx, cy, inner + stroke * 0.3f, stroke, col);
                break;
            case BTN_SQUARE: {
                col = HINT_SQUARE;
                float s = inner * 1.7f;
                int thick = (int)lroundf(stroke * 0.8f);
                if (thick < 2) thick = 2;
                ui_round_rect_outline((int)lroundf(cx - s * 0.5f), (int)lroundf(cy - s * 0.5f),
                                      (int)lroundf(s), (int)lroundf(s), 2, thick, col);
                break;
            }
            case BTN_TRIANGLE:
                col = HINT_TRIANGLE;
                {
                    float tw = inner * 2.1f, th = inner * 1.85f;
                    float ax = cx, ay = cy - th * 0.52f;
                    float bx = cx - tw * 0.5f, by = cy + th * 0.46f;
                    float dx = cx + tw * 0.5f, dy = cy + th * 0.46f;
                    ui_line(ax, ay, bx, by, stroke, col);
                    ui_line(bx, by, dx, dy, stroke, col);
                    ui_line(dx, dy, ax, ay, stroke, col);
                }
                break;
            case BTN_DPAD: {
                float arm = size * 0.30f, t = size * 0.17f;
                ui_round_rect((int)lroundf(cx - t * 0.5f), (int)lroundf(cy - arm), (int)lroundf(t),
                              (int)lroundf(arm * 2), (int)lroundf(t * 0.3f), ink);
                ui_round_rect((int)lroundf(cx - arm), (int)lroundf(cy - t * 0.5f), (int)lroundf(arm * 2),
                              (int)lroundf(t), (int)lroundf(t * 0.3f), ink);
                ui_circle(cx, cy, t * 0.22f, body);
                break;
            }
            default: break;
        }
        return;
    }
    if (b == BTN_L1 || b == BTN_R1) {
        const float h = size * 0.74f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.34f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.34f), 1, edge);
        ui_line(x + h * 0.45f, cy - h * 0.5f + 4.0f, x + w - h * 0.45f, cy - h * 0.5f + 4.0f, 2.0f, 0x66FFFFFFu);
        glyph_text_center(F_TINY, cx, cy, b == BTN_L1 ? "L1" : "R1", ink);
        return;
    }
    if (b == BTN_L2 || b == BTN_R2) {
        const float h = size * 0.92f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.32f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.32f), 1, edge);
        ui_round_rect((int)lroundf(x + 5), (int)lroundf(cy - h * 0.5f + 5), (int)lroundf(w - 10),
                      (int)lroundf(h * 0.22f), (int)lroundf(h * 0.11f), 0x22FFFFFFu);
        glyph_text_center(F_TINY, cx, cy + 1, b == BTN_L2 ? "L2" : "R2", ink);
        return;
    }
    if (b == BTN_OPTIONS) {
        const float h = size * 0.70f;
        ui_round_rect((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w), (int)lroundf(h),
                      (int)lroundf(h * 0.5f), body);
        ui_round_rect_outline((int)lroundf(x), (int)lroundf(cy - h * 0.5f), (int)lroundf(w),
                              (int)lroundf(h), (int)lroundf(h * 0.5f), 1, edge);
        float half = w * 0.20f;
        float stroke = size * 0.07f;
        for (int i = -1; i <= 1; i++)
            ui_line(cx - half, cy + (float)i * size * 0.13f, cx + half, cy + (float)i * size * 0.13f, stroke, ink);
        return;
    }
    if (b == BTN_LSTICK || b == BTN_RSTICK) {
        ui_circle(cx, cy, size * 0.5f, body);
        ui_ring(cx, cy, size * 0.5f - 0.75f, 1.5f, edge);
        glyph_text_center(F_TINY, cx, cy + 1, b == BTN_LSTICK ? "L3" : "R3", ink);
        return;
    }
    /* falls back to a small labelled cap */
    ui_circle(cx, cy, size * 0.5f, body);
    ui_ring(cx, cy, size * 0.5f - 0.75f, 1.5f, edge);
}

static float hints_width(const hint_t* h, int n) {
    const float size = 36.0f;
    float total = 0.0f;
    for (int i = 0; i < n; i++) {
        total += button_width(h[i].btn, size) + 12.0f + (float)ui_text_w(F_SM, h[i].label);
        if (h[i].second != BTN_NONE) total += 6.0f + button_width(h[i].second, size);
        if (i + 1 < n) total += 34.0f;
    }
    return total;
}

static void draw_footer_fade(void) {
    ui_gradient_v(0, 984, 1920, 46, 0x00000000u, 0xF2050506u);
    ui_rect(0, 1030, 1920, 50, 0xF5050506u);
}

static void draw_hints(const hint_t* h, int n) {
    draw_footer_fade();
    if (!h || n <= 0) return;
    const float size = 36.0f;
    const float cy = 1040.0f;
    float cursor = 1820.0f - hints_width(h, n);
    int ty = (int)lroundf(cy - (float)ui_text_h(F_SM) * 0.5f) - 1;
    for (int i = 0; i < n; i++) {
        draw_glyph(h[i].btn, cursor, cy, size);
        cursor += button_width(h[i].btn, size);
        if (h[i].second != BTN_NONE) {
            cursor += 6.0f;
            draw_glyph(h[i].second, cursor, cy, size);
            cursor += button_width(h[i].second, size);
        }
        cursor += 12.0f;
        ui_text(F_SM, (int)lroundf(cursor), ty, h[i].label, 0xDCF5F3FFu);
        cursor += (float)ui_text_w(F_SM, h[i].label) + 34.0f;
    }
}

/* ------------------------------------------------------------------ top bar */

static void draw_brand_mark(int x, int y, int s) {
    int half = s * 23 / 40;
    ui_round_rect(x, y, half + 2, s, s / 3, C_RED);
    ui_round_rect(x + s - half - 2, y, half + 2, s, s / 3, C_WHITE);
    ui_circle((float)(x + s * 30 / 100), (float)(y + s * 34 / 100), (float)(s * 8 / 100), C_WHITE);
    ui_circle((float)(x + s * 70 / 100), (float)(y + s * 66 / 100), (float)(s * 8 / 100), C_RED);
}

static int draw_tab(int x, int y, int h, const char* label, int active, int count) {
    char cnt[16];
    cnt[0] = 0;
    if (count > 0) snprintf(cnt, sizeof cnt, "%d", count);
    int tw = ui_text_w(F_MED, label);
    int cw = cnt[0] ? ui_text_w(F_TINY, cnt) + 18 : 0;
    int w = 24 + tw + (cw ? 10 + cw : 0) + 24;
    if (active) {
        ui_round_rect(x, y, w, h, h / 2, 0x1FFFFFFFu);
        ui_round_rect_outline(x, y, w, h, h / 2, 1, 0x2EFFFFFFu);
    }
    ui_text(F_MED, x + 24, y + (h - ui_text_h(F_MED)) / 2 - 1, label, active ? C_TEXT : C_TEXT2);
    if (cw) {
        int px = x + 24 + tw + 10;
        int py = y + (h - 24) / 2;
        ui_round_rect(px, py, cw, 24, 12, C_WHITE);
        ui_text_center(F_TINY, px + cw / 2, py + (24 - ui_text_h(F_TINY)) / 2 - 1, cnt, C_DARK);
    }
    return w;
}

static void draw_topbar(void) {
    /* brand */
    draw_brand_mark(100, 30, 40);
    ui_text(F_MED, 154, 31, "Switch Store", C_TEXT);
    int bw = ui_text_w(F_MED, "Switch Store");
    int bx = 154 + bw + 14;
    char badge[32];
    snprintf(badge, sizeof badge, "PS5  ·  v%s fork", APP_VERSION);
    int ps5w = ui_text_w(F_TINY, badge) + 20;
    ui_round_rect_outline(bx, 36, ps5w, 26, 7, 1, 0x99FFFFFFu);
    ui_text_center(F_TINY, bx + ps5w / 2, 36 + (26 - ui_text_h(F_TINY)) / 2 - 1, badge, C_TEXT);

    /* Store / Library / Downloads tabs */
    int tx = bx + ps5w + 46;
    int store_active = (app.screen == SCR_CATALOG || app.screen == SCR_DETAIL);
    tx += draw_tab(tx, 28, 46, "Store", store_active, 0);
    tx += 10;
    tx += draw_tab(tx, 28, 46, "Library", app.screen == SCR_LIBRARY, app.installed_count);
    tx += 10;
    int dl_badge = app.ndl_active;
    if (job_active_now() && dl_badge < 1) dl_badge = 1;
    draw_tab(tx, 28, 46, "Downloads", app.screen == SCR_DOWNLOADS, dl_badge);

    /* status cluster, right aligned */
    char l1[128], l2[128];
    uint32_t dot = C_GREEN;
    if (app.online) {
        char num[32];
        fmt_int_commas(app.catalog_count, num, sizeof num);
        if (app.crawling) {
            dot = C_AMBER;
            snprintf(l1, sizeof l1, "SYNCING  ·  PAGE %d / %d", app.crawl_page, app.crawl_pages);
            snprintf(l2, sizeof l2, "fetching the console catalogue");
        } else if (app.verifying && app.verify_pending > 0) {
            dot = C_AMBER;
            snprintf(l1, sizeof l1, "ONLINE  ·  %s GAMES", num);
            snprintf(l2, sizeof l2, "checking game links on console  ·  %d left", app.verify_pending);
        } else {
            snprintf(l1, sizeof l1, "ONLINE  ·  %s GAMES", num);
            snprintf(l2, sizeof l2, "playable catalogue · links resolved on console");
        }
    } else {
        dot = C_RED2;
        snprintf(l1, sizeof l1, "STARTING SERVICE…");
        snprintf(l2, sizeof l2, "console service · port 34279");
    }
    int w1 = ui_text_w(F_SM, l1);
    ui_text_right(F_SM, 1820, 25, l1, C_TEXT2);
    ui_circle((float)(1820 - w1 - 16), 25.0f + (float)ui_text_h(F_SM) * 0.5f + 1.0f, 5.0f, dot);
    ui_text_right(F_SMALL, 1820, 58, l2, C_TEXT3);
    if (app.online && app.crawling && app.crawl_pages > 0) {
        int pw = 420, px = 1820 - pw, py = 86;
        draw_progress_pill(px, py, pw, 4, (double)app.crawl_page / (double)app.crawl_pages, C_WHITE);
    }
    ui_rect(0, 100, 1920, 1, C_LINE);
}

/* ------------------------------------------------------------------ catalog screen */

static void draw_catalog_sidebar(int x, int y, int w) {
    ui_text(F_TINY, x + 6, y, "BROWSE", C_TEXT3);
    int iy = y + 32;
    for (int i = 0; i < app.ncats; i++) {
        if (iy + 44 > 990) break;
        int sel = (i == app.cat_sel);
        if (sel) ui_round_rect(x, iy, w, 42, 21, C_WHITE);
        ui_text_clip(F_MED, x + 22, iy + (42 - ui_text_h(F_MED)) / 2 - 1, w - 22 - 62, app.cats[i].name,
                     sel ? C_DARK : C_TEXT2);
        char cnt[24];
        snprintf(cnt, sizeof cnt, "%d", app.cats[i].count);
        ui_text_right(F_SMALL, x + w - 22, iy + (42 - ui_text_h(F_SMALL)) / 2 - 1, cnt,
                      sel ? 0xB3080808u : C_TEXT3);
        iy += 46;
    }
}

static void draw_cover_art(int media, const char* title, int x, int y, int w, int h, int sel) {
    cover_entry_t* ce = media > 0 ? cover_find(media) : NULL;
    if (ce && ce->tex) {
        ui_img_draw_cover(ce->tex, ce->w, ce->h, x, y, w, h);
        ui_rect(x, y, w, 1, 0x1FFFFFFFu);
        ui_rect(x, y + h - 1, w, 1, 0x1FFFFFFFu);
        ui_rect(x, y, 1, h, 0x1FFFFFFFu);
        ui_rect(x + w - 1, y, 1, h, 0x1FFFFFFFu);
    } else {
        draw_cover_placeholder(x, y, w, h, title);
    }
    if (!sel) ui_rect(x, y, w, h, 0x1A000000u);
}

static void draw_format_badge(int x, int y, const char* fmt, int reserve_top_right) {
    char fshort[8];
    const char* src = fmt[0] ? fmt : "NSP";
    size_t n = 0;
    while (src[n] && src[n] != ' ' && n + 1 < sizeof fshort) {
        fshort[n] = src[n];
        n++;
    }
    fshort[n] = 0;
    int fw = ui_text_w(F_TINY, fshort) + 18;
    int bx = reserve_top_right ? x - fw : x;
    ui_round_rect(bx, y, fw, 26, 8, 0xCC08080Au);
    ui_text(F_TINY, bx + (fw - ui_text_w(F_TINY, fshort)) / 2,
            y + (26 - ui_text_h(F_TINY)) / 2 - 1, fshort, C_TEXT);
}

static void draw_skeleton_catalog(void) {
    const int mx = 440, mw = 1380;
    const int gap_x = 20;
    const int card_w = (mw - gap_x * (COLS - 1)) / COLS;
    const int cover_h = 300;
    double t = fmod(now_sec(), 1.2) / 1.2;
    double pulse = sin(t * 3.14159265);
    uint32_t a_top = (uint32_t)(0x14 + (int)(0x0C * pulse)) << 24 | 0xFFFFFFu;
    uint32_t a_bot = (uint32_t)(0x08 + (int)(0x06 * pulse)) << 24 | 0xFFFFFFu;
    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int x = mx + c * (card_w + gap_x);
            int y = 224 + r * (cover_h + 70);
            ui_round_rect_grad(x, y, card_w, cover_h, 12, a_top, a_bot);
            ui_round_rect(x, y + cover_h + 10, card_w * 3 / 4, 14, 7, a_bot);
            ui_round_rect(x, y + cover_h + 34, card_w / 2, 11, 5, a_bot);
        }
    }
}

static void draw_service_starting(void) {
    double t = now_sec();
    float cx = 960.0f, cy = 330.0f, r = 38.0f;
    ui_ring(cx, cy, r, 4.0f, 0x24FFFFFFu);
    for (int i = 0; i < 10; i++) {
        double a = t * 4.2 + (double)i * 0.45;
        float px = cx + (float)cos(a) * r;
        float py = cy + (float)sin(a) * r;
        int alpha = 35 + (225 * i) / 9;
        uint32_t col = ((uint32_t)alpha << 24) | 0xFFFFFFu;
        ui_circle(px, py, 3.6f, col);
    }
    ui_text_center(F_H1, 960, 408, "Starting the store service", C_TEXT);
    ui_text_center(F_SM, 960, 482, "The console-side service is launched automatically through elfldr.", C_TEXT2);
    if (app.svc_msg[0]) ui_text_center(F_SMALL, 960, 528, app.svc_msg, C_GREEN);
    if (app.conn_err[0]) ui_text_center(F_SMALL, 960, 560, app.conn_err, C_TEXT3);
    ui_text_center(F_SMALL, 960, 640, "log: /data/switchstore/service.log", C_MUTED);
    hint_t hints[] = {
        {BTN_CROSS, BTN_NONE, "Retry"},
        {BTN_OPTIONS, BTN_NONE, "Library"},
        {BTN_SQUARE, BTN_NONE, "Downloads"},
    };
    draw_hints(hints, 3);
}

static const char* const OSK_ROWS[4][10] = {
    {"1","2","3","4","5","6","7","8","9","0"},
    {"Q","W","E","R","T","Y","U","I","O","P"},
    {"A","S","D","F","G","H","J","K","L","-"},
    {"Z","X","C","V","B","N","M",":","'","."},
};

static const char* const OSK_ACTIONS[4] = {
    "SPACE", "BACKSPACE", "CLEAR", "SEARCH"
};

static void draw_search_icon(float cx, float cy, float r, uint32_t col) {
    ui_ring(cx, cy, r, 2.2f, col);
    float d = r * 0.72f;
    ui_line(cx + d, cy + d, cx + d + r * 0.75f, cy + d + r * 0.75f, 2.4f, col);
}

static void draw_search_osk(void) {
    ui_rect(0, 0, 1920, 1080, 0xCC050506u);

    const int mx = 360, my = 180, mw = 1200, mh = 660;
    ui_round_rect_grad(mx, my, mw, mh, 26, 0xFF1A1A20u, 0xFF101014u);
    ui_round_rect_outline(mx, my, mw, mh, 26, 2, 0x38FFFFFFu);

    ui_text(F_TITLE, mx + 44, my + 32, "Search Switch Store", C_TEXT);
    ui_text_right(F_SMALL, mx + mw - 44, my + 42, "Searches all playable games", C_TEXT3);

    /* input field */
    const int ix = mx + 44, iy = my + 92, iw = mw - 88, ih = 66;
    ui_round_rect(ix, iy, iw, ih, 18, 0xFF0A0A0Du);
    ui_round_rect_outline(ix, iy, iw, ih, 18, 2, 0x55FFFFFFu);
    draw_search_icon((float)(ix + 30), (float)(iy + ih / 2 - 2), 10.0f, C_TEXT2);

    char disp[112];
    int blink = ((int)(now_sec() * 2.0)) & 1;
    if (app.search_buf[0]) {
        snprintf(disp, sizeof disp, "%s%s", app.search_buf, blink ? "|" : "");
        ui_text_clip(F_TITLE, ix + 58, iy + (ih - ui_text_h(F_TITLE)) / 2 - 1, iw - 84, disp, C_TEXT);
    } else {
        snprintf(disp, sizeof disp, "%sType a game title (e.g. Mario, Zelda, Pokemon)...", blink ? "| " : "  ");
        ui_text_clip(F_MED, ix + 58, iy + (ih - ui_text_h(F_MED)) / 2 - 1, iw - 84, disp, C_MUTED);
    }

    /* 4x10 character key grid */
    const int gx = mx + 44, gy = iy + ih + 28;
    const int gap = 12;
    const int kw = (iw - gap * 9) / 10;
    const int kh = 76;
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 10; c++) {
            int x = gx + c * (kw + gap);
            int y = gy + r * (kh + gap);
            int sel = (app.osk_row == r && app.osk_col == c);
            if (sel) draw_focus_glow(x, y, kw, kh, 14);
            ui_round_rect(x, y, kw, kh, 14, sel ? C_WHITE : C_FIELD);
            ui_round_rect_outline(x, y, kw, kh, 14, 1, sel ? C_WHITE : 0x22FFFFFFu);
            const char* lbl = OSK_ROWS[r][c];
            ui_text_center(F_TITLE, x + kw / 2, y + (kh - ui_text_h(F_TITLE)) / 2 - 1, lbl, sel ? C_DARK : C_TEXT);
        }
    }

    /* 5th action row: SPACE, BACKSPACE, CLEAR, SEARCH */
    const int ay = gy + 4 * (kh + gap) + 8;
    const int ah = 74;
    const int aw = (iw - gap * 3) / 4;
    for (int c = 0; c < 4; c++) {
        int x = gx + c * (aw + gap);
        int sel = (app.osk_row == 4 && app.osk_col == c);
        int is_cta = (c == 3);
        uint32_t bg = sel ? C_WHITE : (is_cta ? 0x2E46D6B0u : C_FIELD);
        uint32_t bd = sel ? C_WHITE : (is_cta ? C_GREEN : 0x26FFFFFFu);
        uint32_t fg = sel ? C_DARK : (is_cta ? C_GREEN : C_TEXT);
        if (sel) draw_focus_glow(x, ay, aw, ah, 16);
        ui_round_rect(x, ay, aw, ah, 16, bg);
        ui_round_rect_outline(x, ay, aw, ah, 16, sel ? 2 : 1, bd);
        ui_text_center(F_MED, x + aw / 2, ay + (ah - ui_text_h(F_MED)) / 2 - 1, OSK_ACTIONS[c], fg);
    }

    hint_t hints[] = {
        {BTN_CROSS, BTN_NONE, "Type"},
        {BTN_SQUARE, BTN_NONE, "Backspace"},
        {BTN_TRIANGLE, BTN_NONE, "Space"},
        {BTN_OPTIONS, BTN_NONE, "Search"},
        {BTN_CIRCLE, BTN_NONE, "Cancel"},
    };
    draw_hints(hints, 5);
}

static void draw_catalog(void) {
    draw_background();
    draw_topbar();

    if (!app.online) {
        draw_service_starting();
        return;
    }

    draw_catalog_sidebar(100, 136, 310);

    const int mx = 440, mw = 1380;
    const char* cat_name = app.cat_sel < app.ncats ? app.cats[app.cat_sel].name : "All Games";
    char hdr[140];
    if (app.search_query[0]) snprintf(hdr, sizeof hdr, "Search: \"%s\"", app.search_query);
    else snprintf(hdr, sizeof hdr, "%s", cat_name);
    ui_text_clip(F_H1, mx, 120, 580, hdr, C_TEXT);
    char num[32], sub[140];
    fmt_int_commas(app.total, num, sizeof num);
    if (app.search_query[0]) {
        if (app.n > 0 && app.n < app.total)
            snprintf(sub, sizeof sub, "%s results in %s  ·  showing %d", num, cat_name, app.n);
        else
            snprintf(sub, sizeof sub, "%s results in %s", num, cat_name);
    } else if (app.n > 0 && app.n < app.total) {
        snprintf(sub, sizeof sub, "%s games  ·  showing %d", num, app.n);
    } else {
        snprintf(sub, sizeof sub, "%s games", num);
    }
    ui_text(F_SM, mx + 2, 184, sub, C_TEXT3);

    /* sort pill (Triangle cycles) */
    const char* sort_lbl = app.sort_idx == 1 ? "Z → A" : app.sort_idx == 2 ? "NEWEST" : "A → Z";
    int pw = 238, ph = 52, px = 1820 - pw, py = 132;
    ui_round_rect(px, py, pw, ph, 26, C_FIELD);
    ui_round_rect_outline(px, py, pw, ph, 26, 1, 0x22FFFFFFu);
    ui_text(F_SM, px + 24, py + (ph - ui_text_h(F_SM)) / 2 - 1, "Sort", C_TEXT3);
    ui_text(F_MED, px + 84, py + (ph - ui_text_h(F_MED)) / 2 - 1, sort_lbl, C_TEXT);
    {
        float cx2 = (float)(px + pw - 30), cy2 = (float)(py + ph / 2);
        ui_line(cx2 - 6.0f, cy2 - 3.0f, cx2, cy2 + 3.0f, 2.0f, C_TEXT2);
        ui_line(cx2, cy2 + 3.0f, cx2 + 6.0f, cy2 - 3.0f, 2.0f, C_TEXT2);
    }

    /* search pill (R3 / Touchpad or Up from top row) */
    int sw = 516, sh = 52, sx = px - 18 - sw, sy = 132;
    if (app.search_focus) draw_focus_glow(sx, sy, sw, sh, 26);
    ui_round_rect(sx, sy, sw, sh, 26, (app.search_focus || app.search_query[0]) ? C_FIELD_OPEN : C_FIELD);
    ui_round_rect_outline(sx, sy, sw, sh, 26, app.search_focus ? 2 : 1,
                          app.search_focus ? C_WHITE : (app.search_query[0] ? C_BLUE : 0x22FFFFFFu));
    draw_search_icon((float)(sx + 28), (float)(sy + sh / 2 - 2), 8.5f,
                     app.search_query[0] ? C_TEXT : C_TEXT3);
    if (app.search_query[0]) {
        ui_text_clip(F_MED, sx + 52, sy + (sh - ui_text_h(F_MED)) / 2 - 1, sw - 150, app.search_query, C_TEXT);
        ui_text_right(F_TINY, sx + sw - 20, sy + (sh - ui_text_h(F_TINY)) / 2 - 1, "O CLEAR", C_RED2);
    } else {
        ui_text_clip(F_SM, sx + 52, sy + (sh - ui_text_h(F_SM)) / 2 - 1, sw - 120, "Search games…", C_TEXT3);
        ui_text_right(F_TINY, sx + sw - 22, sy + (sh - ui_text_h(F_TINY)) / 2 - 1, "R3", C_TEXT3);
    }

    if (app.cat_pending && app.n > 0)
        ui_text_right(F_SMALL, 1820, 192, "Loading more…", C_TEXT3);

    hint_t hints[8];
    int nh = 0;

    if (app.n == 0) {
        if (app.cat_err[0]) {
            ui_text_center(F_TITLE, 960, 470, "Could not load the catalogue", C_TEXT);
            ui_text_center(F_SM, 960, 520, app.cat_err, C_TEXT3);
        } else if (app.catalog_count == 0 && app.crawling) {
            ui_text_center(F_H1, 1110, 430, "Building the console catalogue", C_TEXT);
            char line[128];
            snprintf(line, sizeof line, "page %d / %d", app.crawl_page, app.crawl_pages);
            ui_text_center(F_SM, 1110, 500, line, C_TEXT2);
            draw_progress_pill(810, 550, 600, 10, app.crawl_pages > 0 ? (double)app.crawl_page / app.crawl_pages : 0, C_WHITE);
            ui_text_center(F_SMALL, 1110, 584, "Games and cover art are fetched directly on the console.", C_TEXT3);
        } else if (app.catalog_count == 0 && (app.verifying || app.verify_pending > 0)) {
            ui_text_center(F_H1, 1110, 430, "Checking game links on console", C_TEXT);
            char line[128];
            snprintf(line, sizeof line, "%d games still being checked", app.verify_pending);
            ui_text_center(F_SM, 1110, 500, line, C_TEXT2);
            draw_progress_pill(810, 550, 600, 10,
                               app.catalog_total > 0 ? (double)(app.catalog_total - app.verify_pending) / app.catalog_total : 0,
                               C_WHITE);
            ui_text_center(F_SMALL, 1110, 584, "Only games with an automatic console download are kept.", C_TEXT3);
        } else if (app.gen_loaded == app.gen) {
            if (app.search_query[0]) {
                ui_text_center(F_H1, 1110, 460, "No matching games found", C_TEXT);
                ui_text_center(F_SM, 1110, 528, "Press R3 to edit search or Circle to clear.", C_TEXT3);
            } else {
                ui_text_center(F_H1, 1110, 460, "Nothing in this category yet", C_TEXT);
                ui_text_center(F_SM, 1110, 528, "Pick another category on the left.", C_TEXT3);
            }
        } else {
            draw_skeleton_catalog();
        }
        hints[nh++] = (hint_t){BTN_RSTICK, BTN_NONE, "Search"};
        if (app.search_query[0]) hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Clear"};
        hints[nh++] = (hint_t){BTN_L1, BTN_R1, "Category"};
        hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, "Sort"};
        hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
        hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
        draw_hints(hints, nh);
        if (app.search_open) draw_search_osk();
        return;
    }

    /* 6 x 2 cover grid */
    const int gap_x = 20;
    const int card_w = (mw - gap_x * (COLS - 1)) / COLS;
    const int cover_h = 300;
    const int caption_h = 56;
    const int row_step = cover_h + caption_h + 14;
    const int gy0 = 224;

    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int idx = (app.top_row + r) * COLS + c;
            if (idx >= app.n) break;
            cat_item_t* it = &app.items[idx];
            int x = mx + c * (card_w + gap_x);
            int y = gy0 + r * row_step;
            int sel = (!app.search_focus && idx == app.sel);

            if (sel) draw_focus_glow(x, y, card_w, cover_h, 12);
            draw_cover_art(it->media, it->title, x, y, card_w, cover_h, sel);
            if (sel) draw_focus_ring(x, y, card_w, cover_h, 12);
            draw_format_badge(x + 10, y + 10, it->fmt[0] ? it->fmt : "NSP", 0);

            int ty = y + cover_h + 9;
            ui_text_clip(F_SM, x, ty, card_w, it->title, sel ? C_TEXT : C_TEXT2);

            char line2[96] = {0};
            uint32_t l2col = C_TEXT3;
            if (app.job_id > 0 && app.job_wp == it->id && app.job_state[0] && !job_terminal(app.job_state)) {
                if (!strcmp(app.job_state, "browser"))
                    snprintf(line2, sizeof line2, "Resolving link…");
                else if (!strcmp(app.job_state, "downloading")) {
                    int pct = app.job_total > 0 ? (int)(100.0 * app.job_got / app.job_total) : 0;
                    snprintf(line2, sizeof line2, "Downloading  %d%%", pct);
                } else if (!strcmp(app.job_state, "extracting"))
                    snprintf(line2, sizeof line2, "Unpacking…");
                l2col = C_TEXT2;
            } else if (it->ready) {
                snprintf(line2, sizeof line2, "In Eglantine");
                l2col = C_GREEN;
            } else if (it->date[0]) {
                pretty_date(it->date, line2, sizeof line2);
            }
            if (line2[0]) {
                if (l2col == C_GREEN) {
                    ui_circle((float)(x + 4), (float)(ty + 36 + 9), 3.5f, C_GREEN);
                    ui_text(F_SMALL, x + 14, ty + 34, line2, l2col);
                } else {
                    ui_text(F_SMALL, x, ty + 34, line2, l2col);
                }
            }
        }
    }

    hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, app.search_focus ? "Search" : "Open"};
    hints[nh++] = (hint_t){BTN_RSTICK, BTN_NONE, "Search"};
    if (app.search_query[0]) hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Clear"};
    hints[nh++] = (hint_t){BTN_L1, BTN_R1, "Category"};
    hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, "Sort"};
    hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
    hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    draw_hints(hints, nh);
    if (app.search_open) draw_search_osk();
}

/* ------------------------------------------------------------------ detail screen */

static void draw_option_row(int x, int y, int w, int h, option_t* o, int sel) {
    if (sel) draw_focus_glow(x, y, w, h, 16);
    ui_round_rect(x, y, w, h, 16, sel ? C_FIELD_OPEN : C_FIELD);
    if (sel) draw_focus_ring(x, y, w, h, 16);

    const char* klabel = "GAME";
    uint32_t kcol = C_RED;
    if (!strcmp(o->kind, "update")) { klabel = "UPDATE"; kcol = C_AMBER; }
    else if (!strcmp(o->kind, "dlc")) { klabel = "DLC"; kcol = C_PURPLE; }

    int kw = ui_text_w(F_TINY, klabel) + 22;
    int kx = x + 22, ky = y + (h - 28) / 2;
    ui_round_rect(kx, ky, kw, 28, 8, (kcol & 0x00FFFFFFu) | 0x2B000000u);
    ui_round_rect_outline(kx, ky, kw, 28, 8, 1, (kcol & 0x00FFFFFFu) | 0x99000000u);
    ui_text(F_TINY, kx + (kw - ui_text_w(F_TINY, klabel)) / 2, ky + (28 - ui_text_h(F_TINY)) / 2 - 1, klabel, kcol);

    char host[64];
    const char* hs = o->host[0] ? o->host : "LINK";
    size_t hl = strlen(hs);
    if (hl >= sizeof host) hl = sizeof host - 1;
    for (size_t i = 0; i < hl; i++) host[i] = (char)toupper((unsigned char)hs[i]);
    host[hl] = 0;

    int hx = kx + kw + 18;
    ui_text(F_TITLE, hx, y + 10, host, C_TEXT);
    int tx_badge = hx + ui_text_w(F_TITLE, host) + 12;
    if (o->mirror) {
        const char* ml = "MIRROR";
        int mw = ui_text_w(F_TINY, ml) + 18;
        ui_round_rect_outline(tx_badge, y + 17, mw, 24, 7, 1, 0x33FFFFFFu);
        ui_text(F_TINY, tx_badge + (mw - ui_text_w(F_TINY, ml)) / 2, y + 17 + (24 - ui_text_h(F_TINY)) / 2 - 1, ml, C_TEXT3);
        tx_badge += mw + 8;
    }
    if (o->pc) {
        const char* pl = "PC SERVER";
        int pw = ui_text_w(F_TINY, pl) + 18;
        ui_round_rect(tx_badge, y + 17, pw, 24, 7, (C_AMBER & 0x00FFFFFFu) | 0x24000000u);
        ui_round_rect_outline(tx_badge, y + 17, pw, 24, 7, 1, (C_AMBER & 0x00FFFFFFu) | 0x88000000u);
        ui_text(F_TINY, tx_badge + (pw - ui_text_w(F_TINY, pl)) / 2, y + 17 + (24 - ui_text_h(F_TINY)) / 2 - 1, pl, C_AMBER);
    }

    char sub[320];
    snprintf(sub, sizeof sub, "%s%s%s", o->label,
             (o->filename[0] && strcasecmp(o->label, o->filename)) ? "  ·  " : "",
             o->filename[0] && strcasecmp(o->label, o->filename) ? o->filename : "");
    int right_reserve = sel ? 200 : 24;
    int avail = (x + w - right_reserve) - hx;
    if (avail < 40) avail = 40;
    ui_text_clip(F_SMALL, hx, y + 47, avail, sub, C_TEXT3);

    if (sel) {
        const char* lbl = "Download";
        int pw = ui_text_w(F_MED, lbl) + 52;
        if (pw < 150) pw = 150;
        int ph = 44;
        int px = x + w - 22 - pw;
        int py = y + (h - ph) / 2;
        ui_round_rect(px, py, pw, ph, 22, C_WHITE);
        ui_text(F_MED, px + (pw - ui_text_w(F_MED, lbl)) / 2, py + (ph - ui_text_h(F_MED)) / 2 - 1, lbl, C_DARK);
    }
}

static void draw_job_panel(int x, int y, int w, int h) {
    const char* st = app.job_state;
    uint32_t accent = C_TEXT;
    if (!strcmp(st, "browser")) accent = C_BLUE;
    else if (!strcmp(st, "downloading")) accent = C_WHITE;
    else if (!strcmp(st, "extracting")) accent = C_AMBER;
    else if (!strcmp(st, "done")) accent = C_GREEN;
    else if (!strcmp(st, "failed")) accent = C_RED2;
    else if (!strcmp(st, "cancelled")) accent = C_MUTED;

    ui_round_rect_grad(x, y, w, h, 20, 0xFF1C1C20u, 0xFF111113u);
    ui_round_rect_outline(x, y, w, h, 20, 1, C_LINE);
    ui_round_rect(x + 18, y + 20, 5, h - 40, 3, accent);

    int tx = x + 46, ty = y + 20;
    int innerw = w - 46 - 32;
    char line[512];

    if (!strcmp(st, "browser")) {
        ui_text(F_TITLE, tx, ty, "Resolving link", C_TEXT);
        ui_text_clip(F_SM, tx, ty + 44, innerw, app.job_msg[0] ? app.job_msg : "Resolving the download link automatically — no input needed.", C_TEXT2);
        ui_text_clip(F_SMALL, tx, ty + 82, innerw, "The signed download link is being fetched now; the download starts by itself.", C_TEXT3);
        if (app.dialog_failed)
            ui_text_clip(F_SMALL, tx, ty + 110, innerw, "The browser window could not open on this console.", C_RED2);
    } else if (!strcmp(st, "downloading")) {
        ui_text(F_TITLE, tx, ty, "Downloading on console", C_TEXT);
        int pct = app.job_total > 0 ? (int)(100.0 * app.job_got / app.job_total) : 0;
        char pb[32];
        snprintf(pb, sizeof pb, "%d%%", pct);
        ui_text_right(F_TITLE, x + w - 32, ty, pb, C_TEXT);
        draw_progress_pill(tx, y + 106, innerw, 12, app.job_total > 0 ? app.job_got / app.job_total : 0, C_WHITE);
        char a[32], b[32];
        fmt_bytes(app.job_got, a, sizeof a);
        fmt_bytes(app.job_total, b, sizeof b);
        if (app.job_speed > 0) {
            char sp[32];
            fmt_bytes(app.job_speed, sp, sizeof sp);
            snprintf(line, sizeof line, "%s  ·  %s / %s  ·  %s/s", app.job_saved[0] ? app.job_saved : "Downloading", a, b, sp);
        } else {
            snprintf(line, sizeof line, "%s  ·  %s / %s", app.job_saved[0] ? app.job_saved : "Downloading", a, b);
        }
        ui_text_clip(F_SMALL, tx, y + 132, innerw, line, C_TEXT3);
    } else if (!strcmp(st, "extracting")) {
        ui_text(F_TITLE, tx, ty, "Unpacking archive", C_TEXT);
        double got = app.job_got, total = app.job_total;
        if (total > 0 && got >= total) got = total * 0.98;
        int pct = total > 0 ? (int)(100.0 * got / total) : 0;
        char pb[32];
        snprintf(pb, sizeof pb, "%d%%", pct);
        ui_text_right(F_TITLE, x + w - 32, ty, pb, C_TEXT);
        draw_progress_pill(tx, y + 106, innerw, 12, total > 0 ? got / total : 0, C_AMBER);
        char a[32], b[32];
        fmt_bytes(app.job_got, a, sizeof a);
        fmt_bytes(app.job_total, b, sizeof b);
        snprintf(line, sizeof line, "%s  ·  %s / %s", app.job_saved[0] ? app.job_saved : "Unpacking", a, b);
        ui_text_clip(F_SMALL, tx, y + 132, innerw, line, C_TEXT3);
    } else if (!strcmp(st, "done")) {
        ui_text(F_TITLE, tx, ty, "In Eglantine", C_GREEN);
        ui_text(F_SM, tx, ty + 44, "Reopen EglantinePS5 and open its Library — the game is there.", C_TEXT2);
        if (app.job_saved[0]) ui_text_clip(F_SMALL, tx, ty + 86, innerw, app.job_saved, C_TEXT3);
        ui_text(F_SMALL, tx, ty + 116, "Stored in /data/eglantineps5/roms · updates and DLC go to updates.", C_TEXT3);
    } else if (!strcmp(st, "failed")) {
        ui_text(F_TITLE, tx, ty, "Download failed", C_RED2);
        ui_text_wrap(F_SM, tx, ty + 44, innerw, 2, app.job_err[0] ? app.job_err : app.job_msg, C_TEXT2);
        ui_text(F_SMALL, tx, ty + 126, "Press Cross on a download option to try again.", C_AMBER);
    } else if (!strcmp(st, "cancelled")) {
        ui_text(F_TITLE, tx, ty, "Cancelled", C_TEXT2);
        ui_text(F_SM, tx, ty + 44, "Press Cross on a download option to start again.", C_TEXT3);
    } else {
        ui_text(F_SM, tx, ty + 16, app.job_msg[0] ? app.job_msg : "Starting…", C_TEXT3);
    }
}

static void draw_detail(void) {
    draw_background();
    draw_topbar();
    detail_t* d = &app.d;

    /* left cover panel */
    const int cx = 100, cy = 146, cw = 400, ch = 600;
    ui_round_rect_outline(cx - 10, cy - 10, cw + 20, ch + 20, 20, 8, 0x08FFFFFFu);
    draw_cover_art(d->media, d->title, cx, cy, cw, ch, 0);
    draw_format_badge(cx + 12, cy + 12, d->formats[0] ? d->formats : "NSP", 0);
    if (d->installed) {
        const char* lbl = "IN EGLANTINE";
        int pw = ui_text_w(F_SMALL, lbl) + 50;
        int px = cx, py = cy + ch + 22;
        ui_round_rect(px, py, pw, 38, 19, 0x1F46D6B0u);
        ui_round_rect_outline(px, py, pw, 38, 19, 1, 0x6646D6B0u);
        ui_circle((float)(px + 20), (float)(py + 19), 4.0f, C_GREEN);
        ui_text(F_SMALL, px + 32, py + (38 - ui_text_h(F_SMALL)) / 2 - 1, lbl, C_GREEN);
    }

    /* right column */
    const int x = 560, w = 1260;
    ui_text(F_TINY, x, 142, "GAME DETAILS", C_TEXT3);
    int ty = 164;
    int th = ui_text_wrap(F_H1, x, ty, w, 2, d->title, C_TEXT);
    int my = ty + th + 8;

    char pd[32], meta[320];
    pretty_date(d->date, pd, sizeof pd);
    const char* src_name = "romslab.com";
    if (pd[0]) snprintf(meta, sizeof meta, "%s   ·   %s   ·   %s", pd, d->formats[0] ? d->formats : "NSP", src_name);
    else snprintf(meta, sizeof meta, "%s   ·   %s", d->formats[0] ? d->formats : "NSP", src_name);
    ui_text(F_SM, x, my, meta, C_TEXT2);

    int div_y = my + 40;
    ui_rect(x, div_y, w, 1, C_LINE2);
    int oy = div_y + 22;
    ui_text(F_TINY, x, oy, "DOWNLOAD OPTIONS", C_TEXT3);
    {
        char obuf[64];
        snprintf(obuf, sizeof obuf, "%d source%s", d->nopts, d->nopts == 1 ? "" : "s");
        ui_text_right(F_SMALL, x + w, oy + 1, obuf, C_TEXT3);
    }
    int list_y = oy + 34;

    if (d->nopts == 0) {
        int ph = 86;
        ui_round_rect(x, list_y, w, ph, 16, C_FIELD);
        const char* msg = app.detail_pending == d->id ? "Loading the download links…"
                                                        : d->err[0]          ? d->err
                                                                             : "No console-downloadable links on this game's page.";
        uint32_t mc = d->err[0] ? C_AMBER : C_TEXT2;
        ui_text(F_SM, x + 28, list_y + (ph - ui_text_h(F_SM)) / 2 - 1, msg, mc);
        if (app.detail_pending == d->id && !g_job) {
            /* spinner dots while waiting */
            double t = now_sec();
            for (int i = 0; i < 3; i++) {
                int a = 70 + (int)(185.0 * (0.5 + 0.5 * sin(t * 6.0 - (double)i * 0.8)));
                ui_circle((float)(x + w - 52 + i * 12), (float)(list_y + ph / 2), 3.2f,
                          ((uint32_t)a << 24) | 0xFFFFFFu);
            }
        }
    } else {
        const int max_show = 5;
        const int row_h = 74, row_gap = 10;
        int first = 0;
        if (app.opt_sel >= max_show) first = app.opt_sel - max_show + 1;
        for (int r = 0; r < max_show && first + r < d->nopts; r++) {
            draw_option_row(x, list_y + r * (row_h + row_gap), w, row_h, &d->opts[first + r],
                            first + r == app.opt_sel);
        }
    }

    if (app.job_state[0]) draw_job_panel(x, 808, w, 174);

    if (app.dialog_active) return;

    hint_t hints[5];
    int nh = 0;
    int active_job = job_active_now();
    if (active_job) {
        hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Cancel job"};
        hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
        hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    } else {
        const char* cross_lbl = d->nopts == 0 && !app.detail_pending ? "Retry" : "Download";
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, cross_lbl};
        if (d->nopts > 0) hints[nh++] = (hint_t){BTN_DPAD, BTN_NONE, "Choose link"};
        hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
        hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
        hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    }
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ library screen */

static int scan_dir(const char* dir, egl_entry_t* out, int max) {
    int n = 0;
    DIR* d = opendir(dir);
    if (!d) return 0;
    struct dirent* e;
    while ((e = readdir(d)) && n < max) {
        if (e->d_name[0] == '.') continue;
        char path[600];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(out[n].name, sizeof out[n].name, "%s", e->d_name);
        out[n].size = (long long)st.st_size;
        n++;
    }
    closedir(d);
    for (int i = 1; i < n; i++) {
        egl_entry_t key = out[i];
        int k = i - 1;
        while (k >= 0 && strcasecmp(out[k].name, key.name) > 0) { out[k + 1] = out[k]; k--; }
        out[k + 1] = key;
    }
    return n;
}

static void rescan_egl(void) {
    app.lib_need = 1;
    if (!app.online) {
        g_egl_roms_n = scan_dir(EGL_ROMS, g_egl_roms, 120);
        g_egl_upd_n = scan_dir(EGL_UPD, g_egl_upd, 120);
    }
}

static int draw_lib_pill(int x, int y, const char* text, uint32_t col) {
    int pw = ui_text_w(F_TINY, text) + 18;
    ui_round_rect(x, y, pw, 22, 6, (col & 0x00FFFFFFu) | 0x28000000u);
    ui_round_rect_outline(x, y, pw, 22, 6, 1, (col & 0x00FFFFFFu) | 0x88000000u);
    ui_text(F_TINY, x + 9, y + (22 - ui_text_h(F_TINY)) / 2 - 1, text, col);
    return pw + 8;
}

static void draw_library_panel(int x, int y, int w, int h, const char* title,
                               egl_entry_t* list, int n, const char* empty_t, const char* empty_s,
                               int panel_idx, int focused) {
    ui_round_rect_grad(x, y, w, h, 20, 0xFF1A1A1Eu, 0xFF101012u);
    ui_round_rect_outline(x, y, w, h, 20, focused ? 2 : 1, focused ? 0x55FFFFFFu : C_LINE);
    ui_text(F_TINY, x + 30, y + 24, title, focused ? C_TEXT : C_TEXT3);
    char cnt[48];
    snprintf(cnt, sizeof cnt, "%d file%s", n, n == 1 ? "" : "s");
    ui_text_right(F_SMALL, x + w - 30, y + 23, cnt, C_TEXT3);
    ui_rect(x + 30, y + 58, w - 60, 1, C_LINE2);

    if (n == 0) {
        ui_circle((float)(x + w / 2), (float)(y + h / 2 - 84), 26.0f, 0x12FFFFFFu);
        ui_ring((float)(x + w / 2), (float)(y + h / 2 - 84), 26.0f, 2.0f, 0x40FFFFFFu);
        ui_text_center(F_TITLE, x + w / 2, y + h / 2 - 34, empty_t, C_TEXT2);
        ui_text_center(F_SM, x + w / 2, y + h / 2 + 10, empty_s, C_TEXT3);
        return;
    }

    const int row_h = 74;
    int max_rows = (h - 96) / row_h;
    if (max_rows < 1) max_rows = 1;
    int sel = app.lib_sel[panel_idx];
    if (sel >= n) sel = n - 1;
    if (sel < 0) sel = 0;
    app.lib_sel[panel_idx] = sel;

    int top = app.lib_top[panel_idx];
    if (sel < top) top = sel;
    if (sel >= top + max_rows) top = sel - max_rows + 1;
    int max_top = n > max_rows ? n - max_rows : 0;
    if (top > max_top) top = max_top;
    if (top < 0) top = 0;
    app.lib_top[panel_idx] = top;

    int show = n - top;
    if (show > max_rows) show = max_rows;
    int row = y + 66;
    for (int r = 0; r < show; r++) {
        int idx = top + r;
        egl_entry_t* e = &list[idx];
        int is_sel = focused && (idx == sel);
        if (is_sel) {
            ui_round_rect(x + 16, row, w - 32, row_h - 6, 12, 0x16FFFFFFu);
            ui_round_rect_outline(x + 16, row, w - 32, row_h - 6, 12, 1, 0x44FFFFFFu);
        }

        char sz[32];
        fmt_bytes((double)e->size, sz, sizeof sz);
        ui_text_right(F_SMALL, x + w - 30, row + 11, sz, C_TEXT3);
        ui_text_clip(F_BODY, x + 30, row + 8, w - 60 - 125, e->name, C_TEXT);

        int bx = x + 30, by = row + 39;
        uint32_t kcol = e->keys_ok ? (!strcmp(e->key_state, "none") ? C_BLUE : C_GREEN) : C_RED2;
        const char* klbl = e->key_reason[0] ? e->key_reason : (e->keys_ok ? "KEYS OK" : "NO KEYS");
        bx += draw_lib_pill(bx, by, klbl, kcol);
        if (!e->fw_ok && strcmp(e->key_state, "none") != 0) {
            bx += draw_lib_pill(bx, by, app.fw_fetching ? "FW INSTALLING" : "NO FW", C_AMBER);
        }

        if (panel_idx == 0) {
            if (e->updates_count > 0) {
                char ub[24];
                snprintf(ub, sizeof ub, "%d UPD", e->updates_count);
                bx += draw_lib_pill(bx, by, ub, C_AMBER);
            }
            if (e->dlc_count > 0) {
                char db[24];
                snprintf(db, sizeof db, "%d DLC", e->dlc_count);
                bx += draw_lib_pill(bx, by, db, C_PURPLE);
            }
        } else {
            const char* tlbl = !strcmp(e->content_type, "dlc") ? "DLC" : "UPDATE";
            uint32_t tcol = !strcmp(e->content_type, "dlc") ? C_PURPLE : C_AMBER;
            bx += draw_lib_pill(bx, by, tlbl, tcol);
            bx += draw_lib_pill(bx, by, e->base_matched ? "LINKED" : "NO BASE", e->base_matched ? C_GREEN : C_AMBER);
        }

        const char* tid = (panel_idx == 1 && e->base_id[0]) ? e->base_id : e->title_id;
        int right_tag_reserve = is_sel ? 130 : 0;
        if (tid[0] && bx + 110 < x + w - 24 - right_tag_reserve) {
            char tb[24];
            snprintf(tb, sizeof tb, "[%s]", tid);
            ui_text_clip(F_TINY, bx + 4, by + (22 - ui_text_h(F_TINY)) / 2 - 1,
                         (x + w - 30 - right_tag_reserve) - (bx + 4), tb, C_MUTED);
        }
        if (is_sel) {
            const char* act = (!e->keys_ok || !e->fw_ok) ? "X: Fix >" : (e->wp_id > 0 ? "X: Store >" : "X: Search >");
            uint32_t acol = (!e->keys_ok || !e->fw_ok) ? C_AMBER : C_BLUE;
            ui_text_right(F_TINY, x + w - 30, by + (22 - ui_text_h(F_TINY)) / 2 - 1, act, acol);
        }

        if (!is_sel && r + 1 < show) ui_rect(x + 30, row + row_h - 3, w - 60, 1, 0x0FFFFFFF);
        row += row_h;
    }
    if (n > max_rows) {
        char more[64];
        snprintf(more, sizeof more, "Showing %d-%d of %d", top + 1, top + show, n);
        ui_text(F_SMALL, x + 30, y + h - 34, more, C_TEXT3);
    }
}

static void draw_kf_confirm(void) {
    int is_fw = (app.kf_confirm == 2);
    ui_rect(0, 0, 1920, 1080, 0xC8050507u);
    const int mw = 860, mh = 370;
    int mx = (1920 - mw) / 2, my = (1080 - mh) / 2;
    ui_round_rect(mx, my, mw, mh, 20, C_PANEL);
    ui_round_rect_outline(mx, my, mw, mh, 20, 1, C_LINE);
    ui_text(F_TINY, mx + 44, my + 34, "KEYS & FIRMWARE", C_AMBER);
    ui_text(F_H1, mx + 44, my + 60,
            is_fw ? "Firmware already up to date" : "Keys already up to date", C_TEXT);
    char cur[140];
    const char* ver = is_fw ? app.fw_ver : app.keys_ver;
    if (ver[0]) snprintf(cur, sizeof cur, "You already have the latest %s (v%s).", is_fw ? "firmware" : "keys", ver);
    else snprintf(cur, sizeof cur, "You already have the latest %s installed.", is_fw ? "firmware" : "keys");
    ui_text_clip(F_SM, mx + 44, my + 122, mw - 88, cur, C_GREEN);
    ui_text_clip(F_SM, mx + 44, my + 154, mw - 88,
                 "No new version was found on the server. Force a fresh download anyway?", C_TEXT2);

    const char* labels[2] = {"Keep current", "Force re-download"};
    const char* descs[2] = {
        "Close this dialog without downloading again",
        is_fw ? "Download and reinstall firmware from the configured source"
              : "Download and reinstall keys from the configured source"
    };
    int oy = my + 198, oh = 68, gap = 12;
    for (int i = 0; i < 2; i++) {
        int y = oy + i * (oh + gap);
        int sel = (app.kf_confirm_sel == i);
        ui_round_rect(mx + 40, y, mw - 80, oh, 12, sel ? C_PANEL2 : 0xFF101014u);
        ui_round_rect_outline(mx + 40, y, mw - 80, oh, 12, sel ? 2 : 1, sel ? C_WHITE : C_LINE2);
        ui_text(F_MED, mx + 64, y + 12, labels[i], sel ? C_TEXT : C_TEXT2);
        ui_text_clip(F_SMALL, mx + 64, y + 40, mw - 128, descs[i], C_TEXT3);
    }
    hint_t hints[3] = {
        {BTN_CROSS, BTN_NONE, "Confirm"},
        {BTN_DPAD, BTN_NONE, "Choose"},
        {BTN_CIRCLE, BTN_NONE, "Back"},
    };
    draw_hints(hints, 3);
}

static void draw_library(void) {
    draw_background();
    draw_topbar();
    ui_text(F_H1, 100, 126, "Library", C_TEXT);
    if (app.fw_fetching && app.fw_total > 0 && !strcmp(app.fw_phase, "downloading")) {
        char a[32], b[32], sub[220];
        fmt_bytes(app.fw_got, a, sizeof a);
        fmt_bytes(app.fw_total, b, sizeof b);
        snprintf(sub, sizeof sub, "EglantinePS5  ·  Downloading firmware 19.0.1 (%s / %s)", a, b);
        ui_text_clip(F_SM, 102, 188, 920, sub, C_AMBER);
    } else if (app.fw_fetching && app.fw_status[0]) {
        char sub[220];
        snprintf(sub, sizeof sub, "EglantinePS5  ·  %s", app.fw_status);
        ui_text_clip(F_SM, 102, 188, 920, sub, C_AMBER);
    } else if (app.fw_status[0] && !app.keys_fetching) {
        char sub[220];
        snprintf(sub, sizeof sub, "EglantinePS5  ·  %s%s%s", app.fw_status,
                 app.keys_status[0] ? "  ·  " : "", app.keys_status[0] ? app.keys_status : "");
        ui_text_clip(F_SM, 102, 188, 920, sub, C_TEXT3);
    } else if (app.keys_status[0]) {
        char sub[220];
        snprintf(sub, sizeof sub, "EglantinePS5  ·  %s", app.keys_status);
        ui_text_clip(F_SM, 102, 188, 920, sub, C_TEXT3);
    } else {
        ui_text(F_SM, 102, 188, "EglantinePS5  ·  /data/eglantineps5", C_TEXT3);
    }

    int right_x = 1820;
    if (app.free_known && app.free_bytes > 0) {
        char tmp[32], fb[64];
        fmt_bytes(app.free_bytes, tmp, sizeof tmp);
        snprintf(fb, sizeof fb, "%s free", tmp);
        int w = ui_text_w(F_SM, fb) + 62;
        int x = right_x - w, y = 134;
        ui_round_rect(x, y, w, 52, 26, C_FIELD);
        ui_round_rect_outline(x, y, w, 52, 26, 1, 0x22FFFFFFu);
        ui_circle((float)(x + 25), (float)(y + 26), 4.0f, C_GREEN);
        ui_text(F_SM, x + 40, y + (52 - ui_text_h(F_SM)) / 2 - 1, fb, C_TEXT);
        right_x = x - 14;
    }

    int missing_n = 0;
    for (int i = 0; i < g_egl_roms_n; i++)
        if (app.lib_loaded && !g_egl_roms[i].keys_ok) missing_n++;
    for (int i = 0; i < g_egl_upd_n; i++)
        if (app.lib_loaded && !g_egl_upd[i].keys_ok) missing_n++;

    char kpill[96];
    uint32_t kdot = C_GREEN;
    if (app.keys_fetching || app.keys_fetch_pending) {
        snprintf(kpill, sizeof kpill, "Downloading keys...");
        kdot = C_AMBER;
    } else if (!app.lib_loaded) {
        snprintf(kpill, sizeof kpill, "Checking keys...");
        kdot = C_TEXT3;
    } else if (app.kf_checking) {
        snprintf(kpill, sizeof kpill, "Checking updates...");
        kdot = C_AMBER;
    } else if (!app.keys_cfg) {
        snprintf(kpill, sizeof kpill, "Keys: edit keys.conf");
        kdot = C_MUTED;
    } else if (!app.keys_prod_ok || !app.keys_has_header) {
        snprintf(kpill, sizeof kpill, "Keys missing · Triangle");
        kdot = C_RED2;
    } else if (app.keys_upd) {
        snprintf(kpill, sizeof kpill, "Keys update v%s · Triangle", app.keys_rver[0] ? app.keys_rver : "new");
        kdot = C_AMBER;
    } else if (missing_n > 0) {
        snprintf(kpill, sizeof kpill, "%d need keys · Triangle", missing_n);
        kdot = C_AMBER;
    } else {
        if (app.keys_max_mk >= 0)
            snprintf(kpill, sizeof kpill, "Keys OK (mk00..%02x)", app.keys_max_mk);
        else
            snprintf(kpill, sizeof kpill, "Keys OK");
        kdot = C_GREEN;
    }
    int kw = ui_text_w(F_SM, kpill) + 62;
    int kx = right_x - kw, ky = 134;
    ui_round_rect(kx, ky, kw, 52, 26, C_FIELD);
    ui_round_rect_outline(kx, ky, kw, 52, 26, 1, kdot == C_GREEN ? 0x22FFFFFFu : ((kdot & 0x00FFFFFFu) | 0x66000000u));
    ui_circle((float)(kx + 25), (float)(ky + 26), 4.0f, kdot);
    ui_text(F_SM, kx + 40, ky + (52 - ui_text_h(F_SM)) / 2 - 1, kpill, C_TEXT);
    right_x = kx - 14;

    char fpill[96];
    uint32_t fdot = C_GREEN;
    if (app.fw_fetching || app.fw_fetch_pending) {
        if (!strcmp(app.fw_phase, "extracting")) snprintf(fpill, sizeof fpill, "Installing FW...");
        else if (app.fw_total > 0) snprintf(fpill, sizeof fpill, "FW %d%%", (int)(100.0 * app.fw_got / app.fw_total + 0.5));
        else snprintf(fpill, sizeof fpill, "Downloading FW...");
        fdot = C_AMBER;
    } else if (!app.lib_loaded) {
        snprintf(fpill, sizeof fpill, "Checking FW...");
        fdot = C_TEXT3;
    } else if (!app.fw_cfg) {
        snprintf(fpill, sizeof fpill, "FW: edit keys.conf");
        fdot = C_MUTED;
    } else if (app.fw_ok && app.fw_upd) {
        snprintf(fpill, sizeof fpill, "FW update v%s · R2", app.fw_rver[0] ? app.fw_rver : "new");
        fdot = C_AMBER;
    } else if (app.fw_ok) {
        snprintf(fpill, sizeof fpill, "FW %s OK", app.fw_ver[0] ? app.fw_ver : "19.0.1");
        fdot = C_GREEN;
    } else {
        snprintf(fpill, sizeof fpill, "FW missing · R2");
        fdot = C_RED2;
    }
    int fw_w = ui_text_w(F_SM, fpill) + 62;
    int fw_x = right_x - fw_w;
    ui_round_rect(fw_x, ky, fw_w, 52, 26, C_FIELD);
    ui_round_rect_outline(fw_x, ky, fw_w, 52, 26, 1, fdot == C_GREEN ? 0x22FFFFFFu : ((fdot & 0x00FFFFFFu) | 0x66000000u));
    ui_circle((float)(fw_x + 25), (float)(ky + 26), 4.0f, fdot);
    ui_text(F_SM, fw_x + 40, ky + (52 - ui_text_h(F_SM)) / 2 - 1, fpill, C_TEXT);

    draw_library_panel(100, 256, 850, 700, "GAMES", g_egl_roms, g_egl_roms_n,
                       "No games yet", "Pick a game in the store and download it.",
                       0, app.lib_panel == 0);
    draw_library_panel(970, 256, 850, 700, "UPDATES & DLC", g_egl_upd, g_egl_upd_n,
                       "No updates or DLC yet", "Updates and DLC are auto-configured here.",
                       1, app.lib_panel == 1);

    int cur_n = app.lib_panel == 0 ? g_egl_roms_n : g_egl_upd_n;
    egl_entry_t* cur_list = app.lib_panel == 0 ? g_egl_roms : g_egl_upd;
    int cur_sel = app.lib_sel[app.lib_panel];
    int sel_needs_fix = (cur_n > 0 && cur_sel >= 0 && cur_sel < cur_n &&
                         (!cur_list[cur_sel].keys_ok || !cur_list[cur_sel].fw_ok));
    hint_t hints[7];
    int nh = 0;
    if (cur_n > 0)
        hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, sel_needs_fix ? "Fix Keys/FW" : "Open in Store"};
    hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, app.keys_fetching ? "Downloading keys..." : (app.keys_upd ? "Update Keys" : "Keys")};
    hints[nh++] = (hint_t){BTN_R2, BTN_NONE, app.fw_fetching ? "Installing FW..." : (app.fw_ok ? (app.fw_upd ? "Update FW" : "FW") : "Install FW")};
    hints[nh++] = (hint_t){BTN_LSTICK, BTN_NONE, "Check updates"};
    hints[nh++] = (hint_t){BTN_L1, BTN_R1, "Panel"};
    hints[nh++] = (hint_t){BTN_SQUARE, BTN_NONE, "Downloads"};
    hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
    draw_hints(hints, nh);
    if (app.kf_confirm) draw_kf_confirm();
}

/* ------------------------------------------------------------------ downloads screen */

static uint32_t dl_state_color(const char* st) {
    if (!strcmp(st, "downloading")) return C_WHITE;
    if (!strcmp(st, "extracting")) return C_AMBER;
    if (!strcmp(st, "done")) return C_GREEN;
    if (!strcmp(st, "failed")) return C_RED2;
    if (!strcmp(st, "cancelled")) return C_MUTED;
    if (!strcmp(st, "browser")) return C_BLUE;
    return C_TEXT2;
}

static const char* dl_state_label(const char* st) {
    if (!strcmp(st, "browser")) return "Resolving link";
    if (!strcmp(st, "downloading")) return "Downloading";
    if (!strcmp(st, "extracting")) return "Unpacking";
    if (!strcmp(st, "done")) return "In Eglantine";
    if (!strcmp(st, "failed")) return "Failed";
    if (!strcmp(st, "cancelled")) return "Cancelled";
    return "Queued";
}

static void draw_downloads(void) {
    draw_background();
    draw_topbar();
    ui_text(F_H1, 100, 126, "Downloads", C_TEXT);

    int n_done = 0, n_fail = 0, n_term = 0;
    for (int i = 0; i < app.ndl; i++) {
        if (!strcmp(app.dl[i].state, "done")) n_done++;
        else if (!strcmp(app.dl[i].state, "failed")) n_fail++;
        if (job_terminal(app.dl[i].state)) n_term++;
    }

    char sub[220];
    if (app.ndl == 0)
        snprintf(sub, sizeof sub, "Queue empty  ·  downloads are saved straight into EglantinePS5");
    else
        snprintf(sub, sizeof sub, "%d active  ·  %d done  ·  %d failed  ·  use D-pad to manage jobs",
                 app.ndl_active, n_done, n_fail);
    ui_text(F_SM, 102, 188, sub, C_TEXT3);

    /* top-right action pill to clear finished/failed jobs */
    if (n_term > 0) {
        const char* clbl = "R1  Clear finished";
        int cw = ui_text_w(F_SMALL, clbl) + 36;
        int cx = 1820 - cw, cy = 140, ch = 44;
        ui_round_rect(cx, cy, cw, ch, 22, C_FIELD);
        ui_round_rect_outline(cx, cy, cw, ch, 22, 1, 0x2AFFFFFFu);
        ui_text_center(F_SMALL, cx + cw / 2, cy + (ch - ui_text_h(F_SMALL)) / 2 - 1, clbl, C_TEXT2);
    }

    if (app.ndl == 0) {
        const int x = 100, y = 260, w = 1720, h = 660;
        ui_round_rect_grad(x, y, w, h, 24, 0xFF1A1A1Eu, 0xFF101012u);
        ui_round_rect_outline(x, y, w, h, 24, 1, C_LINE);
        ui_text_center(F_TITLE, 960, 540, "No downloads yet", C_TEXT2);
        ui_text_center(F_SM, 960, 590, "Open a game in the Store, pick a download link and press Cross.", C_TEXT3);
    } else {
        const int x = 100, w = 1720, row_h = 108, gap = 12, y0 = 248;
        const int max_rows = 6;
        if (app.dl_sel >= app.ndl) app.dl_sel = app.ndl - 1;
        if (app.dl_sel < 0) app.dl_sel = 0;
        if (app.dl_sel < app.dl_top) app.dl_top = app.dl_sel;
        if (app.dl_sel >= app.dl_top + max_rows) app.dl_top = app.dl_sel - max_rows + 1;
        int max_top = app.ndl > max_rows ? app.ndl - max_rows : 0;
        if (app.dl_top > max_top) app.dl_top = max_top;
        if (app.dl_top < 0) app.dl_top = 0;

        int show = app.ndl - app.dl_top;
        if (show > max_rows) show = max_rows;
        for (int r = 0; r < show; r++) {
            int idx = app.dl_top + r;
            dl_item_t* d = &app.dl[idx];
            int sel = (idx == app.dl_sel);
            int y = y0 + r * (row_h + gap);
            int term = job_terminal(d->state);
            uint32_t accent = dl_state_color(d->state);

            if (sel) draw_focus_glow(x, y, w, row_h, 18);
            ui_round_rect_grad(x, y, w, row_h, 18, sel ? 0xFF24242Cu : 0xFF1B1B20u, sel ? 0xFF16161Bu : 0xFF111113u);
            if (sel) draw_focus_ring(x, y, w, row_h, 18);
            else ui_round_rect_outline(x, y, w, row_h, 18, 1, C_LINE);
            ui_round_rect(x + 18, y + 18, 5, row_h - 36, 3, accent);

            const char* klabel = "GAME";
            uint32_t kcol = C_RED;
            if (!strcmp(d->kind, "update")) { klabel = "UPDATE"; kcol = C_AMBER; }
            else if (!strcmp(d->kind, "dlc")) { klabel = "DLC"; kcol = C_PURPLE; }
            int tx = x + 40, ty = y + 16;
            int kw = ui_text_w(F_TINY, klabel) + 20;
            ui_round_rect(tx, ty + 4, kw, 26, 8, (kcol & 0x00FFFFFFu) | 0x2B000000u);
            ui_round_rect_outline(tx, ty + 4, kw, 26, 8, 1, (kcol & 0x00FFFFFFu) | 0x99000000u);
            ui_text(F_TINY, tx + (kw - ui_text_w(F_TINY, klabel)) / 2, ty + 4 + (26 - ui_text_h(F_TINY)) / 2 - 1, klabel, kcol);

            char title[200];
            if (d->title[0]) snprintf(title, sizeof title, "%s", d->title);
            else if (d->saved[0]) snprintf(title, sizeof title, "%s", d->saved);
            else snprintf(title, sizeof title, "Download #%d", d->id);

            double frac = d->total > 0 ? d->got / d->total : 0;
            if (frac < 0) frac = 0;
            if (frac > 1) frac = 1;
            int pct = (int)(frac * 100.0 + 0.5);
            char right[96];
            if (!strcmp(d->state, "downloading") || !strcmp(d->state, "extracting")) snprintf(right, sizeof right, "%d%%", pct);
            else if (!strcmp(d->state, "done")) snprintf(right, sizeof right, "Ready");
            else snprintf(right, sizeof right, "%s", dl_state_label(d->state));

            int action_w = 0;
            if (sel) {
                const char* act = !term ? "Cancel" : (d->wp > 0 && d->wp != 900000 ? "Open game" : "Dismiss");
                int aw = ui_text_w(F_SMALL, act) + 34;
                if (aw < 120) aw = 120;
                int ah = 36;
                int ax = x + w - 26 - aw;
                int ay = y + 14;
                uint32_t abg = !term ? 0x33FF6B7Du : C_WHITE;
                uint32_t afg = !term ? C_RED2 : C_DARK;
                ui_round_rect(ax, ay, aw, ah, 18, abg);
                if (!term) ui_round_rect_outline(ax, ay, aw, ah, 18, 1, C_RED2);
                ui_text_center(F_SMALL, ax + aw / 2, ay + (ah - ui_text_h(F_SMALL)) / 2 - 1, act, afg);
                action_w = aw + 18;
            }

            int rw = ui_text_w(F_MED, right);
            ui_text_right(F_MED, x + w - 28 - action_w, ty + 2, right, accent);

            int avail = (x + w - 28 - action_w - rw - 28) - (tx + kw + 16);
            if (avail < 60) avail = 60;
            ui_text_clip(F_TITLE, tx + kw + 16, ty, avail, title, C_TEXT);

            int bx = x + 40, bw = w - 80, by = y + 60;
            if (!strcmp(d->state, "downloading") || !strcmp(d->state, "extracting")) {
                uint32_t pc = !strcmp(d->state, "extracting") ? C_AMBER : C_WHITE;
                draw_progress_pill(bx, by, bw, 8, frac, pc);
            } else if (!strcmp(d->state, "done")) {
                draw_progress_pill(bx, by, bw, 8, 1.0, C_GREEN);
            } else {
                ui_round_rect(bx, by, bw, 8, 4, 0x1AFFFFFFu);
                if (strcmp(d->state, "failed") && strcmp(d->state, "cancelled")) {
                    double t = fmod(now_sec() * 0.35 + (double)idx * 0.13, 1.0);
                    int sw = 160;
                    int sx = bx + (int)((double)(bw - sw) * t);
                    ui_round_rect(sx, by, sw, 8, 4, 0x55FFFFFFu);
                }
            }

            char line[480];
            line[0] = 0;
            if (!strcmp(d->state, "downloading")) {
                char a[32], b[32];
                fmt_bytes(d->got, a, sizeof a);
                fmt_bytes(d->total, b, sizeof b);
                if (d->total > 0 && d->speed > 0) {
                    char sp[32], eta[40] = {0};
                    fmt_bytes(d->speed, sp, sizeof sp);
                    double rem = (d->total - d->got) / d->speed;
                    if (rem >= 1.0 && rem < 86400.0) {
                        int sec = (int)rem;
                        if (sec >= 3600) snprintf(eta, sizeof eta, "  ·  %dh %dm left", sec / 3600, (sec % 3600) / 60);
                        else if (sec >= 60) snprintf(eta, sizeof eta, "  ·  %dm %ds left", sec / 60, sec % 60);
                        else snprintf(eta, sizeof eta, "  ·  %ds left", sec);
                    }
                    snprintf(line, sizeof line, "%s  ·  %s / %s  ·  %s/s%s%s%s", d->saved[0] ? d->saved : "Downloading", a, b, sp, eta,
                             d->host[0] ? "  ·  " : "", d->host);
                } else {
                    snprintf(line, sizeof line, "%s  ·  %s / %s%s%s", d->saved[0] ? d->saved : "Downloading", a, b,
                             d->host[0] ? "  ·  " : "", d->host);
                }
            } else if (!strcmp(d->state, "extracting")) {
                char a[32], b[32];
                fmt_bytes(d->got, a, sizeof a);
                fmt_bytes(d->total, b, sizeof b);
                snprintf(line, sizeof line, "Unpacking %s  ·  %s / %s", d->saved[0] ? d->saved : "archive", a, b);
            } else if (!strcmp(d->state, "done")) {
                snprintf(line, sizeof line, "%s%s%s", d->saved[0] ? d->saved : "Saved", d->saved[0] ? "  ·  " : "",
                         "in EglantinePS5 — reopen its Library to play");
            } else if (!strcmp(d->state, "failed")) {
                snprintf(line, sizeof line, "%s", d->error[0] ? d->error : (d->message[0] ? d->message : "Download failed"));
            } else if (!strcmp(d->state, "cancelled")) {
                snprintf(line, sizeof line, "Cancelled  ·  press Cross to open game or Triangle to dismiss");
            } else {
                snprintf(line, sizeof line, "%s", d->message[0] ? d->message : dl_state_label(d->state));
            }
            uint32_t lcol = !strcmp(d->state, "failed") ? C_RED2 : C_TEXT3;
            if (line[0]) ui_text_clip(F_SMALL, bx, y + 76, bw, line, lcol);
        }
        if (app.ndl > max_rows) {
            char pos[64];
            snprintf(pos, sizeof pos, "Showing %d–%d of %d", app.dl_top + 1, app.dl_top + show, app.ndl);
            ui_text_right(F_SMALL, x + w - 8, y0 + max_rows * (row_h + gap) + 4, pos, C_TEXT3);
        }
    }

    hint_t hints[7];
    int nh = 0;
    if (app.ndl > 0 && app.dl_sel >= 0 && app.dl_sel < app.ndl) {
        dl_item_t* cur = &app.dl[app.dl_sel];
        int cur_term = job_terminal(cur->state);
        if (!cur_term) {
            hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Cancel job"};
        } else {
            if (cur->wp > 0 && cur->wp != 900000) hints[nh++] = (hint_t){BTN_CROSS, BTN_NONE, "Open game"};
            hints[nh++] = (hint_t){BTN_TRIANGLE, BTN_NONE, "Dismiss"};
        }
        if (n_term > 0) hints[nh++] = (hint_t){BTN_R1, BTN_NONE, "Clear finished"};
    }
    hints[nh++] = (hint_t){BTN_CIRCLE, BTN_NONE, "Back"};
    hints[nh++] = (hint_t){BTN_OPTIONS, BTN_NONE, "Library"};
    draw_hints(hints, nh);
}

/* ------------------------------------------------------------------ library / dialog / input logic */

static void start_job_for_selected_option(void) {
    if (g_job) return;
    if (app.job_state[0] && !job_terminal(app.job_state) && !app.autotest_mode) return;
    if (app.autotest_mode) return;
    if (app.opt_sel < 0 || app.opt_sel >= app.d.nopts) return;
    app.job_id = 0;
    app.job_state[0] = 0;
    app.job_err[0] = 0;
    app.job_msg[0] = 0;
    app.job_saved[0] = 0;
    app.job_browser[0] = 0;
    app.dialog_active = 0;
    app.dialog_running = 0;
    app.dialog_close_requested = 0;
    app.dialog_close_attempts = 0;
    app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
    app.dialog_failed = 0;
    send_start_download();
}

static void open_search_osk(void) {
    app.search_open = 1;
    snprintf(app.search_buf, sizeof app.search_buf, "%s", app.search_query);
    app.osk_row = 1;
    app.osk_col = 0;
}

static void submit_search_osk(void) {
    app.search_open = 0;
    app.search_focus = 0;
    /* trim leading/trailing spaces */
    char* s = app.search_buf;
    while (*s == ' ') s++;
    char trimmed[96];
    snprintf(trimmed, sizeof trimmed, "%s", s);
    size_t len = strlen(trimmed);
    while (len > 0 && trimmed[len - 1] == ' ') trimmed[--len] = 0;
    if (strcmp(app.search_query, trimmed) != 0) {
        snprintf(app.search_query, sizeof app.search_query, "%s", trimmed);
        if (app.search_query[0]) app.cat_sel = 0; /* search across All Games first */
        trigger_catalog_reload();
    }
}

static void handle_search_osk_input(void) {
    if (g_hits[PB_B]) {
        app.search_open = 0;
        return;
    }
    if (g_hits[PB_START] || g_hits[PB_R2]) {
        submit_search_osk();
        return;
    }
    if (g_hits[PB_X]) {
        size_t len = strlen(app.search_buf);
        if (len > 0) app.search_buf[len - 1] = 0;
        return;
    }
    if (g_hits[PB_Y]) {
        size_t len = strlen(app.search_buf);
        if (len + 1 < sizeof app.search_buf) {
            app.search_buf[len] = ' ';
            app.search_buf[len + 1] = 0;
        }
        return;
    }
    int cols = (app.osk_row == 4) ? 4 : 10;
    if (g_hits[PB_LEFT]) app.osk_col = (app.osk_col + cols - 1) % cols;
    if (g_hits[PB_RIGHT]) app.osk_col = (app.osk_col + 1) % cols;
    if (g_hits[PB_UP]) {
        int prev_row = app.osk_row;
        app.osk_row = (app.osk_row + 4) % 5;
        if (prev_row == 4 && app.osk_row < 4) app.osk_col = (app.osk_col * 10) / 4;
        else if (prev_row < 4 && app.osk_row == 4) app.osk_col = (app.osk_col * 4) / 10;
    }
    if (g_hits[PB_DOWN]) {
        int prev_row = app.osk_row;
        app.osk_row = (app.osk_row + 1) % 5;
        if (prev_row == 4 && app.osk_row < 4) app.osk_col = (app.osk_col * 10) / 4;
        else if (prev_row < 4 && app.osk_row == 4) app.osk_col = (app.osk_col * 4) / 10;
    }
    if (g_hits[PB_A]) {
        if (app.osk_row < 4) {
            size_t len = strlen(app.search_buf);
            if (len + 1 < sizeof app.search_buf) {
                app.search_buf[len] = OSK_ROWS[app.osk_row][app.osk_col][0];
                app.search_buf[len + 1] = 0;
            }
        } else {
            if (app.osk_col == 0) { /* SPACE */
                size_t len = strlen(app.search_buf);
                if (len + 1 < sizeof app.search_buf) {
                    app.search_buf[len] = ' ';
                    app.search_buf[len + 1] = 0;
                }
            } else if (app.osk_col == 1) { /* BACKSPACE */
                size_t len = strlen(app.search_buf);
                if (len > 0) app.search_buf[len - 1] = 0;
            } else if (app.osk_col == 2) { /* CLEAR */
                app.search_buf[0] = 0;
            } else if (app.osk_col == 3) { /* SEARCH */
                submit_search_osk();
            }
        }
    }
}

static void open_library_screen(void) {
    app.screen = SCR_LIBRARY;
    app.kf_confirm = 0;
    app.kf_check_pending = 1;
    app.lib_need = 1;
    rescan_egl();
}

static void handle_catalog_input(void) {
    if (!app.online) {
        if (g_hits[PB_A] && !g_job) request_status();
        if (g_hits[PB_START]) { open_library_screen(); }
        if (g_hits[PB_X]) { app.screen = SCR_DOWNLOADS; app.dl_last_poll = 0; }
        return;
    }
    if (app.search_open) {
        handle_search_osk_input();
        return;
    }
    if (g_hits[PB_R3] || g_hits[PB_TOUCHPAD]) {
        open_search_osk();
        return;
    }
    if (g_hits[PB_B] && app.search_query[0]) {
        app.search_query[0] = 0;
        app.search_focus = 0;
        trigger_catalog_reload();
        return;
    }
    if (app.search_focus) {
        if (g_hits[PB_A]) { open_search_osk(); return; }
        if (g_hits[PB_DOWN] || g_hits[PB_B]) { app.search_focus = 0; return; }
        if (g_hits[PB_R1] || g_hits[PB_L1]) {
            app.search_focus = 0;
            if (app.ncats > 0) {
                app.cat_sel = (app.cat_sel + (g_hits[PB_R1] ? 1 : app.ncats - 1)) % app.ncats;
                trigger_catalog_reload();
            }
        }
        if (g_hits[PB_Y]) { app.sort_idx = (app.sort_idx + 1) % 3; trigger_catalog_reload(); }
        if (g_hits[PB_START]) { open_library_screen(); }
        if (g_hits[PB_X]) { app.screen = SCR_DOWNLOADS; app.dl_last_poll = 0; }
        return;
    }
    int n = app.n;
    if (n > 0) {
        if (g_hits[PB_RIGHT]) { if (app.sel < n - 1) app.sel++; }
        if (g_hits[PB_LEFT]) { if (app.sel > 0) app.sel--; }
        if (g_hits[PB_DOWN]) {
            int ns = app.sel + COLS;
            if (ns < n) app.sel = ns;
            else if (app.sel < n - 1) app.sel = n - 1;
        }
        if (g_hits[PB_UP]) {
            int ns = app.sel - COLS;
            if (ns >= 0) app.sel = ns;
            else app.search_focus = 1;
        }
        if (g_hits[PB_R2]) { int ns = app.sel + COLS * VIS_ROWS; if (ns < n) app.sel = ns; else if (n > 0) app.sel = n - 1; }
        if (g_hits[PB_L2]) { int ns = app.sel - COLS * VIS_ROWS; if (ns >= 0) app.sel = ns; }
        int nr = app.sel / COLS;
        if (nr < app.top_row) app.top_row = nr;
        if (nr >= app.top_row + VIS_ROWS) app.top_row = nr - VIS_ROWS + 1;
        if (app.top_row < 0) app.top_row = 0;
        int max_top = n > 0 ? (n - 1) / COLS - VIS_ROWS + 1 : 0;
        if (max_top < 0) max_top = 0;
        if (app.top_row > max_top) app.top_row = max_top;

        if (g_hits[PB_A]) {
            cat_item_t* it = &app.items[app.sel];
            app.detail_return_screen = SCR_CATALOG;
            app.screen = SCR_DETAIL;
            memset(&app.d, 0, sizeof app.d);
            app.d.id = it->id;
            app.d.media = it->media;
            snprintf(app.d.title, sizeof app.d.title, "%s", it->title);
            snprintf(app.d.date, sizeof app.d.date, "%s", it->date);
            snprintf(app.d.formats, sizeof app.d.formats, "%s", it->fmt);
            app.d.installed = it->ready;
            app.detail_id = it->id;
            app.opt_sel = 0;
            app.autotest_mode = 0;
            app.job_id = 0;
            app.job_state[0] = 0;
            app.job_err[0] = 0;
            app.job_msg[0] = 0;
            app.job_saved[0] = 0;
            app.dialog_active = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            request_detail(it->id);
            if (!cover_find(it->media)) request_cover(it->media);
        }
        if (!app.cat_eof && app.n > 0 && app.n < app.total && app.sel >= app.n - 12 && !app.cat_pending && !g_job && app.gen_loaded == app.gen) {
            request_catalog(app.n, 1);
        }
    } else if (g_hits[PB_UP]) {
        app.search_focus = 1;
    }
    if (g_hits[PB_R1] || g_hits[PB_L1]) {
        if (app.ncats > 0) {
            app.cat_sel = (app.cat_sel + (g_hits[PB_R1] ? 1 : app.ncats - 1)) % app.ncats;
            trigger_catalog_reload();
        }
    }
    if (g_hits[PB_Y]) {
        app.sort_idx = (app.sort_idx + 1) % 3;
        trigger_catalog_reload();
    }
    if (g_hits[PB_START]) {
        open_library_screen();
    }
    if (g_hits[PB_X]) {
        app.screen = SCR_DOWNLOADS;
        app.dl_last_poll = 0;
    }
}

static void open_game_detail_by_id(int wp_id, const char* fallback_title) {
    if (wp_id <= 0 || wp_id == 900000) return;
    app.screen = SCR_DETAIL;
    memset(&app.d, 0, sizeof app.d);
    app.d.id = wp_id;
    snprintf(app.d.title, sizeof app.d.title, "%s", (fallback_title && *fallback_title) ? fallback_title : "Loading…");
    app.detail_id = wp_id;
    app.opt_sel = 0;
    app.autotest_mode = 0;
    app.job_id = 0;
    app.job_state[0] = 0;
    app.job_err[0] = 0;
    app.job_msg[0] = 0;
    app.job_saved[0] = 0;
    app.dialog_active = 0;
    app.dialog_running = 0;
    app.dialog_close_requested = 0;
    app.dialog_close_attempts = 0;
    app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
    app.dialog_failed = 0;
    request_detail(wp_id);
}

static void handle_downloads_input(void) {
    if (g_hits[PB_B] || g_hits[PB_X]) { app.screen = SCR_CATALOG; return; }
    if (g_hits[PB_START]) { open_library_screen(); return; }
    if (g_hits[PB_L1]) { app.dl_last_poll = 0; return; }
    if (app.ndl <= 0) return;

    if (g_hits[PB_DOWN] && app.dl_sel < app.ndl - 1) app.dl_sel++;
    if (g_hits[PB_UP] && app.dl_sel > 0) app.dl_sel--;
    if (g_hits[PB_R2]) { app.dl_sel += 6; if (app.dl_sel >= app.ndl) app.dl_sel = app.ndl - 1; }
    if (g_hits[PB_L2]) { app.dl_sel -= 6; if (app.dl_sel < 0) app.dl_sel = 0; }

    if (g_hits[PB_R1]) {
        int removed = 0;
        int out_n = 0;
        for (int i = 0; i < app.ndl; i++) {
            if (job_terminal(app.dl[i].state)) {
                dl_hide_id(app.dl[i].id);
                removed++;
            } else {
                app.dl[out_n++] = app.dl[i];
            }
        }
        if (removed > 0) {
            app.ndl = out_n;
            if (app.dl_sel >= app.ndl) app.dl_sel = app.ndl > 0 ? app.ndl - 1 : 0;
        }
        return;
    }

    if (app.dl_sel < 0 || app.dl_sel >= app.ndl) return;
    dl_item_t* cur = &app.dl[app.dl_sel];
    int term = job_terminal(cur->state);

    if (g_hits[PB_A]) {
        if (!term) {
            if (!g_job) request_cancel_job_id(cur->id);
        } else if (cur->wp > 0 && cur->wp != 900000) {
            app.detail_return_screen = SCR_DOWNLOADS;
            open_game_detail_by_id(cur->wp, cur->title);
        } else {
            dl_hide_id(cur->id);
            memmove(&app.dl[app.dl_sel], &app.dl[app.dl_sel + 1], sizeof(dl_item_t) * (size_t)(app.ndl - app.dl_sel - 1));
            app.ndl--;
            if (app.dl_sel >= app.ndl) app.dl_sel = app.ndl > 0 ? app.ndl - 1 : 0;
        }
        return;
    }

    if (g_hits[PB_Y]) {
        if (!term) {
            if (!g_job) request_cancel_job_id(cur->id);
        } else {
            dl_hide_id(cur->id);
            memmove(&app.dl[app.dl_sel], &app.dl[app.dl_sel + 1], sizeof(dl_item_t) * (size_t)(app.ndl - app.dl_sel - 1));
            app.ndl--;
            if (app.dl_sel >= app.ndl) app.dl_sel = app.ndl > 0 ? app.ndl - 1 : 0;
        }
    }
}

static void handle_detail_input(void) {
    if (app.dialog_active) return; /* the browser overlay owns the controller */
    if (g_hits[PB_X]) { app.screen = SCR_DOWNLOADS; app.dl_last_poll = 0; return; }
    if (g_hits[PB_B]) {
        if (app.job_state[0] && !job_terminal(app.job_state) && app.job_id > 0 && !g_job) {
            request_cancel_job();
            return;
        }
        app.screen = (app.detail_return_screen == SCR_LIBRARY || app.detail_return_screen == SCR_DOWNLOADS)
                         ? app.detail_return_screen
                         : SCR_CATALOG;
        app.detail_need = 0;
        return;
    }
    if (g_hits[PB_START]) { open_library_screen(); return; }
    if (app.d.nopts > 0 && !job_active_now()) {
        if (g_hits[PB_DOWN]) { if (app.opt_sel < app.d.nopts - 1) app.opt_sel++; }
        if (g_hits[PB_UP]) { if (app.opt_sel > 0) app.opt_sel--; }
    }
    if (g_hits[PB_A]) {
        if (app.autotest_mode) return;
        if (!app.online) { request_status(); return; }
        if (g_job) return;
        if (app.job_state[0] && !job_terminal(app.job_state)) return;
        if (app.d.nopts == 0) {
            if (!app.detail_pending) request_detail(app.detail_id);
            return;
        }
        start_job_for_selected_option();
    }
}

static void clean_search_title(const char* filename, char* out, size_t cap) {
    size_t n = 0;
    int sp = 1;
    for (const unsigned char* p = (const unsigned char*)(filename ? filename : ""); *p && n + 1 < cap; p++) {
        unsigned char c = *p;
        if (c == '[' || c == '(') break;
        if (c == '.' && (!strncasecmp((const char*)p, ".nsp", 4) || !strncasecmp((const char*)p, ".xci", 4) ||
                         !strncasecmp((const char*)p, ".nsz", 4) || !strncasecmp((const char*)p, ".nup", 4)))
            break;
        if (c == '_' || c == '-') {
            if (!sp) { out[n++] = ' '; sp = 1; }
        } else if (c == ' ' || c == '\t') {
            if (!sp) { out[n++] = ' '; sp = 1; }
        } else {
            out[n++] = (char)c;
            sp = 0;
        }
    }
    while (n > 0 && out[n - 1] == ' ') n--;
    out[n] = 0;
}

static void handle_library_input(void) {
    if (app.kf_confirm) {
        if (g_hits[PB_UP] || g_hits[PB_DOWN]) app.kf_confirm_sel ^= 1;
        if (g_hits[PB_B]) { app.kf_confirm = 0; return; }
        if (g_hits[PB_A]) {
            int mode = app.kf_confirm;
            int choice = app.kf_confirm_sel;
            app.kf_confirm = 0;
            if (choice == 1 && app.online) {
                if (mode == 1) request_fetch_keys(1);
                else if (mode == 2) request_fetch_fw(1);
            }
        }
        return;
    }
    if (g_hits[PB_X]) { app.screen = SCR_DOWNLOADS; app.dl_last_poll = 0; return; }
    if (g_hits[PB_B] || g_hits[PB_START]) { app.screen = SCR_CATALOG; return; }
    if (g_hits[PB_L3] && app.online) {
        request_kf_check(1);
        return;
    }
    if (g_hits[PB_Y]) {
        if (app.online && !app.keys_fetching && !app.keys_fetch_pending) {
            if (app.keys_cfg && app.keys_prod_ok && app.keys_title_ok && !app.keys_upd) {
                app.kf_confirm = 1;
                app.kf_confirm_sel = 0;
            } else {
                request_fetch_keys(1);
            }
        }
        return;
    }
    if (g_hits[PB_R2]) {
        if (app.online && !app.fw_fetching && !app.fw_fetch_pending) {
            if (app.fw_cfg && app.fw_ok && !app.fw_upd) {
                app.kf_confirm = 2;
                app.kf_confirm_sel = 0;
            } else {
                request_fetch_fw(1);
            }
        }
        return;
    }
    if (g_hits[PB_L1] || g_hits[PB_R1] || g_hits[PB_LEFT] || g_hits[PB_RIGHT]) {
        app.lib_panel ^= 1;
        return;
    }
    int n = app.lib_panel == 0 ? g_egl_roms_n : g_egl_upd_n;
    egl_entry_t* list = app.lib_panel == 0 ? g_egl_roms : g_egl_upd;
    if (n > 0) {
        int* sel = &app.lib_sel[app.lib_panel];
        if (g_hits[PB_DOWN] && *sel < n - 1) (*sel)++;
        if (g_hits[PB_UP] && *sel > 0) (*sel)--;
        if (g_hits[PB_A] && *sel >= 0 && *sel < n) {
            egl_entry_t* cur = &list[*sel];
            if (!cur->keys_ok) {
                if (app.online && !app.keys_fetching && !app.keys_fetch_pending) request_fetch_keys(1);
            } else if (!cur->fw_ok) {
                if (app.online && !app.fw_fetching && !app.fw_fetch_pending) request_fetch_fw(1);
            } else if (cur->wp_id > 0) {
                app.detail_return_screen = SCR_LIBRARY;
                open_game_detail_by_id(cur->wp_id, cur->catalog_title[0] ? cur->catalog_title : cur->name);
                logmsg("library -> open store wp=%d (%s)", cur->wp_id, cur->name);
            } else {
                char q[96];
                clean_search_title(cur->name, q, sizeof q);
                snprintf(app.search_query, sizeof app.search_query, "%s", q);
                app.cat_sel = 0;
                app.search_focus = 0;
                app.screen = SCR_CATALOG;
                trigger_catalog_reload();
                logmsg("library -> fallback store search q='%s'", app.search_query);
            }
        }
    }
}

/* ------------------------------------------------------------------ dialog + polling orchestration */

static void update_download_flow(void) {
    unsigned int now = SDL_GetTicks();
    int in_browser = app.job_state[0] && !strcmp(app.job_state, "browser");

    if (app.job_id > 0 && !job_terminal(app.job_state) && !g_job) {
        if (now - app.job_last_poll > 450) {
            app.job_last_poll = now;
            request_job_poll();
        }
    }

    /* open the provider page in the in-app browser dialog */
    if (in_browser && !app.dialog_active && !app.job_dialog_attempted && !g_job) {
        if (app.job_browser[0]) {
            app.job_dialog_attempted = 1;
            if (browser_dialog_init() != 0) {
                app.dialog_failed = 1;
                logmsg("dialog init failed");
            } else if (browser_dialog_open(app.job_browser) != 0) {
                app.dialog_failed = 1;
                logmsg("dialog open failed for %.100s err=0x%x", app.job_browser, (unsigned)browser_dialog_error());
            } else {
                app.dialog_active = 1;
                app.dialog_running = 0;
                app.dialog_close_requested = 0;
                app.dialog_close_attempts = 0;
                app.dialog_opened_ms = now;
                request_opened(app.job_id);
                logmsg("dialog opened for job %d: %.100s", app.job_id, app.job_browser);
            }
        }
    }

    if (app.dialog_active) {
        int st = browser_dialog_status();
        if (st == 2) app.dialog_running = 1;
        int finished = (st <= 0 || st == 3 || (st == 1 && (app.dialog_running || now - app.dialog_opened_ms > 5000)));
        if (finished) {
            app.dialog_active = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            int code = browser_dialog_error();
            logmsg("dialog closed (status %d err=0x%x)", st, (unsigned)code);
            if (in_browser && app.job_id > 0 && !g_job && !app.dialog_cancel_sent) {
                app.dialog_cancel_sent = 1;
                request_cancel_job();
            }
        } else if (!in_browser) {
            /* the link was captured (or the job ended): close the dialog and
               wait for the common dialog to report FINISHED before releasing input */
            if (app.job_id > 0 && app.dialog_close_attempts < 3 &&
                (!app.dialog_close_requested || (int)(now - app.dialog_close_next_ms) >= 0)) {
                int rc = browser_dialog_close();
                app.dialog_close_requested = 1;
                app.dialog_close_attempts++;
                app.dialog_close_next_ms = now + 2000;
                logmsg("dialog close request %d rc=0x%x", app.dialog_close_attempts, (unsigned)rc);
            } else if (app.dialog_close_attempts >= 3 && (int)(now - app.dialog_close_next_ms) >= 0) {
                logmsg("dialog close timed out; releasing input");
                app.dialog_active = 0;
                app.dialog_close_requested = 0;
                app.dialog_close_attempts = 0;
            }
        }
    }

    /* if the browser closed before the job finished (or failed to open), cancel
       the waiting job once — not on every frame while the stale poll catches up */
    if (in_browser && !app.dialog_active && app.job_dialog_attempted && app.job_id > 0 && !g_job &&
        !app.dialog_cancel_sent) {
        app.dialog_cancel_sent = 1;
        request_cancel_job();
    }
}

static void update_cover_prefetch(void) {
    if (!app.online || g_job || app.cover_pending_media || job_active_now()) return;
    if (app.screen == SCR_DETAIL) {
        if (app.d.media > 0 && !cover_find(app.d.media)) {
            request_cover(app.d.media);
            return;
        }
    }
    if (app.screen != SCR_CATALOG || app.n == 0) return;
    /* selected tile first */
    if (app.sel >= 0 && app.sel < app.n) {
        cat_item_t* sel = &app.items[app.sel];
        if (sel->media > 0 && !cover_find(sel->media)) {
            request_cover(sel->media);
            return;
        }
    }
    for (int r = 0; r < VIS_ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            int idx = (app.top_row + r) * COLS + c;
            if (idx >= app.n) break;
            cat_item_t* it = &app.items[idx];
            if (it->media > 0 && !cover_find(it->media)) {
                request_cover(it->media);
                return;
            }
        }
    }
}

/* ------------------------------------------------------------------ main */

int main(void) {
    mkdir_p_simple(EGL_ROOT);
    mkdir_p_simple(EGL_ROMS);
    mkdir_p_simple(EGL_UPD);
    mkdir_p_simple("/data/switchstore");
    {
        char old[256];
        snprintf(old, sizeof old, "%s.old", LOG_FILE);
        rename(LOG_FILE, old);
    }
    logmsg("Switch Store %s booting", APP_VERSION);
    memset(&app, 0, sizeof app);
    app.gen = 1;
    app.sort_idx = 0;
    load_conf();
    if (app.autotest_url[0]) logmsg("autotest url: %s", app.autotest_url);

    if (ui_init() != 0) { logmsg("ui_init failed"); return 1; }
    pad_open();
    logmsg("entering main loop");

    unsigned int last_status_ms = 0;
    unsigned int frames = 0;
    unsigned int start_ms = SDL_GetTicks();
    last_status_ms = start_ms - 30000;

    while (g_running) {
        Uint32 now = SDL_GetTicks();
        for (int b = 0; b < PB_COUNT; b++) g_hits[b] = 0;
        pump_events();
        input_update(now);

        if (g_job && g_job->done) {
            job_t* done_job = g_job;
            g_job = NULL;
            __sync_synchronize();
            consume_job(done_job);
            free(done_job);
        }

        /* ---- service heartbeat + auto start ---- */
        if (!g_job) {
            if (now - last_status_ms > (app.online ? 4000 : 2200)) {
                last_status_ms = now;
                request_status();
            }
        }
        /* if the service is down, push the bundled service to elfldr */
        if (!g_job && app.online == 0 && app.status_fails >= 1 &&
            (app.last_svc_try == 0 || now - app.last_svc_try > 6000)) {
            request_start_service();
        }

        /* ---- first data loads ---- */
        if (app.online && !app.cats_loaded && !g_job) request_categories();
        if (app.online && app.keys_fetch_need && !app.keys_fetch_pending && !g_job) request_fetch_keys(app.keys_fetch_force);
        if (app.online && app.fw_fetch_need && !app.fw_fetch_pending && !g_job) request_fetch_fw(app.fw_fetch_force);
        if (app.online && app.kf_check_need && !g_job) request_kf_check(1);
        if (app.online && (app.keys_fetching || app.fw_fetching || app.kf_checking) && !app.lib_pending && !g_job &&
            (now - app.keys_poll_ms > 900)) {
            app.keys_poll_ms = now;
            request_library();
        }
        if (app.online && (app.lib_need || !app.lib_loaded) && !app.lib_pending && !g_job) request_library();
        if (app.detail_need && app.screen == SCR_DETAIL && !app.detail_pending && !g_job) {
            int want = app.detail_need;
            app.detail_need = 0;
            request_detail(want);
        }

        /* ---- catalogue loading ---- */
        if (app.online && app.screen == SCR_CATALOG && app.cats_loaded && !g_job && !app.cat_pending) {
            if (app.gen_loaded != app.gen) {
                request_catalog(0, 0);
            } else if (!app.cat_eof && app.n > 0 && app.n < app.total && app.sel >= app.n - 12) {
                request_catalog(app.n, 1);
            }
        }

        /* ---- autotest (only when /data/switchstore.conf has autotest=) ---- */
        if (app.autotest_url[0] && app.online && !app.autotest_started && !g_job && !app.job_post_pending) {
            app.autotest_started = 1;
            app.autotest_mode = 1;
            memset(&app.d, 0, sizeof app.d);
            app.d.id = 900000;
            snprintf(app.d.title, sizeof app.d.title, "Capture test");
            snprintf(app.d.date, sizeof app.d.date, "2026-01-01");
            snprintf(app.d.formats, sizeof app.d.formats, "NSP");
            app.screen = SCR_DETAIL;
            app.detail_id = 900000;
            app.job_id = 0;
            app.job_state[0] = 0;
            app.job_err[0] = 0;
            app.job_msg[0] = 0;
            app.job_saved[0] = 0;
            app.dialog_active = 0;
            app.dialog_running = 0;
            app.dialog_close_requested = 0;
            app.dialog_close_attempts = 0;
            app.job_dialog_attempted = 0;
    app.dialog_cancel_sent = 0;
            app.dialog_failed = 0;
            send_start_download();
        }

        /* ---- downloads list poll (feeds the Downloads tab + window) ---- */
        if (app.online && !g_job && !app.dl_pending) {
            unsigned int dl_interval = app.screen == SCR_DOWNLOADS
                                           ? 700u
                                           : ((app.ndl_active > 0 || job_active_now()) ? 1200u : 6000u);
            if (app.dl_last_poll == 0 || now - app.dl_last_poll >= dl_interval) request_jobs();
        }

        /* ---- input ---- */
        if (!app.dialog_active) {
            if (app.screen == SCR_CATALOG) handle_catalog_input();
            else if (app.screen == SCR_DETAIL) handle_detail_input();
            else if (app.screen == SCR_DOWNLOADS) handle_downloads_input();
            else handle_library_input();
        }

        update_download_flow();
        update_cover_prefetch();

        /* ---- draw ---- */
        ui_begin();
        if (app.screen == SCR_CATALOG) draw_catalog();
        else if (app.screen == SCR_DETAIL) draw_detail();
        else if (app.screen == SCR_DOWNLOADS) draw_downloads();
        else draw_library();
        if (!frames) SDL_ClearError();
        ui_end();
        if (++frames == 1) logmsg("first frame presented (sdl error='%s')", SDL_GetError());
        SDL_Delay(16);
    }

    logmsg("shutting down");
    free(app.items);
    app.items = NULL;
    cover_clear_all();
    ui_shutdown();
    return 0;
}
