#ifndef SAVEMYSAVE_CONFIG_H
#define SAVEMYSAVE_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#define SMS_VERSION     "1.2.9"
#define SMS_DATA_DIR    "/data/savemysave"
#define SMS_BACKUP_DIR  "/data/savemysave/backups"
#define SMS_TMP_DIR     "/data/savemysave/tmp"
#define SMS_CONFIG_PATH "/data/savemysave/config.json"

typedef struct {
    char client_id[256];
    char client_secret[256];
    char refresh_token[512];
    char access_token[1024];
    int64_t token_expires_at;
    int64_t last_sync_at;
    char root_folder_id[128];
    char console_name[64];
    bool auto_backup_before_restore;
    bool auto_sync_enabled;
    int auto_sync_delay_sec;
    int auto_sync_interval_sec;      /* periodic in-game sync interval (default 900s = 15m) */
    uint64_t auto_sync_ingame_max_mb;/* max save size for in-game periodic sync (0 = unlimited, default 512 MB) */
    bool bind_loopback_only;
    bool auto_update_enabled;
    char last_notified_version[32];
    char language[16];               /* "system", "pt-BR", or "en-US" */
} AppConfig;

void config_init_dirs(void);
void config_cleanup_tmp(void);
void config_set_defaults(AppConfig *cfg);
bool config_load(AppConfig *cfg);
bool config_save(const AppConfig *cfg);
bool config_has_oauth_client(const AppConfig *cfg);
bool config_is_linked(const AppConfig *cfg);
const char *config_detect_system_language(void);
const char *config_resolve_language(const AppConfig *cfg, const char *browser_fallback);

#endif
