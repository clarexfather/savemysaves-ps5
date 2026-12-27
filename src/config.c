#include "config.h"
#include "cJSON.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int sceKernelGetHwModelName(char *);
int sceKernelGetHwSerialNumber(char *);

static pthread_mutex_t g_cfg_save_mu = PTHREAD_MUTEX_INITIALIZER;

static void detect_console_name(char *out, size_t out_sz) {
    char model[32] = {0};
    char serial[32] = {0};
    if (sceKernelGetHwModelName(model) != 0) model[0] = '\0';
    if (sceKernelGetHwSerialNumber(serial) != 0) serial[0] = '\0';
    model[sizeof(model) - 1] = '\0';
    serial[sizeof(serial) - 1] = '\0';
    size_t slen = strlen(serial);
    if (model[0] && slen >= 4) {
        snprintf(out, out_sz, "%s-%s", model, serial + slen - 4);
    } else if (model[0]) {
        snprintf(out, out_sz, "%s", model);
    } else if (slen >= 4) {
        snprintf(out, out_sz, "PS5-%s", serial + slen - 4);
    } else {
        snprintf(out, out_sz, "PS5");
    }
}

static void ensure_dir(const char *path) {
    mkdir(path, 0700);
    chmod(path, 0700);
}

void config_init_dirs(void) {
    ensure_dir(SMS_DATA_DIR);
    ensure_dir(SMS_BACKUP_DIR);
    ensure_dir(SMS_TMP_DIR);
}

void config_cleanup_tmp(void) {
    DIR *d = opendir(SMS_TMP_DIR);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[512];
        snprintf(full, sizeof(full), "%s/%s", SMS_TMP_DIR, ent->d_name);
        remove(full);
    }
    closedir(d);
}

void config_set_defaults(AppConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->auto_backup_before_restore = true;
    cfg->auto_sync_enabled = true;
    cfg->auto_sync_delay_sec = 20;
    cfg->auto_sync_interval_sec = 900;
    cfg->auto_sync_ingame_max_mb = 512;
    cfg->bind_loopback_only = true;
    cfg->auto_update_enabled = false;
    cfg->last_notified_version[0] = '\0';
    snprintf(cfg->language, sizeof(cfg->language), "system");
    detect_console_name(cfg->console_name, sizeof(cfg->console_name));
#ifdef SMS_DEFAULT_CLIENT_ID
    snprintf(cfg->client_id, sizeof(cfg->client_id), "%s", SMS_DEFAULT_CLIENT_ID);
#endif
#ifdef SMS_DEFAULT_CLIENT_SECRET
    snprintf(cfg->client_secret, sizeof(cfg->client_secret), "%s", SMS_DEFAULT_CLIENT_SECRET);
#endif
}

static void copy_json_str(const cJSON *obj, const char *key, char *dst, size_t dst_sz) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring) {
        snprintf(dst, dst_sz, "%s", item->valuestring);
    }
}

bool config_load(AppConfig *cfg) {
    config_set_defaults(cfg);
    config_init_dirs();

    FILE *f = fopen(SMS_CONFIG_PATH, "rb");
    if (!f) {
        return false;
    }

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 256 * 1024) {
        fclose(f);
        return false;
    }

    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) {
        return false;
    }

    copy_json_str(root, "client_id", cfg->client_id, sizeof(cfg->client_id));
    copy_json_str(root, "client_secret", cfg->client_secret, sizeof(cfg->client_secret));
#ifdef SMS_DEFAULT_CLIENT_ID
    if (cfg->client_id[0] == '\0') {
        snprintf(cfg->client_id, sizeof(cfg->client_id), "%s", SMS_DEFAULT_CLIENT_ID);
    }
#endif
#ifdef SMS_DEFAULT_CLIENT_SECRET
    if (cfg->client_secret[0] == '\0') {
        snprintf(cfg->client_secret, sizeof(cfg->client_secret), "%s", SMS_DEFAULT_CLIENT_SECRET);
    }
#endif
    copy_json_str(root, "refresh_token", cfg->refresh_token, sizeof(cfg->refresh_token));
    copy_json_str(root, "access_token", cfg->access_token, sizeof(cfg->access_token));
    copy_json_str(root, "root_folder_id", cfg->root_folder_id, sizeof(cfg->root_folder_id));
    copy_json_str(root, "console_name", cfg->console_name, sizeof(cfg->console_name));
    if (cfg->console_name[0] == '\0') {
        detect_console_name(cfg->console_name, sizeof(cfg->console_name));
    }

    const cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "token_expires_at");
    if (cJSON_IsNumber(exp)) {
        cfg->token_expires_at = (int64_t)exp->valuedouble;
    }
    const cJSON *ls = cJSON_GetObjectItemCaseSensitive(root, "last_sync_at");
    if (cJSON_IsNumber(ls)) {
        int64_t v = (int64_t)ls->valuedouble;
        if (v > 1577836800LL && v < 4102444800LL) {
            cfg->last_sync_at = v;
        }
    }
    const cJSON *ab = cJSON_GetObjectItemCaseSensitive(root, "auto_backup_before_restore");
    if (cJSON_IsBool(ab)) {
        cfg->auto_backup_before_restore = cJSON_IsTrue(ab);
    }
    const cJSON *as = cJSON_GetObjectItemCaseSensitive(root, "auto_sync_enabled");
    if (cJSON_IsBool(as)) {
        cfg->auto_sync_enabled = cJSON_IsTrue(as);
    }
    const cJSON *ad = cJSON_GetObjectItemCaseSensitive(root, "auto_sync_delay_sec");
    if (cJSON_IsNumber(ad) && ad->valueint >= 5 && ad->valueint <= 600) {
        cfg->auto_sync_delay_sec = ad->valueint;
    }
    const cJSON *ai = cJSON_GetObjectItemCaseSensitive(root, "auto_sync_interval_sec");
    if (cJSON_IsNumber(ai) && ai->valueint >= 60 && ai->valueint <= 86400) {
        cfg->auto_sync_interval_sec = ai->valueint;
    }
    const cJSON *am = cJSON_GetObjectItemCaseSensitive(root, "auto_sync_ingame_max_mb");
    if (cJSON_IsNumber(am) && am->valuedouble >= 0 && am->valuedouble <= 16384) {
        cfg->auto_sync_ingame_max_mb = (uint64_t)am->valuedouble;
    }
    const cJSON *bl = cJSON_GetObjectItemCaseSensitive(root, "bind_loopback_only");
    if (cJSON_IsBool(bl)) {
        cfg->bind_loopback_only = cJSON_IsTrue(bl);
    }
    const cJSON *au = cJSON_GetObjectItemCaseSensitive(root, "auto_update_enabled");
    if (cJSON_IsBool(au)) {
        cfg->auto_update_enabled = cJSON_IsTrue(au);
    }
    copy_json_str(root, "last_notified_version", cfg->last_notified_version,
                  sizeof(cfg->last_notified_version));
    copy_json_str(root, "language", cfg->language, sizeof(cfg->language));
    if (strcmp(cfg->language, "system") != 0 &&
        strcmp(cfg->language, "en-US") != 0 &&
        strcmp(cfg->language, "pt-BR") != 0) {
        snprintf(cfg->language, sizeof(cfg->language), "system");
    }

    cJSON_Delete(root);
    return true;
}

bool config_save(const AppConfig *cfg) {
    pthread_mutex_lock(&g_cfg_save_mu);
    config_init_dirs();

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        pthread_mutex_unlock(&g_cfg_save_mu);
        return false;
    }

    cJSON_AddStringToObject(root, "client_id", cfg->client_id);
    cJSON_AddStringToObject(root, "client_secret", cfg->client_secret);
    cJSON_AddStringToObject(root, "refresh_token", cfg->refresh_token);
    cJSON_AddStringToObject(root, "access_token", cfg->access_token);
    cJSON_AddNumberToObject(root, "token_expires_at", (double)cfg->token_expires_at);
    cJSON_AddNumberToObject(root, "last_sync_at", (double)cfg->last_sync_at);
    cJSON_AddStringToObject(root, "root_folder_id", cfg->root_folder_id);
    cJSON_AddStringToObject(root, "console_name", cfg->console_name);
    cJSON_AddBoolToObject(root, "auto_backup_before_restore", cfg->auto_backup_before_restore);
    cJSON_AddBoolToObject(root, "auto_sync_enabled", cfg->auto_sync_enabled);
    cJSON_AddNumberToObject(root, "auto_sync_delay_sec", cfg->auto_sync_delay_sec);
    cJSON_AddNumberToObject(root, "auto_sync_interval_sec", cfg->auto_sync_interval_sec);
    cJSON_AddNumberToObject(root, "auto_sync_ingame_max_mb", (double)cfg->auto_sync_ingame_max_mb);
    cJSON_AddBoolToObject(root, "bind_loopback_only", cfg->bind_loopback_only);
    cJSON_AddBoolToObject(root, "auto_update_enabled", cfg->auto_update_enabled);
    cJSON_AddStringToObject(root, "last_notified_version", cfg->last_notified_version);
    cJSON_AddStringToObject(root, "language", cfg->language[0] ? cfg->language : "system");

    char *out = cJSON_Print(root);
    cJSON_Delete(root);
    if (!out) {
        pthread_mutex_unlock(&g_cfg_save_mu);
        return false;
    }

    char tmp_path[256];
    snprintf(tmp_path, sizeof(tmp_path), "%s.%ld.tmp", SMS_CONFIG_PATH, (long)getpid());

    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        free(out);
        pthread_mutex_unlock(&g_cfg_save_mu);
        return false;
    }
    fchmod(fd, 0600);
    FILE *f = fdopen(fd, "wb");
    if (!f) {
        close(fd);
        remove(tmp_path);
        free(out);
        pthread_mutex_unlock(&g_cfg_save_mu);
        return false;
    }
    size_t len = strlen(out);
    bool ok = (fwrite(out, 1, len, f) == len);
    if (ok && fflush(f) != 0) ok = false;
    if (ok && fsync(fileno(f)) != 0) ok = false;
    if (fclose(f) != 0) ok = false;
    free(out);

    if (ok) {
        if (rename(tmp_path, SMS_CONFIG_PATH) != 0) {
            remove(tmp_path);
            ok = false;
        }
    } else {
        remove(tmp_path);
    }

    pthread_mutex_unlock(&g_cfg_save_mu);
    return ok;
}

bool config_has_oauth_client(const AppConfig *cfg) {
    return cfg->client_id[0] != '\0' && cfg->client_secret[0] != '\0';
}

bool config_is_linked(const AppConfig *cfg) {
    return config_has_oauth_client(cfg) && cfg->refresh_token[0] != '\0';
}

const char *config_detect_system_language(void) {
    typedef int (*SceSystemServiceParamGetIntFn)(int, int *);
    static SceSystemServiceParamGetIntFn fn = NULL;
    static bool looked_up = false;
    if (!looked_up) {
        fn = (SceSystemServiceParamGetIntFn)dlsym(RTLD_DEFAULT, "sceSystemServiceParamGetInt");
        looked_up = true;
    }
    if (!fn) return NULL;
    int lang = -1;
    /* SCE_SYSTEM_SERVICE_PARAM_ID_LANG = 1 */
    if (fn(1, &lang) != 0) return NULL;
    /* SCE_SYSTEM_PARAM_LANG_PORTUGUESE_PT = 7, SCE_SYSTEM_PARAM_LANG_PORTUGUESE_BR = 17 */
    if (lang == 17 || lang == 7) return "pt-BR";
    /* Fail-safe: any unsupported system language (e.g. Russian, Japanese, Spanish) -> en-US */
    return "en-US";
}

const char *config_resolve_language(const AppConfig *cfg, const char *browser_fallback) {
    if (cfg) {
        if (strcmp(cfg->language, "pt-BR") == 0) return "pt-BR";
        if (strcmp(cfg->language, "en-US") == 0) return "en-US";
    }
    const char *sys = config_detect_system_language();
    if (sys) return sys;
    if (browser_fallback) {
        if (strcmp(browser_fallback, "pt-BR") == 0) return "pt-BR";
        if (strcmp(browser_fallback, "en-US") == 0) return "en-US";
    }
    /* Ultimate fail-safe: always en-US */
    return "en-US";
}
