#include "cJSON.h"
#include "config.h"
#include "gdrive.h"
#include "meta_cache.h"
#include "saves.h"
#include "sync.h"
#include "updater.h"
#include "qrcode_js.h"
#include "icon0_png.h"
#include "webui.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>

#define SMS_HTTP_PORT          8089
#define SMS_PROC_NAME          "Save-My-Saves.elf"
#define SMS_PROC_NAME_LEGACY   "savemysave-ps5.elf"
#define SMS_MAX_HTTP_CLIENTS   16
#define SMS_MAX_HTTP_REQ_BYTES (64 * 1024)
#define SMS_RESTORE_RING_SZ    32

typedef struct {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char     title_id[10];
    char     unknown2[0x3c];
} SmsAppInfo;

int sceKernelSetProcessName(const char *);
int sceKernelGetAppInfo(pid_t pid, SmsAppInfo *info);
int sceAppInstUtilInitialize(void);

static void ensure_media_tile_installed(void) {
    const char *param_path = "/user/app/SMSV00001/sce_sys/param.json";
    const char *icon_path  = "/user/app/SMSV00001/sce_sys/icon0.png";
    struct stat st_p, st_i;
    if (stat(param_path, &st_p) == 0 && st_p.st_size > 0 &&
        stat(icon_path, &st_i) == 0 && st_i.st_size > 0) {
        return;
    }

    mkdir("/user/app", 0755);
    mkdir("/user/app/SMSV00001", 0755);
    mkdir("/user/app/SMSV00001/sce_sys", 0755);

    static const char k_param_json[] =
        "{\n"
        "    \"titleId\": \"SMSV00001\",\n"
        "    \"applicationCategoryType\": 65536,\n"
        "    \"deeplinkUri\": \"http://127.0.0.1:8089/\",\n"
        "    \"localizedParameters\": {\n"
        "        \"defaultLanguage\": \"en-US\",\n"
        "        \"en-US\": {\n"
        "            \"titleName\": \"Save My Saves\"\n"
        "        }\n"
        "    }\n"
        "}\n";

    FILE *fp = fopen(param_path, "wb");
    if (!fp) {
        printf("[SMS] Failed to write %s (errno=%d)\n", param_path, errno);
        return;
    }
    fwrite(k_param_json, 1, sizeof(k_param_json) - 1, fp);
    fclose(fp);

    fp = fopen(icon_path, "wb");
    if (!fp) {
        printf("[SMS] Failed to write %s (errno=%d)\n", icon_path, errno);
        return;
    }
    fwrite(g_icon0_png, 1, g_icon0_png_len, fp);
    fclose(fp);

    int init_rc = sceAppInstUtilInitialize();
    int (*fn_all)(void *) = (int (*)(void *))dlsym(RTLD_DEFAULT, "sceAppInstUtilAppInstallAll");
    int inst_rc = fn_all ? fn_all(0) : -1;
    printf("[SMS] Auto-installed Media tile SMSV00001 (init=0x%x, install=0x%x)\n", init_rc, inst_rc);
}

static bool is_title_running(const char *title_id) {
    if (!title_id || !title_id[0]) return false;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0) return false;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) return false;
    bool running = false;
    if (sysctl(mib, 4, buf, &sz, NULL, 0) == 0) {
        for (uint8_t *p = buf; p + sizeof(struct kinfo_proc) <= buf + sz;) {
            struct kinfo_proc *ki = (struct kinfo_proc *)p;
            if (ki->ki_structsize <= 0) break;
            uint8_t ai[0x80];
            memset(ai, 0, sizeof(ai));
            if (sceKernelGetAppInfo(ki->ki_pid, (SmsAppInfo *)ai) == 0 &&
                memcmp(ai + 0x10, title_id, 9) == 0) {
                running = true;
                break;
            }
            p += ki->ki_structsize;
        }
    }
    free(buf);
    return running;
}

typedef struct {
    char uid[32];
    char title_id[32];
    bool is_ps5;
    bool require_game_closed;
} UploadGuard;

static bool upload_guard_aborted(void *ud) {
    const UploadGuard *g = (const UploadGuard *)ud;
    if (saves_is_mounted(g->uid, g->title_id, g->is_ps5)) return true;
    if (g->require_game_closed && is_title_running(g->title_id)) return true;
    return false;
}

#ifdef SMS_ENABLE_DEBUG_API
static char *build_debug_mounts_json(void) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;

    char *mstr = saves_debug_mounts_json();
    cJSON *marr = mstr ? cJSON_Parse(mstr) : NULL;
    free(mstr);
    cJSON_AddItemToObject(root, "mounts", marr ? marr : cJSON_CreateArray());

    cJSON *running = cJSON_CreateArray();
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) == 0 && sz > 0) {
        uint8_t *buf = (uint8_t *)malloc(sz);
        if (buf && sysctl(mib, 4, buf, &sz, NULL, 0) == 0) {
            for (uint8_t *p = buf; p + sizeof(struct kinfo_proc) <= buf + sz;) {
                struct kinfo_proc *ki = (struct kinfo_proc *)p;
                if (ki->ki_structsize <= 0) break;
                uint8_t ai[0x80];
                memset(ai, 0, sizeof(ai));
                if (sceKernelGetAppInfo(ki->ki_pid, (SmsAppInfo *)ai) == 0) {
                    char tid[10];
                    memcpy(tid, ai + 0x10, 9);
                    tid[9] = '\0';
                    if (strncmp(tid, "PPSA", 4) == 0 || strncmp(tid, "CUSA", 4) == 0) {
                        cJSON *o = cJSON_CreateObject();
                        cJSON_AddNumberToObject(o, "pid", ki->ki_pid);
                        cJSON_AddStringToObject(o, "comm", ki->ki_comm);
                        cJSON_AddStringToObject(o, "title_id", tid);
                        cJSON_AddItemToArray(running, o);
                    }
                }
                p += ki->ki_structsize;
            }
        }
        free(buf);
    }
    cJSON_AddItemToObject(root, "running_titles", running);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}
#endif

static void kill_previous_instance(void) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    pid_t mypid = getpid();
    size_t sz = 0;
    if (sysctl(mib, 4, NULL, &sz, NULL, 0) != 0 || sz == 0) return;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) return;
    if (sysctl(mib, 4, buf, &sz, NULL, 0) == 0) {
        for (uint8_t *p = buf; p + sizeof(struct kinfo_proc) <= buf + sz;) {
            struct kinfo_proc *ki = (struct kinfo_proc *)p;
            if (ki->ki_structsize <= 0) break;
            if (ki->ki_pid != mypid &&
                (strcmp(ki->ki_comm, SMS_PROC_NAME) == 0 ||
                 strcmp(ki->ki_comm, SMS_PROC_NAME_LEGACY) == 0)) {
                kill(ki->ki_pid, SIGTERM);
            }
            p += ki->ki_structsize;
        }
    }
    free(buf);
    usleep(200000);
}

typedef struct {
    char unused[45];
    char message[3075];
} NotifyReq;

int sceKernelSendNotificationRequest(int, NotifyReq *, size_t, int);

static void ps5_notify(const char *fmt, ...) {
    NotifyReq req;
    memset(&req, 0, sizeof(req));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof(req.message), fmt, ap);
    va_end(ap);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

typedef enum {
    JOB_NONE = 0,
    JOB_REFRESH_CLOUD,
    JOB_UPLOAD_ONE,
    JOB_DOWNLOAD_ONE,
    JOB_SYNC_ALL,
    JOB_DOWNLOAD_ALL,
    JOB_UPLOAD_ALL,
    JOB_SYNC_SELECTED,
    JOB_DEVICE_AUTH,
    JOB_CHECK_UPDATE,
    JOB_APPLY_UPDATE
} JobKind;

typedef struct {
    char title_id[32];
    bool is_ps5;
} TargetKey;

typedef struct {
    char uid[32];
    char title_id[32];
    bool is_ps5;
    int64_t mtime;
} RestoredMark;

typedef struct {
    pthread_mutex_t mu;
    bool busy;
    bool cancel_auth;
    uint32_t auth_gen;
    JobKind job;
    TargetKey target_key;
    TargetKey sel_targets[SMS_MAX_SAVES];
    int sel_count;
    bool sel_download;

    AppConfig cfg;
    char browser_lang[16]; /* fallback from Accept-Language if PS5 system lang API fails */
    CloudManifest manifest;
    LocalSave locals[SMS_MAX_SAVES];
    int local_count;

    UserProfile users[SMS_MAX_USERS];
    int user_count;
    int active_user;

    SyncItem items[SMS_MAX_SAVES];
    int item_count;

    bool cloud_loaded;
    bool meta_running;
    int meta_ver;
    bool catchup_requested;
    bool auto_sync_running;
    int64_t last_catchup_at;
    char status_bar[256];

    char modal[32]; /* "", "PROGRESS", "DEVICE_AUTH", "MESSAGE" */
    char modal_title[128];
    char modal_msg[512];
    char progress_stage[128];
    char progress_file[160];
    int progress_files_done;
    int progress_files_total;
    uint64_t progress_done;
    uint64_t progress_total;

    DeviceAuthSession auth_sess;
    UpdateInfo update_info;
    int64_t last_update_check_at;

    RestoredMark restored[SMS_RESTORE_RING_SZ];
    int restored_pos;
} App;

static App g_app;
static pthread_mutex_t g_http_cnt_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_http_active_clients = 0;

static inline const char *app_resolved_lang_locked(const App *app) {
    return config_resolve_language(&app->cfg, app->browser_lang);
}

static inline bool app_is_en_locked(const App *app) {
    return strcmp(app_resolved_lang_locked(app), "en-US") == 0;
}

static bool app_is_en(App *app) {
    pthread_mutex_lock(&app->mu);
    bool en = app_is_en_locked(app);
    pthread_mutex_unlock(&app->mu);
    return en;
}

static inline const char *tr(bool en, const char *pt, const char *en_s) {
    return en ? en_s : pt;
}

static const char *tr_stage(bool en, const char *stage) {
    if (!en || !stage) return stage ? stage : "";
    if (strcmp(stage, "Iniciando...") == 0) return "Starting...";
    if (strcmp(stage, "Empacotando save...") == 0) return "Packing save...";
    if (strcmp(stage, "Enviando para o Google Drive...") == 0) return "Uploading to Google Drive...";
    if (strcmp(stage, "Baixando do Google Drive...") == 0) return "Downloading from Google Drive...";
    if (strcmp(stage, "Atualizando índice na nuvem...") == 0) return "Updating cloud index...";
    if (strcmp(stage, "Preparando pasta savemysaves-ps5 no Drive...") == 0) return "Preparing savemysaves-ps5 folder on Drive...";
    if (strcmp(stage, "Verificando integridade (SHA-256)...") == 0) return "Verifying integrity (SHA-256)...";
    if (strcmp(stage, "Aguardando o sistema liberar o save...") == 0) return "Waiting for system to release save...";
    return stage;
}

static const char *sync_state_key(SyncState st) {
    switch (st) {
        case SYNC_LOCAL_ONLY:  return "LOCAL_ONLY";
        case SYNC_CLOUD_ONLY:  return "CLOUD_ONLY";
        case SYNC_SYNCED:      return "SYNCED";
        case SYNC_LOCAL_NEWER: return "LOCAL_NEWER";
        case SYNC_CLOUD_NEWER: return "CLOUD_NEWER";
        case SYNC_CONFLICT:    return "CONFLICT";
        default:               return "LOCAL_ONLY";
    }
}

static void record_restored_locked(App *app, const char *uid, const char *tid, bool is_ps5, int64_t mtime) {
    RestoredMark *rm = &app->restored[app->restored_pos % SMS_RESTORE_RING_SZ];
    snprintf(rm->uid, sizeof(rm->uid), "%s", uid);
    snprintf(rm->title_id, sizeof(rm->title_id), "%s", tid);
    rm->is_ps5 = is_ps5;
    rm->mtime = mtime;
    app->restored_pos++;
}

static bool was_just_restored_locked(const App *app, const char *uid, const char *tid, bool is_ps5, int64_t mtime) {
    for (int i = 0; i < SMS_RESTORE_RING_SZ; i++) {
        const RestoredMark *rm = &app->restored[i];
        if (rm->title_id[0] &&
            strcmp(rm->uid, uid) == 0 &&
            strcmp(rm->title_id, tid) == 0 &&
            rm->is_ps5 == is_ps5 &&
            llabs(rm->mtime - mtime) <= 2) {
            return true;
        }
    }
    return false;
}

static bool merge_cfg_tokens_locked(App *app, const AppConfig *snap, uint32_t expected_gen) {
    if (app->auth_gen != expected_gen) return false;
    bool changed = false;
    if (snap->access_token[0] &&
        (strcmp(app->cfg.access_token, snap->access_token) != 0 ||
         app->cfg.token_expires_at != snap->token_expires_at)) {
        snprintf(app->cfg.access_token, sizeof(app->cfg.access_token), "%s", snap->access_token);
        app->cfg.token_expires_at = snap->token_expires_at;
        changed = true;
    }
    if (snap->refresh_token[0] && strcmp(app->cfg.refresh_token, snap->refresh_token) != 0) {
        snprintf(app->cfg.refresh_token, sizeof(app->cfg.refresh_token), "%s", snap->refresh_token);
        changed = true;
    }
    if (snap->root_folder_id[0] && strcmp(app->cfg.root_folder_id, snap->root_folder_id) != 0) {
        snprintf(app->cfg.root_folder_id, sizeof(app->cfg.root_folder_id), "%s", snap->root_folder_id);
        changed = true;
    }
    return changed;
}

static void save_cfg_unlocked(App *app) {
    pthread_mutex_lock(&app->mu);
    AppConfig snap = app->cfg;
    pthread_mutex_unlock(&app->mu);
    config_save(&snap);
}

static void job_progress(const char *stage, uint64_t done, uint64_t total, void *ud) {
    App *app = (App *)ud;
    pthread_mutex_lock(&app->mu);
    snprintf(app->progress_stage, sizeof(app->progress_stage), "%s", stage);
    app->progress_done = done;
    app->progress_total = total;
    pthread_mutex_unlock(&app->mu);
}

static void refresh_local_locked(App *app) {
    if (app->user_count <= 0) {
        app->local_count = 0;
        app->item_count = 0;
        return;
    }
    const char *uid = app->users[app->active_user].uid;
    app->local_count = saves_scan_user(uid, app->locals, SMS_MAX_SAVES);
    app->item_count = sync_merge(app->locals, app->local_count,
                                 app->cloud_loaded ? &app->manifest : NULL,
                                 app->items, SMS_MAX_SAVES);
}

static void refresh_local_unlocked(App *app) {
    char uid[32] = {0};
    pthread_mutex_lock(&app->mu);
    if (app->user_count > 0) {
        snprintf(uid, sizeof(uid), "%s", app->users[app->active_user].uid);
    } else {
        app->local_count = 0;
        app->item_count = 0;
        pthread_mutex_unlock(&app->mu);
        return;
    }
    pthread_mutex_unlock(&app->mu);

    LocalSave *tmp = (LocalSave *)calloc(SMS_MAX_SAVES, sizeof(LocalSave));
    if (!tmp) {
        pthread_mutex_lock(&app->mu);
        refresh_local_locked(app);
        pthread_mutex_unlock(&app->mu);
        return;
    }
    int n = saves_scan_user(uid, tmp, SMS_MAX_SAVES);
    pthread_mutex_lock(&app->mu);
    if (app->user_count > 0 && strcmp(app->users[app->active_user].uid, uid) == 0) {
        memcpy(app->locals, tmp, (size_t)n * sizeof(LocalSave));
        app->local_count = n;
        app->item_count = sync_merge(app->locals, app->local_count,
                                     app->cloud_loaded ? &app->manifest : NULL,
                                     app->items, SMS_MAX_SAVES);
    }
    pthread_mutex_unlock(&app->mu);
    free(tmp);
}

static int find_item_locked(const App *app, const char *tid, bool is_ps5) {
    for (int i = 0; i < app->item_count; i++) {
        if (strcmp(app->items[i].title_id, tid) == 0 && app->items[i].is_ps5 == is_ps5) {
            return i;
        }
    }
    return -1;
}

static void *worker_thread(void *arg) {
    App *app = (App *)arg;
    char err[256] = {0};

    pthread_mutex_lock(&app->mu);
    JobKind job = app->job;
    TargetKey tkey = app->target_key;
    AppConfig cfg_snap = app->cfg;
    uint32_t agen = app->auth_gen;
    char uid[32] = {0};
    char uname[64] = {0};
    if (app->user_count > 0) {
        snprintf(uid, sizeof(uid), "%s", app->users[app->active_user].uid);
        snprintf(uname, sizeof(uname), "%s", app->users[app->active_user].username);
    }
    pthread_mutex_unlock(&app->mu);

    if (job == JOB_REFRESH_CLOUD) {
        job_progress("Consultando manifest.json no Google Drive...", 0, 0, app);
        CloudManifest *cm = (CloudManifest *)calloc(1, sizeof(CloudManifest));
        if (!cm) {
            pthread_mutex_lock(&app->mu);
            bool en = app_is_en_locked(app);
            snprintf(app->modal, sizeof(app->modal), "MESSAGE");
            snprintf(app->modal_title, sizeof(app->modal_title), "%s", tr(en, "Erro de memória", "Memory error"));
            snprintf(app->modal_msg, sizeof(app->modal_msg), "%s",
                     tr(en, "Memória insuficiente ao consultar o Google Drive.",
                            "Insufficient memory while checking Google Drive."));
            app->busy = false;
            pthread_mutex_unlock(&app->mu);
            return NULL;
        }
        bool ok = gdrive_load_manifest(&cfg_snap, uid, uname, cm, err, sizeof(err));
        bool need_save = false;
        pthread_mutex_lock(&app->mu);
        bool en = app_is_en_locked(app);
        need_save = merge_cfg_tokens_locked(app, &cfg_snap, agen);
        if (ok && app->auth_gen == agen) {
            app->manifest = *cm;
            app->cloud_loaded = true;
            if (app->cfg.last_sync_at == 0) {
                for (int i = 0; i < cm->count; i++) {
                    if (cm->items[i].uploaded_at > app->cfg.last_sync_at) {
                        app->cfg.last_sync_at = cm->items[i].uploaded_at;
                    }
                }
            }
            if (en) {
                snprintf(app->status_bar, sizeof(app->status_bar),
                         cm->count == 1 ? "Cloud checked (1 save on Google Drive)."
                                        : "Cloud checked (%d saves on Google Drive).",
                         cm->count);
            } else {
                snprintf(app->status_bar, sizeof(app->status_bar),
                         cm->count == 1 ? "Nuvem verificada (1 save no Google Drive)."
                                        : "Nuvem verificada (%d saves no Google Drive).",
                         cm->count);
            }
            app->modal[0] = '\0';
        } else if (!ok) {
            snprintf(app->modal, sizeof(app->modal), "MESSAGE");
            snprintf(app->modal_title, sizeof(app->modal_title), "%s",
                     tr(en, "Erro ao conectar ao Google Drive", "Failed to connect to Google Drive"));
            snprintf(app->modal_msg, sizeof(app->modal_msg), "%s",
                     err[0] ? err : tr(en, "Não foi possível consultar a nuvem.", "Could not reach Google Drive."));
        }
        app->busy = false;
        pthread_mutex_unlock(&app->mu);
        if (need_save) save_cfg_unlocked(app);
        if (ok) refresh_local_unlocked(app);
        free(cm);
        return NULL;
    }

    if (job == JOB_UPLOAD_ONE || job == JOB_DOWNLOAD_ONE) {
        CloudManifest *cm = (CloudManifest *)calloc(1, sizeof(CloudManifest));
        pthread_mutex_lock(&app->mu);
        int idx = find_item_locked(app, tkey.title_id, tkey.is_ps5);
        if (idx < 0 || !cm) {
            app->modal[0] = '\0';
            app->busy = false;
            pthread_mutex_unlock(&app->mu);
            free(cm);
            return NULL;
        }
        SyncItem item = app->items[idx];
        *cm = app->manifest;
        snprintf(app->progress_file, sizeof(app->progress_file), "%s (%s_%s.zip)",
                 item.title_name, item.title_id, item.is_ps5 ? "PS5" : "PS4");
        app->progress_files_done = 0;
        app->progress_files_total = 1;
        pthread_mutex_unlock(&app->mu);

        bool ok = false;
        bool en_one = app_is_en(app);
        if (is_title_running(item.title_id)) {
            snprintf(err, sizeof(err),
                     job == JOB_UPLOAD_ONE
                         ? tr(en_one, "Feche o jogo %s antes de enviar o save para evitar corrupção!",
                                      "Close %s before uploading the save to prevent corruption!")
                         : tr(en_one, "Feche o jogo %s antes de restaurar o save!",
                                      "Close %s before restoring the save!"),
                     item.title_name);
        } else if (!saves_wait_if_mounted(uid, item.title_id, item.is_ps5, 20, job_progress, app)) {
            snprintf(err, sizeof(err),
                     tr(en_one, "O save de %s ainda está em uso pelo sistema. Tente novamente em instantes.",
                                "The save for %s is still in use by the system. Try again shortly."),
                     item.title_name);
        } else if (job == JOB_UPLOAD_ONE) {
            UploadGuard guard;
            memset(&guard, 0, sizeof(guard));
            snprintf(guard.uid, sizeof(guard.uid), "%s", uid);
            snprintf(guard.title_id, sizeof(guard.title_id), "%s", item.title_id);
            guard.is_ps5 = item.is_ps5;
            guard.require_game_closed = true;
            ok = sync_upload_item_ex(&cfg_snap, uid, uname, cm, &item,
                                     upload_guard_aborted, &guard,
                                     job_progress, app, err, sizeof(err));
        } else {
            UploadGuard guard;
            memset(&guard, 0, sizeof(guard));
            snprintf(guard.uid, sizeof(guard.uid), "%s", uid);
            snprintf(guard.title_id, sizeof(guard.title_id), "%s", item.title_id);
            guard.is_ps5 = item.is_ps5;
            guard.require_game_closed = true;
            ok = sync_download_item_ex(&cfg_snap, uid, &item,
                                       upload_guard_aborted, &guard,
                                       job_progress, app, err, sizeof(err));
        }

        bool need_save = false;
        pthread_mutex_lock(&app->mu);
        bool en = app_is_en_locked(app);
        need_save = merge_cfg_tokens_locked(app, &cfg_snap, agen);
        if (ok) {
            if (job == JOB_UPLOAD_ONE && app->auth_gen == agen) {
                app->manifest = *cm;
                app->cloud_loaded = true;
            } else if (job == JOB_DOWNLOAD_ONE) {
                record_restored_locked(app, uid, item.title_id, item.is_ps5, item.cloud.mtime);
            }
            app->progress_files_done = 1;
            app->cfg.last_sync_at = (int64_t)time(NULL);
            need_save = true;
            if (en) {
                snprintf(app->status_bar, sizeof(app->status_bar),
                         "%s: %s successfully!",
                         item.title_name,
                         job == JOB_UPLOAD_ONE ? "uploaded" : "restored");
            } else {
                snprintf(app->status_bar, sizeof(app->status_bar),
                         "%s: %s com sucesso!",
                         item.title_name,
                         job == JOB_UPLOAD_ONE ? "envio concluído" : "restauração concluída");
            }
            app->modal[0] = '\0';
        } else {
            snprintf(app->modal, sizeof(app->modal), "MESSAGE");
            snprintf(app->modal_title, sizeof(app->modal_title), "%s",
                     job == JOB_UPLOAD_ONE
                         ? tr(en, "Falha ao Enviar Save", "Failed to Upload Save")
                         : tr(en, "Falha ao Baixar Save", "Failed to Download Save"));
            snprintf(app->modal_msg, sizeof(app->modal_msg), "%s",
                     err[0] ? err : tr(en, "Erro desconhecido.", "Unknown error."));
        }
        app->busy = false;
        pthread_mutex_unlock(&app->mu);
        if (need_save) save_cfg_unlocked(app);
        if (ok) refresh_local_unlocked(app);
        free(cm);
        return NULL;
    }

    if (job == JOB_SYNC_ALL || job == JOB_DOWNLOAD_ALL || job == JOB_UPLOAD_ALL || job == JOB_SYNC_SELECTED) {
        TargetKey list_keys[SMS_MAX_SAVES];
        int list_mode[SMS_MAX_SAVES]; /* 1 = upload, 2 = download */
        int to_process = 0;

        CloudManifest *cm = (CloudManifest *)calloc(1, sizeof(CloudManifest));
        pthread_mutex_lock(&app->mu);
        if (!cm) {
            app->modal[0] = '\0';
            app->busy = false;
            pthread_mutex_unlock(&app->mu);
            return NULL;
        }
        *cm = app->manifest;

        if (job == JOB_SYNC_SELECTED) {
            for (int k = 0; k < app->sel_count && to_process < SMS_MAX_SAVES; k++) {
                int i = find_item_locked(app, app->sel_targets[k].title_id, app->sel_targets[k].is_ps5);
                if (i < 0) continue;
                const SyncItem *it = &app->items[i];
                if (app->sel_download && it->has_cloud) {
                    list_keys[to_process] = app->sel_targets[k];
                    list_mode[to_process++] = 2;
                } else if (!app->sel_download && it->has_local) {
                    list_keys[to_process] = app->sel_targets[k];
                    list_mode[to_process++] = 1;
                }
            }
        } else {
            for (int i = 0; i < app->item_count && to_process < SMS_MAX_SAVES; i++) {
                const SyncItem *it = &app->items[i];
                TargetKey tk;
                snprintf(tk.title_id, sizeof(tk.title_id), "%s", it->title_id);
                tk.is_ps5 = it->is_ps5;
                if (job == JOB_DOWNLOAD_ALL) {
                    if (it->has_cloud) {
                        list_keys[to_process] = tk;
                        list_mode[to_process++] = 2;
                    }
                } else if (job == JOB_UPLOAD_ALL) {
                    if (it->has_local) {
                        list_keys[to_process] = tk;
                        list_mode[to_process++] = 1;
                    }
                } else {
                    if (it->state == SYNC_LOCAL_ONLY || it->state == SYNC_LOCAL_NEWER) {
                        list_keys[to_process] = tk;
                        list_mode[to_process++] = 1;
                    } else if (it->state == SYNC_CLOUD_ONLY || it->state == SYNC_CLOUD_NEWER) {
                        list_keys[to_process] = tk;
                        list_mode[to_process++] = 2;
                    }
                }
            }
        }
        app->progress_files_done = 0;
        app->progress_files_total = to_process;
        pthread_mutex_unlock(&app->mu);

        int synced = 0, failed = 0;
        char last_err[256] = {0};
        for (int k = 0; k < to_process; k++) {
            pthread_mutex_lock(&app->mu);
            int i = find_item_locked(app, list_keys[k].title_id, list_keys[k].is_ps5);
            if (i < 0) {
                pthread_mutex_unlock(&app->mu);
                continue;
            }
            SyncItem item = app->items[i];
            snprintf(app->progress_file, sizeof(app->progress_file), "%s (%s_%s.zip)",
                     item.title_name, item.title_id, item.is_ps5 ? "PS5" : "PS4");
            pthread_mutex_unlock(&app->mu);

            err[0] = '\0';
            bool ok = false;
            bool en_b = app_is_en(app);
            if (is_title_running(item.title_id)) {
                snprintf(err, sizeof(err),
                         tr(en_b, "Jogo %s está aberto (ignorado por segurança).",
                                  "Game %s is running (skipped for safety)."),
                         item.title_name);
            } else if (!saves_wait_if_mounted(uid, item.title_id, item.is_ps5, 20, job_progress, app)) {
                snprintf(err, sizeof(err),
                         tr(en_b, "Save de %s está em uso pelo sistema (ignorado).",
                                  "Save for %s is in use by the system (skipped)."),
                         item.title_name);
            } else if (list_mode[k] == 1) {
                UploadGuard guard;
                memset(&guard, 0, sizeof(guard));
                snprintf(guard.uid, sizeof(guard.uid), "%s", uid);
                snprintf(guard.title_id, sizeof(guard.title_id), "%s", item.title_id);
                guard.is_ps5 = item.is_ps5;
                guard.require_game_closed = true;
                ok = sync_upload_item_ex(&cfg_snap, uid, uname, cm, &item,
                                         upload_guard_aborted, &guard,
                                         job_progress, app, err, sizeof(err));
            } else {
                UploadGuard guard;
                memset(&guard, 0, sizeof(guard));
                snprintf(guard.uid, sizeof(guard.uid), "%s", uid);
                snprintf(guard.title_id, sizeof(guard.title_id), "%s", item.title_id);
                guard.is_ps5 = item.is_ps5;
                guard.require_game_closed = true;
                ok = sync_download_item_ex(&cfg_snap, uid, &item,
                                           upload_guard_aborted, &guard,
                                           job_progress, app, err, sizeof(err));
            }
            if (ok) {
                synced++;
                if (list_mode[k] == 2) {
                    pthread_mutex_lock(&app->mu);
                    record_restored_locked(app, uid, item.title_id, item.is_ps5, item.cloud.mtime);
                    pthread_mutex_unlock(&app->mu);
                }
            } else {
                failed++;
                if (err[0]) snprintf(last_err, sizeof(last_err), "%s", err);
            }
            pthread_mutex_lock(&app->mu);
            app->progress_files_done = k + 1;
            pthread_mutex_unlock(&app->mu);
        }

        bool need_save = false;
        pthread_mutex_lock(&app->mu);
        bool en = app_is_en_locked(app);
        need_save = merge_cfg_tokens_locked(app, &cfg_snap, agen);
        if (synced > 0 && app->auth_gen == agen) {
            app->manifest = *cm;
            app->cloud_loaded = true;
            app->cfg.last_sync_at = (int64_t)time(NULL);
            need_save = true;
        }
        if (to_process == 0) {
            snprintf(app->status_bar, sizeof(app->status_bar), "%s",
                     tr(en, "Nenhum save pendente para processar.", "No pending saves to process."));
            app->modal[0] = '\0';
        } else if (failed > 0) {
            if (en) {
                snprintf(app->status_bar, sizeof(app->status_bar),
                         "Done with warnings: %d processed, %d %s.",
                         synced, failed, failed == 1 ? "error" : "errors");
                snprintf(app->modal, sizeof(app->modal), "MESSAGE");
                snprintf(app->modal_title, sizeof(app->modal_title), "Sync completed with warnings");
                snprintf(app->modal_msg, sizeof(app->modal_msg),
                         "%d %s succeeded and %d failed.\nLast notice: %s",
                         synced, synced == 1 ? "save" : "saves",
                         failed, last_err[0] ? last_err : "network or disk error.");
            } else {
                snprintf(app->status_bar, sizeof(app->status_bar),
                         "Concluído com avisos: %d %s, %d %s.",
                         synced, synced == 1 ? "processado" : "processados",
                         failed, failed == 1 ? "erro" : "erros");
                snprintf(app->modal, sizeof(app->modal), "MESSAGE");
                snprintf(app->modal_title, sizeof(app->modal_title), "Sincronização concluída com avisos");
                snprintf(app->modal_msg, sizeof(app->modal_msg),
                         "%d %s com sucesso e %d com falha.\nÚltimo aviso: %s",
                         synced, synced == 1 ? "save processado" : "saves processados",
                         failed, last_err[0] ? last_err : "erro de comunicação ou disco.");
            }
        } else {
            if (en) {
                snprintf(app->status_bar, sizeof(app->status_bar),
                         synced == 1 ? "Done: 1 save processed successfully."
                                     : "Done: %d saves processed successfully.",
                         synced);
            } else {
                snprintf(app->status_bar, sizeof(app->status_bar),
                         synced == 1 ? "Concluído: 1 save processado com sucesso."
                                     : "Concluído: %d saves processados com sucesso.",
                         synced);
            }
            app->modal[0] = '\0';
        }
        app->busy = false;
        pthread_mutex_unlock(&app->mu);
        if (need_save) save_cfg_unlocked(app);
        refresh_local_unlocked(app);
        free(cm);
        return NULL;
    }

    if (job == JOB_CHECK_UPDATE) {
        job_progress("Verificando atualizações...", 0, 0, app);
        UpdateInfo ui;
        bool ok = updater_check(&ui, err, sizeof(err));
        pthread_mutex_lock(&app->mu);
        bool en = app_is_en_locked(app);
        app->last_update_check_at = (int64_t)time(NULL);
        if (ok) {
            app->update_info = ui;
            if (ui.available) {
                snprintf(app->modal, sizeof(app->modal), "UPDATE_PROMPT");
                snprintf(app->modal_title, sizeof(app->modal_title),
                         en ? "Update available (%s)" : "Atualização disponível (%s)",
                         ui.latest_version);
                snprintf(app->modal_msg, sizeof(app->modal_msg),
                         en ? "A new version (%s) is available (current: v%s).\n\nWould you like to update now? If you prefer to update later, the update button will remain available in the bottom-right corner."
                            : "Uma nova versão (%s) está disponível (atual: v%s).\n\nDeseja atualizar agora? Se preferir atualizar depois, o botão de atualização ficará disponível no canto inferior direito da tela.",
                         ui.latest_version, SMS_VERSION);
            } else {
                snprintf(app->modal, sizeof(app->modal), "MESSAGE");
                snprintf(app->modal_title, sizeof(app->modal_title),
                         en ? "Save My Saves is up to date" : "Save My Saves atualizado");
                snprintf(app->modal_msg, sizeof(app->modal_msg),
                         en ? "You are already running the latest version (v%s)."
                            : "Você já está na versão mais recente (v%s).",
                         SMS_VERSION);
            }
        } else {
            snprintf(app->modal, sizeof(app->modal), "MESSAGE");
            snprintf(app->modal_title, sizeof(app->modal_title),
                     en ? "Failed to check for updates" : "Erro ao verificar atualizações");
            snprintf(app->modal_msg, sizeof(app->modal_msg), "%s",
                     err[0] ? err : (en ? "Could not reach GitHub right now." : "Não foi possível consultar o GitHub agora."));
        }
        app->busy = false;
        pthread_mutex_unlock(&app->mu);
        return NULL;
    }

    if (job == JOB_APPLY_UPDATE) {
        pthread_mutex_lock(&app->mu);
        UpdateInfo ui = app->update_info;
        bool en = app_is_en_locked(app);
        pthread_mutex_unlock(&app->mu);

        if (!ui.available || !ui.download_url[0]) {
            if (!updater_check(&ui, err, sizeof(err)) || !ui.available) {
                pthread_mutex_lock(&app->mu);
                snprintf(app->modal, sizeof(app->modal), "MESSAGE");
                snprintf(app->modal_title, sizeof(app->modal_title),
                         en ? "No update available" : "Sem atualização disponível");
                snprintf(app->modal_msg, sizeof(app->modal_msg), "%s",
                         err[0] ? err : (en ? "You are already on the latest version." : "Você já está na versão mais recente."));
                app->busy = false;
                pthread_mutex_unlock(&app->mu);
                return NULL;
            }
        }

        bool restarted = false;
        bool ok = updater_apply(&ui, &restarted, job_progress, app, err, sizeof(err));
        pthread_mutex_lock(&app->mu);
        en = app_is_en_locked(app);
        if (ok) {
            app->update_info.available = false;
            snprintf(app->modal, sizeof(app->modal), "MESSAGE");
            snprintf(app->modal_title, sizeof(app->modal_title),
                     en ? "Updated to %s!" : "Atualizado para %s!", ui.latest_version);
            if (restarted) {
                snprintf(app->modal_msg, sizeof(app->modal_msg),
                         en ? "Update installed! Restarting daemon and reloading UI automatically..."
                            : "Atualização instalada! Reiniciando o daemon e recarregando a tela automaticamente...");
                ps5_notify(en ? "Save My Saves updated to %s!" : "Save My Saves atualizado para %s!", ui.latest_version);
            } else {
                snprintf(app->modal_msg, sizeof(app->modal_msg),
                         en ? "Update %s installed to disk! It will be active automatically on next PS5 boot."
                            : "Atualização %s instalada em disco! Será ativada automaticamente no próximo boot do PS5.",
                         ui.latest_version);
                ps5_notify(en ? "Save My Saves %s ready (active on next boot)." : "Save My Saves %s pronto (será ativado no próximo boot).", ui.latest_version);
            }
        } else {
            snprintf(app->modal, sizeof(app->modal), "MESSAGE");
            snprintf(app->modal_title, sizeof(app->modal_title),
                     en ? "Update failed" : "Falha na atualização");
            snprintf(app->modal_msg, sizeof(app->modal_msg), "%s",
                     err[0] ? err : (en ? "Could not download or install the update." : "Não foi possível baixar ou instalar a atualização."));
        }
        app->busy = false;
        pthread_mutex_unlock(&app->mu);
        return NULL;
    }

    if (job == JOB_DEVICE_AUTH) {
        DeviceAuthSession sess;
        if (!gdrive_start_device_auth(&cfg_snap, &sess, err, sizeof(err))) {
            pthread_mutex_lock(&app->mu);
            bool en = app_is_en_locked(app);
            snprintf(app->modal, sizeof(app->modal), "MESSAGE");
            snprintf(app->modal_title, sizeof(app->modal_title), "%s",
                     tr(en, "Erro ao conectar ao Google", "Failed to connect to Google"));
            snprintf(app->modal_msg, sizeof(app->modal_msg), "%s",
                     err[0] ? err : tr(en, "Falha na autenticação.", "Authentication failed."));
            app->busy = false;
            pthread_mutex_unlock(&app->mu);
            return NULL;
        }

        pthread_mutex_lock(&app->mu);
        bool en_a = app_is_en_locked(app);
        app->auth_sess = sess;
        snprintf(app->modal, sizeof(app->modal), "DEVICE_AUTH");
        snprintf(app->modal_title, sizeof(app->modal_title), "%s",
                 tr(en_a, "Conectar Conta Google", "Connect Google Account"));
        pthread_mutex_unlock(&app->mu);

        int interval = sess.interval > 0 ? sess.interval : 5;
        for (;;) {
            for (int s = 0; s < interval * 10; s++) {
                usleep(100000);
                pthread_mutex_lock(&app->mu);
                bool cancel = app->cancel_auth;
                pthread_mutex_unlock(&app->mu);
                if (cancel) {
                    pthread_mutex_lock(&app->mu);
                    app->modal[0] = '\0';
                    app->busy = false;
                    pthread_mutex_unlock(&app->mu);
                    return NULL;
                }
            }

            err[0] = '\0';
            DevicePollResult pr = gdrive_poll_device_auth(&cfg_snap, &sess, err, sizeof(err));
            if (pr == POLL_PENDING) continue;
            if (pr == POLL_SLOW_DOWN) {
                interval += 5;
                continue;
            }

            if (pr == POLL_SUCCESS) {
                CloudManifest *cm = (CloudManifest *)calloc(1, sizeof(CloudManifest));
                bool loaded = cm && gdrive_load_manifest(&cfg_snap, uid, uname, cm, err, sizeof(err));
                pthread_mutex_lock(&app->mu);
                bool en = app_is_en_locked(app);
                merge_cfg_tokens_locked(app, &cfg_snap, agen);
                if (loaded) {
                    app->manifest = *cm;
                    app->cloud_loaded = true;
                    snprintf(app->modal, sizeof(app->modal), "MESSAGE");
                    snprintf(app->modal_title, sizeof(app->modal_title), "%s",
                             tr(en, "Google Drive conectado!", "Google Drive connected!"));
                    snprintf(app->modal_msg, sizeof(app->modal_msg), "%s",
                             tr(en, "Conta conectada com sucesso! Pasta savemysaves-ps5 pronta para sincronizar seus saves.",
                                    "Account connected successfully! Folder savemysaves-ps5 is ready to sync your saves."));
                    snprintf(app->status_bar, sizeof(app->status_bar), "%s",
                             tr(en, "Google Drive conectado (pasta savemysaves-ps5).",
                                    "Google Drive connected (savemysaves-ps5 folder)."));
                } else {
                    snprintf(app->modal, sizeof(app->modal), "MESSAGE");
                    snprintf(app->modal_title, sizeof(app->modal_title), "%s",
                             tr(en, "Conectado com aviso", "Connected with warning"));
                    snprintf(app->modal_msg, sizeof(app->modal_msg),
                             tr(en, "Sua conta Google foi conectada, mas não foi possível ler a nuvem agora: %s",
                                    "Your Google account was connected, but the cloud could not be read right now: %s"),
                             err[0] ? err : tr(en, "tente verificar novamente.", "try checking again."));
                    snprintf(app->status_bar, sizeof(app->status_bar), "%s",
                             tr(en, "Conta conectada. Use 'Verificar dados na nuvem' para tentar novamente.",
                                    "Account connected. Use 'Check cloud data' to try again."));
                }
                free(cm);
                app->busy = false;
                pthread_mutex_unlock(&app->mu);
                save_cfg_unlocked(app);
                if (loaded) refresh_local_unlocked(app);
                return NULL;
            } else {
                pthread_mutex_lock(&app->mu);
                bool en = app_is_en_locked(app);
                snprintf(app->modal, sizeof(app->modal), "MESSAGE");
                snprintf(app->modal_title, sizeof(app->modal_title), "%s",
                         tr(en, "Autorização interrompida", "Authorization stopped"));
                snprintf(app->modal_msg, sizeof(app->modal_msg), "%s",
                         err[0] ? err : tr(en, "Código expirado ou acesso negado.", "Code expired or access denied."));
                app->busy = false;
                pthread_mutex_unlock(&app->mu);
                return NULL;
            }
        }
    }

    return NULL;
}

static void *meta_enrich_thread(void *arg) {
    App *app = (App *)arg;
    typedef struct { char tid[32]; bool is_ps5; bool need_title; } Target;
    Target *cands = (Target *)calloc(SMS_MAX_SAVES, sizeof(Target));
    int ccount = 0;
    if (!cands) {
        pthread_mutex_lock(&app->mu);
        app->meta_running = false;
        pthread_mutex_unlock(&app->mu);
        return NULL;
    }

    pthread_mutex_lock(&app->mu);
    for (int i = 0; i < app->item_count && ccount < SMS_MAX_SAVES; i++) {
        const SyncItem *it = &app->items[i];
        snprintf(cands[ccount].tid, sizeof(cands[ccount].tid), "%s", it->title_id);
        cands[ccount].is_ps5 = it->is_ps5;
        cands[ccount].need_title = (strcmp(it->title_name, it->title_id) == 0);
        ccount++;
    }
    pthread_mutex_unlock(&app->mu);

    for (int i = 0; i < ccount; i++) {
        char local_ic[256];
        snprintf(local_ic, sizeof(local_ic), "/user/appmeta/%s/icon0.png", cands[i].tid);
        struct stat st;
        bool has_local_ic = (stat(local_ic, &st) == 0);
        bool need_icon = (!has_local_ic && !meta_cache_has_icon(cands[i].tid));
        if (!cands[i].need_title && !need_icon) continue;

        char title[128] = {0};
        if (meta_cache_fetch_online(cands[i].tid, cands[i].is_ps5, title, sizeof(title))) {
            pthread_mutex_lock(&app->mu);
            for (int j = 0; j < app->item_count; j++) {
                if (strcmp(app->items[j].title_id, cands[i].tid) == 0 && title[0]) {
                    snprintf(app->items[j].title_name, sizeof(app->items[j].title_name), "%s", title);
                }
            }
            for (int j = 0; j < app->local_count; j++) {
                if (strcmp(app->locals[j].title_id, cands[i].tid) == 0 && title[0]) {
                    snprintf(app->locals[j].title_name, sizeof(app->locals[j].title_name), "%s", title);
                }
            }
            app->meta_ver++;
            pthread_mutex_unlock(&app->mu);
        }
    }

    free(cands);
    pthread_mutex_lock(&app->mu);
    app->meta_running = false;
    pthread_mutex_unlock(&app->mu);
    return NULL;
}

static void trigger_meta_enrich(App *app) {
    pthread_mutex_lock(&app->mu);
    if (app->meta_running) {
        pthread_mutex_unlock(&app->mu);
        return;
    }
    app->meta_running = true;
    pthread_mutex_unlock(&app->mu);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    if (pthread_create(&th, &attr, meta_enrich_thread, app) == 0) {
        pthread_detach(th);
    } else {
        pthread_mutex_lock(&app->mu);
        app->meta_running = false;
        pthread_mutex_unlock(&app->mu);
    }
    pthread_attr_destroy(&attr);
}

typedef struct {
    char uid[32];
    char title_id[32];
    bool is_ps5;
    int64_t last_mtime;
    int64_t closed_at;
    int64_t first_dirty_at;
    int64_t last_ingame_sync_at;
    bool pending;
    int retry_count;
    int64_t next_retry_at;
    bool error_notified;
} WatchEntry;

static int backoff_seconds(int retry_count) {
    static const int steps[] = { 30, 120, 600, 1800 };
    if (retry_count <= 0) return steps[0];
    if (retry_count >= 4) return steps[3];
    return steps[retry_count - 1];
}

static int find_or_add_watch(WatchEntry *watch, int *wcount, const char *uid,
                             const char *title_id, bool is_ps5, int64_t mtime) {
    for (int w = 0; w < *wcount; w++) {
        if (strcmp(watch[w].uid, uid) == 0 &&
            strcmp(watch[w].title_id, title_id) == 0 &&
            watch[w].is_ps5 == is_ps5) {
            return w;
        }
    }
    if (*wcount >= 512) return -1;
    int idx = (*wcount)++;
    WatchEntry *we = &watch[idx];
    memset(we, 0, sizeof(*we));
    snprintf(we->uid, sizeof(we->uid), "%s", uid);
    snprintf(we->title_id, sizeof(we->title_id), "%s", title_id);
    we->is_ps5 = is_ps5;
    we->last_mtime = mtime;
    return idx;
}

typedef struct {
    App *app;
    char title_name[128];
    uint64_t start_ms;
    uint64_t last_ms;
    uint64_t last_done;
} AutoSyncProgressCtx;

static uint64_t autosync_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void autosync_progress_cb(const char *stage, uint64_t done, uint64_t total, void *ud) {
    AutoSyncProgressCtx *ctx = (AutoSyncProgressCtx *)ud;
    if (!ctx || !ctx->app) return;
    uint64_t now = autosync_now_ms();
    if (ctx->start_ms == 0 || done < ctx->last_done) {
        ctx->start_ms = now;
        ctx->last_done = 0;
    }
    if (now - ctx->last_ms < 400 && (total == 0 || done < total)) return;
    ctx->last_ms = now;
    ctx->last_done = done;

    double elapsed_s = (now > ctx->start_ms) ? (double)(now - ctx->start_ms) / 1000.0 : 0.001;
    double mb_done = (double)done / (1024.0 * 1024.0);
    double mb_total = (double)total / (1024.0 * 1024.0);
    double speed_mbs = (elapsed_s > 0.2) ? (mb_done / elapsed_s) : 0.0;

    pthread_mutex_lock(&ctx->app->mu);
    bool en = app_is_en_locked(ctx->app);
    const char *st_disp = tr_stage(en, stage);
    snprintf(ctx->app->progress_stage, sizeof(ctx->app->progress_stage), "%s", stage ? stage : "");
    ctx->app->progress_done = done;
    ctx->app->progress_total = total;
    if (total > 0) {
        int pct = (int)((done * 100ULL) / total);
        if (speed_mbs > 0.01) {
            snprintf(ctx->app->status_bar, sizeof(ctx->app->status_bar),
                     "Auto-Sync: %s\n%s %d%% (%.1f/%.1f MB @ %.2f MB/s)",
                     ctx->title_name, st_disp, pct, mb_done, mb_total, speed_mbs);
        } else {
            snprintf(ctx->app->status_bar, sizeof(ctx->app->status_bar),
                     "Auto-Sync: %s\n%s %d%% (%.1f/%.1f MB)",
                     ctx->title_name, st_disp, pct, mb_done, mb_total);
        }
    } else {
        snprintf(ctx->app->status_bar, sizeof(ctx->app->status_bar),
                 "Auto-Sync: %s\n%s", ctx->title_name, st_disp);
    }
    pthread_mutex_unlock(&ctx->app->mu);
}

static void *auto_sync_thread(void *arg) {
    App *app = (App *)arg;
    WatchEntry *watch = (WatchEntry *)calloc(512, sizeof(WatchEntry));
    LocalSave *scan = (LocalSave *)calloc(SMS_MAX_SAVES, sizeof(LocalSave));
    SyncItem *merged = (SyncItem *)calloc(SMS_MAX_SAVES, sizeof(SyncItem));
    CloudManifest *cm = (CloudManifest *)calloc(1, sizeof(CloudManifest));
    if (!watch || !scan || !merged || !cm) {
        free(watch);
        free(scan);
        free(merged);
        free(cm);
        return NULL;
    }
    int wcount = 0;
    bool seeded = false;
    int boot_net_retries = 0;

    for (;;) {
        /* Sleep up to 10s, waking early if a catch-up sync was requested (boot / app open) */
        for (int t = 0; t < 10; t++) {
            pthread_mutex_lock(&app->mu);
            bool want_catchup = app->catchup_requested && !app->busy &&
                                app->cfg.auto_sync_enabled && config_is_linked(&app->cfg);
            pthread_mutex_unlock(&app->mu);
            if (want_catchup) break;
            sleep(1);
        }

        pthread_mutex_lock(&app->mu);
        bool enabled = app->cfg.auto_sync_enabled && config_is_linked(&app->cfg);
        bool busy = app->busy;
        bool do_catchup = app->catchup_requested;
        int delay_sec = app->cfg.auto_sync_delay_sec > 0 ? app->cfg.auto_sync_delay_sec : 20;
        int interval_sec = app->cfg.auto_sync_interval_sec >= 60 ? app->cfg.auto_sync_interval_sec : 900;
        uint64_t ingame_max_bytes = app->cfg.auto_sync_ingame_max_mb * 1024ULL * 1024ULL;
        int ucount = app->user_count;
        UserProfile users[SMS_MAX_USERS];
        memcpy(users, app->users, sizeof(users));
        int64_t last_chk = app->last_update_check_at;
        bool auto_upd = app->cfg.auto_update_enabled;
        pthread_mutex_unlock(&app->mu);

        /* Periodic self-update check (on boot + every 24h) — independent of Auto-Sync / Drive link */
        int64_t now_upd = (int64_t)time(NULL);
        if (!busy && (last_chk == 0 || now_upd - last_chk >= 86400)) {
            UpdateInfo ui;
            char uerr[128] = {0};
            if (updater_check(&ui, uerr, sizeof(uerr))) {
                bool need_save_upd = false;
                pthread_mutex_lock(&app->mu);
                app->last_update_check_at = now_upd;
                app->update_info = ui;
                bool should_notify = ui.available && !auto_upd &&
                                     strcmp(app->cfg.last_notified_version, ui.latest_version) != 0;
                if (should_notify) {
                    snprintf(app->cfg.last_notified_version,
                             sizeof(app->cfg.last_notified_version), "%s", ui.latest_version);
                    need_save_upd = true;
                }
                pthread_mutex_unlock(&app->mu);
                if (need_save_upd) save_cfg_unlocked(app);

                if (should_notify) {
                    bool en_n = app_is_en(app);
                    ps5_notify(tr(en_n, "Save My Saves %s disponível! Abra o app na aba Mídia para atualizar.",
                                        "Save My Saves %s available! Open the app in the Media tab to update."),
                               ui.latest_version);
                } else if (ui.available && auto_upd) {
                    pthread_mutex_lock(&app->mu);
                    bool can_upd = !app->busy;
                    if (can_upd) app->busy = true;
                    pthread_mutex_unlock(&app->mu);
                    if (can_upd) {
                        bool restarted = false;
                        if (updater_apply(&ui, &restarted, NULL, NULL, uerr, sizeof(uerr))) {
                            pthread_mutex_lock(&app->mu);
                            bool en_n = app_is_en_locked(app);
                            app->update_info.available = false;
                            app->busy = false;
                            pthread_mutex_unlock(&app->mu);
                            ps5_notify(tr(en_n, "Save My Saves atualizado automaticamente para %s!",
                                                "Save My Saves automatically updated to %s!"), ui.latest_version);
                        } else {
                            pthread_mutex_lock(&app->mu);
                            app->busy = false;
                            pthread_mutex_unlock(&app->mu);
                        }
                    }
                }
            } else {
                /* Retry update check in 10 minutes on transient boot network error */
                pthread_mutex_lock(&app->mu);
                app->last_update_check_at = now_upd - 86400 + 600;
                pthread_mutex_unlock(&app->mu);
            }
        }

        if (!enabled || busy || ucount <= 0) continue;

        /* 1. Catch-up sync (Boot via Payload Manager & App Open): upload-only (local -> cloud) */
        if (do_catchup) {
            pthread_mutex_lock(&app->mu);
            if (app->busy || !app->cfg.auto_sync_enabled || !config_is_linked(&app->cfg)) {
                pthread_mutex_unlock(&app->mu);
                continue;
            }
            app->auto_sync_running = true;
            app->catchup_requested = false;
            AppConfig cfg_snap = app->cfg;
            uint32_t agen = app->auth_gen;
            snprintf(app->status_bar, sizeof(app->status_bar), "%s",
                     tr(app_is_en_locked(app),
                        "Auto-Sync: verificando pendências para enviar ao Google Drive...",
                        "Auto-Sync: checking pending saves to upload to Google Drive..."));
            pthread_mutex_unlock(&app->mu);

            bool any_net_err = false;
            int uploaded = 0;
            int pending_deferred = 0;

            for (int u = 0; u < ucount; u++) {
                char err[256] = {0};
                memset(cm, 0, sizeof(*cm));
                if (!gdrive_load_manifest(&cfg_snap, users[u].uid, users[u].username, cm, err, sizeof(err))) {
                    any_net_err = true;
                    continue;
                }

                int n = saves_scan_user(users[u].uid, scan, SMS_MAX_SAVES);
                int mcount = sync_merge(scan, n, cm, merged, SMS_MAX_SAVES);

                bool tok_changed = false;
                pthread_mutex_lock(&app->mu);
                tok_changed = merge_cfg_tokens_locked(app, &cfg_snap, agen);
                if (app->auth_gen == agen && app->user_count > 0 &&
                    strcmp(app->users[app->active_user].uid, users[u].uid) == 0) {
                    app->manifest = *cm;
                    app->cloud_loaded = true;
                    if (app->cfg.last_sync_at == 0) {
                        for (int j = 0; j < cm->count; j++) {
                            if (cm->items[j].uploaded_at > app->cfg.last_sync_at) {
                                app->cfg.last_sync_at = cm->items[j].uploaded_at;
                            }
                        }
                    }
                    memcpy(app->locals, scan, (size_t)n * sizeof(LocalSave));
                    app->local_count = n;
                    memcpy(app->items, merged, (size_t)mcount * sizeof(SyncItem));
                    app->item_count = mcount;
                }
                pthread_mutex_unlock(&app->mu);
                if (tok_changed) save_cfg_unlocked(app);

                int64_t now_cu = (int64_t)time(NULL);
                for (int i = 0; i < mcount; i++) {
                    SyncItem *it = &merged[i];
                    if (!it->has_local) continue;

                    int wi = find_or_add_watch(watch, &wcount, users[u].uid,
                                               it->title_id, it->is_ps5, it->local.latest_mtime);
                    if (wi >= 0) {
                        watch[wi].last_mtime = it->local.latest_mtime;
                    }

                    /* Strictly one-way: local -> cloud only */
                    if (it->state != SYNC_LOCAL_ONLY && it->state != SYNC_LOCAL_NEWER) {
                        if (wi >= 0) watch[wi].pending = false;
                        continue;
                    }

                    bool running = is_title_running(it->title_id);
                    bool mounted = saves_is_mounted(users[u].uid, it->title_id, it->is_ps5);
                    if (mounted || (running && ((ingame_max_bytes > 0 && it->local.total_size > ingame_max_bytes) ||
                                                (now_cu - it->local.latest_mtime < delay_sec)))) {
                        if (wi >= 0) {
                            watch[wi].pending = true;
                            if (watch[wi].first_dirty_at == 0) watch[wi].first_dirty_at = now_cu;
                        }
                        pending_deferred++;
                        continue;
                    }

                    /* Only claim busy during actual upload so UI stays responsive during manifest checks */
                    pthread_mutex_lock(&app->mu);
                    if (app->busy) {
                        pthread_mutex_unlock(&app->mu);
                        if (wi >= 0) watch[wi].pending = true;
                        pending_deferred++;
                        break;
                    }
                    app->busy = true;
                    snprintf(app->status_bar, sizeof(app->status_bar),
                             tr(app_is_en_locked(app),
                                "Auto-Sync: enviando %s para o Google Drive...",
                                "Auto-Sync: uploading %s to Google Drive..."),
                             it->title_name);
                    pthread_mutex_unlock(&app->mu);

                    UploadGuard guard;
                    memset(&guard, 0, sizeof(guard));
                    snprintf(guard.uid, sizeof(guard.uid), "%s", users[u].uid);
                    snprintf(guard.title_id, sizeof(guard.title_id), "%s", it->title_id);
                    guard.is_ps5 = it->is_ps5;
                    guard.require_game_closed = !running;

                    AutoSyncProgressCtx apctx;
                    memset(&apctx, 0, sizeof(apctx));
                    apctx.app = app;
                    snprintf(apctx.title_name, sizeof(apctx.title_name), "%s", it->title_name);

                    err[0] = '\0';
                    if (sync_upload_item_ex(&cfg_snap, users[u].uid, users[u].username, cm, it,
                                            upload_guard_aborted, &guard,
                                            autosync_progress_cb, &apctx, err, sizeof(err))) {
                        uploaded++;
                        if (wi >= 0) {
                            watch[wi].pending = false;
                            watch[wi].retry_count = 0;
                            watch[wi].next_retry_at = 0;
                            watch[wi].error_notified = false;
                            watch[wi].first_dirty_at = 0;
                            if (running) watch[wi].last_ingame_sync_at = (int64_t)time(NULL);
                        }
                        pthread_mutex_lock(&app->mu);
                        merge_cfg_tokens_locked(app, &cfg_snap, agen);
                        app->cfg.last_sync_at = (int64_t)time(NULL);
                        if (app->auth_gen == agen && app->user_count > 0 &&
                            strcmp(app->users[app->active_user].uid, users[u].uid) == 0) {
                            app->manifest = *cm;
                            app->cloud_loaded = true;
                        }
                        app->busy = false;
                        pthread_mutex_unlock(&app->mu);
                        save_cfg_unlocked(app);
                        refresh_local_unlocked(app);
                    } else {
                        if (wi >= 0) {
                            watch[wi].pending = true;
                            watch[wi].retry_count++;
                            watch[wi].next_retry_at = (int64_t)time(NULL) + backoff_seconds(watch[wi].retry_count);
                        }
                        pending_deferred++;
                        pthread_mutex_lock(&app->mu);
                        if (err[0]) {
                            snprintf(app->status_bar, sizeof(app->status_bar),
                                     "Auto-Sync erro (%s): %s", it->title_name, err);
                        }
                        app->progress_stage[0] = '\0';
                        app->progress_done = 0;
                        app->progress_total = 0;
                        app->busy = false;
                        pthread_mutex_unlock(&app->mu);
                    }
                }
            }

            bool tok_changed_end = false;
            pthread_mutex_lock(&app->mu);
            bool en_end = app_is_en_locked(app);
            tok_changed_end = merge_cfg_tokens_locked(app, &cfg_snap, agen);
            if (!any_net_err) {
                seeded = true;
                boot_net_retries = 0;
                app->last_catchup_at = (int64_t)time(NULL);
                if (uploaded > 0) {
                    if (en_end) {
                        snprintf(app->status_bar, sizeof(app->status_bar),
                                 uploaded == 1 ? "Auto-Sync: 1 pending save uploaded to Google Drive."
                                               : "Auto-Sync: %d pending saves uploaded to Google Drive.",
                                 uploaded);
                    } else {
                        snprintf(app->status_bar, sizeof(app->status_bar),
                                 uploaded == 1 ? "Auto-Sync: 1 save pendente enviado para o Google Drive."
                                               : "Auto-Sync: %d saves pendentes enviados para o Google Drive.",
                                 uploaded);
                    }
                } else if (pending_deferred > 0) {
                    if (en_end) {
                        snprintf(app->status_bar, sizeof(app->status_bar),
                                 "Auto-Sync: %d %s waiting to be unlocked for upload.",
                                 pending_deferred, pending_deferred == 1 ? "save" : "saves");
                    } else {
                        snprintf(app->status_bar, sizeof(app->status_bar),
                                 "Auto-Sync: %d %s aguardando liberação para envio.",
                                 pending_deferred, pending_deferred == 1 ? "save" : "saves");
                    }
                } else {
                    snprintf(app->status_bar, sizeof(app->status_bar), "%s",
                             tr(en_end, "Nuvem verificada: tudo sincronizado.",
                                        "Cloud checked: everything is in sync."));
                }
            } else {
                /* PS5 Wi-Fi may still be connecting after boot: retry quickly up to ~3 min */
                if (!seeded && boot_net_retries < 18) {
                    boot_net_retries++;
                    app->catchup_requested = true;
                    snprintf(app->status_bar, sizeof(app->status_bar), "%s",
                             tr(en_end, "Auto-Sync: aguardando conexão com o Google Drive...",
                                        "Auto-Sync: waiting for Google Drive connection..."));
                } else {
                    snprintf(app->status_bar, sizeof(app->status_bar), "%s",
                             tr(en_end, "Auto-Sync: falha ao conectar ao Google Drive.",
                                        "Auto-Sync: failed to connect to Google Drive."));
                }
            }
            app->auto_sync_running = false;
            pthread_mutex_unlock(&app->mu);
            if (tok_changed_end) save_cfg_unlocked(app);
            continue;
        }

        /* 2. Periodic local scan (detects new/modified saves) */
        int64_t now = (int64_t)time(NULL);
        bool active_changed = false;
        for (int u = 0; u < ucount; u++) {
            int n = saves_scan_user(users[u].uid, scan, SMS_MAX_SAVES);
            for (int i = 0; i < n; i++) {
                int idx = -1;
                for (int w = 0; w < wcount; w++) {
                    if (strcmp(watch[w].uid, users[u].uid) == 0 &&
                        strcmp(watch[w].title_id, scan[i].title_id) == 0 &&
                        watch[w].is_ps5 == scan[i].is_ps5) {
                        idx = w;
                        break;
                    }
                }
                bool just_restored = false;
                if (seeded) {
                    pthread_mutex_lock(&app->mu);
                    just_restored = was_just_restored_locked(app, users[u].uid, scan[i].title_id,
                                                             scan[i].is_ps5, scan[i].latest_mtime);
                    pthread_mutex_unlock(&app->mu);
                }

                if (idx < 0) {
                    int ni = find_or_add_watch(watch, &wcount, users[u].uid,
                                               scan[i].title_id, scan[i].is_ps5, scan[i].latest_mtime);
                    if (ni >= 0) {
                        watch[ni].pending = (seeded && !just_restored);
                        if (watch[ni].pending) {
                            watch[ni].first_dirty_at = now;
                            active_changed = true;
                        }
                    }
                } else {
                    if (scan[i].latest_mtime > watch[idx].last_mtime) {
                        watch[idx].last_mtime = scan[i].latest_mtime;
                        watch[idx].closed_at = 0;
                        watch[idx].retry_count = 0;
                        watch[idx].next_retry_at = 0;
                        watch[idx].error_notified = false;
                        if (!just_restored) {
                            if (!watch[idx].pending) watch[idx].first_dirty_at = now;
                            watch[idx].pending = true;
                            active_changed = true;
                        }
                    }
                }
            }
        }
        seeded = true;
        if (active_changed) {
            bool is_b = false;
            pthread_mutex_lock(&app->mu);
            is_b = app->busy;
            pthread_mutex_unlock(&app->mu);
            if (!is_b) refresh_local_unlocked(app);
        }

        /* 3. Upload pending saves: after game closes OR periodically in-game when unmounted & stable */
        for (int w = 0; w < wcount; w++) {
            if (!watch[w].pending) continue;
            if (watch[w].next_retry_at > now) continue;

            bool running = is_title_running(watch[w].title_id);
            bool mounted = saves_is_mounted(watch[w].uid, watch[w].title_id, watch[w].is_ps5);

            if (mounted) {
                watch[w].closed_at = 0;
                continue;
            }

            if (running) {
                watch[w].closed_at = 0;
                /* In-game periodic sync: only when unmounted, mtime stable >= delay_sec, and interval elapsed */
                if (now - watch[w].last_mtime < delay_sec) continue;
                int64_t ref_t = watch[w].last_ingame_sync_at > 0
                                    ? watch[w].last_ingame_sync_at
                                    : watch[w].first_dirty_at;
                if (ref_t == 0) {
                    watch[w].first_dirty_at = now;
                    continue;
                }
                if (now - ref_t < interval_sec) continue;
            } else {
                if (watch[w].closed_at == 0) {
                    watch[w].closed_at = now;
                    continue;
                }
                if (now - watch[w].closed_at < delay_sec) {
                    continue;
                }
            }

            pthread_mutex_lock(&app->mu);
            if (app->busy || !app->cfg.auto_sync_enabled || !config_is_linked(&app->cfg)) {
                pthread_mutex_unlock(&app->mu);
                break;
            }
            app->busy = true;
            AppConfig cfg_snap = app->cfg;
            uint32_t agen = app->auth_gen;
            pthread_mutex_unlock(&app->mu);

            const char *uname = watch[w].uid;
            for (int u = 0; u < ucount; u++) {
                if (strcmp(users[u].uid, watch[w].uid) == 0) {
                    uname = users[u].username;
                    break;
                }
            }

            int n = saves_scan_user(watch[w].uid, scan, SMS_MAX_SAVES);
            LocalSave *found = NULL;
            for (int i = 0; i < n; i++) {
                if (strcmp(scan[i].title_id, watch[w].title_id) == 0 &&
                    scan[i].is_ps5 == watch[w].is_ps5) {
                    found = &scan[i];
                    break;
                }
            }

            bool skip_size = (found && running && ingame_max_bytes > 0 && found->total_size > ingame_max_bytes);
            if (skip_size) {
                /* Avoid busy-flapping and rescanning every 10s while oversized game stays open */
                watch[w].next_retry_at = now + interval_sec;
            } else if (found && !saves_is_mounted(watch[w].uid, watch[w].title_id, watch[w].is_ps5)) {
                pthread_mutex_lock(&app->mu);
                snprintf(app->status_bar, sizeof(app->status_bar),
                         "Auto-Sync: enviando %s para o Google Drive...", found->title_name);
                pthread_mutex_unlock(&app->mu);

                char err[256] = {0};
                memset(cm, 0, sizeof(*cm));
                if (gdrive_load_manifest(&cfg_snap, watch[w].uid, uname, cm, err, sizeof(err))) {
                    SyncItem it;
                    memset(&it, 0, sizeof(it));
                    snprintf(it.title_id, sizeof(it.title_id), "%s", found->title_id);
                    snprintf(it.title_name, sizeof(it.title_name), "%s", found->title_name);
                    it.is_ps5 = found->is_ps5;
                    it.has_local = true;
                    it.local = *found;
                    for (int j = 0; j < cm->count; j++) {
                        if (strcmp(cm->items[j].title_id, it.title_id) == 0 &&
                            cm->items[j].is_ps5 == it.is_ps5) {
                            it.has_cloud = true;
                            it.cloud = cm->items[j];
                            break;
                        }
                    }

                    /* Safety: never blindly overwrite a newer or conflicting cloud save (e.g. from another PS5) */
                    SyncState eval_st = sync_evaluate_state(watch[w].uid, &it);
                    bool other_console_newer = it.has_cloud &&
                        (eval_st == SYNC_CONFLICT || eval_st == SYNC_CLOUD_NEWER ||
                         (it.cloud.source_console[0] != '\0' &&
                          strcmp(it.cloud.source_console, cfg_snap.console_name) != 0 &&
                          eval_st != SYNC_LOCAL_NEWER));

                    if (other_console_newer) {
                        watch[w].pending = false;
                        bool en_c = app_is_en(app);
                        ps5_notify(tr(en_c,
                                      "Save My Saves: conflito em %s — abra o app para escolher qual versão manter.",
                                      "Save My Saves: conflict in %s — open the app to choose which version to keep."),
                                   it.title_name);
                        pthread_mutex_lock(&app->mu);
                        bool tc = merge_cfg_tokens_locked(app, &cfg_snap, agen);
                        if (app->auth_gen == agen && app->user_count > 0 &&
                            strcmp(app->users[app->active_user].uid, watch[w].uid) == 0) {
                            app->manifest = *cm;
                            app->cloud_loaded = true;
                        }
                        snprintf(app->status_bar, sizeof(app->status_bar),
                                 tr(app_is_en_locked(app),
                                    "Auto-Sync: conflito em %s (nuvem de outro console/mais nova); escolha manualmente.",
                                    "Auto-Sync: conflict in %s (newer/other console in cloud); choose manually."),
                                 it.title_name);
                        pthread_mutex_unlock(&app->mu);
                        if (tc) save_cfg_unlocked(app);
                        refresh_local_unlocked(app);
                    } else {
                        UploadGuard guard;
                        memset(&guard, 0, sizeof(guard));
                        snprintf(guard.uid, sizeof(guard.uid), "%s", watch[w].uid);
                        snprintf(guard.title_id, sizeof(guard.title_id), "%s", watch[w].title_id);
                        guard.is_ps5 = watch[w].is_ps5;
                        guard.require_game_closed = !running;

                        AutoSyncProgressCtx apctx2;
                        memset(&apctx2, 0, sizeof(apctx2));
                        apctx2.app = app;
                        snprintf(apctx2.title_name, sizeof(apctx2.title_name), "%s", it.title_name);

                        if (sync_upload_item_ex(&cfg_snap, watch[w].uid, uname, cm, &it,
                                                upload_guard_aborted, &guard,
                                                autosync_progress_cb, &apctx2, err, sizeof(err))) {
                            watch[w].pending = false;
                            watch[w].retry_count = 0;
                            watch[w].next_retry_at = 0;
                            watch[w].error_notified = false;
                            watch[w].first_dirty_at = 0;
                            if (running) watch[w].last_ingame_sync_at = (int64_t)time(NULL);
                            pthread_mutex_lock(&app->mu);
                            merge_cfg_tokens_locked(app, &cfg_snap, agen);
                            app->cfg.last_sync_at = (int64_t)time(NULL);
                            if (app->auth_gen == agen && app->user_count > 0 &&
                                strcmp(app->users[app->active_user].uid, watch[w].uid) == 0) {
                                app->manifest = *cm;
                                app->cloud_loaded = true;
                            }
                            snprintf(app->status_bar, sizeof(app->status_bar),
                                     tr(app_is_en_locked(app),
                                        "Auto-Sync: %s enviado para o Google Drive.",
                                        "Auto-Sync: %s uploaded to Google Drive."),
                                     it.title_name);
                            pthread_mutex_unlock(&app->mu);
                            save_cfg_unlocked(app);
                            refresh_local_unlocked(app);
                        } else if (strstr(err, "em uso") != NULL || strstr(err, "alterado durante") != NULL) {
                            /* Save became active mid-read: silently defer to next cycle without error notification */
                            watch[w].closed_at = 0;
                            watch[w].next_retry_at = (int64_t)time(NULL) + 30;
                            pthread_mutex_lock(&app->mu);
                            bool tc = merge_cfg_tokens_locked(app, &cfg_snap, agen);
                            snprintf(app->status_bar, sizeof(app->status_bar),
                                     tr(app_is_en_locked(app),
                                        "Auto-Sync: %s em uso; envio adiado por segurança.",
                                        "Auto-Sync: %s in use; upload deferred for safety."),
                                     it.title_name);
                            pthread_mutex_unlock(&app->mu);
                            if (tc) save_cfg_unlocked(app);
                        } else {
                            watch[w].retry_count++;
                            watch[w].next_retry_at = (int64_t)time(NULL) + backoff_seconds(watch[w].retry_count);
                            bool en_e = app_is_en(app);
                            if (!watch[w].error_notified) {
                                watch[w].error_notified = true;
                                ps5_notify(tr(en_e, "Save My Saves: erro ao sincronizar %s",
                                                    "Save My Saves: failed to sync %s"), it.title_name);
                            }
                            pthread_mutex_lock(&app->mu);
                            bool tc = merge_cfg_tokens_locked(app, &cfg_snap, agen);
                            snprintf(app->status_bar, sizeof(app->status_bar),
                                     tr(app_is_en_locked(app),
                                        "Auto-Sync: erro ao enviar %s (nova tentativa agendada).",
                                        "Auto-Sync: failed to upload %s (retry scheduled)."),
                                     it.title_name);
                            pthread_mutex_unlock(&app->mu);
                            if (tc) save_cfg_unlocked(app);
                        }
                    }
                } else {
                    watch[w].retry_count++;
                    watch[w].next_retry_at = (int64_t)time(NULL) + backoff_seconds(watch[w].retry_count);
                    bool en_e = app_is_en(app);
                    if (!watch[w].error_notified) {
                        watch[w].error_notified = true;
                        ps5_notify("%s", tr(en_e, "Save My Saves: erro ao conectar ao Google Drive",
                                                  "Save My Saves: failed to connect to Google Drive"));
                    }
                    pthread_mutex_lock(&app->mu);
                    bool tc = merge_cfg_tokens_locked(app, &cfg_snap, agen);
                    pthread_mutex_unlock(&app->mu);
                    if (tc) save_cfg_unlocked(app);
                }
            } else if (!found) {
                watch[w].pending = false;
            }

            pthread_mutex_lock(&app->mu);
            app->busy = false;
            pthread_mutex_unlock(&app->mu);
        }
    }
    return NULL;
}

static bool start_job_locked(App *app, JobKind job, const TargetKey *tkey, const char *title) {
    if (app->busy) return false;
    app->busy = true;
    app->cancel_auth = false;
    app->job = job;
    if (tkey) {
        app->target_key = *tkey;
    } else {
        memset(&app->target_key, 0, sizeof(app->target_key));
    }
    snprintf(app->modal, sizeof(app->modal), "PROGRESS");
    snprintf(app->modal_title, sizeof(app->modal_title), "%s", title);
    snprintf(app->progress_stage, sizeof(app->progress_stage), "Iniciando...");
    app->progress_file[0] = '\0';
    app->progress_files_done = 0;
    app->progress_files_total = 0;
    app->progress_done = 0;
    app->progress_total = 0;
    return true;
}

static void spawn_worker_thread(App *app) {
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    if (pthread_create(&th, &attr, worker_thread, app) == 0) {
        pthread_detach(th);
    } else {
        pthread_mutex_lock(&app->mu);
        snprintf(app->modal, sizeof(app->modal), "MESSAGE");
        snprintf(app->modal_title, sizeof(app->modal_title), "Erro interno");
        snprintf(app->modal_msg, sizeof(app->modal_msg), "Não foi possível iniciar a tarefa em segundo plano.");
        app->busy = false;
        pthread_mutex_unlock(&app->mu);
    }
    pthread_attr_destroy(&attr);
}

static void start_job(App *app, JobKind job, const TargetKey *tkey, const char *title) {
    pthread_mutex_lock(&app->mu);
    bool started = start_job_locked(app, job, tkey, title);
    pthread_mutex_unlock(&app->mu);
    if (started) spawn_worker_thread(app);
}

static void trigger_device_auth_or_warn(App *app) {
    pthread_mutex_lock(&app->mu);
    bool en = app_is_en_locked(app);
    bool has_oauth = config_has_oauth_client(&app->cfg);
    if (!has_oauth) {
        if (!app->busy) {
            snprintf(app->modal, sizeof(app->modal), "MESSAGE");
            snprintf(app->modal_title, sizeof(app->modal_title), "%s",
                     tr(en, "App sem credencial Google embutida", "Missing embedded Google OAuth credentials"));
            snprintf(app->modal_msg, sizeof(app->modal_msg), "%s",
                     tr(en, "Configure o arquivo oauth.env com o Client ID do app e recompile (veja o README.md).",
                            "Configure oauth.env with your app Client ID and rebuild (see README.md)."));
        }
        pthread_mutex_unlock(&app->mu);
        return;
    }
    pthread_mutex_unlock(&app->mu);
    start_job(app, JOB_DEVICE_AUTH, NULL, tr(en, "Conectando ao Google...", "Connecting to Google..."));
}

static char *build_state_json(App *app) {
    pthread_mutex_lock(&app->mu);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "busy", app->busy);
    cJSON_AddBoolToObject(root, "auto_sync_running", app->auto_sync_running);
    cJSON_AddBoolToObject(root, "drive_linked", config_is_linked(&app->cfg));
    cJSON_AddBoolToObject(root, "cloud_loaded", app->cloud_loaded);
    cJSON_AddBoolToObject(root, "has_oauth", config_has_oauth_client(&app->cfg));
    cJSON_AddBoolToObject(root, "auto_sync_enabled", app->cfg.auto_sync_enabled);
    cJSON_AddBoolToObject(root, "auto_update_enabled", app->cfg.auto_update_enabled);
    cJSON_AddStringToObject(root, "version", SMS_VERSION);
    cJSON_AddBoolToObject(root, "update_available", app->update_info.available);
    cJSON_AddStringToObject(root, "update_version", app->update_info.latest_version);
    cJSON_AddStringToObject(root, "language", app->cfg.language[0] ? app->cfg.language : "system");
    cJSON_AddStringToObject(root, "resolved_language", app_resolved_lang_locked(app));
    cJSON_AddStringToObject(root, "console_name", app->cfg.console_name);
    cJSON_AddNumberToObject(root, "last_sync_at", (double)app->cfg.last_sync_at);
    cJSON_AddNumberToObject(root, "meta_ver", app->meta_ver);
    cJSON_AddNumberToObject(root, "active_user", app->active_user);
    cJSON_AddStringToObject(root, "status_bar", app->status_bar);
    cJSON_AddStringToObject(root, "modal", app->modal);
    cJSON_AddStringToObject(root, "modal_title", app->modal_title);
    cJSON_AddStringToObject(root, "modal_msg", app->modal_msg);
    cJSON_AddStringToObject(root, "progress_stage", app->progress_stage);
    cJSON_AddStringToObject(root, "progress_file", app->progress_file);
    cJSON_AddNumberToObject(root, "progress_files_done", app->progress_files_done);
    cJSON_AddNumberToObject(root, "progress_files_total", app->progress_files_total);
    cJSON_AddNumberToObject(root, "progress_done", (double)app->progress_done);
    cJSON_AddNumberToObject(root, "progress_total", (double)app->progress_total);
    cJSON_AddStringToObject(root, "auth_url", app->auth_sess.verification_url);
    cJSON_AddStringToObject(root, "auth_code", app->auth_sess.user_code);

    cJSON *users = cJSON_CreateArray();
    for (int i = 0; i < app->user_count; i++) {
        cJSON *u = cJSON_CreateObject();
        cJSON_AddStringToObject(u, "uid", app->users[i].uid);
        cJSON_AddStringToObject(u, "username", app->users[i].username);
        cJSON_AddItemToArray(users, u);
    }
    cJSON_AddItemToObject(root, "users", users);

    cJSON *items = cJSON_CreateArray();
    for (int i = 0; i < app->item_count; i++) {
        const SyncItem *it = &app->items[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "title_id", it->title_id);
        cJSON_AddStringToObject(o, "title_name", it->title_name);
        cJSON_AddBoolToObject(o, "is_ps5", it->is_ps5);
        cJSON_AddBoolToObject(o, "has_local", it->has_local);
        cJSON_AddBoolToObject(o, "has_cloud", it->has_cloud);
        cJSON_AddNumberToObject(o, "local_size", (double)it->local.total_size);
        cJSON_AddNumberToObject(o, "local_mtime", (double)it->local.latest_mtime);
        cJSON_AddNumberToObject(o, "cloud_size", (double)it->cloud.size);
        cJSON_AddNumberToObject(o, "cloud_mtime", (double)it->cloud.mtime);
        cJSON_AddStringToObject(o, "cloud_console", it->cloud.source_console);
        cJSON_AddStringToObject(o, "state", sync_state_key(it->state));
        cJSON_AddItemToArray(items, o);
    }
    cJSON_AddItemToObject(root, "items", items);
    pthread_mutex_unlock(&app->mu);

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static bool send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = send(fd, buf + sent, len - sent, 0);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        sent += (size_t)w;
    }
    return true;
}

static void send_http(int fd, int code, const char *ctype, const char *body, size_t len) {
    const char *status_txt = "OK";
    if (code == 400) status_txt = "Bad Request";
    else if (code == 403) status_txt = "Forbidden";
    else if (code == 404) status_txt = "Not Found";
    else if (code == 413) status_txt = "Payload Too Large";
    else if (code == 500) status_txt = "Internal Server Error";
    else if (code == 503) status_txt = "Service Unavailable";
    char hdr[768];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "X-Content-Type-Options: nosniff\r\n"
                     "X-Frame-Options: DENY\r\n"
                     "Content-Security-Policy: default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; img-src 'self' data:\r\n"
                     "Connection: close\r\n\r\n",
                     code, status_txt, ctype, len);
    if (n < 0 || (size_t)n >= sizeof(hdr)) return;
    if (!send_all(fd, hdr, (size_t)n)) return;
    if (body && len > 0) send_all(fd, body, len);
}

static bool extract_req_header(const char *hdrs, size_t hdr_len, const char *name,
                               char *out, size_t out_sz) {
    out[0] = '\0';
    size_t nlen = strlen(name);
    for (size_t i = 0; i + nlen + 1 < hdr_len; i++) {
        if (i == 0 || hdrs[i - 1] == '\n') {
            size_t j = 0;
            while (j < nlen && tolower((unsigned char)hdrs[i + j]) == tolower((unsigned char)name[j])) j++;
            if (j == nlen && hdrs[i + nlen] == ':') {
                size_t v = i + nlen + 1;
                while (v < hdr_len && (hdrs[v] == ' ' || hdrs[v] == '\t')) v++;
                size_t e = v;
                while (e < hdr_len && hdrs[e] != '\r' && hdrs[e] != '\n') e++;
                while (e > v && (hdrs[e - 1] == ' ' || hdrs[e - 1] == '\t')) e--;
                size_t vlen = e - v;
                if (vlen >= out_sz) vlen = out_sz - 1;
                memcpy(out, hdrs + v, vlen);
                out[vlen] = '\0';
                return true;
            }
        }
    }
    return false;
}

static bool has_csrf_header(const char *hdrs, size_t hdr_len) {
    char val[32];
    if (!extract_req_header(hdrs, hdr_len, "X-SMS-Req", val, sizeof(val))) return false;
    return strcmp(val, "1") == 0;
}

static bool is_valid_host_header(const char *host, bool loopback_only) {
    if (!host || !host[0]) return false;
    if (strcmp(host, "127.0.0.1:8089") == 0 || strcmp(host, "localhost:8089") == 0 ||
        strcmp(host, "127.0.0.1") == 0 || strcmp(host, "localhost") == 0) {
        return true;
    }
    if (loopback_only) return false;
    /* When LAN access is enabled, allow literal IPv4[:8089] only (blocks DNS rebinding domains) */
    char ip[64] = {0};
    const char *colon = strchr(host, ':');
    size_t iplen = colon ? (size_t)(colon - host) : strlen(host);
    if (iplen == 0 || iplen >= sizeof(ip)) return false;
    memcpy(ip, host, iplen);
    ip[iplen] = '\0';
    if (colon && strcmp(colon + 1, "8089") != 0) return false;
    struct in_addr ina;
    return inet_pton(AF_INET, ip, &ina) == 1;
}

static bool is_valid_origin_for_host(const char *origin, const char *host) {
    if (!origin || !origin[0]) return true;
    char expected[160];
    snprintf(expected, sizeof(expected), "http://%s", host);
    return strcmp(origin, expected) == 0;
}

static bool is_safe_tid(const char *s) {
    size_t len = strlen(s);
    if (len < 4 || len > 16) return false;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

static void serve_game_icon(int fd, const char *tid) {
    if (!is_safe_tid(tid)) {
        send_http(fd, 404, "text/plain", "Not Found", 9);
        return;
    }
    const char *fmts[] = {
        "/user/appmeta/%s/icon0.png",
        "/user/app/%s/sce_sys/icon0.png",
        "/user/appmeta/external/%s/icon0.png",
        SMS_CACHE_DIR "/%s.img",
        NULL
    };
    char path[256];
    FILE *f = NULL;
    for (int i = 0; fmts[i]; i++) {
        snprintf(path, sizeof(path), fmts[i], tid);
        f = fopen(path, "rb");
        if (f) break;
    }
    if (!f) {
        send_http(fd, 404, "text/plain", "No Icon", 7);
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 4 * 1024 * 1024) {
        fclose(f);
        send_http(fd, 404, "text/plain", "No Icon", 7);
        return;
    }
    char *buf = (char *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        send_http(fd, 500, "text/plain", "OOM", 3);
        return;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    const char *mime = "image/png";
    if (n >= 12 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WEBP", 4) == 0) {
        mime = "image/webp";
    } else if (n >= 3 && (unsigned char)buf[0] == 0xFF && (unsigned char)buf[1] == 0xD8) {
        mime = "image/jpeg";
    }
    send_http(fd, 200, mime, buf, n);
    free(buf);
}

static void handle_client(int fd) {
    size_t cap = 8192;
    char *req = (char *)malloc(cap);
    if (!req) return;
    size_t total = 0;
    char *body = NULL;
    char *hdr_end = NULL;
    size_t content_len = 0;
    bool bad_req = false;
    bool too_large = false;

    while (total < SMS_MAX_HTTP_REQ_BYTES) {
        if (total + 1 >= cap) {
            size_t ncap = cap * 2;
            if (ncap > SMS_MAX_HTTP_REQ_BYTES + 1) ncap = SMS_MAX_HTTP_REQ_BYTES + 1;
            if (ncap <= cap) { too_large = true; break; }
            char *nr = (char *)realloc(req, ncap);
            if (!nr) { free(req); return; }
            req = nr;
            cap = ncap;
            if (hdr_end) {
                hdr_end = strstr(req, "\r\n\r\n");
                body = hdr_end ? hdr_end + 4 : NULL;
            }
        }
        ssize_t n = recv(fd, req + total, cap - 1 - total, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        total += (size_t)n;
        req[total] = '\0';
        if (!body) {
            hdr_end = strstr(req, "\r\n\r\n");
            if (hdr_end) {
                size_t hdr_len = (size_t)(hdr_end - req);
                body = hdr_end + 4;
                char cl_val[64];
                if (extract_req_header(req, hdr_len, "Content-Length", cl_val, sizeof(cl_val))) {
                    if (!isdigit((unsigned char)cl_val[0])) {
                        bad_req = true;
                        break;
                    }
                    errno = 0;
                    char *end = NULL;
                    unsigned long cl = strtoul(cl_val, &end, 10);
                    if (errno == ERANGE || end == cl_val || *end != '\0') {
                        bad_req = true;
                        break;
                    }
                    if (hdr_len + 4 + cl > SMS_MAX_HTTP_REQ_BYTES) {
                        too_large = true;
                        break;
                    }
                    content_len = (size_t)cl;
                }
            }
        }
        if (body) {
            size_t got_body = total - (size_t)(body - req);
            if (got_body >= content_len) break;
        }
    }
    if (total == 0) { free(req); return; }
    if (too_large) {
        send_http(fd, 413, "application/json; charset=utf-8", "{\"error\":\"payload_too_large\"}", 29);
        free(req);
        return;
    }
    if (bad_req || !hdr_end) {
        send_http(fd, 400, "application/json; charset=utf-8", "{\"error\":\"bad_request\"}", 23);
        free(req);
        return;
    }

    size_t hdr_len = (size_t)(hdr_end - req);
    char host_hdr[128] = {0};
    extract_req_header(req, hdr_len, "Host", host_hdr, sizeof(host_hdr));
    char accept_lang[128] = {0};
    if (extract_req_header(req, hdr_len, "Accept-Language", accept_lang, sizeof(accept_lang))) {
        const char *p = accept_lang;
        while (*p == ' ' || *p == '\t') p++;
        bool is_pt = ((p[0] == 'p' || p[0] == 'P') && (p[1] == 't' || p[1] == 'T') &&
                      (p[2] == '\0' || p[2] == '-' || p[2] == '_' || p[2] == ',' || p[2] == ';' || p[2] == ' '));
        const char *mapped = is_pt ? "pt-BR" : "en-US";
        pthread_mutex_lock(&g_app.mu);
        snprintf(g_app.browser_lang, sizeof(g_app.browser_lang), "%s", mapped);
        pthread_mutex_unlock(&g_app.mu);
    }
    pthread_mutex_lock(&g_app.mu);
    bool loopback_only = g_app.cfg.bind_loopback_only;
    pthread_mutex_unlock(&g_app.mu);
    if (!is_valid_host_header(host_hdr, loopback_only)) {
        send_http(fd, 403, "application/json; charset=utf-8", "{\"error\":\"invalid_host\"}", 24);
        free(req);
        return;
    }

    char method[16] = {0}, path[256] = {0};
    sscanf(req, "%15s %255s", method, path);
    char *qmark = strchr(path, '?');
    if (qmark) *qmark = '\0';

    if (strcmp(method, "GET") == 0 && strcmp(path, "/") == 0) {
        send_http(fd, 200, "text/html; charset=utf-8", WEBUI_HTML, sizeof(WEBUI_HTML) - 1);
        free(req);
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/qrcode.js") == 0) {
        send_http(fd, 200, "application/javascript", (const char *)QRCODE_JS, QRCODE_JS_LEN);
        free(req);
        return;
    }

    if (strcmp(method, "GET") == 0 && strncmp(path, "/api/icon/", 10) == 0) {
        serve_game_icon(fd, path + 10);
        free(req);
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/state") == 0) {
        char *json = build_state_json(&g_app);
        if (json) {
            send_http(fd, 200, "application/json; charset=utf-8", json, strlen(json));
            free(json);
        }
        free(req);
        return;
    }

#ifdef SMS_ENABLE_DEBUG_API
    if (strcmp(method, "GET") == 0 && strcmp(path, "/api/debug/mounts") == 0) {
        char *json = build_debug_mounts_json();
        if (json) {
            send_http(fd, 200, "application/json; charset=utf-8", json, strlen(json));
            free(json);
        } else {
            send_http(fd, 500, "application/json; charset=utf-8", "{\"error\":\"oom\"}", 15);
        }
        free(req);
        return;
    }
#endif

    /* Anti-CSRF + Origin check on all POST endpoints */
    if (strcmp(method, "POST") == 0) {
        char origin_hdr[160] = {0};
        extract_req_header(req, hdr_len, "Origin", origin_hdr, sizeof(origin_hdr));
        if (!has_csrf_header(req, hdr_len) || !is_valid_origin_for_host(origin_hdr, host_hdr)) {
            send_http(fd, 403, "application/json; charset=utf-8", "{\"error\":\"csrf_header_required\"}", 32);
            free(req);
            return;
        }
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/app_open") == 0) {
        bool start_refresh = false;
        bool do_local_refresh = false;
        pthread_mutex_lock(&g_app.mu);
        if (!g_app.busy) {
            do_local_refresh = true;
            bool linked = config_is_linked(&g_app.cfg);
            int64_t now = (int64_t)time(NULL);
            if (linked && g_app.cfg.auto_sync_enabled) {
                if (now - g_app.last_catchup_at >= 60) {
                    g_app.catchup_requested = true;
                }
            } else if (linked && !g_app.cloud_loaded) {
                start_refresh = true;
            }
        }
        pthread_mutex_unlock(&g_app.mu);
        if (do_local_refresh) refresh_local_unlocked(&g_app);
        if (start_refresh) {
            bool en = app_is_en(&g_app);
            start_job(&g_app, JOB_REFRESH_CLOUD, NULL, tr(en, "Verificando dados na nuvem", "Checking cloud data"));
        }
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/refresh") == 0) {
        pthread_mutex_lock(&g_app.mu);
        bool linked = config_is_linked(&g_app.cfg);
        bool en = app_is_en_locked(&g_app);
        pthread_mutex_unlock(&g_app.mu);
        if (linked) {
            start_job(&g_app, JOB_REFRESH_CLOUD, NULL, tr(en, "Verificando dados na nuvem", "Checking cloud data"));
        } else {
            trigger_device_auth_or_warn(&g_app);
        }
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/auth/start") == 0) {
        trigger_device_auth_or_warn(&g_app);
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/auth/cancel") == 0) {
        pthread_mutex_lock(&g_app.mu);
        g_app.cancel_auth = true;
        pthread_mutex_unlock(&g_app.mu);
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/auth/logout") == 0) {
        bool did_logout = false;
        pthread_mutex_lock(&g_app.mu);
        if (!g_app.busy && !g_app.auto_sync_running) {
            g_app.auth_gen++;
            g_app.cfg.refresh_token[0] = '\0';
            g_app.cfg.access_token[0] = '\0';
            g_app.cfg.token_expires_at = 0;
            g_app.cfg.root_folder_id[0] = '\0';
            memset(&g_app.manifest, 0, sizeof(g_app.manifest));
            g_app.cloud_loaded = false;
            snprintf(g_app.status_bar, sizeof(g_app.status_bar), "%s",
                     tr(app_is_en_locked(&g_app),
                        "Conta Google desconectada. Selecione 'Conectar Google Drive' para entrar com outra conta.",
                        "Google account disconnected. Select 'Connect Google Drive' to sign in again."));
            did_logout = true;
        }
        pthread_mutex_unlock(&g_app.mu);
        if (did_logout) {
            save_cfg_unlocked(&g_app);
            refresh_local_unlocked(&g_app);
        }
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/modal/close") == 0) {
        pthread_mutex_lock(&g_app.mu);
        if (!g_app.busy) g_app.modal[0] = '\0';
        pthread_mutex_unlock(&g_app.mu);
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/user") == 0) {
        int target = -1;
        int delta = 0;
        cJSON *j = body ? cJSON_Parse(body) : NULL;
        if (j) {
            const cJSON *idx = cJSON_GetObjectItemCaseSensitive(j, "index");
            const cJSON *d = cJSON_GetObjectItemCaseSensitive(j, "delta");
            if (cJSON_IsNumber(idx)) target = idx->valueint;
            if (cJSON_IsNumber(d)) delta = d->valueint;
            cJSON_Delete(j);
        }
        bool changed = false;
        bool linked = false;
        pthread_mutex_lock(&g_app.mu);
        if (g_app.user_count > 0 && !g_app.busy) {
            int next = g_app.active_user;
            if (target >= 0 && target < g_app.user_count) {
                next = target;
            } else if (delta != 0 && g_app.user_count > 1) {
                int step = delta % g_app.user_count;
                next = (g_app.active_user + step + g_app.user_count) % g_app.user_count;
            }
            if (next != g_app.active_user) {
                g_app.active_user = next;
                g_app.cloud_loaded = false;
                snprintf(g_app.status_bar, sizeof(g_app.status_bar),
                         tr(app_is_en_locked(&g_app), "Perfil alterado para %s.", "Profile switched to %s."),
                         g_app.users[g_app.active_user].username);
                changed = true;
            }
        }
        linked = config_is_linked(&g_app.cfg);
        bool en_u = app_is_en_locked(&g_app);
        pthread_mutex_unlock(&g_app.mu);
        if (changed) {
            refresh_local_unlocked(&g_app);
            trigger_meta_enrich(&g_app);
        }
        if (changed && linked) start_job(&g_app, JOB_REFRESH_CLOUD, NULL, tr(en_u, "Verificando dados na nuvem", "Checking cloud data"));
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/config") == 0) {
        bool saved = false;
        cJSON *j = body ? cJSON_Parse(body) : NULL;
        if (j) {
            const cJSON *cid = cJSON_GetObjectItemCaseSensitive(j, "client_id");
            const cJSON *csec = cJSON_GetObjectItemCaseSensitive(j, "client_secret");
            pthread_mutex_lock(&g_app.mu);
            if (!g_app.busy) {
                if (cJSON_IsString(cid) && cid->valuestring && cid->valuestring[0]) {
                    snprintf(g_app.cfg.client_id, sizeof(g_app.cfg.client_id), "%s", cid->valuestring);
                }
                if (cJSON_IsString(csec) && csec->valuestring && csec->valuestring[0]) {
                    snprintf(g_app.cfg.client_secret, sizeof(g_app.cfg.client_secret), "%s", csec->valuestring);
                }
                snprintf(g_app.status_bar, sizeof(g_app.status_bar), "%s",
                         tr(app_is_en_locked(&g_app),
                            "Credenciais OAuth salvas. Selecione 'Conectar Google Drive' para continuar.",
                            "OAuth credentials saved. Select 'Connect Google Drive' to continue."));
                saved = true;
            }
            pthread_mutex_unlock(&g_app.mu);
            cJSON_Delete(j);
        }
        if (saved) save_cfg_unlocked(&g_app);
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/language") == 0) {
        bool saved = false;
        cJSON *j = body ? cJSON_Parse(body) : NULL;
        if (j) {
            const cJSON *lg = cJSON_GetObjectItemCaseSensitive(j, "language");
            if (cJSON_IsString(lg) && lg->valuestring &&
                (strcmp(lg->valuestring, "system") == 0 ||
                 strcmp(lg->valuestring, "pt-BR") == 0 ||
                 strcmp(lg->valuestring, "en-US") == 0)) {
                pthread_mutex_lock(&g_app.mu);
                snprintf(g_app.cfg.language, sizeof(g_app.cfg.language), "%s", lg->valuestring);
                bool en = app_is_en_locked(&g_app);
                if (strcmp(g_app.cfg.language, "system") == 0) {
                    snprintf(g_app.status_bar, sizeof(g_app.status_bar), "%s",
                             en ? "Language set to System (English - US)."
                                : "Idioma definido para Sistema (Português - BR).");
                } else {
                    snprintf(g_app.status_bar, sizeof(g_app.status_bar), "%s",
                             en ? "Language switched to English (US)."
                                : "Idioma alterado para Português (BR).");
                }
                saved = true;
                pthread_mutex_unlock(&g_app.mu);
            }
            cJSON_Delete(j);
        }
        if (saved) save_cfg_unlocked(&g_app);
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/autoupdate") == 0) {
        bool saved = false;
        cJSON *j = body ? cJSON_Parse(body) : NULL;
        if (j) {
            const cJSON *en = cJSON_GetObjectItemCaseSensitive(j, "enabled");
            if (cJSON_IsBool(en)) {
                pthread_mutex_lock(&g_app.mu);
                if (!g_app.busy) {
                    g_app.cfg.auto_update_enabled = cJSON_IsTrue(en);
                    bool is_en = app_is_en_locked(&g_app);
                    snprintf(g_app.status_bar, sizeof(g_app.status_bar), "%s",
                             g_app.cfg.auto_update_enabled
                                 ? tr(is_en, "Auto-Update em segundo plano ATIVADO.", "Background Auto-Update ENABLED.")
                                 : tr(is_en, "Auto-Update em segundo plano DESATIVADO.", "Background Auto-Update DISABLED."));
                    saved = true;
                }
                pthread_mutex_unlock(&g_app.mu);
            }
            cJSON_Delete(j);
        }
        if (saved) save_cfg_unlocked(&g_app);
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/update/check") == 0) {
        bool is_en = app_is_en(&g_app);
        start_job(&g_app, JOB_CHECK_UPDATE, NULL, tr(is_en, "Verificando Atualizações", "Checking for Updates"));
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/update/apply") == 0) {
        bool is_en = app_is_en(&g_app);
        start_job(&g_app, JOB_APPLY_UPDATE, NULL, tr(is_en, "Atualizando Save My Saves", "Updating Save My Saves"));
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/autosync") == 0) {
        bool saved = false;
        cJSON *j = body ? cJSON_Parse(body) : NULL;
        if (j) {
            const cJSON *en = cJSON_GetObjectItemCaseSensitive(j, "enabled");
            if (cJSON_IsBool(en)) {
                pthread_mutex_lock(&g_app.mu);
                if (!g_app.busy) {
                    g_app.cfg.auto_sync_enabled = cJSON_IsTrue(en);
                    bool is_en = app_is_en_locked(&g_app);
                    snprintf(g_app.status_bar, sizeof(g_app.status_bar), "%s",
                             g_app.cfg.auto_sync_enabled
                                 ? tr(is_en, "Auto-Sync em segundo plano ATIVADO.", "Background Auto-Sync ENABLED.")
                                 : tr(is_en, "Auto-Sync em segundo plano DESATIVADO.", "Background Auto-Sync DISABLED."));
                    saved = true;
                }
                pthread_mutex_unlock(&g_app.mu);
            }
            cJSON_Delete(j);
        }
        if (saved) save_cfg_unlocked(&g_app);
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/sync_all") == 0) {
        pthread_mutex_lock(&g_app.mu);
        bool linked = config_is_linked(&g_app.cfg);
        bool is_en = app_is_en_locked(&g_app);
        pthread_mutex_unlock(&g_app.mu);
        if (!linked) {
            trigger_device_auth_or_warn(&g_app);
        } else {
            start_job(&g_app, JOB_SYNC_ALL, NULL, tr(is_en, "Sincronizando Todos os Saves", "Syncing All Saves"));
        }
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/download_all") == 0) {
        pthread_mutex_lock(&g_app.mu);
        bool linked = config_is_linked(&g_app.cfg);
        bool is_en = app_is_en_locked(&g_app);
        pthread_mutex_unlock(&g_app.mu);
        if (!linked) {
            trigger_device_auth_or_warn(&g_app);
        } else {
            start_job(&g_app, JOB_DOWNLOAD_ALL, NULL, tr(is_en, "Baixando Todos os Saves da Nuvem", "Downloading All Cloud Saves"));
        }
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/upload_all") == 0) {
        pthread_mutex_lock(&g_app.mu);
        bool linked = config_is_linked(&g_app.cfg);
        bool is_en = app_is_en_locked(&g_app);
        pthread_mutex_unlock(&g_app.mu);
        if (!linked) {
            trigger_device_auth_or_warn(&g_app);
        } else {
            start_job(&g_app, JOB_UPLOAD_ALL, NULL, tr(is_en, "Enviando Todos os Saves para o Drive", "Uploading All Saves to Drive"));
        }
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/sync_selected") == 0) {
        pthread_mutex_lock(&g_app.mu);
        bool linked = config_is_linked(&g_app.cfg);
        bool is_busy = g_app.busy;
        pthread_mutex_unlock(&g_app.mu);
        if (!linked) {
            trigger_device_auth_or_warn(&g_app);
        } else if (!is_busy) {
            cJSON *j = body ? cJSON_Parse(body) : NULL;
            if (j) {
                const cJSON *mm = cJSON_GetObjectItemCaseSensitive(j, "mode");
                const cJSON *tarr = cJSON_GetObjectItemCaseSensitive(j, "targets");
                const cJSON *iarr = cJSON_GetObjectItemCaseSensitive(j, "indices");
                bool is_dl = (cJSON_IsString(mm) && mm->valuestring && strcmp(mm->valuestring, "download") == 0);
                bool started = false;
                pthread_mutex_lock(&g_app.mu);
                if (!g_app.busy) {
                    g_app.sel_count = 0;
                    g_app.sel_download = is_dl;
                    if (cJSON_IsArray(tarr)) {
                        int n = cJSON_GetArraySize(tarr);
                        for (int i = 0; i < n && g_app.sel_count < SMS_MAX_SAVES; i++) {
                            const cJSON *o = cJSON_GetArrayItem(tarr, i);
                            const cJSON *tid = cJSON_GetObjectItemCaseSensitive(o, "title_id");
                            const cJSON *ps5 = cJSON_GetObjectItemCaseSensitive(o, "is_ps5");
                            if (cJSON_IsString(tid) && tid->valuestring) {
                                TargetKey *tk = &g_app.sel_targets[g_app.sel_count++];
                                snprintf(tk->title_id, sizeof(tk->title_id), "%s", tid->valuestring);
                                tk->is_ps5 = cJSON_IsBool(ps5) ? cJSON_IsTrue(ps5) : true;
                            }
                        }
                    } else if (cJSON_IsArray(iarr)) {
                        int n = cJSON_GetArraySize(iarr);
                        for (int i = 0; i < n && g_app.sel_count < SMS_MAX_SAVES; i++) {
                            const cJSON *v = cJSON_GetArrayItem(iarr, i);
                            if (cJSON_IsNumber(v) && v->valueint >= 0 && v->valueint < g_app.item_count) {
                                TargetKey *tk = &g_app.sel_targets[g_app.sel_count++];
                                snprintf(tk->title_id, sizeof(tk->title_id), "%s", g_app.items[v->valueint].title_id);
                                tk->is_ps5 = g_app.items[v->valueint].is_ps5;
                            }
                        }
                    }
                    if (g_app.sel_count > 0) {
                        bool is_en = app_is_en_locked(&g_app);
                        started = start_job_locked(&g_app, JOB_SYNC_SELECTED, NULL,
                                                   is_dl
                                                       ? tr(is_en, "Baixando Saves Selecionados", "Downloading Selected Saves")
                                                       : tr(is_en, "Enviando Saves Selecionados", "Uploading Selected Saves"));
                    }
                }
                pthread_mutex_unlock(&g_app.mu);
                cJSON_Delete(j);
                if (started) spawn_worker_thread(&g_app);
            }
        }
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/sync") == 0) {
        int idx = -1;
        TargetKey tk;
        memset(&tk, 0, sizeof(tk));
        bool has_tid = false;
        char mode[32] = "smart";
        cJSON *j = body ? cJSON_Parse(body) : NULL;
        if (j) {
            const cJSON *tid = cJSON_GetObjectItemCaseSensitive(j, "title_id");
            const cJSON *ps5 = cJSON_GetObjectItemCaseSensitive(j, "is_ps5");
            const cJSON *ii = cJSON_GetObjectItemCaseSensitive(j, "index");
            const cJSON *mm = cJSON_GetObjectItemCaseSensitive(j, "mode");
            if (cJSON_IsString(tid) && tid->valuestring && tid->valuestring[0]) {
                snprintf(tk.title_id, sizeof(tk.title_id), "%s", tid->valuestring);
                tk.is_ps5 = cJSON_IsBool(ps5) ? cJSON_IsTrue(ps5) : true;
                has_tid = true;
            }
            if (cJSON_IsNumber(ii)) idx = ii->valueint;
            if (cJSON_IsString(mm) && mm->valuestring) snprintf(mode, sizeof(mode), "%s", mm->valuestring);
            cJSON_Delete(j);
        }

        pthread_mutex_lock(&g_app.mu);
        bool linked = config_is_linked(&g_app.cfg);
        bool is_busy = g_app.busy;
        bool valid = false;
        SyncState st = SYNC_SYNCED;
        if (linked && !is_busy) {
            int found = has_tid ? find_item_locked(&g_app, tk.title_id, tk.is_ps5) : idx;
            if (found >= 0 && found < g_app.item_count) {
                valid = true;
                snprintf(tk.title_id, sizeof(tk.title_id), "%s", g_app.items[found].title_id);
                tk.is_ps5 = g_app.items[found].is_ps5;
                st = g_app.items[found].state;
            }
        }
        pthread_mutex_unlock(&g_app.mu);

        if (!linked) {
            trigger_device_auth_or_warn(&g_app);
        } else if (valid) {
            bool is_en = app_is_en(&g_app);
            if (strcmp(mode, "upload") == 0) {
                start_job(&g_app, JOB_UPLOAD_ONE, &tk, tr(is_en, "Enviando Save para o Drive", "Uploading Save to Drive"));
            } else if (strcmp(mode, "download") == 0) {
                start_job(&g_app, JOB_DOWNLOAD_ONE, &tk, tr(is_en, "Baixando Save do Drive", "Downloading Save from Drive"));
            } else {
                if (st == SYNC_LOCAL_ONLY || st == SYNC_LOCAL_NEWER) {
                    start_job(&g_app, JOB_UPLOAD_ONE, &tk, tr(is_en, "Sincronizando (Envio)", "Syncing (Upload)"));
                } else if (st == SYNC_CLOUD_ONLY || st == SYNC_CLOUD_NEWER) {
                    start_job(&g_app, JOB_DOWNLOAD_ONE, &tk, tr(is_en, "Sincronizando (Download)", "Syncing (Download)"));
                } else if (st == SYNC_CONFLICT) {
                    pthread_mutex_lock(&g_app.mu);
                    if (!g_app.busy) {
                        bool en_c = app_is_en_locked(&g_app);
                        snprintf(g_app.modal, sizeof(g_app.modal), "MESSAGE");
                        snprintf(g_app.modal_title, sizeof(g_app.modal_title), "%s",
                                 tr(en_c, "Conflito detectado", "Conflict detected"));
                        snprintf(g_app.modal_msg, sizeof(g_app.modal_msg), "%s",
                                 tr(en_c, "As versões local e da nuvem divergem. Abra o jogo na lista e escolha manualmente 'Enviar Save Local' ou 'Baixar Save da Nuvem'.",
                                          "Local and cloud versions differ. Open the game from the list and manually choose 'Upload Local Save' or 'Download Cloud Save'."));
                    }
                    pthread_mutex_unlock(&g_app.mu);
                } else {
                    pthread_mutex_lock(&g_app.mu);
                    if (!g_app.busy) {
                        snprintf(g_app.status_bar, sizeof(g_app.status_bar), "%s",
                                 tr(app_is_en_locked(&g_app), "Este save já está sincronizado!", "This save is already synced!"));
                    }
                    pthread_mutex_unlock(&g_app.mu);
                }
            }
        }
        send_http(fd, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11);
        free(req);
        return;
    }

    send_http(fd, 404, "text/plain", "Not Found", 9);
    free(req);
}

static void *http_client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    handle_client(cfd);
    close(cfd);

    pthread_mutex_lock(&g_http_cnt_mu);
    if (g_http_active_clients > 0) g_http_active_clients--;
    pthread_mutex_unlock(&g_http_cnt_mu);
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IONBF, 0);
    kill_previous_instance();
    sceKernelSetProcessName(SMS_PROC_NAME);
    printf("[SMS] Starting SaveMySave daemon v%s...\n", SMS_VERSION);

    memset(&g_app, 0, sizeof(g_app));
    pthread_mutex_init(&g_app.mu, NULL);
    config_load(&g_app.cfg);
    config_cleanup_tmp();
    saves_recover_incomplete_restores();
    ensure_media_tile_installed();

    g_app.user_count = saves_list_users(g_app.users, SMS_MAX_USERS);
    g_app.active_user = 0;
    refresh_local_locked(&g_app);
    trigger_meta_enrich(&g_app);

    bool boot_en = app_is_en_locked(&g_app);
    if (config_is_linked(&g_app.cfg)) {
        if (g_app.cfg.auto_sync_enabled) {
            g_app.catchup_requested = true;
            snprintf(g_app.status_bar, sizeof(g_app.status_bar), "%s",
                     tr(boot_en, "Auto-Sync: verificando pendências no Google Drive...",
                                 "Auto-Sync: checking pending saves on Google Drive..."));
        } else {
            snprintf(g_app.status_bar, sizeof(g_app.status_bar), "%s",
                     tr(boot_en, "Pronto. Verificando dados no Google Drive...",
                                 "Ready. Checking Google Drive data..."));
        }
    } else {
        snprintf(g_app.status_bar, sizeof(g_app.status_bar), "%s",
                 tr(boot_en, "Selecione 'Conectar Google Drive' no topo para conectar sua conta.",
                             "Select 'Connect Google Drive' at the top to sign in."));
    }

    pthread_t ast;
    pthread_attr_t aattr;
    pthread_attr_init(&aattr);
    pthread_attr_setstacksize(&aattr, 512 * 1024);
    if (pthread_create(&ast, &aattr, auto_sync_thread, &g_app) == 0) {
        pthread_detach(ast);
    }
    pthread_attr_destroy(&aattr);

    if (config_is_linked(&g_app.cfg) && !g_app.cfg.auto_sync_enabled) {
        start_job(&g_app, JOB_REFRESH_CLOUD, NULL, tr(boot_en, "Verificando dados na nuvem", "Checking cloud data"));
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        perror("socket");
        return 1;
    }
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = g_app.cfg.bind_loopback_only ? htonl(INADDR_LOOPBACK) : htonl(INADDR_ANY);
    addr.sin_port = htons(SMS_HTTP_PORT);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(srv);
        return 1;
    }
    if (listen(srv, 16) < 0) {
        perror("listen");
        close(srv);
        return 1;
    }

    printf("[SMS] SaveMySave listening on port %d (%d users, %d saves, loopback_only=%d)\n",
           SMS_HTTP_PORT, g_app.user_count, g_app.item_count, g_app.cfg.bind_loopback_only ? 1 : 0);
    ps5_notify("%s", tr(boot_en, "Save My Saves pronto! Abra o app Save My Saves na aba Mídia.",
                                 "Save My Saves ready! Open Save My Saves in the Media tab."));

    for (;;) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) continue;

        struct timeval tv;
        tv.tv_sec = 5;
        tv.tv_usec = 0;
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        pthread_mutex_lock(&g_http_cnt_mu);
        bool can_spawn = (g_http_active_clients < SMS_MAX_HTTP_CLIENTS);
        if (can_spawn) g_http_active_clients++;
        pthread_mutex_unlock(&g_http_cnt_mu);

        if (can_spawn) {
            pthread_t cth;
            pthread_attr_t cattr;
            pthread_attr_init(&cattr);
            pthread_attr_setstacksize(&cattr, 128 * 1024);
            if (pthread_create(&cth, &cattr, http_client_thread, (void *)(intptr_t)cfd) == 0) {
                pthread_detach(cth);
                pthread_attr_destroy(&cattr);
                continue;
            }
            pthread_attr_destroy(&cattr);
            pthread_mutex_lock(&g_http_cnt_mu);
            if (g_http_active_clients > 0) g_http_active_clients--;
            pthread_mutex_unlock(&g_http_cnt_mu);
        }

        /* Reject cleanly with 503 instead of blocking the accept thread */
        send_http(cfd, 503, "application/json; charset=utf-8", "{\"error\":\"server_busy\"}", 23);
        close(cfd);
    }

    return 0;
}
