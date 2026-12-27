#ifndef SAVEMYSAVE_SAVES_H
#define SAVEMYSAVE_SAVES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SMS_MAX_USERS 16
#define SMS_MAX_SAVES 256

typedef struct {
    char uid[32];       /* e.g. "1c6d6b7f" */
    char username[64];  /* from username.dat or uid */
} UserProfile;

typedef struct {
    char title_id[32];  /* e.g. "PPSA36082" or "CUSA00001" */
    char title_name[128];
    bool is_ps5;        /* true = savedata_prospero, false = savedata (PS4) */
    uint64_t total_size;
    int64_t latest_mtime;
    int file_count;
    char sha256[65];    /* hex digest of sorted save files */
} LocalSave;

typedef void (*ProgressCb)(const char *stage, uint64_t done, uint64_t total, void *ud);
typedef bool (*AbortCheckCb)(void *ud);

bool saves_is_valid_title_id(const char *name);
void saves_recover_incomplete_restores(void);
int saves_list_users(UserProfile *out, int max_users);
int saves_scan_user(const char *uid, LocalSave *out, int max_saves);
bool saves_check_free_space(const char *path, uint64_t required_bytes);
void saves_prune_backups(const char *uid, const char *title_id, int keep_max);
bool saves_is_mounted(const char *uid, const char *title_id, bool is_ps5);
bool saves_wait_if_mounted(const char *uid, const char *title_id, bool is_ps5,
                           int max_wait_sec, ProgressCb cb, void *ud);
char *saves_debug_mounts_json(void);
bool saves_compute_hash(const char *uid, LocalSave *save, ProgressCb cb, void *ud);
bool saves_pack_zip(const char *uid, const LocalSave *save, const char *zip_path,
                    ProgressCb cb, void *ud, char *err_buf, size_t err_sz);
bool saves_pack_zip_with_hash(const char *uid, const LocalSave *save, const char *zip_path,
                              char out_sha256[65],
                              AbortCheckCb abort_cb, void *abort_ud,
                              ProgressCb cb, void *ud,
                              char *err_buf, size_t err_sz);
bool saves_pack_zip_with_meta(const char *uid, const LocalSave *save, const char *zip_path,
                              char out_sha256[65],
                              uint64_t *out_total_size, int64_t *out_latest_mtime,
                              AbortCheckCb abort_cb, void *abort_ud,
                              ProgressCb cb, void *ud,
                              char *err_buf, size_t err_sz);
bool saves_unpack_zip(const char *uid, const char *title_id, bool is_ps5,
                      const char *zip_path, bool make_safety_backup,
                      const char *expected_sha256, int64_t fallback_mtime,
                      ProgressCb cb, void *ud, char *err_buf, size_t err_sz);
bool saves_unpack_zip_ex(const char *uid, const char *title_id, bool is_ps5,
                         const char *zip_path, bool make_safety_backup,
                         const char *expected_sha256, int64_t fallback_mtime,
                         AbortCheckCb abort_cb, void *abort_ud,
                         ProgressCb cb, void *ud, char *err_buf, size_t err_sz);
void saves_resolve_title_name(const char *title_id, char *out, size_t out_sz);

#endif
