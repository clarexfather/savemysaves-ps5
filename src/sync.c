#include "sync.h"
#include "cJSON.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SMS_SYNC_STATE_PATH "/data/savemysave/sync_state.json"

static pthread_mutex_t g_baseline_mu = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    bool found;
    char sha256[65];
    int64_t local_mtime;
    uint64_t local_size;
    int64_t cloud_mtime;
} SyncBaseline;

static void make_baseline_key(const char *uid, const char *title_id, bool is_ps5,
                              char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s:%s:%s", uid ? uid : "", title_id ? title_id : "",
             is_ps5 ? "PS5" : "PS4");
}

static cJSON *load_baseline_root_locked(void) {
    FILE *f = fopen(SMS_SYNC_STATE_PATH, "rb");
    if (!f) return cJSON_CreateObject();
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 512 * 1024) {
        fclose(f);
        return cJSON_CreateObject();
    }
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return cJSON_CreateObject();
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return cJSON_CreateObject();
    }
    return root;
}

static void save_baseline_root_locked(cJSON *root) {
    char *out = cJSON_PrintUnformatted(root);
    if (!out) return;
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.%ld.tmp", SMS_SYNC_STATE_PATH, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        FILE *f = fdopen(fd, "wb");
        if (f) {
            size_t len = strlen(out);
            bool ok = (fwrite(out, 1, len, f) == len) && (fflush(f) == 0) && (fsync(fileno(f)) == 0);
            if (fclose(f) != 0) ok = false;
            if (ok) {
                if (rename(tmp, SMS_SYNC_STATE_PATH) != 0) remove(tmp);
            } else {
                remove(tmp);
            }
        } else {
            close(fd);
            remove(tmp);
        }
    }
    free(out);
}

static SyncBaseline baseline_get_from_root(const cJSON *root, const char *uid,
                                           const char *title_id, bool is_ps5) {
    SyncBaseline b;
    memset(&b, 0, sizeof(b));
    if (!root || !uid || !uid[0] || !title_id || !title_id[0]) return b;

    char key[96];
    make_baseline_key(uid, title_id, is_ps5, key, sizeof(key));
    const cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsObject(obj)) return b;

    const cJSON *sha = cJSON_GetObjectItemCaseSensitive(obj, "sha256");
    const cJSON *lm  = cJSON_GetObjectItemCaseSensitive(obj, "local_mtime");
    const cJSON *ls  = cJSON_GetObjectItemCaseSensitive(obj, "local_size");
    const cJSON *cm  = cJSON_GetObjectItemCaseSensitive(obj, "cloud_mtime");
    if (cJSON_IsString(sha) && sha->valuestring) {
        snprintf(b.sha256, sizeof(b.sha256), "%s", sha->valuestring);
    }
    if (cJSON_IsNumber(lm)) b.local_mtime = (int64_t)lm->valuedouble;
    if (cJSON_IsNumber(ls) && ls->valuedouble >= 0) b.local_size = (uint64_t)ls->valuedouble;
    if (cJSON_IsNumber(cm)) b.cloud_mtime = (int64_t)cm->valuedouble;
    b.found = (b.sha256[0] != '\0' || b.local_mtime > 0);
    return b;
}

static void baseline_record(const char *uid, const char *title_id, bool is_ps5,
                            const char *sha256, int64_t local_mtime,
                            uint64_t local_size, int64_t cloud_mtime) {
    if (!uid || !uid[0] || !title_id || !title_id[0]) return;
    pthread_mutex_lock(&g_baseline_mu);
    cJSON *root = load_baseline_root_locked();
    if (root) {
        char key[96];
        make_baseline_key(uid, title_id, is_ps5, key, sizeof(key));
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "sha256", sha256 ? sha256 : "");
        cJSON_AddNumberToObject(obj, "local_mtime", (double)local_mtime);
        cJSON_AddNumberToObject(obj, "local_size", (double)local_size);
        cJSON_AddNumberToObject(obj, "cloud_mtime", (double)cloud_mtime);
        cJSON_DeleteItemFromObjectCaseSensitive(root, key);
        cJSON_AddItemToObject(root, key, obj);
        save_baseline_root_locked(root);
        cJSON_Delete(root);
    }
    pthread_mutex_unlock(&g_baseline_mu);
}

static SyncState compute_state_with_baseline(const SyncItem *it, const SyncBaseline *base) {
    if (it->has_local && !it->has_cloud) return SYNC_LOCAL_ONLY;
    if (!it->has_local && it->has_cloud) return SYNC_CLOUD_ONLY;

    if (it->local.sha256[0] && it->cloud.sha256[0] &&
        strcmp(it->local.sha256, it->cloud.sha256) == 0) {
        return SYNC_SYNCED;
    }

    /* Three-way comparison against last known synced baseline (protects against PS5 clock skew) */
    if (base && base->found) {
        int64_t ldiff = it->local.latest_mtime - base->local_mtime;
        bool local_changed = (ldiff < -2 || ldiff > 2 || it->local.total_size != base->local_size);
        if (it->local.sha256[0] && base->sha256[0]) {
            local_changed = (strcmp(it->local.sha256, base->sha256) != 0);
        }
        bool cloud_changed = false;
        if (it->cloud.sha256[0] && base->sha256[0]) {
            cloud_changed = (strcmp(it->cloud.sha256, base->sha256) != 0);
        } else {
            int64_t cdiff = it->cloud.mtime - base->cloud_mtime;
            cloud_changed = (cdiff < -2 || cdiff > 2);
        }

        if (!local_changed && !cloud_changed) return SYNC_SYNCED;
        if (local_changed && !cloud_changed)  return SYNC_LOCAL_NEWER;
        if (!local_changed && cloud_changed)  return SYNC_CLOUD_NEWER;
        return SYNC_CONFLICT;
    }

    int64_t diff = it->local.latest_mtime - it->cloud.mtime;
    if (diff >= -2 && diff <= 2 && it->local.total_size == it->cloud.size) {
        return SYNC_SYNCED;
    }
    if (diff > 2) return SYNC_LOCAL_NEWER;
    if (diff < -2) return SYNC_CLOUD_NEWER;
    return SYNC_CONFLICT;
}

SyncState sync_evaluate_state(const char *uid, const SyncItem *item) {
    if (!item) return SYNC_CONFLICT;
    SyncBaseline b;
    memset(&b, 0, sizeof(b));
    if (uid && uid[0]) {
        pthread_mutex_lock(&g_baseline_mu);
        cJSON *root = load_baseline_root_locked();
        if (root) {
            b = baseline_get_from_root(root, uid, item->title_id, item->is_ps5);
            cJSON_Delete(root);
        }
        pthread_mutex_unlock(&g_baseline_mu);
    }
    return compute_state_with_baseline(item, &b);
}

static int item_cmp(const void *a, const void *b) {
    const SyncItem *ia = (const SyncItem *)a;
    const SyncItem *ib = (const SyncItem *)b;
    int64_t ma = ia->has_local ? ia->local.latest_mtime : ia->cloud.mtime;
    int64_t mb = ib->has_local ? ib->local.latest_mtime : ib->cloud.mtime;
    if (mb != ma) return (mb > ma) ? 1 : -1;
    return strcmp(ia->title_id, ib->title_id);
}

int sync_merge(const LocalSave *locals, int local_count,
               const CloudManifest *manifest,
               SyncItem *out, int max_items) {
    int count = 0;

    for (int i = 0; i < local_count && count < max_items; i++) {
        SyncItem *it = &out[count++];
        memset(it, 0, sizeof(*it));
        snprintf(it->title_id, sizeof(it->title_id), "%s", locals[i].title_id);
        snprintf(it->title_name, sizeof(it->title_name), "%s", locals[i].title_name);
        it->is_ps5 = locals[i].is_ps5;
        it->has_local = true;
        it->local = locals[i];
        it->state = SYNC_LOCAL_ONLY;
    }

    if (manifest) {
        pthread_mutex_lock(&g_baseline_mu);
        cJSON *broot = load_baseline_root_locked();

        for (int i = 0; i < manifest->count; i++) {
            const CloudSaveEntry *ce = &manifest->items[i];
            int found = -1;
            for (int j = 0; j < count; j++) {
                if (strcmp(out[j].title_id, ce->title_id) == 0 && out[j].is_ps5 == ce->is_ps5) {
                    found = j;
                    break;
                }
            }
            if (found >= 0) {
                out[found].has_cloud = true;
                out[found].cloud = *ce;
                SyncBaseline b = baseline_get_from_root(broot, manifest->uid, ce->title_id, ce->is_ps5);
                out[found].state = compute_state_with_baseline(&out[found], &b);
            } else if (count < max_items) {
                SyncItem *it = &out[count++];
                memset(it, 0, sizeof(*it));
                snprintf(it->title_id, sizeof(it->title_id), "%s", ce->title_id);
                snprintf(it->title_name, sizeof(it->title_name), "%s",
                         ce->title_name[0] ? ce->title_name : ce->title_id);
                it->is_ps5 = ce->is_ps5;
                it->has_cloud = true;
                it->cloud = *ce;
                it->state = SYNC_CLOUD_ONLY;
            }
        }

        cJSON_Delete(broot);
        pthread_mutex_unlock(&g_baseline_mu);
    }

    if (count > 1) {
        qsort(out, (size_t)count, sizeof(SyncItem), item_cmp);
    }
    return count;
}

static bool upsert_manifest_entry(CloudManifest *manifest, const CloudSaveEntry *entry) {
    int idx = -1;
    for (int i = 0; i < manifest->count; i++) {
        if (strcmp(manifest->items[i].title_id, entry->title_id) == 0 &&
            manifest->items[i].is_ps5 == entry->is_ps5) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        if (manifest->count >= SMS_MAX_SAVES) return false;
        idx = manifest->count++;
    }
    manifest->items[idx] = *entry;
    return true;
}

bool sync_upload_item_ex(AppConfig *cfg, const char *uid, const char *folder_name,
                         CloudManifest *manifest, SyncItem *item,
                         AbortCheckCb abort_cb, void *abort_ud,
                         ProgressCb cb, void *ud,
                         char *err_buf, size_t err_sz) {
    if (!item->has_local) {
        if (err_buf) snprintf(err_buf, err_sz, "Este save não existe localmente no PS5.");
        return false;
    }

    if (manifest->user_folder_id[0] == '\0') {
        if (cb) cb("Preparando pasta savemysaves-ps5 no Drive...", 0, 0, ud);
        if (!gdrive_load_manifest(cfg, uid, folder_name, manifest, err_buf, err_sz)) {
            return false;
        }
    }

    char zip_path[256];
    snprintf(zip_path, sizeof(zip_path), "%s/%s_%s.zip",
             SMS_TMP_DIR, item->title_id, item->is_ps5 ? "PS5" : "PS4");

    /* Single-pass safe pack: computes SHA-256 and exact packed size/mtime while packing */
    uint64_t packed_size = item->local.total_size;
    int64_t packed_mtime = item->local.latest_mtime;
    if (!saves_pack_zip_with_meta(uid, &item->local, zip_path, item->local.sha256,
                                  &packed_size, &packed_mtime,
                                  abort_cb, abort_ud, cb, ud, err_buf, err_sz)) {
        return false;
    }
    item->local.total_size = packed_size;
    item->local.latest_mtime = packed_mtime;

    /* Skip redundant upload if content SHA-256 already matches cloud (only sync mtime metadata) */
    bool content_unchanged = (item->has_cloud &&
                              item->cloud.drive_file_id[0] != '\0' &&
                              item->cloud.sha256[0] != '\0' &&
                              strcmp(item->local.sha256, item->cloud.sha256) == 0);

    char old_file_id[128] = {0};
    if (item->has_cloud && item->cloud.drive_file_id[0]) {
        snprintf(old_file_id, sizeof(old_file_id), "%s", item->cloud.drive_file_id);
    }

    char file_id[128] = {0};
    bool uploaded_new_file = false;
    if (content_unchanged) {
        remove(zip_path);
        snprintf(file_id, sizeof(file_id), "%s", item->cloud.drive_file_id);
    } else {
        char remote_name[64];
        snprintf(remote_name, sizeof(remote_name), "%s_%s.zip",
                 item->title_id, item->is_ps5 ? "PS5" : "PS4");

        /* Atomic cloud update: upload to a new file ID first, switch manifest, then delete old file */
        bool ok = gdrive_upload_save_new(cfg, manifest->user_folder_id,
                                         remote_name, zip_path, file_id, sizeof(file_id),
                                         cb, ud, err_buf, err_sz);
        remove(zip_path);
        if (!ok) return false;
        uploaded_new_file = true;
    }

    CloudSaveEntry new_entry;
    memset(&new_entry, 0, sizeof(new_entry));
    snprintf(new_entry.title_id, sizeof(new_entry.title_id), "%s", item->title_id);
    snprintf(new_entry.title_name, sizeof(new_entry.title_name), "%s", item->title_name);
    new_entry.is_ps5 = item->is_ps5;
    snprintf(new_entry.sha256, sizeof(new_entry.sha256), "%s", item->local.sha256);
    new_entry.size = packed_size;
    new_entry.mtime = packed_mtime;
    new_entry.uploaded_at = content_unchanged ? item->cloud.uploaded_at : (int64_t)time(NULL);
    snprintf(new_entry.drive_file_id, sizeof(new_entry.drive_file_id), "%s", file_id);
    snprintf(new_entry.source_console, sizeof(new_entry.source_console), "%s",
             content_unchanged && item->cloud.source_console[0] ? item->cloud.source_console : cfg->console_name);

    /* Re-fetch latest manifest from Drive before PATCH; abort on failure so we never clobber other consoles */
    if (cb) cb("Atualizando índice na nuvem...", 0, 0, ud);
    CloudManifest *fresh = (CloudManifest *)calloc(1, sizeof(CloudManifest));
    if (!fresh) {
        if (uploaded_new_file) gdrive_delete_file(cfg, file_id, NULL, 0);
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente ao atualizar índice na nuvem.");
        return false;
    }
    if (!gdrive_load_manifest(cfg, uid, folder_name, fresh, err_buf, err_sz)) {
        free(fresh);
        if (uploaded_new_file) gdrive_delete_file(cfg, file_id, NULL, 0);
        return false;
    }
    *manifest = *fresh;
    free(fresh);

    if (!upsert_manifest_entry(manifest, &new_entry)) {
        if (uploaded_new_file) gdrive_delete_file(cfg, file_id, NULL, 0);
        if (err_buf) snprintf(err_buf, err_sz, "Limite de %d jogos no manifesto atingido.", SMS_MAX_SAVES);
        return false;
    }

    if (!gdrive_save_manifest(cfg, manifest, err_buf, err_sz)) {
        if (uploaded_new_file) gdrive_delete_file(cfg, file_id, NULL, 0);
        return false;
    }

    /* Manifest now points to the new file; best-effort cleanup of superseded Drive file */
    if (uploaded_new_file && old_file_id[0] && strcmp(old_file_id, file_id) != 0) {
        gdrive_delete_file(cfg, old_file_id, NULL, 0);
    }

    item->has_cloud = true;
    item->cloud = new_entry;
    item->state = SYNC_SYNCED;
    baseline_record(uid, item->title_id, item->is_ps5, new_entry.sha256,
                    packed_mtime, packed_size, new_entry.mtime);
    return true;
}

bool sync_upload_item(AppConfig *cfg, const char *uid, const char *folder_name,
                      CloudManifest *manifest, SyncItem *item, ProgressCb cb, void *ud,
                      char *err_buf, size_t err_sz) {
    return sync_upload_item_ex(cfg, uid, folder_name, manifest, item,
                               NULL, NULL, cb, ud, err_buf, err_sz);
}

bool sync_download_item_ex(AppConfig *cfg, const char *uid, SyncItem *item,
                           AbortCheckCb abort_cb, void *abort_ud,
                           ProgressCb cb, void *ud,
                           char *err_buf, size_t err_sz) {
    if (!item->has_cloud || item->cloud.drive_file_id[0] == '\0') {
        if (err_buf) snprintf(err_buf, err_sz, "Save não encontrado no Google Drive.");
        return false;
    }

    uint64_t dl_need = item->cloud.size + (16ULL * 1024 * 1024);
    if (!saves_check_free_space(SMS_TMP_DIR, dl_need)) {
        if (err_buf) snprintf(err_buf, err_sz, "Espaço livre insuficiente no PS5 para baixar este save.");
        return false;
    }

    char zip_path[256];
    snprintf(zip_path, sizeof(zip_path), "%s/dl_%s_%s.zip",
             SMS_TMP_DIR, item->title_id, item->is_ps5 ? "PS5" : "PS4");

    if (!gdrive_download_save(cfg, item->cloud.drive_file_id, zip_path,
                              cb, ud, err_buf, err_sz)) {
        remove(zip_path);
        return false;
    }

    bool ok = saves_unpack_zip_ex(uid, item->title_id, item->is_ps5, zip_path,
                                  item->has_local && cfg->auto_backup_before_restore,
                                  item->cloud.sha256, item->cloud.mtime,
                                  abort_cb, abort_ud,
                                  cb, ud, err_buf, err_sz);
    remove(zip_path);
    if (!ok) {
        return false;
    }

    item->has_local = true;
    item->local.is_ps5 = item->is_ps5;
    snprintf(item->local.title_id, sizeof(item->local.title_id), "%s", item->title_id);
    snprintf(item->local.title_name, sizeof(item->local.title_name), "%s", item->title_name);
    item->local.total_size = item->cloud.size;
    item->local.latest_mtime = item->cloud.mtime;
    snprintf(item->local.sha256, sizeof(item->local.sha256), "%s", item->cloud.sha256);
    item->state = SYNC_SYNCED;
    baseline_record(uid, item->title_id, item->is_ps5, item->cloud.sha256,
                    item->cloud.mtime, item->cloud.size, item->cloud.mtime);
    return true;
}

bool sync_download_item(AppConfig *cfg, const char *uid, SyncItem *item,
                        ProgressCb cb, void *ud,
                        char *err_buf, size_t err_sz) {
    return sync_download_item_ex(cfg, uid, item, NULL, NULL, cb, ud, err_buf, err_sz);
}
