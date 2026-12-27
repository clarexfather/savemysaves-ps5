#include "sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const char *sync_state_label(SyncState st) {
    switch (st) {
        case SYNC_LOCAL_ONLY:  return "SOMENTE LOCAL";
        case SYNC_CLOUD_ONLY:  return "SOMENTE NUVEM";
        case SYNC_SYNCED:      return "SINCRONIZADO";
        case SYNC_LOCAL_NEWER: return "LOCAL MAIS NOVO";
        case SYNC_CLOUD_NEWER: return "NUVEM MAIS NOVA";
        case SYNC_CONFLICT:    return "CONFLITO";
        default:               return "?";
    }
}

static SyncState compute_state(const SyncItem *it) {
    if (it->has_local && !it->has_cloud) return SYNC_LOCAL_ONLY;
    if (!it->has_local && it->has_cloud) return SYNC_CLOUD_ONLY;

    if (it->local.sha256[0] && it->cloud.sha256[0] &&
        strcmp(it->local.sha256, it->cloud.sha256) == 0) {
        return SYNC_SYNCED;
    }

    int64_t diff = it->local.latest_mtime - it->cloud.mtime;
    if (diff >= -2 && diff <= 2 && it->local.total_size == it->cloud.size) {
        return SYNC_SYNCED;
    }
    if (diff > 2) return SYNC_LOCAL_NEWER;
    if (diff < -2) return SYNC_CLOUD_NEWER;
    return SYNC_CONFLICT;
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
                out[found].state = compute_state(&out[found]);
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
    }

    if (count > 1) {
        qsort(out, (size_t)count, sizeof(SyncItem), item_cmp);
    }
    return count;
}

static void upsert_manifest_entry(CloudManifest *manifest, const CloudSaveEntry *entry) {
    int idx = -1;
    for (int i = 0; i < manifest->count; i++) {
        if (strcmp(manifest->items[i].title_id, entry->title_id) == 0 &&
            manifest->items[i].is_ps5 == entry->is_ps5) {
            idx = i;
            break;
        }
    }
    if (idx < 0 && manifest->count < SMS_MAX_SAVES) {
        idx = manifest->count++;
    }
    if (idx >= 0) {
        manifest->items[idx] = *entry;
    }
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

    /* Single-pass safe pack: computes SHA-256 while packing and verifies stability pre/post read */
    if (!saves_pack_zip_with_hash(uid, &item->local, zip_path, item->local.sha256,
                                  abort_cb, abort_ud, cb, ud, err_buf, err_sz)) {
        return false;
    }

    /* Skip redundant upload if content SHA-256 already matches cloud (only sync mtime metadata) */
    bool content_unchanged = (item->has_cloud &&
                              item->cloud.drive_file_id[0] != '\0' &&
                              item->cloud.sha256[0] != '\0' &&
                              strcmp(item->local.sha256, item->cloud.sha256) == 0);

    char file_id[128] = {0};
    if (content_unchanged) {
        remove(zip_path);
        snprintf(file_id, sizeof(file_id), "%s", item->cloud.drive_file_id);
    } else {
        char remote_name[64];
        snprintf(remote_name, sizeof(remote_name), "%s_%s.zip",
                 item->title_id, item->is_ps5 ? "PS5" : "PS4");

        bool ok = gdrive_upload_save(cfg, manifest->user_folder_id,
                                     item->has_cloud ? item->cloud.drive_file_id : NULL,
                                     remote_name, zip_path, file_id, sizeof(file_id),
                                     cb, ud, err_buf, err_sz);
        remove(zip_path);
        if (!ok) return false;
    }

    CloudSaveEntry new_entry;
    memset(&new_entry, 0, sizeof(new_entry));
    snprintf(new_entry.title_id, sizeof(new_entry.title_id), "%s", item->title_id);
    snprintf(new_entry.title_name, sizeof(new_entry.title_name), "%s", item->title_name);
    new_entry.is_ps5 = item->is_ps5;
    snprintf(new_entry.sha256, sizeof(new_entry.sha256), "%s", item->local.sha256);
    new_entry.size = item->local.total_size;
    new_entry.mtime = item->local.latest_mtime;
    new_entry.uploaded_at = content_unchanged ? item->cloud.uploaded_at : (int64_t)time(NULL);
    snprintf(new_entry.drive_file_id, sizeof(new_entry.drive_file_id), "%s", file_id);
    snprintf(new_entry.source_console, sizeof(new_entry.source_console), "%s",
             content_unchanged && item->cloud.source_console[0] ? item->cloud.source_console : cfg->console_name);

    /* H2: Re-fetch latest manifest from Drive before PATCH so multi-console updates merge cleanly */
    if (cb) cb("Atualizando índice na nuvem...", 0, 0, ud);
    CloudManifest *fresh = (CloudManifest *)calloc(1, sizeof(CloudManifest));
    if (fresh) {
        char dummy_err[128] = {0};
        if (gdrive_load_manifest(cfg, uid, folder_name, fresh, dummy_err, sizeof(dummy_err))) {
            *manifest = *fresh;
        }
        free(fresh);
    }

    upsert_manifest_entry(manifest, &new_entry);
    item->has_cloud = true;
    item->cloud = new_entry;
    item->state = SYNC_SYNCED;

    return gdrive_save_manifest(cfg, manifest, err_buf, err_sz);
}

bool sync_upload_item(AppConfig *cfg, const char *uid, const char *folder_name,
                      CloudManifest *manifest, SyncItem *item, ProgressCb cb, void *ud,
                      char *err_buf, size_t err_sz) {
    return sync_upload_item_ex(cfg, uid, folder_name, manifest, item,
                               NULL, NULL, cb, ud, err_buf, err_sz);
}

bool sync_download_item(AppConfig *cfg, const char *uid, SyncItem *item,
                        ProgressCb cb, void *ud,
                        char *err_buf, size_t err_sz) {
    if (!item->has_cloud || item->cloud.drive_file_id[0] == '\0') {
        if (err_buf) snprintf(err_buf, err_sz, "Save não encontrado no Google Drive.");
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

    bool ok = saves_unpack_zip(uid, item->title_id, item->is_ps5, zip_path,
                               item->has_local && cfg->auto_backup_before_restore,
                               item->cloud.sha256, item->cloud.mtime,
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
    return true;
}
