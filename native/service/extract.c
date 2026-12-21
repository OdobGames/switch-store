// Archive extraction on the console using libarchive (zip / rar / rar5 / 7z),
// paired with a 16 MB async double/ring-buffered writer, preallocation, and a
// direct zero-decompression fast-path for uncompressed RAR5 (Store) entries.
#include "svc.h"
#include <archive.h>
#include <archive_entry.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>

static const char* PASSWORDS[] = {
    "", "DLPSGAME.COM", "[DLPSGAME.COM]", "SuperPSX", "www.DLPSGAME.COM",
    "downloadgameps3.com", "hako", "pippo", "romslab", "switch", NULL
};

static int wanted_file(const char* name) {
    return ends_ci(name, ".nsp") || ends_ci(name, ".xci") || ends_ci(name, ".nsz") || ends_ci(name, ".nup");
}

/* ------------------------------------------------------------------ 16 MB async writer ring */

#define EXT_SLOT_SIZE (4 * 1024 * 1024)
#define EXT_SLOTS 4

typedef struct {
    int fd;
    volatile int* cancel;
    volatile long long* done_bytes;
    unsigned char* slots[EXT_SLOTS];
    size_t lens[EXT_SLOTS];
    int head;
    int tail;
    int count;
    int eof;
    int abort_flag;
    int err_no;
    int started;
    pthread_t th;
    pthread_mutex_t mu;
    pthread_cond_t not_full;
    pthread_cond_t not_empty;
} ext_writer_t;

static void* writer_thread_fn(void* arg) {
    ext_writer_t* w = (ext_writer_t*)arg;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while (w->count == 0 && !w->eof && !w->abort_flag) {
            pthread_cond_wait(&w->not_empty, &w->mu);
        }
        if (w->abort_flag || (w->count == 0 && w->eof)) {
            pthread_mutex_unlock(&w->mu);
            break;
        }
        int idx = w->head;
        unsigned char* buf = w->slots[idx];
        size_t len = w->lens[idx];
        pthread_mutex_unlock(&w->mu);

        size_t off = 0;
        int werr = 0;
        while (off < len) {
            if (w->abort_flag || (w->cancel && *w->cancel)) { werr = ECANCELED; break; }
            ssize_t n = write(w->fd, buf + off, len - off);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                werr = errno ? errno : EIO;
                break;
            }
            off += (size_t)n;
        }

        pthread_mutex_lock(&w->mu);
        if (werr && !w->err_no) {
            w->err_no = werr;
            w->abort_flag = 1;
        } else if (!werr && w->done_bytes) {
            *w->done_bytes += (long long)len;
        }
        w->head = (w->head + 1) % EXT_SLOTS;
        w->count--;
        pthread_cond_broadcast(&w->not_full);
        pthread_mutex_unlock(&w->mu);
        if (werr) break;
    }
    return NULL;
}

static int ext_writer_init(ext_writer_t* w, int fd, volatile int* cancel, volatile long long* done_bytes) {
    memset(w, 0, sizeof *w);
    w->fd = fd;
    w->cancel = cancel;
    w->done_bytes = done_bytes;
    for (int i = 0; i < EXT_SLOTS; i++) {
        w->slots[i] = malloc(EXT_SLOT_SIZE);
        if (!w->slots[i]) {
            for (int k = 0; k < i; k++) free(w->slots[k]);
            return -1;
        }
    }
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->not_full, NULL);
    pthread_cond_init(&w->not_empty, NULL);
    if (pthread_create(&w->th, NULL, writer_thread_fn, w) != 0) {
        for (int i = 0; i < EXT_SLOTS; i++) free(w->slots[i]);
        pthread_cond_destroy(&w->not_empty);
        pthread_cond_destroy(&w->not_full);
        pthread_mutex_destroy(&w->mu);
        return -1;
    }
    w->started = 1;
    return 0;
}

static unsigned char* ext_writer_acquire(ext_writer_t* w) {
    pthread_mutex_lock(&w->mu);
    while (w->count == EXT_SLOTS && !w->abort_flag && !w->err_no) {
        if (w->cancel && *w->cancel) {
            w->err_no = ECANCELED;
            w->abort_flag = 1;
            break;
        }
        pthread_cond_wait(&w->not_full, &w->mu);
    }
    unsigned char* p = (!w->abort_flag && !w->err_no) ? w->slots[w->tail] : NULL;
    pthread_mutex_unlock(&w->mu);
    return p;
}

static void ext_writer_commit(ext_writer_t* w, size_t len) {
    pthread_mutex_lock(&w->mu);
    w->lens[w->tail] = len;
    w->tail = (w->tail + 1) % EXT_SLOTS;
    w->count++;
    pthread_cond_signal(&w->not_empty);
    pthread_mutex_unlock(&w->mu);
}

static int ext_writer_finish(ext_writer_t* w, int abort_now) {
    if (!w->started) return w->err_no;
    pthread_mutex_lock(&w->mu);
    if (abort_now) w->abort_flag = 1;
    w->eof = 1;
    pthread_cond_broadcast(&w->not_empty);
    pthread_cond_broadcast(&w->not_full);
    pthread_mutex_unlock(&w->mu);
    pthread_join(w->th, NULL);
    int err = w->err_no;
    for (int i = 0; i < EXT_SLOTS; i++) free(w->slots[i]);
    pthread_cond_destroy(&w->not_empty);
    pthread_cond_destroy(&w->not_full);
    pthread_mutex_destroy(&w->mu);
    w->started = 0;
    return err;
}

/* ------------------------------------------------------------------ RAR5 Store fast-path */

static int rd_vint(const unsigned char* buf, size_t len, size_t* pos, uint64_t* out) {
    uint64_t v = 0;
    int shift = 0;
    while (*pos < len && shift < 64) {
        unsigned char b = buf[(*pos)++];
        v |= (uint64_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            *out = v;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

/* Extract uncompressed (method=0 Store) wanted files directly from RAR5 without
 * libarchive overhead. Returns:
 *   0 = extracted completely and deleted archive
 *   1 = fallback to libarchive (not RAR5, compressed, encrypted, split, etc.)
 *  -1 = fatal I/O error or cancelled (req->err filled) */
static int try_fast_rar5_store(extract_req_t* req) {
    typedef struct {
        off_t data_off;
        uint64_t size;
        char base[300];
    } rar5_item_t;

    int in = open(req->archive_path, O_RDONLY);
    if (in < 0) return 1;
    struct stat ast;
    if (fstat(in, &ast) != 0 || ast.st_size < 16) {
        close(in);
        return 1;
    }
    uint64_t file_sz = (uint64_t)ast.st_size;

    unsigned char sig[8];
    static const unsigned char RAR5_SIG[8] = {0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x01, 0x00};
    if (pread(in, sig, 8, 0) != 8 || memcmp(sig, RAR5_SIG, 8) != 0) {
        close(in);
        return 1;
    }

    rar5_item_t* items = calloc(64, sizeof(rar5_item_t));
    if (!items) { close(in); return 1; }
    int nitems = 0;
    int fallback = 0;

    uint64_t off = 8;
    unsigned char hbuf[4096];
    while (off + 8 <= file_sz) {
        size_t want = sizeof hbuf;
        if (file_sz - off < want) want = (size_t)(file_sz - off);
        ssize_t r = pread(in, hbuf, want, (off_t)off);
        if (r < 8) { fallback = 1; break; }
        size_t pos = 4; /* skip head CRC32 */
        uint64_t hsz = 0;
        if (rd_vint(hbuf, (size_t)r, &pos, &hsz) != 0 || hsz < 2 || hsz > 65536) { fallback = 1; break; }
        size_t hdr_start = pos;
        if (hdr_start + hsz > (size_t)r) { fallback = 1; break; }
        size_t hdr_end = hdr_start + (size_t)hsz;

        uint64_t htype = 0, hflags = 0, extra_sz = 0, data_sz = 0;
        if (rd_vint(hbuf, hdr_end, &pos, &htype) != 0 ||
            rd_vint(hbuf, hdr_end, &pos, &hflags) != 0) {
            fallback = 1;
            break;
        }
        if ((hflags & 0x01u) && rd_vint(hbuf, hdr_end, &pos, &extra_sz) != 0) { fallback = 1; break; }
        if ((hflags & 0x02u) && rd_vint(hbuf, hdr_end, &pos, &data_sz) != 0) { fallback = 1; break; }

        if (htype == 4) { /* encrypted archive header */
            fallback = 1;
            break;
        }

        uint64_t data_off = off + (uint64_t)hdr_end;
        if (data_off + data_sz > file_sz) { fallback = 1; break; }

        if (htype == 2) {
            uint64_t fflags = 0, unp_sz = 0, attr = 0, comp_info = 0, host_os = 0, name_len = 0;
            if (rd_vint(hbuf, hdr_end, &pos, &fflags) != 0 ||
                rd_vint(hbuf, hdr_end, &pos, &unp_sz) != 0 ||
                rd_vint(hbuf, hdr_end, &pos, &attr) != 0) {
                fallback = 1;
                break;
            }
            if (fflags & 0x02u) { if (pos + 4 > hdr_end) { fallback = 1; break; } pos += 4; }
            if (fflags & 0x04u) { if (pos + 4 > hdr_end) { fallback = 1; break; } pos += 4; }
            if (rd_vint(hbuf, hdr_end, &pos, &comp_info) != 0 ||
                rd_vint(hbuf, hdr_end, &pos, &host_os) != 0 ||
                rd_vint(hbuf, hdr_end, &pos, &name_len) != 0) {
                fallback = 1;
                break;
            }
            if (name_len == 0 || name_len >= 1024 || pos + name_len > hdr_end) { fallback = 1; break; }
            char rawname[1024];
            memcpy(rawname, hbuf + pos, (size_t)name_len);
            rawname[name_len] = 0;

            if ((fflags & 0x01u) == 0) { /* regular file */
                char base[300];
                safe_filename(rawname, base, sizeof base);
                if (wanted_file(base)) {
                    uint64_t method = (comp_info >> 7) & 7u;
                    int has_enc_extra = 0;
                    if (extra_sz > 0 && extra_sz <= hdr_end) {
                        size_t epos = hdr_end - (size_t)extra_sz;
                        while (epos < hdr_end) {
                            uint64_t rsz = 0, rtype = 0;
                            if (rd_vint(hbuf, hdr_end, &epos, &rsz) != 0) { has_enc_extra = 1; break; }
                            size_t rec_start = epos;
                            if (rsz == 0 || rec_start + rsz > hdr_end) { has_enc_extra = 1; break; }
                            if (rd_vint(hbuf, rec_start + (size_t)rsz, &epos, &rtype) != 0) { has_enc_extra = 1; break; }
                            if (rtype == 0x01u) { has_enc_extra = 1; break; }
                            epos = rec_start + (size_t)rsz;
                        }
                    }
                    if (method != 0 || (hflags & 0x18u) != 0 || (fflags & 0x08u) != 0 ||
                        has_enc_extra || data_sz != unp_sz || data_sz == 0 || nitems >= 64) {
                        fallback = 1;
                        break;
                    }
                    items[nitems].data_off = (off_t)data_off;
                    items[nitems].size = data_sz;
                    snprintf(items[nitems].base, sizeof items[nitems].base, "%s", base);
                    nitems++;
                }
            }
        }
        off = data_off + data_sz;
        if (htype == 5) break;
    }

    if (fallback || nitems == 0) {
        free(items);
        close(in);
        return 1;
    }

    slog("extract: fast RAR5 Store path (%d file(s))", nitems);
    for (int i = 0; i < nitems; i++) {
        char dest[600], part[640];
        snprintf(dest, sizeof dest, "%s/%s", req->dest_dir, items[i].base);
        snprintf(part, sizeof part, "%s.part", dest);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            snprintf(req->err, sizeof req->err, "cannot write %s: %d", part, errno);
            free(items);
            close(in);
            return -1;
        }
        if (items[i].size > 0) ftruncate(fd, (off_t)items[i].size);

        ext_writer_t w;
        if (ext_writer_init(&w, fd, req->cancel, req->done_bytes) != 0) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "out of memory");
            free(items);
            close(in);
            return -1;
        }

        uint64_t rem = items[i].size;
        off_t cur = items[i].data_off;
        int canceled = 0, rerr = 0;
        while (rem > 0) {
            if (req->cancel && *req->cancel) { canceled = 1; break; }
            unsigned char* slot = ext_writer_acquire(&w);
            if (!slot) { rerr = w.err_no ? w.err_no : EIO; break; }
            size_t want = rem > EXT_SLOT_SIZE ? EXT_SLOT_SIZE : (size_t)rem;
            size_t got = 0;
            while (got < want) {
                if (req->cancel && *req->cancel) { canceled = 1; break; }
                ssize_t n = pread(in, slot + got, want - got, cur + (off_t)got);
                if (n <= 0) {
                    if (n < 0 && errno == EINTR) continue;
                    rerr = errno ? errno : EIO;
                    break;
                }
                got += (size_t)n;
            }
            if (got > 0 && !canceled && !rerr) ext_writer_commit(&w, got);
            if (canceled || rerr) break;
            cur += (off_t)got;
            rem -= got;
        }
        int werr = ext_writer_finish(&w, canceled || rerr);
        if (canceled || werr == ECANCELED) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "cancelled");
            free(items);
            close(in);
            return -1;
        }
        if (rerr || werr) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "fast copy failed (%d)", rerr ? rerr : werr);
            free(items);
            close(in);
            return -1;
        }
        fsync(fd);
        close(fd);
        if (rename(part, dest) != 0) {
            unlink(part);
            snprintf(req->err, sizeof req->err, "rename failed (%d)", errno);
            free(items);
            close(in);
            return -1;
        }
        slog("extract: fast wrote %s (%llu bytes)", dest, (unsigned long long)items[i].size);
    }

    free(items);
    close(in);
    unlink(req->archive_path);
    return 0;
}

/* ------------------------------------------------------------------ libarchive fallback (4 MB + async writer) */

static struct archive* open_archive(const char* path, const char* pw) {
    struct archive* a = archive_read_new();
    if (!a) return NULL;
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (pw && *pw) archive_read_add_passphrase(a, pw);
    if (archive_read_open_filename(a, path, 4 * 1024 * 1024) != ARCHIVE_OK) {
        archive_read_free(a);
        return NULL;
    }
    return a;
}

/* Build a sanitized relative dest path from an archive pathname, keeping the
   directory layout (bundle fallback). Returns 0 when nothing usable remains. */
static int safe_relpath(const char* pathname, char* out, size_t cap) {
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s", pathname);
    size_t n = 0;
    out[0] = 0;
    char* seg = strtok(tmp, "/\\");
    while (seg) {
        char comp[256];
        safe_filename(seg, comp, sizeof comp);
        size_t l = strlen(comp);
        if (n + l + 2 > cap) break;
        if (n) out[n++] = '/';
        memcpy(out + n, comp, l);
        n += l;
        seg = strtok(NULL, "/\\");
    }
    out[n] = 0;
    return n > 0;
}

static int run_extract(struct archive* a, extract_req_t* req, int* extracted, int* canceled) {
    struct archive_entry* entry = NULL;
    int rc;
    int last_err_rc = ARCHIVE_OK;
    *extracted = 0;
    *canceled = 0;
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        if (req->cancel && *req->cancel) {
            snprintf(req->err, sizeof req->err, "cancelled");
            *canceled = 1;
            return -1;
        }
        const char* pathname = archive_entry_pathname(entry);
        if (!pathname) continue;
        if (archive_entry_filetype(entry) != AE_IFREG) continue;
        char base[300];
        safe_filename(pathname, base, sizeof base);
        char dest[600], part[640];
        if (req->extract_all) {
            char rel[512];
            if (!safe_relpath(pathname, rel, sizeof rel)) {
                archive_read_data_skip(a);
                continue;
            }
            snprintf(dest, sizeof dest, "%s/%s", req->dest_dir, rel);
            char* slash = strrchr(dest, '/');
            if (slash) { *slash = 0; mkdir_p(dest); *slash = '/'; }
        } else {
            if (!wanted_file(base)) {
                slog("extract: skipping %s", pathname);
                archive_read_data_skip(a);
                continue;
            }
            snprintf(dest, sizeof dest, "%s/%s", req->dest_dir, base);
        }
        snprintf(part, sizeof part, "%s.part", dest);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            snprintf(req->err, sizeof req->err, "cannot write %s: %d", part, errno);
            return -1;
        }
        if (archive_entry_size_is_set(entry)) {
            la_int64_t esz = archive_entry_size(entry);
            if (esz > 0) ftruncate(fd, (off_t)esz);
        }
        ext_writer_t w;
        if (ext_writer_init(&w, fd, req->cancel, req->done_bytes) != 0) {
            close(fd);
            unlink(part);
            snprintf(req->err, sizeof req->err, "out of memory");
            return -1;
        }

        long long written = 0;
        ssize_t n = 0;
        int eof = 0;
        while (!eof) {
            if (req->cancel && *req->cancel) {
                ext_writer_finish(&w, 1);
                close(fd);
                unlink(part);
                snprintf(req->err, sizeof req->err, "cancelled");
                *canceled = 1;
                return -1;
            }
            unsigned char* slot = ext_writer_acquire(&w);
            if (!slot) {
                int werr = w.err_no;
                ext_writer_finish(&w, 1);
                close(fd);
                unlink(part);
                if (werr == ECANCELED) {
                    snprintf(req->err, sizeof req->err, "cancelled");
                    *canceled = 1;
                } else {
                    snprintf(req->err, sizeof req->err, "disk write failed (%d)", werr);
                }
                return -1;
            }
            size_t fill = 0;
            while (fill < EXT_SLOT_SIZE) {
                if (req->cancel && *req->cancel) { *canceled = 1; break; }
                n = archive_read_data(a, slot + fill, EXT_SLOT_SIZE - fill);
                if (n <= 0) {
                    if (n == 0) eof = 1;
                    break;
                }
                fill += (size_t)n;
                written += n;
            }
            if (fill > 0 && !*canceled && n >= 0) ext_writer_commit(&w, fill);
            if (*canceled) {
                ext_writer_finish(&w, 1);
                close(fd);
                unlink(part);
                snprintf(req->err, sizeof req->err, "cancelled");
                return -1;
            }
            if (n < 0) {
                ext_writer_finish(&w, 1);
                close(fd);
                unlink(part);
                snprintf(req->err, sizeof req->err, "extract error: %s",
                         archive_error_string(a) ? archive_error_string(a) : "bad data");
                return -1;
            }
        }
        int werr = ext_writer_finish(&w, 0);
        if (werr != 0) {
            close(fd);
            unlink(part);
            if (werr == ECANCELED) {
                snprintf(req->err, sizeof req->err, "cancelled");
                *canceled = 1;
            } else {
                snprintf(req->err, sizeof req->err, "disk write failed (%d)", werr);
            }
            return -1;
        }
        fsync(fd);
        close(fd);
        if (rename(part, dest) != 0) {
            unlink(part);
            snprintf(req->err, sizeof req->err, "rename failed (%d)", errno);
            return -1;
        }
        (*extracted)++;
        slog("extract: wrote %s (%lld bytes)", dest, written);
    }
    last_err_rc = rc;
    if (rc == ARCHIVE_EOF) return 0;
    if (archive_errno(a) == 0 && *extracted > 0) return 0;
    snprintf(req->err, sizeof req->err, "archive error: %s",
             archive_error_string(a) ? archive_error_string(a) : "corrupt archive");
    slog("extract: failed rc=%d errno=%d (%s)", last_err_rc, archive_errno(a), req->err);
    return -1;
}

int extract_archive(extract_req_t* req) {
    req->err[0] = 0;
    mkdir_p(req->dest_dir);

    if (!req->extract_all) {
        int fast = try_fast_rar5_store(req);
        if (fast == 0) return 0;
        if (fast < 0) return -1;
    }

    char last_err[256] = "archive could not be opened";
    for (int i = 0; PASSWORDS[i]; i++) {
        struct archive* a = open_archive(req->archive_path, PASSWORDS[i]);
        if (!a) continue;
        int extracted = 0, canceled = 0;
        req->err[0] = 0;
        int r = run_extract(a, req, &extracted, &canceled);
        int aerr = archive_errno(a);
        archive_read_close(a);
        archive_read_free(a);
        if (r == 0) {
            slog("extract: done with password '%s' (%d files)", PASSWORDS[i][0] ? PASSWORDS[i] : "(none)", extracted);
            if (extracted == 0) {
                snprintf(req->err, sizeof req->err, req->extract_all
                         ? "archive contained no regular files"
                         : "archive did not contain .nsp/.xci/.nsz/.nup files");
                return -1;
            }
            unlink(req->archive_path);
            return 0;
        }
        if (canceled) return -1;
        if (extracted > 0) return -1; /* real extraction error, not a password problem */
        if (aerr == EINVAL || aerr == EPERM || aerr == EACCES) {
            /* wrong password / encrypted entry: try the next known password */
            snprintf(last_err, sizeof last_err, "%s", req->err[0] ? req->err : "encrypted archive");
            continue;
        }
        snprintf(last_err, sizeof last_err, "%s", req->err[0] ? req->err : "archive error");
        /* try next password only when the archive looks encrypted */
        if (!strcasestr(req->err, "pass") && !strcasestr(req->err, "encrypt") && !strcasestr(req->err, "decrypt"))
            break;
    }
    snprintf(req->err, sizeof req->err, "%s", last_err);
    return -1;
}

static int fw_nca_target_name(const char* pathname, char* out, size_t cap) {
    if (!pathname || !pathname[0]) return 0;
    size_t len = strlen(pathname);
    if (ends_ci(pathname, ".nca")) {
        safe_filename(pathname, out, cap);
        return ends_ci(out, ".nca");
    }
    /* Directory-style firmware dumps: <32hex>.nca/00 or <32hex>.cnmt.nca/00 */
    if (len > 7 && ends_ci(pathname, ".nca/00")) {
        char parent[512];
        size_t plen = len - 3;
        if (plen >= sizeof parent) plen = sizeof parent - 1;
        memcpy(parent, pathname, plen);
        parent[plen] = 0;
        safe_filename(parent, out, cap);
        return ends_ci(out, ".nca");
    }
    return 0;
}

int extract_firmware_archive(const char* archive_path, const char* dest_dir,
                             volatile int* extracted_out, char* err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (extracted_out) *extracted_out = 0;
    mkdir_p(dest_dir);

    struct archive* a = archive_read_new();
    if (!a) {
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (archive_read_open_filename(a, archive_path, 2 * 1024 * 1024) != ARCHIVE_OK) {
        if (err && errcap)
            snprintf(err, errcap, "cannot open firmware zip: %s",
                     archive_error_string(a) ? archive_error_string(a) : "bad archive");
        archive_read_free(a);
        return -1;
    }

    unsigned char* buf = malloc(256 * 1024);
    if (!buf) {
        archive_read_free(a);
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }

    struct archive_entry* entry = NULL;
    int rc;
    int count = 0;
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        if (archive_entry_filetype(entry) != AE_IFREG) continue;
        const char* pathname = archive_entry_pathname(entry);
        char name[300];
        if (!fw_nca_target_name(pathname, name, sizeof name)) {
            archive_read_data_skip(a);
            continue;
        }
        char dest[600], part[640];
        snprintf(dest, sizeof dest, "%s/%s", dest_dir, name);
        snprintf(part, sizeof part, "%s.part", dest);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            if (err && errcap) snprintf(err, errcap, "cannot write %s (%d)", name, errno);
            free(buf);
            archive_read_close(a);
            archive_read_free(a);
            return -1;
        }
        ssize_t n;
        while ((n = archive_read_data(a, buf, 256 * 1024)) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, (size_t)(n - off));
                if (w <= 0) {
                    if (errno == EINTR) continue;
                    close(fd);
                    unlink(part);
                    free(buf);
                    if (err && errcap) snprintf(err, errcap, "disk write failed (%d)", errno);
                    archive_read_close(a);
                    archive_read_free(a);
                    return -1;
                }
                off += w;
            }
        }
        if (n < 0) {
            close(fd);
            unlink(part);
            free(buf);
            if (err && errcap)
                snprintf(err, errcap, "firmware extract error: %s",
                         archive_error_string(a) ? archive_error_string(a) : "bad data");
            archive_read_close(a);
            archive_read_free(a);
            return -1;
        }
        close(fd);
        if (rename(part, dest) != 0) {
            unlink(part);
            free(buf);
            if (err && errcap) snprintf(err, errcap, "rename failed (%d)", errno);
            archive_read_close(a);
            archive_read_free(a);
            return -1;
        }
        count++;
        if (extracted_out) *extracted_out = count;
    }

    free(buf);
    if (rc != ARCHIVE_EOF && count == 0) {
        if (err && errcap)
            snprintf(err, errcap, "firmware archive error: %s",
                     archive_error_string(a) ? archive_error_string(a) : "corrupt");
        archive_read_close(a);
        archive_read_free(a);
        return -1;
    }
    archive_read_close(a);
    archive_read_free(a);
    return count;
}

/* Recursively search an archive for prod.keys and title.keys (case-insensitive
   basename, ignoring __MACOSX/ metadata and dotfiles) and write them atomically
   to prod_out / title_out. Caps each extracted key file at 4 MiB. */
int extract_keys_archive(const char* archive_path, const char* prod_out, const char* title_out,
                         int* got_prod, int* got_title, char* err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (got_prod) *got_prod = 0;
    if (got_title) *got_title = 0;
    int want_prod = (prod_out && prod_out[0]);
    int want_title = (title_out && title_out[0]);
    if (!archive_path || !archive_path[0] || (!want_prod && !want_title)) {
        if (err && errcap) snprintf(err, errcap, "nothing to extract");
        return -1;
    }

    struct archive* a = archive_read_new();
    if (!a) {
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (archive_read_open_filename(a, archive_path, 256 * 1024) != ARCHIVE_OK) {
        if (err && errcap)
            snprintf(err, errcap, "cannot open keys archive: %s",
                     archive_error_string(a) ? archive_error_string(a) : "bad archive");
        archive_read_free(a);
        return -1;
    }

    unsigned char* buf = malloc(64 * 1024);
    if (!buf) {
        archive_read_free(a);
        if (err && errcap) snprintf(err, errcap, "out of memory");
        return -1;
    }

    const size_t MAX_KEY_BYTES = 4 * 1024 * 1024;
    int found_p = 0, found_t = 0;
    struct archive_entry* entry = NULL;
    int rc;
    while ((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        if (archive_entry_filetype(entry) != AE_IFREG) continue;
        const char* pathname = archive_entry_pathname(entry);
        if (!pathname || !pathname[0]) {
            archive_read_data_skip(a);
            continue;
        }
        if (strstr(pathname, "__MACOSX/") || strstr(pathname, "__MACOSX\\")) {
            archive_read_data_skip(a);
            continue;
        }
        const char* base = pathname;
        const char* s1 = strrchr(pathname, '/');
        const char* s2 = strrchr(pathname, '\\');
        const char* sep = (s1 && s2) ? (s1 > s2 ? s1 : s2) : (s1 ? s1 : s2);
        if (sep) base = sep + 1;
        if (!base[0] || base[0] == '.') {
            archive_read_data_skip(a);
            continue;
        }

        const char* target = NULL;
        int* flag = NULL;
        if (want_prod && !found_p && !strcasecmp(base, "prod.keys")) {
            target = prod_out;
            flag = &found_p;
        } else if (want_title && !found_t && !strcasecmp(base, "title.keys")) {
            target = title_out;
            flag = &found_t;
        } else {
            archive_read_data_skip(a);
            continue;
        }

        char part[640];
        snprintf(part, sizeof part, "%s.part", target);
        int fd = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            if (err && errcap) snprintf(err, errcap, "cannot write %s (%d)", base, errno);
            free(buf);
            archive_read_close(a);
            archive_read_free(a);
            return -1;
        }
        size_t total = 0;
        int bad = 0;
        ssize_t n;
        while ((n = archive_read_data(a, buf, 64 * 1024)) > 0) {
            if (total + (size_t)n > MAX_KEY_BYTES) {
                bad = 1;
                break;
            }
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(fd, buf + off, (size_t)(n - off));
                if (w <= 0) {
                    if (errno == EINTR) continue;
                    bad = 1;
                    break;
                }
                off += w;
            }
            if (bad) break;
            total += (size_t)n;
        }
        if (n < 0) bad = 1;
        if (close(fd) != 0) bad = 1;
        if (bad || total < 32 || rename(part, target) != 0) {
            unlink(part);
            if (bad && n < 0) {
                if (err && errcap)
                    snprintf(err, errcap, "keys archive read error: %s",
                             archive_error_string(a) ? archive_error_string(a) : "bad data");
                free(buf);
                archive_read_close(a);
                archive_read_free(a);
                return -1;
            }
            continue;
        }
        *flag = 1;
        if ((!want_prod || found_p) && (!want_title || found_t)) break;
    }

    free(buf);
    archive_read_close(a);
    archive_read_free(a);
    if (got_prod) *got_prod = found_p;
    if (got_title) *got_title = found_t;
    if (!found_p && !found_t) {
        if (err && errcap && !err[0])
            snprintf(err, errcap, "archive did not contain prod.keys or title.keys");
        return -1;
    }
    return 0;
}
