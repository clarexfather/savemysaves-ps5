#include "saves.h"
#include "config.h"
#include "meta_cache.h"
#include "cJSON.h"
#include "miniz.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mbedtls/sha256.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define SMS_MAX_DIR_DEPTH     16
#define SMS_MAX_ZIP_FILES     8192
#define SMS_MAX_ZIP_UNCOMP    (32ULL * 1024 * 1024 * 1024)

static bool is_hex_uid(const char *name);

bool saves_is_valid_title_id(const char *name) {
    if (!name || strlen(name) != 9) return false;
    if (strncmp(name, "PPSA", 4) != 0 && strncmp(name, "CUSA", 4) != 0) return false;
    for (int i = 4; i < 9; i++) {
        if (!isdigit((unsigned char)name[i])) return false;
    }
    return true;
}

static void fsync_dir_path(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

static void fsync_file_path(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

typedef struct {
    char abs_path[512];
    char rel_path[256]; /* relative to base_home */
    uint64_t size;
    int64_t mtime;
    uint64_t ino;
} FileEntry;

typedef struct {
    FileEntry *items;
    size_t count;
    size_t cap;
} FileList;

static void fl_init(FileList *fl) {
    fl->items = NULL;
    fl->count = 0;
    fl->cap = 0;
}

static void fl_free(FileList *fl) {
    free(fl->items);
    fl->items = NULL;
    fl->count = 0;
    fl->cap = 0;
}

static bool fl_push(FileList *fl, const char *abs_path, const char *rel_path,
                    uint64_t size, int64_t mtime, uint64_t ino) {
    if (fl->count == fl->cap) {
        size_t ncap = fl->cap ? fl->cap * 2 : 32;
        FileEntry *ni = (FileEntry *)realloc(fl->items, ncap * sizeof(FileEntry));
        if (!ni) return false;
        fl->items = ni;
        fl->cap = ncap;
    }
    FileEntry *e = &fl->items[fl->count++];
    snprintf(e->abs_path, sizeof(e->abs_path), "%s", abs_path);
    snprintf(e->rel_path, sizeof(e->rel_path), "%s", rel_path);
    e->size = size;
    e->mtime = mtime;
    e->ino = ino;
    return true;
}

static int fl_cmp(const void *a, const void *b) {
    const FileEntry *fa = (const FileEntry *)a;
    const FileEntry *fb = (const FileEntry *)b;
    return strcmp(fa->rel_path, fb->rel_path);
}

static bool collect_dir_recursive(const char *base_home, const char *rel_dir, FileList *fl, int depth) {
    if (depth > SMS_MAX_DIR_DEPTH) return false;

    char full_dir[512];
    int fn = snprintf(full_dir, sizeof(full_dir), "%s/%s", base_home, rel_dir);
    if (fn < 0 || (size_t)fn >= sizeof(full_dir)) return false;

    DIR *d = opendir(full_dir);
    if (!d) {
        return (errno == ENOENT);
    }

    bool ok = true;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        char child_rel[256];
        char child_abs[512];
        int rn = snprintf(child_rel, sizeof(child_rel), "%s/%s", rel_dir, ent->d_name);
        int an = snprintf(child_abs, sizeof(child_abs), "%s/%s", base_home, child_rel);
        if (rn < 0 || (size_t)rn >= sizeof(child_rel) ||
            an < 0 || (size_t)an >= sizeof(child_abs)) {
            ok = false;
            break;
        }

        struct stat st;
        if (lstat(child_abs, &st) != 0) {
            ok = false;
            break;
        }
        if (S_ISLNK(st.st_mode)) continue;

        if (S_ISDIR(st.st_mode)) {
            if (!collect_dir_recursive(base_home, child_rel, fl, depth + 1)) {
                ok = false;
                break;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (!fl_push(fl, child_abs, child_rel, (uint64_t)st.st_size, (int64_t)st.st_mtime, (uint64_t)st.st_ino)) {
                ok = false;
                break;
            }
        }
    }
    closedir(d);
    return ok;
}

static bool collect_save_files_base(const char *base_home, const char *title_id, bool is_ps5, FileList *fl) {
    if (!saves_is_valid_title_id(title_id)) return false;
    char data_rel[128];
    char meta_rel[128];
    if (is_ps5) {
        snprintf(data_rel, sizeof(data_rel), "savedata_prospero/%s", title_id);
        snprintf(meta_rel, sizeof(meta_rel), "savedata_prospero_meta/user/%s", title_id);
    } else {
        snprintf(data_rel, sizeof(data_rel), "savedata/%s", title_id);
        snprintf(meta_rel, sizeof(meta_rel), "savedata_meta/user/%s", title_id);
    }

    if (!collect_dir_recursive(base_home, data_rel, fl, 0)) return false;
    if (!collect_dir_recursive(base_home, meta_rel, fl, 0)) return false;

    if (fl->count > 1) {
        qsort(fl->items, fl->count, sizeof(FileEntry), fl_cmp);
    }
    return true;
}

static bool collect_save_files(const char *uid, const char *title_id, bool is_ps5, FileList *fl) {
    if (!is_hex_uid(uid) || !saves_is_valid_title_id(title_id)) return false;
    char home[128];
    snprintf(home, sizeof(home), "/user/home/%s", uid);
    return collect_save_files_base(home, title_id, is_ps5, fl);
}

static void remove_dir_recursive(const char *path) {
    DIR *d = opendir(path);
    if (!d) {
        remove(path);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[512];
        snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_dir_recursive(child);
        } else {
            remove(child);
        }
    }
    closedir(d);
    rmdir(path);
}

bool saves_check_free_space(const char *path, uint64_t required_bytes) {
    struct statvfs vfs;
    if (statvfs(path, &vfs) != 0) {
        /* If statvfs is unavailable on a given mount, don't spuriously block */
        return true;
    }
    uint64_t avail = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
    return avail >= required_bytes;
}

bool saves_is_mounted(const char *uid, const char *title_id, bool is_ps5) {
    if (!title_id || !title_id[0]) return false;

    int count = getfsstat(NULL, 0, MNT_NOWAIT);
    if (count <= 0) return false;

    size_t buf_sz = (size_t)(count + 8) * sizeof(struct statfs);
    struct statfs *mnts = (struct statfs *)malloc(buf_sz);
    if (!mnts) return false;

    int got = getfsstat(mnts, (long)buf_sz, MNT_NOWAIT);
    if (got <= 0) {
        free(mnts);
        return false;
    }

    char needle_data[128];
    snprintf(needle_data, sizeof(needle_data), "%s/%s",
             is_ps5 ? "savedata_prospero" : "savedata", title_id);

    bool mounted = false;
    for (int i = 0; i < got; i++) {
        const char *from = mnts[i].f_mntfromname;
        const char *on   = mnts[i].f_mntonname;
        if (strstr(from, needle_data) != NULL || strstr(on, needle_data) != NULL) {
            mounted = true;
            break;
        }
        /* Also match PFS/savedata mounts referencing both title_id and savedata/uid */
        if (strstr(from, title_id) != NULL &&
            ((uid && uid[0] && strstr(from, uid) != NULL) || strstr(from, "sdimg_") != NULL)) {
            mounted = true;
            break;
        }
        if (strstr(on, title_id) != NULL &&
            (strstr(on, "savedata") != NULL || strstr(from, "sdimg_") != NULL)) {
            mounted = true;
            break;
        }
    }

    free(mnts);
    return mounted;
}

bool saves_wait_if_mounted(const char *uid, const char *title_id, bool is_ps5,
                           int max_wait_sec, ProgressCb cb, void *ud) {
    if (!saves_is_mounted(uid, title_id, is_ps5)) return true;
    for (int s = 0; s < max_wait_sec; s++) {
        if (cb) cb("Aguardando o sistema liberar o save...", 0, 0, ud);
        sleep(1);
        if (!saves_is_mounted(uid, title_id, is_ps5)) return true;
    }
    return !saves_is_mounted(uid, title_id, is_ps5);
}

char *saves_debug_mounts_json(void) {
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return NULL;

    int count = getfsstat(NULL, 0, MNT_NOWAIT);
    if (count > 0) {
        size_t buf_sz = (size_t)(count + 8) * sizeof(struct statfs);
        struct statfs *mnts = (struct statfs *)malloc(buf_sz);
        if (mnts) {
            int got = getfsstat(mnts, (long)buf_sz, MNT_NOWAIT);
            for (int i = 0; i < got; i++) {
                cJSON *o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "type", mnts[i].f_fstypename);
                cJSON_AddStringToObject(o, "from", mnts[i].f_mntfromname);
                cJSON_AddStringToObject(o, "on", mnts[i].f_mntonname);
                cJSON_AddItemToArray(arr, o);
            }
            free(mnts);
        }
    }

    char *out = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return out;
}

typedef struct {
    char path[512];
    time_t mtime;
} BackupEntry;

static int bkp_cmp_desc(const void *a, const void *b) {
    const BackupEntry *ba = (const BackupEntry *)a;
    const BackupEntry *bb = (const BackupEntry *)b;
    if (bb->mtime != ba->mtime) return (bb->mtime > ba->mtime) ? 1 : -1;
    return strcmp(bb->path, ba->path);
}

void saves_prune_backups(const char *uid, const char *title_id, int keep_max) {
    if (keep_max < 1) keep_max = 1;
    DIR *d = opendir(SMS_BACKUP_DIR);
    if (!d) return;

    char prefix[96];
    snprintf(prefix, sizeof(prefix), "%s_%s_", uid, title_id);
    size_t plen = strlen(prefix);

    BackupEntry *list = (BackupEntry *)malloc(64 * sizeof(BackupEntry));
    if (!list) {
        closedir(d);
        return;
    }
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < 64) {
        if (strncmp(ent->d_name, prefix, plen) != 0) continue;
        char full[512];
        snprintf(full, sizeof(full), "%s/%s", SMS_BACKUP_DIR, ent->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            snprintf(list[count].path, sizeof(list[count].path), "%s", full);
            list[count].mtime = st.st_mtime;
            count++;
        }
    }
    closedir(d);

    if (count > keep_max) {
        qsort(list, (size_t)count, sizeof(BackupEntry), bkp_cmp_desc);
        for (int i = keep_max; i < count; i++) {
            remove(list[i].path);
        }
    }
    free(list);
}

static bool is_hex_uid(const char *name) {
    size_t len = strlen(name);
    if (len != 8) return false;
    for (size_t i = 0; i < len; i++) {
        if (!isxdigit((unsigned char)name[i])) return false;
    }
    return true;
}

int saves_list_users(UserProfile *out, int max_users) {
    DIR *d = opendir("/user/home");
    if (!d) return 0;

    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < max_users) {
        if (!is_hex_uid(ent->d_name)) continue;

        UserProfile *u = &out[count];
        memset(u, 0, sizeof(*u));
        snprintf(u->uid, sizeof(u->uid), "%s", ent->d_name);
        snprintf(u->username, sizeof(u->username), "%s", ent->d_name);

        char uname_path[128];
        snprintf(uname_path, sizeof(uname_path), "/user/home/%s/username.dat", u->uid);
        FILE *f = fopen(uname_path, "rb");
        if (f) {
            char buf[64];
            size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            buf[n] = '\0';
            while (n > 0 && (buf[n - 1] == '\0' || buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
                buf[--n] = '\0';
            }
            if (buf[0] != '\0') {
                snprintf(u->username, sizeof(u->username), "%s", buf);
            }
        }
        count++;
    }
    closedir(d);
    return count;
}

void saves_resolve_title_name(const char *title_id, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    snprintf(out, out_sz, "%s", title_id ? title_id : "");
    if (!saves_is_valid_title_id(title_id)) return;

    char path[256];
    snprintf(path, sizeof(path), "/user/appmeta/%s/param.json", title_id);
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 0 && sz <= 512 * 1024) {
            char *buf = (char *)malloc((size_t)sz + 1);
            if (buf) {
                size_t n = fread(buf, 1, (size_t)sz, f);
                buf[n] = '\0';
                cJSON *root = cJSON_Parse(buf);
                free(buf);
                if (root) {
                    const cJSON *lp = cJSON_GetObjectItemCaseSensitive(root, "localizedParameters");
                    if (cJSON_IsObject(lp)) {
                        const char *langs[] = { "pt-BR", "en-US", NULL };
                        const cJSON *def = cJSON_GetObjectItemCaseSensitive(lp, "defaultLanguage");
                        const cJSON *chosen = NULL;

                        for (int i = 0; langs[i]; i++) {
                            const cJSON *loc = cJSON_GetObjectItemCaseSensitive(lp, langs[i]);
                            if (cJSON_IsObject(loc)) {
                                chosen = loc;
                                break;
                            }
                        }
                        if (!chosen && cJSON_IsString(def) && def->valuestring) {
                            chosen = cJSON_GetObjectItemCaseSensitive(lp, def->valuestring);
                        }
                        if (cJSON_IsObject(chosen)) {
                            const cJSON *tn = cJSON_GetObjectItemCaseSensitive(chosen, "titleName");
                            if (cJSON_IsString(tn) && tn->valuestring && tn->valuestring[0]) {
                                snprintf(out, out_sz, "%s", tn->valuestring);
                            }
                        }
                    }
                    cJSON_Delete(root);
                }
            }
        }
        fclose(f);
    }

    if (strcmp(out, title_id) == 0) {
        meta_cache_read_title(title_id, out, out_sz);
    }
}

static void scan_save_root(const char *uid, bool is_ps5, LocalSave *out, int *count, int max_saves) {
    char dir_path[256];
    snprintf(dir_path, sizeof(dir_path), "/user/home/%s/%s",
             uid, is_ps5 ? "savedata_prospero" : "savedata");

    DIR *d = opendir(dir_path);
    if (!d) return;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *count < max_saves) {
        if (!saves_is_valid_title_id(ent->d_name)) continue;

        char full[512];
        snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        FileList fl;
        fl_init(&fl);
        if (!collect_save_files(uid, ent->d_name, is_ps5, &fl) || fl.count == 0) {
            fl_free(&fl);
            continue;
        }

        LocalSave *s = &out[*count];
        memset(s, 0, sizeof(*s));
        snprintf(s->title_id, sizeof(s->title_id), "%s", ent->d_name);
        saves_resolve_title_name(s->title_id, s->title_name, sizeof(s->title_name));
        s->is_ps5 = is_ps5;
        s->file_count = (int)fl.count;

        for (size_t i = 0; i < fl.count; i++) {
            s->total_size += fl.items[i].size;
            if (fl.items[i].mtime > s->latest_mtime) {
                s->latest_mtime = fl.items[i].mtime;
            }
        }
        fl_free(&fl);
        (*count)++;
    }
    closedir(d);
}

static int save_cmp(const void *a, const void *b) {
    const LocalSave *sa = (const LocalSave *)a;
    const LocalSave *sb = (const LocalSave *)b;
    if (sb->latest_mtime != sa->latest_mtime) {
        return (sb->latest_mtime > sa->latest_mtime) ? 1 : -1;
    }
    return strcmp(sa->title_id, sb->title_id);
}

int saves_scan_user(const char *uid, LocalSave *out, int max_saves) {
    int count = 0;
    scan_save_root(uid, true, out, &count, max_saves);
    scan_save_root(uid, false, out, &count, max_saves);
    if (count > 1) {
        qsort(out, (size_t)count, sizeof(LocalSave), save_cmp);
    }
    return count;
}

static bool compute_hash_for_base(const char *base_home, const char *title_id, bool is_ps5,
                                  char out_hex[65], ProgressCb cb, void *ud) {
    FileList fl;
    fl_init(&fl);
    if (!collect_save_files_base(base_home, title_id, is_ps5, &fl) || fl.count == 0) {
        fl_free(&fl);
        return false;
    }

    uint64_t total_bytes = 0;
    for (size_t i = 0; i < fl.count; i++) total_bytes += fl.items[i].size;

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);

    const size_t chunk_sz = 256 * 1024;
    unsigned char *buf = (unsigned char *)malloc(chunk_sz);
    if (!buf) {
        mbedtls_sha256_free(&ctx);
        fl_free(&fl);
        return false;
    }

    uint64_t done_bytes = 0;
    uint64_t last_report = 0;
    bool ok = true;
    if (cb) cb("Verificando integridade (SHA-256)...", 0, total_bytes, ud);

    for (size_t i = 0; i < fl.count; i++) {
        mbedtls_sha256_update(&ctx, (const unsigned char *)fl.items[i].rel_path,
                              strlen(fl.items[i].rel_path) + 1);
        FILE *f = fopen(fl.items[i].abs_path, "rb");
        if (!f) {
            ok = false;
            break;
        }
        size_t n;
        while ((n = fread(buf, 1, chunk_sz, f)) > 0) {
            mbedtls_sha256_update(&ctx, buf, n);
            done_bytes += n;
            if (cb && (done_bytes - last_report >= 1024 * 1024 || done_bytes == total_bytes)) {
                last_report = done_bytes;
                cb("Verificando integridade (SHA-256)...", done_bytes, total_bytes, ud);
            }
        }
        if (ferror(f)) {
            fclose(f);
            ok = false;
            break;
        }
        fclose(f);
    }

    unsigned char digest[32];
    if (ok) {
        mbedtls_sha256_finish(&ctx, digest);
    }
    mbedtls_sha256_free(&ctx);
    free(buf);
    fl_free(&fl);

    if (!ok) return false;

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2]     = hex[digest[i] >> 4];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out_hex[64] = '\0';
    return true;
}

bool saves_compute_hash(const char *uid, LocalSave *save, ProgressCb cb, void *ud) {
    char home[128];
    snprintf(home, sizeof(home), "/user/home/%s", uid);
    return compute_hash_for_base(home, save->title_id, save->is_ps5, save->sha256, cb, ud);
}

typedef struct {
    FILE *fp;
    uint64_t cur_ofs;
} ZipWriteCtx;

static size_t zip_write_cb(void *pOpaque, mz_uint64 file_ofs, const void *pBuf, size_t n) {
    ZipWriteCtx *ctx = (ZipWriteCtx *)pOpaque;
    if ((uint64_t)file_ofs != ctx->cur_ofs) {
        if (fseeko(ctx->fp, (off_t)file_ofs, SEEK_SET) != 0) return 0;
        ctx->cur_ofs = (uint64_t)file_ofs;
    }
    size_t put = fwrite(pBuf, 1, n, ctx->fp);
    ctx->cur_ofs += put;
    return put;
}

typedef struct {
    FILE *fp;
    uint64_t cur_ofs;
    uint64_t base_done;
    uint64_t total_bytes;
    uint64_t last_report;
    uint64_t last_abort_check;
    uint64_t expected_ofs;
    mbedtls_sha256_context *sha_ctx;
    bool hash_sequential;
    bool aborted;
    AbortCheckCb abort_cb;
    void *abort_ud;
    ProgressCb cb;
    void *ud;
} ZipReadCtx;

static size_t zip_read_cb(void *pOpaque, mz_uint64 file_ofs, void *pBuf, size_t n) {
    ZipReadCtx *ctx = (ZipReadCtx *)pOpaque;
    if (ctx->aborted) return 0;

    if (ctx->abort_cb && (file_ofs == 0 || (file_ofs >= ctx->last_abort_check &&
        file_ofs - ctx->last_abort_check >= 4ULL * 1024 * 1024))) {
        ctx->last_abort_check = file_ofs;
        if (ctx->abort_cb(ctx->abort_ud)) {
            ctx->aborted = true;
            return 0;
        }
    }

    if ((uint64_t)file_ofs != ctx->cur_ofs) {
        if (fseeko(ctx->fp, (off_t)file_ofs, SEEK_SET) != 0) return 0;
        ctx->cur_ofs = (uint64_t)file_ofs;
    }
    size_t got = fread(pBuf, 1, n, ctx->fp);
    ctx->cur_ofs += got;

    if (ctx->sha_ctx && ctx->hash_sequential) {
        if ((uint64_t)file_ofs == ctx->expected_ofs) {
            if (got > 0) {
                mbedtls_sha256_update(ctx->sha_ctx, (const unsigned char *)pBuf, got);
                ctx->expected_ofs += got;
            }
        } else {
            ctx->hash_sequential = false;
        }
    }

    uint64_t cur = ctx->base_done + file_ofs + got;
    if (ctx->cb && cur >= ctx->last_report &&
        (cur - ctx->last_report >= 512 * 1024 || cur >= ctx->total_bytes)) {
        ctx->last_report = cur;
        ctx->cb("Empacotando save...", cur, ctx->total_bytes, ctx->ud);
    }
    return got;
}

static bool verify_filelist_unchanged(const char *uid, const char *title_id, bool is_ps5,
                                      const FileList *orig) {
    for (size_t i = 0; i < orig->count; i++) {
        struct stat st;
        if (stat(orig->items[i].abs_path, &st) != 0) return false;
        if ((uint64_t)st.st_size != orig->items[i].size) return false;
        if ((int64_t)st.st_mtime != orig->items[i].mtime) return false;
        if ((uint64_t)st.st_ino != orig->items[i].ino) return false;
    }

    FileList after;
    fl_init(&after);
    bool collect_ok = collect_save_files(uid, title_id, is_ps5, &after);
    bool same_count = collect_ok && (after.count == orig->count);
    fl_free(&after);
    return same_count;
}

bool saves_pack_zip_with_meta(const char *uid, const LocalSave *save, const char *zip_path,
                              char out_sha256[65],
                              uint64_t *out_total_size, int64_t *out_latest_mtime,
                              AbortCheckCb abort_cb, void *abort_ud,
                              ProgressCb cb, void *ud,
                              char *err_buf, size_t err_sz) {
    if (out_sha256) out_sha256[0] = '\0';
    if (out_total_size) *out_total_size = 0;
    if (out_latest_mtime) *out_latest_mtime = 0;

    if (!save || !is_hex_uid(uid) || !saves_is_valid_title_id(save->title_id)) {
        if (err_buf) snprintf(err_buf, err_sz, "Identificador de usuário ou jogo inválido.");
        return false;
    }

    if ((abort_cb && abort_cb(abort_ud)) || saves_is_mounted(uid, save->title_id, save->is_ps5)) {
        if (err_buf) snprintf(err_buf, err_sz, "Save está em uso no momento; aguarde liberar.");
        return false;
    }

    FileList fl;
    fl_init(&fl);
    if (!collect_save_files(uid, save->title_id, save->is_ps5, &fl)) {
        fl_free(&fl);
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao enumerar arquivos do save local.");
        return false;
    }
    if (fl.count == 0) {
        fl_free(&fl);
        if (err_buf) snprintf(err_buf, err_sz, "Nenhum arquivo de save encontrado localmente.");
        return false;
    }

    uint64_t total_bytes = 0;
    int64_t latest_mtime = 0;
    for (size_t i = 0; i < fl.count; i++) {
        total_bytes += fl.items[i].size;
        if (fl.items[i].mtime > latest_mtime) latest_mtime = fl.items[i].mtime;
    }

    if (!saves_check_free_space(SMS_DATA_DIR, total_bytes + (16ULL * 1024 * 1024))) {
        fl_free(&fl);
        if (err_buf) snprintf(err_buf, err_sz, "Espaço insuficiente no PS5 para empacotar o save.");
        return false;
    }

    remove(zip_path);
    FILE *zfp = fopen(zip_path, "wb");
    if (!zfp) {
        fl_free(&fl);
        if (err_buf) snprintf(err_buf, err_sz, "Falha ao criar arquivo ZIP temporário.");
        return false;
    }
    setvbuf(zfp, NULL, _IOFBF, 512 * 1024);
    ZipWriteCtx wctx = { .fp = zfp, .cur_ofs = 0 };

    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));
    zip.m_pWrite = zip_write_cb;
    zip.m_pIO_opaque = &wctx;
    if (!mz_zip_writer_init(&zip, 0)) {
        fclose(zfp);
        remove(zip_path);
        fl_free(&fl);
        if (err_buf) snprintf(err_buf, err_sz, "Falha ao criar arquivo ZIP temporário.");
        return false;
    }

    mbedtls_sha256_context sha_ctx;
    bool compute_sha = (out_sha256 != NULL);
    bool hash_sequential = true;
    if (compute_sha) {
        mbedtls_sha256_init(&sha_ctx);
        mbedtls_sha256_starts(&sha_ctx, 0);
    }

    uint64_t done_bytes = 0;
    bool ok = true;
    if (cb) cb("Empacotando save...", 0, total_bytes, ud);

    for (size_t i = 0; i < fl.count; i++) {
        if ((abort_cb && abort_cb(abort_ud)) || saves_is_mounted(uid, save->title_id, save->is_ps5)) {
            ok = false;
            if (err_buf) snprintf(err_buf, err_sz, "Save entrou em uso durante a leitura; envio cancelado por segurança.");
            break;
        }

        if (compute_sha && hash_sequential) {
            mbedtls_sha256_update(&sha_ctx, (const unsigned char *)fl.items[i].rel_path,
                                  strlen(fl.items[i].rel_path) + 1);
        }

        FILE *fp = fopen(fl.items[i].abs_path, "rb");
        if (!fp) {
            ok = false;
            if (err_buf) snprintf(err_buf, err_sz, "Não foi possível ler o save (jogo aberto?).");
            break;
        }
        setvbuf(fp, NULL, _IOFBF, 256 * 1024);
        ZipReadCtx rctx = {
            .fp = fp,
            .cur_ofs = 0,
            .base_done = done_bytes,
            .total_bytes = total_bytes,
            .last_report = done_bytes,
            .last_abort_check = 0,
            .expected_ofs = 0,
            .sha_ctx = compute_sha ? &sha_ctx : NULL,
            .hash_sequential = hash_sequential,
            .aborted = false,
            .abort_cb = abort_cb,
            .abort_ud = abort_ud,
            .cb = cb,
            .ud = ud
        };
        /* Encrypted PS5/PS4 saves are incompressible: store directly (no Deflate) for fast packing */
        mz_uint level = MZ_NO_COMPRESSION;
        time_t mt = (time_t)fl.items[i].mtime;
        mz_bool added = mz_zip_writer_add_read_buf_callback(
            &zip, fl.items[i].rel_path, zip_read_cb, &rctx,
            (mz_uint64)fl.items[i].size, &mt, NULL, 0, level, NULL, 0, NULL, 0);
        fclose(fp);
        if (!rctx.hash_sequential || rctx.expected_ofs != fl.items[i].size) {
            hash_sequential = false;
        }
        if (!added) {
            ok = false;
            if (err_buf) {
                if (rctx.aborted) {
                    snprintf(err_buf, err_sz, "Save entrou em uso durante a leitura; envio cancelado por segurança.");
                } else {
                    snprintf(err_buf, err_sz, "Erro ao gravar arquivo ZIP (espaço insuficiente?).");
                }
            }
            break;
        }
        done_bytes += fl.items[i].size;
        if (cb) cb("Empacotando save...", done_bytes, total_bytes, ud);
    }

    if (ok) {
        ok = mz_zip_writer_finalize_archive(&zip) ? true : false;
        if (!ok && err_buf) snprintf(err_buf, err_sz, "Falha ao finalizar arquivo ZIP.");
    }
    mz_zip_writer_end(&zip);
    if (fclose(zfp) != 0 && ok) {
        ok = false;
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao gravar arquivo ZIP no disco.");
    }

    /* Post-pack stability verification: guarantee no file changed or mounted during read */
    if (ok) {
        if ((abort_cb && abort_cb(abort_ud)) ||
            saves_is_mounted(uid, save->title_id, save->is_ps5) ||
            !verify_filelist_unchanged(uid, save->title_id, save->is_ps5, &fl)) {
            ok = false;
            if (err_buf) {
                snprintf(err_buf, err_sz, "Save foi alterado durante a leitura; envio cancelado por segurança.");
            }
        }
    }

    if (compute_sha) {
        if (ok && hash_sequential) {
            unsigned char digest[32];
            mbedtls_sha256_finish(&sha_ctx, digest);
            static const char hex[] = "0123456789abcdef";
            for (int i = 0; i < 32; i++) {
                out_sha256[i * 2]     = hex[digest[i] >> 4];
                out_sha256[i * 2 + 1] = hex[digest[i] & 0x0f];
            }
            out_sha256[64] = '\0';
        }
        mbedtls_sha256_free(&sha_ctx);
        if (ok && !hash_sequential) {
            /* Defensive fallback if zip callback ever read non-sequentially */
            char home[128];
            snprintf(home, sizeof(home), "/user/home/%s", uid);
            if (!compute_hash_for_base(home, save->title_id, save->is_ps5, out_sha256, cb, ud) ||
                !verify_filelist_unchanged(uid, save->title_id, save->is_ps5, &fl)) {
                ok = false;
                if (err_buf) snprintf(err_buf, err_sz, "Save foi alterado durante verificação de integridade.");
            }
        }
    }

    fl_free(&fl);

    if (!ok) {
        remove(zip_path);
    } else {
        if (out_total_size) *out_total_size = total_bytes;
        if (out_latest_mtime) *out_latest_mtime = latest_mtime;
        if (cb) cb("Empacotando save...", total_bytes, total_bytes, ud);
    }
    return ok;
}

bool saves_pack_zip_with_hash(const char *uid, const LocalSave *save, const char *zip_path,
                              char out_sha256[65],
                              AbortCheckCb abort_cb, void *abort_ud,
                              ProgressCb cb, void *ud,
                              char *err_buf, size_t err_sz) {
    return saves_pack_zip_with_meta(uid, save, zip_path, out_sha256, NULL, NULL,
                                    abort_cb, abort_ud, cb, ud, err_buf, err_sz);
}

bool saves_pack_zip(const char *uid, const LocalSave *save, const char *zip_path,
                    ProgressCb cb, void *ud, char *err_buf, size_t err_sz) {
    return saves_pack_zip_with_meta(uid, save, zip_path, NULL, NULL, NULL,
                                    NULL, NULL, cb, ud, err_buf, err_sz);
}

static void mkdir_p_mode(const char *path, mode_t mode) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, mode);
            *p = '/';
        }
    }
    mkdir(tmp, mode);
}

static bool is_safe_rel_path(const char *p, const char *title_id, bool is_ps5, bool *out_is_data) {
    if (out_is_data) *out_is_data = false;
    if (!p || p[0] == '\0' || p[0] == '/') return false;
    if (strstr(p, "..") != NULL || strchr(p, '\\') != NULL) return false;

    char p1[128], p2[128];
    if (is_ps5) {
        snprintf(p1, sizeof(p1), "savedata_prospero/%s/", title_id);
        snprintf(p2, sizeof(p2), "savedata_prospero_meta/user/%s/", title_id);
    } else {
        snprintf(p1, sizeof(p1), "savedata/%s/", title_id);
        snprintf(p2, sizeof(p2), "savedata_meta/user/%s/", title_id);
    }
    size_t l1 = strlen(p1);
    size_t l2 = strlen(p2);
    if (strncmp(p, p1, l1) == 0 && p[l1] != '\0') {
        if (out_is_data) *out_is_data = true;
        return true;
    }
    if (strncmp(p, p2, l2) == 0 && p[l2] != '\0') {
        return true;
    }
    return false;
}

static bool dir_exists(const char *path) {
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

void saves_recover_incomplete_restores(void) {
    UserProfile users[SMS_MAX_USERS];
    int ucount = saves_list_users(users, SMS_MAX_USERS);
    for (int u = 0; u < ucount; u++) {
        char home[128];
        snprintf(home, sizeof(home), "/user/home/%s", users[u].uid);
        DIR *d = opendir(home);
        if (!d) continue;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strncmp(ent->d_name, ".sms_old_", 9) != 0) continue;
            const char *tid = ent->d_name + 9;
            if (!saves_is_valid_title_id(tid)) continue;
            bool is_ps5 = (strncmp(tid, "PPSA", 4) == 0);
            const char *data_base = is_ps5 ? "savedata_prospero" : "savedata";
            const char *meta_base = is_ps5 ? "savedata_prospero_meta/user" : "savedata_meta/user";

            char old_root[256], old_data[512], old_meta[512], live_data[512], live_meta[512];
            snprintf(old_root,  sizeof(old_root),  "%s/%s", home, ent->d_name);
            snprintf(old_data,  sizeof(old_data),  "%s/data", old_root);
            snprintf(old_meta,  sizeof(old_meta),  "%s/meta", old_root);
            snprintf(live_data, sizeof(live_data), "%s/%s/%s", home, data_base, tid);
            snprintf(live_meta, sizeof(live_meta), "%s/%s/%s", home, meta_base, tid);

            /* Only restore old backup if live_data was left missing by an interrupted swap */
            if (!dir_exists(live_data) && dir_exists(old_data)) {
                rename(old_data, live_data);
                if (!dir_exists(live_meta) && dir_exists(old_meta)) {
                    rename(old_meta, live_meta);
                }
            }
            if (dir_exists(live_data)) {
                remove_dir_recursive(old_root);
            }
        }
        closedir(d);
    }
}

bool saves_unpack_zip_ex(const char *uid, const char *title_id, bool is_ps5,
                         const char *zip_path, bool make_safety_backup,
                         const char *expected_sha256, int64_t fallback_mtime,
                         AbortCheckCb abort_cb, void *abort_ud,
                         ProgressCb cb, void *ud, char *err_buf, size_t err_sz) {
    if (!is_hex_uid(uid) || !saves_is_valid_title_id(title_id)) {
        if (err_buf) snprintf(err_buf, err_sz, "Identificador de usuário ou jogo inválido.");
        return false;
    }

    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));
    if (!mz_zip_reader_init_file(&zip, zip_path, 0)) {
        if (err_buf) snprintf(err_buf, err_sz, "Arquivo ZIP baixado está corrompido ou inválido.");
        return false;
    }

    mz_uint n = mz_zip_reader_get_num_files(&zip);
    if (n > SMS_MAX_ZIP_FILES) {
        mz_zip_reader_end(&zip);
        if (err_buf) snprintf(err_buf, err_sz, "ZIP rejeitado: excesso de arquivos internos.");
        return false;
    }

    uint64_t total_uncomp = 0;
    int valid_files = 0;
    bool has_data_files = false;
    for (mz_uint i = 0; i < n; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&zip, i, &st)) {
            mz_zip_reader_end(&zip);
            if (err_buf) snprintf(err_buf, err_sz, "Erro ao inspecionar conteúdo do ZIP.");
            return false;
        }
        if (mz_zip_reader_is_file_a_directory(&zip, i)) continue;
        bool is_data = false;
        if (!is_safe_rel_path(st.m_filename, title_id, is_ps5, &is_data)) {
            mz_zip_reader_end(&zip);
            if (err_buf) snprintf(err_buf, err_sz, "ZIP rejeitado: caminho interno não pertence a este jogo.");
            return false;
        }
        uint64_t sz = (uint64_t)st.m_uncomp_size;
        if (sz > SMS_MAX_ZIP_UNCOMP || total_uncomp > SMS_MAX_ZIP_UNCOMP - sz) {
            mz_zip_reader_end(&zip);
            if (err_buf) snprintf(err_buf, err_sz, "ZIP rejeitado: tamanho descomprimido excede o limite de segurança.");
            return false;
        }
        total_uncomp += sz;
        if (is_data) has_data_files = true;
        valid_files++;
    }

    if (valid_files == 0 || !has_data_files) {
        mz_zip_reader_end(&zip);
        if (err_buf) snprintf(err_buf, err_sz, "O arquivo ZIP na nuvem não contém dados principais de save.");
        return false;
    }

    char home[128];
    snprintf(home, sizeof(home), "/user/home/%s", uid);

    uint64_t existing_bytes = 0;
    bool has_existing = false;
    {
        FileList existing;
        fl_init(&existing);
        if (collect_save_files(uid, title_id, is_ps5, &existing)) {
            has_existing = (existing.count > 0);
            for (size_t i = 0; i < existing.count; i++) existing_bytes += existing.items[i].size;
        }
        fl_free(&existing);
    }

    uint64_t needed_bytes = total_uncomp + (make_safety_backup && has_existing ? existing_bytes : 0ULL) + (32ULL * 1024 * 1024);
    if (!saves_check_free_space(home, needed_bytes)) {
        mz_zip_reader_end(&zip);
        if (err_buf) snprintf(err_buf, err_sz, "Espaço livre insuficiente no PS5 para restaurar este save.");
        return false;
    }

    /* Mandatory safety backup before touching live save */
    if (make_safety_backup && has_existing) {
        LocalSave cur;
        memset(&cur, 0, sizeof(cur));
        snprintf(cur.title_id, sizeof(cur.title_id), "%s", title_id);
        cur.is_ps5 = is_ps5;
        char bkp_path[256];
        snprintf(bkp_path, sizeof(bkp_path), "%s/%s_%s_%lld.zip",
                 SMS_BACKUP_DIR, uid, title_id, (long long)time(NULL));
        if (cb) cb("Criando backup local de segurança...", 0, 0, ud);
        char bkp_err[128] = {0};
        if (!saves_pack_zip(uid, &cur, bkp_path, NULL, NULL, bkp_err, sizeof(bkp_err))) {
            mz_zip_reader_end(&zip);
            if (err_buf) {
                snprintf(err_buf, err_sz, "Restauração cancelada: falha no backup de segurança (%s).",
                         bkp_err[0] ? bkp_err : "erro de disco");
            }
            return false;
        }
        saves_prune_backups(uid, title_id, 3);
    }

    const char *data_base = is_ps5 ? "savedata_prospero" : "savedata";
    const char *meta_base = is_ps5 ? "savedata_prospero_meta/user" : "savedata_meta/user";

    char parent_data[512], parent_meta[512], live_data[512], live_meta[512];
    snprintf(parent_data, sizeof(parent_data), "%s/%s", home, data_base);
    snprintf(live_data,   sizeof(live_data),   "%s/%s/%s", home, data_base, title_id);
    snprintf(parent_meta, sizeof(parent_meta), "%s/%s", home, meta_base);
    snprintf(live_meta,   sizeof(live_meta),   "%s/%s/%s", home, meta_base, title_id);

    /* Preserve parent directory permissions (fallback 0755 / 0644) */
    mode_t dir_mode = 0755;
    mode_t file_mode = 0644;
    struct stat p_st;
    if (stat(parent_data, &p_st) == 0 && S_ISDIR(p_st.st_mode)) {
        dir_mode = (p_st.st_mode & 0777) | 0700;
        file_mode = (dir_mode & 0666) | 0600;
    }

    /* Extract into staging directory on the same filesystem for atomic swap */
    char stage_root[256];
    char old_root[256];
    snprintf(stage_root, sizeof(stage_root), "%s/.sms_stage_%s", home, title_id);
    snprintf(old_root, sizeof(old_root), "%s/.sms_old_%s", home, title_id);
    remove_dir_recursive(stage_root);
    /* Never wipe an existing .sms_old_ if live_data is missing (previous crash recovery) */
    if (dir_exists(old_root) && !dir_exists(live_data)) {
        mz_zip_reader_end(&zip);
        if (err_buf) snprintf(err_buf, err_sz, "Restauração anterior interrompida detectada; reinicie o app para recuperar.");
        return false;
    }
    remove_dir_recursive(old_root);
    mkdir_p_mode(stage_root, dir_mode);

    bool ok = true;
    uint64_t done_bytes = 0;
    if (cb) cb("Extraindo save em área segura...", 0, total_uncomp, ud);

    for (mz_uint i = 0; i < n; i++) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&zip, i, &st)) {
            ok = false;
            if (err_buf) snprintf(err_buf, err_sz, "Falha ao ler entrada do ZIP.");
            break;
        }
        if (mz_zip_reader_is_file_a_directory(&zip, i)) continue;

        char dst[512];
        int dn = snprintf(dst, sizeof(dst), "%s/%s", stage_root, st.m_filename);
        if (dn < 0 || (size_t)dn >= sizeof(dst)) {
            ok = false;
            if (err_buf) snprintf(err_buf, err_sz, "Caminho de arquivo muito longo no ZIP.");
            break;
        }

        char parent[512];
        snprintf(parent, sizeof(parent), "%s", dst);
        char *slash = strrchr(parent, '/');
        if (slash) {
            *slash = '\0';
            mkdir_p_mode(parent, dir_mode);
        }

        if (!mz_zip_reader_extract_to_file(&zip, i, dst, 0)) {
            ok = false;
            if (err_buf) snprintf(err_buf, err_sz, "Falha ao extrair arquivo do ZIP (espaço insuficiente?).");
            break;
        }
        chmod(dst, file_mode);
        fsync_file_path(dst);

        /* Always prefer UTC fallback_mtime from manifest to avoid ZIP DOS-time timezone skew */
        int64_t mt = (fallback_mtime > 1577836800LL) ? fallback_mtime : (int64_t)st.m_time;
        if (mt > 1577836800LL) {
            struct timeval tv[2];
            tv[0].tv_sec = (time_t)mt;
            tv[0].tv_usec = 0;
            tv[1].tv_sec = (time_t)mt;
            tv[1].tv_usec = 0;
            utimes(dst, tv);
        }

        done_bytes += (uint64_t)st.m_uncomp_size;
        if (cb) cb("Extraindo save em área segura...", done_bytes, total_uncomp, ud);
    }

    mz_zip_reader_end(&zip);

    if (!ok) {
        remove_dir_recursive(stage_root);
        return false;
    }

    /* Verify SHA-256 of staged files against cloud manifest before swapping */
    if (expected_sha256 && expected_sha256[0]) {
        char actual_sha[65] = {0};
        if (!compute_hash_for_base(stage_root, title_id, is_ps5, actual_sha, cb, ud) ||
            strcmp(actual_sha, expected_sha256) != 0) {
            remove_dir_recursive(stage_root);
            if (err_buf) {
                snprintf(err_buf, err_sz, "Falha na verificação de integridade (SHA-256 divergente). Save local mantido intacto.");
            }
            return false;
        }
    }

    /* Re-validate immediately before critical swap that game wasn't launched / save wasn't mounted */
    if ((abort_cb && abort_cb(abort_ud)) || saves_is_mounted(uid, title_id, is_ps5)) {
        remove_dir_recursive(stage_root);
        if (err_buf) {
            snprintf(err_buf, err_sz, "O jogo foi aberto ou o save está em uso; restauração cancelada com segurança.");
        }
        return false;
    }

    /* Atomic directory swap for data + meta with rollback on failure */
    if (cb) cb("Aplicando save restaurado...", 0, 0, ud);

    char stage_data[512], old_data[512];
    char stage_meta[512], old_meta[512];

    snprintf(stage_data,  sizeof(stage_data),  "%s/%s/%s", stage_root, data_base, title_id);
    snprintf(old_data,    sizeof(old_data),    "%s/data", old_root);

    snprintf(stage_meta,  sizeof(stage_meta),  "%s/%s/%s", stage_root, meta_base, title_id);
    snprintf(old_meta,    sizeof(old_meta),    "%s/meta", old_root);

    if (!dir_exists(stage_data)) {
        remove_dir_recursive(stage_root);
        if (err_buf) snprintf(err_buf, err_sz, "Pasta de dados ausente no ZIP; save local preservado.");
        return false;
    }

    mkdir_p_mode(old_root, dir_mode);
    mkdir_p_mode(parent_data, dir_mode);
    mkdir_p_mode(parent_meta, dir_mode);
    fsync_dir_path(stage_data);
    if (dir_exists(stage_meta)) fsync_dir_path(stage_meta);

    bool moved_old_data = false, moved_new_data = false;
    bool moved_old_meta = false;

    if (dir_exists(live_data)) {
        if (rename(live_data, old_data) != 0) {
            ok = false;
        } else {
            moved_old_data = true;
        }
    }
    if (ok) {
        if (rename(stage_data, live_data) != 0) {
            ok = false;
        } else {
            moved_new_data = true;
        }
    }
    /* Only replace live_meta if stage_meta actually exists in the ZIP */
    if (ok && dir_exists(stage_meta)) {
        if (dir_exists(live_meta)) {
            if (rename(live_meta, old_meta) != 0) {
                ok = false;
            } else {
                moved_old_meta = true;
            }
        }
        if (ok && rename(stage_meta, live_meta) != 0) {
            ok = false;
        }
    }

    if (!ok) {
        /* Rollback to keep live save intact */
        if (moved_old_meta) {
            remove_dir_recursive(live_meta);
            rename(old_meta, live_meta);
        }
        if (moved_new_data) {
            remove_dir_recursive(live_data);
        }
        if (moved_old_data) {
            rename(old_data, live_data);
        }
        remove_dir_recursive(stage_root);
        remove_dir_recursive(old_root);
        if (err_buf) snprintf(err_buf, err_sz, "Falha ao substituir pasta do save no PS5 (save anterior preservado).");
        return false;
    }

    fsync_dir_path(parent_data);
    fsync_dir_path(parent_meta);
    remove_dir_recursive(old_root);
    remove_dir_recursive(stage_root);
    return true;
}

bool saves_unpack_zip(const char *uid, const char *title_id, bool is_ps5,
                      const char *zip_path, bool make_safety_backup,
                      const char *expected_sha256, int64_t fallback_mtime,
                      ProgressCb cb, void *ud, char *err_buf, size_t err_sz) {
    return saves_unpack_zip_ex(uid, title_id, is_ps5, zip_path, make_safety_backup,
                               expected_sha256, fallback_mtime, NULL, NULL,
                               cb, ud, err_buf, err_sz);
}
