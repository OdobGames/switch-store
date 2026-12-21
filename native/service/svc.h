// Switch Store console service (switchd) - shared declarations.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define SVC_PORT 34279
#define DATA_ROOT "/data/switchstore"
#define CATALOG_FILE DATA_ROOT "/catalog.tsv"
#define COVERS_DIR DATA_ROOT "/covers"
#define POSTS_DIR DATA_ROOT "/posts"
#define DL_DIR DATA_ROOT "/downloads"
#define LIB_FILE DATA_ROOT "/library.tsv"
#define LOG_FILE DATA_ROOT "/service.log"
#define EGL_ROOT "/data/eglantineps5"
#define EGL_ROMS "/data/eglantineps5/roms"
#define EGL_UPD "/data/eglantineps5/updates"
#define EGL_FW "/data/eglantineps5/firmware"

void slog(const char* fmt, ...);
void mkdir_p(const char* path);
void safe_filename(const char* in, char* out, size_t cap);
void url_encode(const char* in, char* out, size_t cap);
void url_decode(const char* in, char* out, size_t cap);
int ends_ci(const char* s, const char* suf);
int contains_ci(const char* hay, const char* needle);
void json_escape(const char* in, char* out, size_t cap);
long long now_ms(void);

/* Cookies from the PS5 browser (NKCookie.jar.db) */
void cookies_apply_host(void* curl_handle, const char* host);
void cookies_apply_browser(void* curl_handle, const char* url);

/* Archive extraction (libarchive): returns 0 on success. */
typedef struct {
    const char* archive_path;
    const char* dest_dir;
    volatile int* cancel;
    volatile long long* done_bytes;
    volatile long long* total_bytes;
    int extract_all; /* 1: extract every regular file (bundle fallback), keeping the directory layout */
    char err[256];
} extract_req_t;
int extract_archive(extract_req_t* req);

/* nsz.c: rebuild a compressed .nsz into a plain .nsp (0 on success). */
int nsz_to_nsp(const char* in_path, const char* out_path, volatile int* cancel, volatile long long* done,
               char* err, size_t errcap);

/* Extract firmware .nca files from an archive into dest_dir (flattening both
   <id>.nca and <id>.nca/00 layouts). Returns extracted NCA count or -1. */
int extract_firmware_archive(const char* archive_path, const char* dest_dir,
                             volatile int* extracted_out, char* err, size_t errcap);

/* Recursively find prod.keys and title.keys inside an archive (case-insensitive,
   ignoring __MACOSX/ and dotfiles) and write them atomically to prod_out/title_out. */
int extract_keys_archive(const char* archive_path, const char* prod_out, const char* title_out,
                         int* got_prod, int* got_title, char* err, size_t errcap);

/* Browser link capture (capture.c): while the in-app PS5 WebBrowserDialog is
   showing a locked file-host page (e.g. DataNodes), scan the browser's network
   process memory (read-only via kernel_proc_copyout) for the ready signed
   download URL and validate it with a range request before using it. */
typedef struct {
    const char* page_url;
    const char* provider_host;
    const char* expected_filename;
    volatile int* cancel;
    int timeout_sec;
    char out_url[2048];
    char out_filename[256];
    long long out_size;
} capture_req_t;
int capture_find_url(capture_req_t* req);

/* DataNodes turnstile/rand/dl-token probe from the live browser memory. */
typedef struct {
    const char* code;
    volatile int* cancel;
    int timeout_sec;
    int ntokens;
    char tokens[8][2048];
    long long best_ts;
    char dl_token[128];
    char rand[128];
    char referer[320];
} dn_capture_t;
int capture_datanodes(dn_capture_t* out);
