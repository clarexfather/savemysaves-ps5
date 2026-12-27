#ifndef SAVEMYSAVE_GDRIVE_H
#define SAVEMYSAVE_GDRIVE_H

#include "config.h"
#include "saves.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char device_code[256];
    char user_code[32];
    char verification_url[128];
    int expires_in;
    int interval;
    int64_t started_at;
} DeviceAuthSession;

typedef enum {
    POLL_PENDING   = 0,
    POLL_SUCCESS   = 1,
    POLL_EXPIRED   = 2,
    POLL_DENIED    = 3,
    POLL_ERROR     = 4,
    POLL_SLOW_DOWN = 5
} DevicePollResult;

typedef struct {
    char title_id[32];
    char title_name[128];
    bool is_ps5;
    char sha256[65];
    uint64_t size;
    int64_t mtime;
    int64_t uploaded_at;
    char drive_file_id[128];
    char source_console[64];
} CloudSaveEntry;

typedef struct {
    char uid[32];
    char user_folder_id[128];
    char manifest_file_id[128];
    CloudSaveEntry items[SMS_MAX_SAVES];
    int count;
    bool truncated;
} CloudManifest;

bool gdrive_start_device_auth(const AppConfig *cfg, DeviceAuthSession *out,
                              char *err_buf, size_t err_sz);
DevicePollResult gdrive_poll_device_auth(AppConfig *cfg, const DeviceAuthSession *sess,
                                         char *err_buf, size_t err_sz);
bool gdrive_ensure_token(AppConfig *cfg, char *err_buf, size_t err_sz);

bool gdrive_load_manifest(AppConfig *cfg, const char *uid, const char *folder_name,
                          CloudManifest *out, char *err_buf, size_t err_sz);
bool gdrive_save_manifest(AppConfig *cfg, CloudManifest *manifest,
                          char *err_buf, size_t err_sz);

bool gdrive_upload_save(AppConfig *cfg, const char *user_folder_id,
                        const char *existing_file_id, const char *filename,
                        const char *zip_path, char *out_file_id, size_t out_sz,
                        ProgressCb cb, void *ud, char *err_buf, size_t err_sz);

bool gdrive_upload_save_new(AppConfig *cfg, const char *user_folder_id,
                            const char *filename, const char *zip_path,
                            char *out_file_id, size_t out_sz,
                            ProgressCb cb, void *ud, char *err_buf, size_t err_sz);

bool gdrive_delete_file(AppConfig *cfg, const char *file_id,
                        char *err_buf, size_t err_sz);

bool gdrive_download_save(AppConfig *cfg, const char *file_id, const char *dst_zip,
                          ProgressCb cb, void *ud, char *err_buf, size_t err_sz);

#endif
