#ifndef SAVEMYSAVE_SYNC_H
#define SAVEMYSAVE_SYNC_H

#include "config.h"
#include "gdrive.h"
#include "saves.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SYNC_LOCAL_ONLY = 0,
    SYNC_CLOUD_ONLY,
    SYNC_SYNCED,
    SYNC_LOCAL_NEWER,
    SYNC_CLOUD_NEWER,
    SYNC_CONFLICT
} SyncState;

typedef struct {
    char title_id[32];
    char title_name[128];
    bool is_ps5;
    bool has_local;
    bool has_cloud;
    LocalSave local;
    CloudSaveEntry cloud;
    SyncState state;
} SyncItem;

int sync_merge(const LocalSave *locals, int local_count,
               const CloudManifest *manifest,
               SyncItem *out, int max_items);

SyncState sync_evaluate_state(const char *uid, const SyncItem *item);

bool sync_upload_item(AppConfig *cfg, const char *uid, const char *folder_name,
                      CloudManifest *manifest, SyncItem *item, ProgressCb cb, void *ud,
                      char *err_buf, size_t err_sz);

bool sync_upload_item_ex(AppConfig *cfg, const char *uid, const char *folder_name,
                         CloudManifest *manifest, SyncItem *item,
                         AbortCheckCb abort_cb, void *abort_ud,
                         ProgressCb cb, void *ud,
                         char *err_buf, size_t err_sz);

bool sync_download_item(AppConfig *cfg, const char *uid, SyncItem *item,
                        ProgressCb cb, void *ud,
                        char *err_buf, size_t err_sz);

bool sync_download_item_ex(AppConfig *cfg, const char *uid, SyncItem *item,
                           AbortCheckCb abort_cb, void *abort_ud,
                           ProgressCb cb, void *ud,
                           char *err_buf, size_t err_sz);

#endif
