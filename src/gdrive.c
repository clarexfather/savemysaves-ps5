#include "gdrive.h"
#include "https.h"
#include "cJSON.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define G_OAUTH_HOST "oauth2.googleapis.com"
#define G_API_HOST   "www.googleapis.com"
#define G_SCOPE      "https://www.googleapis.com/auth/drive.file"
#define G_RESUMABLE_THRESHOLD (4ULL * 1024 * 1024)
#define G_RESUMABLE_CHUNK     (32ULL * 1024 * 1024)

static bool is_valid_drive_id(const char *s) {
    if (!s || !s[0]) return false;
    size_t len = 0;
    for (const char *p = s; *p; p++, len++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_' || c == '-')) return false;
    }
    return len >= 1 && len <= 128;
}

static bool is_allowed_google_upload_host(const char *host) {
    if (!host || !host[0]) return false;
    if (strcmp(host, "www.googleapis.com") == 0) return true;
    size_t len = strlen(host);
    const char *suf = ".googleapis.com";
    size_t slen = strlen(suf);
    if (len > slen && strcmp(host + len - slen, suf) == 0) {
        for (size_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)host[i];
            if (!(isalnum(c) || c == '.' || c == '-')) return false;
        }
        return true;
    }
    return false;
}

static void copy_str(const cJSON *obj, const char *key, char *dst, size_t sz) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(dst, sz, "%s", v->valuestring);
    }
}

static void escape_drive_q(const char *src, char *dst, size_t dst_sz) {
    size_t w = 0;
    for (size_t i = 0; src && src[i] && w + 2 < dst_sz; i++) {
        if (src[i] == '\'' || src[i] == '\\') {
            dst[w++] = '\\';
        }
        dst[w++] = src[i];
    }
    dst[w] = '\0';
}

static bool is_retryable_status(int code) {
    return code == 429 || code == 500 || code == 502 || code == 503 || code == 504;
}

static bool gdrive_refresh_token_force(AppConfig *cfg, char *err_buf, size_t err_sz) {
    if (!config_is_linked(cfg)) {
        if (err_buf) snprintf(err_buf, err_sz, "Google Drive não está conectado.");
        return false;
    }

    char enc_id[768], enc_sec[768], enc_ref[2048];
    url_encode(cfg->client_id, enc_id, sizeof(enc_id));
    url_encode(cfg->client_secret, enc_sec, sizeof(enc_sec));
    url_encode(cfg->refresh_token, enc_ref, sizeof(enc_ref));

    char body[4096];
    int n = snprintf(body, sizeof(body),
                     "client_id=%s&client_secret=%s&refresh_token=%s&grant_type=refresh_token",
                     enc_id, enc_sec, enc_ref);
    if (n < 0 || (size_t)n >= sizeof(body)) {
        if (err_buf) snprintf(err_buf, err_sz, "Credenciais OAuth excederam o tamanho suportado.");
        return false;
    }

    HttpResponse resp;
    if (!https_request("POST", G_OAUTH_HOST, "/token", NULL,
                       "application/x-www-form-urlencoded",
                       body, (size_t)n, &resp, err_buf, err_sz)) {
        return false;
    }

    cJSON *root = cJSON_Parse(resp.body);
    if (!root || resp.status_code != 200) {
        if (err_buf) {
            if (resp.status_code == 400 || resp.status_code == 401) {
                snprintf(err_buf, err_sz, "Sessão do Google expirada ou revogada (HTTP %d). Reconecte sua conta.",
                         resp.status_code);
            } else {
                snprintf(err_buf, err_sz, "Falha ao renovar acesso ao Google (HTTP %d).", resp.status_code);
            }
        }
        cJSON_Delete(root);
        https_response_free(&resp);
        return false;
    }

    copy_str(root, "access_token", cfg->access_token, sizeof(cfg->access_token));
    const cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
    int expires = cJSON_IsNumber(exp) ? exp->valueint : 3500;
    cfg->token_expires_at = (int64_t)time(NULL) + expires - 60;

    cJSON_Delete(root);
    https_response_free(&resp);
    return cfg->access_token[0] != '\0';
}

bool gdrive_ensure_token(AppConfig *cfg, char *err_buf, size_t err_sz) {
    if (!config_is_linked(cfg)) {
        if (err_buf) snprintf(err_buf, err_sz, "Google Drive não está conectado.");
        return false;
    }
    int64_t now = (int64_t)time(NULL);
    if (cfg->access_token[0] != '\0' && cfg->token_expires_at > now + 30) {
        return true;
    }
    return gdrive_refresh_token_force(cfg, err_buf, err_sz);
}

/* Authenticated Drive API request with 401 token-refresh retry + 429/5xx backoff */
static bool gdrive_api_request(AppConfig *cfg, const char *method, const char *path,
                               const char *content_type, const void *req_body, size_t req_body_len,
                               HttpResponse *resp, char *err_buf, size_t err_sz) {
    bool refreshed = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!https_request(method, G_API_HOST, path, cfg->access_token,
                           content_type, req_body, req_body_len, resp, err_buf, err_sz)) {
            if (attempt < 2) {
                sleep((unsigned)(attempt + 1));
                continue;
            }
            return false;
        }
        if (resp->status_code == 401 && !refreshed) {
            https_response_free(resp);
            refreshed = true;
            if (!gdrive_refresh_token_force(cfg, err_buf, err_sz)) {
                return false;
            }
            attempt--; /* Do not consume a transport retry attempt for token refresh */
            continue;
        }
        if (is_retryable_status(resp->status_code) && attempt < 2) {
            https_response_free(resp);
            sleep((unsigned)(1 << attempt));
            continue;
        }
        return true;
    }
    if (err_buf && !err_buf[0]) {
        snprintf(err_buf, err_sz, "Falha de comunicação com o Google Drive após múltiplas tentativas.");
    }
    return false;
}

bool gdrive_start_device_auth(const AppConfig *cfg, DeviceAuthSession *out,
                              char *err_buf, size_t err_sz) {
    memset(out, 0, sizeof(*out));
    char enc_id[768], enc_scope[256];
    url_encode(cfg->client_id, enc_id, sizeof(enc_id));
    url_encode(G_SCOPE, enc_scope, sizeof(enc_scope));

    char body[1280];
    int n = snprintf(body, sizeof(body), "client_id=%s&scope=%s", enc_id, enc_scope);
    if (n < 0 || (size_t)n >= sizeof(body)) {
        if (err_buf) snprintf(err_buf, err_sz, "Client ID OAuth excedeu o tamanho suportado.");
        return false;
    }

    HttpResponse resp;
    if (!https_request("POST", G_OAUTH_HOST, "/device/code", NULL,
                       "application/x-www-form-urlencoded",
                       body, (size_t)n, &resp, err_buf, err_sz)) {
        return false;
    }

    cJSON *root = cJSON_Parse(resp.body);
    if (!root || resp.status_code != 200) {
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao iniciar login no Google (HTTP %d).", resp.status_code);
        cJSON_Delete(root);
        https_response_free(&resp);
        return false;
    }

    copy_str(root, "device_code", out->device_code, sizeof(out->device_code));
    copy_str(root, "user_code", out->user_code, sizeof(out->user_code));
    copy_str(root, "verification_url", out->verification_url, sizeof(out->verification_url));
    const cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
    const cJSON *itv = cJSON_GetObjectItemCaseSensitive(root, "interval");
    out->expires_in = cJSON_IsNumber(exp) ? exp->valueint : 1800;
    out->interval = cJSON_IsNumber(itv) ? itv->valueint : 5;
    out->started_at = (int64_t)time(NULL);

    cJSON_Delete(root);
    https_response_free(&resp);
    return out->device_code[0] != '\0' && out->user_code[0] != '\0';
}

DevicePollResult gdrive_poll_device_auth(AppConfig *cfg, const DeviceAuthSession *sess,
                                         char *err_buf, size_t err_sz) {
    char enc_id[768], enc_sec[768], enc_code[768], enc_grant[256];
    url_encode(cfg->client_id, enc_id, sizeof(enc_id));
    url_encode(cfg->client_secret, enc_sec, sizeof(enc_sec));
    url_encode(sess->device_code, enc_code, sizeof(enc_code));
    url_encode("urn:ietf:params:oauth:grant-type:device_code", enc_grant, sizeof(enc_grant));

    char body[3072];
    int n = snprintf(body, sizeof(body),
                     "client_id=%s&client_secret=%s&device_code=%s&grant_type=%s",
                     enc_id, enc_sec, enc_code, enc_grant);
    if (n < 0 || (size_t)n >= sizeof(body)) {
        if (err_buf) snprintf(err_buf, err_sz, "Parâmetros OAuth excederam o tamanho suportado.");
        return POLL_ERROR;
    }

    HttpResponse resp;
    if (!https_request("POST", G_OAUTH_HOST, "/token", NULL,
                       "application/x-www-form-urlencoded",
                       body, (size_t)n, &resp, err_buf, err_sz)) {
        return POLL_ERROR;
    }

    cJSON *root = cJSON_Parse(resp.body);
    if (!root) {
        if (err_buf) snprintf(err_buf, err_sz, "Resposta inválida do Google durante o login.");
        https_response_free(&resp);
        return POLL_ERROR;
    }

    if (resp.status_code == 200) {
        copy_str(root, "access_token", cfg->access_token, sizeof(cfg->access_token));
        copy_str(root, "refresh_token", cfg->refresh_token, sizeof(cfg->refresh_token));
        const cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
        int expires = cJSON_IsNumber(exp) ? exp->valueint : 3500;
        cfg->token_expires_at = (int64_t)time(NULL) + expires - 60;
        cJSON_Delete(root);
        https_response_free(&resp);
        return POLL_SUCCESS;
    }

    char err[64] = {0};
    copy_str(root, "error", err, sizeof(err));
    cJSON_Delete(root);
    https_response_free(&resp);

    if (strcmp(err, "authorization_pending") == 0) {
        return POLL_PENDING;
    }
    if (strcmp(err, "slow_down") == 0) {
        return POLL_SLOW_DOWN;
    }
    if (strcmp(err, "expired_token") == 0) {
        if (err_buf) snprintf(err_buf, err_sz, "O código de verificação expirou. Tente conectar novamente.");
        return POLL_EXPIRED;
    }
    if (strcmp(err, "access_denied") == 0) {
        if (err_buf) snprintf(err_buf, err_sz, "Acesso negado na conta Google.");
        return POLL_DENIED;
    }
    if (err_buf) snprintf(err_buf, err_sz, "Erro na autorização do Google (%s).", err[0] ? err : "desconhecido");
    return POLL_ERROR;
}

static bool find_file_in_folder(AppConfig *cfg, const char *parent_id, const char *name,
                                const char *mime, char *out_id, size_t out_sz,
                                char *err_buf, size_t err_sz) {
    out_id[0] = '\0';
    char esc_name[256], esc_parent[256], esc_mime[256];
    escape_drive_q(name, esc_name, sizeof(esc_name));
    escape_drive_q(parent_id ? parent_id : "", esc_parent, sizeof(esc_parent));
    escape_drive_q(mime ? mime : "", esc_mime, sizeof(esc_mime));

    char q[768];
    const char *eff_parent = (parent_id && parent_id[0]) ? esc_parent : "root";
    if (mime && mime[0]) {
        snprintf(q, sizeof(q), "name='%s' and '%s' in parents and mimeType='%s' and trashed=false",
                 esc_name, eff_parent, esc_mime);
    } else {
        snprintf(q, sizeof(q), "name='%s' and '%s' in parents and trashed=false",
                 esc_name, eff_parent);
    }

    char enc_q[1536];
    url_encode(q, enc_q, sizeof(enc_q));

    char path[1792];
    snprintf(path, sizeof(path),
             "/drive/v3/files?q=%s&orderBy=createdTime%%20asc&fields=files(id,name)&pageSize=1",
             enc_q);

    HttpResponse resp;
    if (!gdrive_api_request(cfg, "GET", path, NULL, NULL, 0, &resp, err_buf, err_sz)) {
        return false;
    }

    cJSON *root = cJSON_Parse(resp.body);
    if (!root || resp.status_code != 200) {
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao consultar arquivos no Google Drive (HTTP %d).", resp.status_code);
        cJSON_Delete(root);
        https_response_free(&resp);
        return false;
    }

    const cJSON *files = cJSON_GetObjectItemCaseSensitive(root, "files");
    if (cJSON_IsArray(files) && cJSON_GetArraySize(files) > 0) {
        const cJSON *first = cJSON_GetArrayItem(files, 0);
        copy_str(first, "id", out_id, out_sz);
    }

    cJSON_Delete(root);
    https_response_free(&resp);
    return true;
}

static bool create_file_metadata(AppConfig *cfg, const char *parent_id, const char *name,
                                 const char *mime, char *out_id, size_t out_sz,
                                 char *err_buf, size_t err_sz) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "name", name);
    cJSON_AddStringToObject(obj, "mimeType", mime);
    if (parent_id && parent_id[0]) {
        cJSON *arr = cJSON_CreateArray();
        cJSON_AddItemToArray(arr, cJSON_CreateString(parent_id));
        cJSON_AddItemToObject(obj, "parents", arr);
    }
    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!json) {
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente ao criar arquivo no Drive.");
        return false;
    }

    HttpResponse resp;
    bool ok = gdrive_api_request(cfg, "POST", "/drive/v3/files?fields=id",
                                 "application/json", json, strlen(json),
                                 &resp, err_buf, err_sz);
    free(json);
    if (!ok) return false;

    cJSON *root = cJSON_Parse(resp.body);
    if (!root || (resp.status_code != 200 && resp.status_code != 201)) {
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao criar arquivo/pasta no Google Drive (HTTP %d).", resp.status_code);
        cJSON_Delete(root);
        https_response_free(&resp);
        return false;
    }

    copy_str(root, "id", out_id, out_sz);
    cJSON_Delete(root);
    https_response_free(&resp);
    return out_id[0] != '\0';
}

static bool ensure_folder(AppConfig *cfg, const char *parent_id, const char *name,
                          char *out_id, size_t out_sz, char *err_buf, size_t err_sz) {
    const char *folder_mime = "application/vnd.google-apps.folder";
    if (!find_file_in_folder(cfg, parent_id, name, folder_mime, out_id, out_sz, err_buf, err_sz)) {
        return false;
    }
    if (out_id[0] != '\0') return true;
    return create_file_metadata(cfg, parent_id, name, folder_mime, out_id, out_sz, err_buf, err_sz);
}

static void sanitize_folder_name(const char *src, char *dst, size_t dst_sz) {
    size_t w = 0;
    for (size_t i = 0; src && src[i] && w + 1 < dst_sz; i++) {
        char c = src[i];
        if (c == '\'' || c == '/' || c == '\\' || c == '"' || (unsigned char)c < 32) {
            dst[w++] = '_';
        } else {
            dst[w++] = c;
        }
    }
    dst[w] = '\0';
}

bool gdrive_load_manifest(AppConfig *cfg, const char *uid, const char *folder_name,
                          CloudManifest *out, char *err_buf, size_t err_sz) {
    memset(out, 0, sizeof(*out));
    snprintf(out->uid, sizeof(out->uid), "%s", uid);

    if (!gdrive_ensure_token(cfg, err_buf, err_sz)) return false;

    /* Reuse cached root_folder_id when valid; otherwise look up or create in 'root' */
    if (!is_valid_drive_id(cfg->root_folder_id)) {
        if (!ensure_folder(cfg, NULL, "savemysaves-ps5", cfg->root_folder_id,
                           sizeof(cfg->root_folder_id), err_buf, err_sz)) {
            return false;
        }
    }

    char safe_name[64];
    sanitize_folder_name((folder_name && folder_name[0]) ? folder_name : uid,
                         safe_name, sizeof(safe_name));
    if (safe_name[0] == '\0') snprintf(safe_name, sizeof(safe_name), "%s", uid);

    /* Prefer stable "<safe_name>_<uid>" folder, with backward-compatible lookup of legacy "<safe_name>" */
    char stable_name[96];
    if (strcmp(safe_name, uid) == 0) {
        snprintf(stable_name, sizeof(stable_name), "%s", uid);
    } else {
        snprintf(stable_name, sizeof(stable_name), "%s_%s", safe_name, uid);
    }

    const char *folder_mime = "application/vnd.google-apps.folder";
    if (!find_file_in_folder(cfg, cfg->root_folder_id, stable_name, folder_mime,
                             out->user_folder_id, sizeof(out->user_folder_id), err_buf, err_sz)) {
        /* Cached root_folder_id may have been deleted; re-ensure root once */
        cfg->root_folder_id[0] = '\0';
        if (!ensure_folder(cfg, NULL, "savemysaves-ps5", cfg->root_folder_id,
                           sizeof(cfg->root_folder_id), err_buf, err_sz)) {
            return false;
        }
        if (!find_file_in_folder(cfg, cfg->root_folder_id, stable_name, folder_mime,
                                 out->user_folder_id, sizeof(out->user_folder_id), err_buf, err_sz)) {
            return false;
        }
    }
    if (out->user_folder_id[0] == '\0' && strcmp(stable_name, safe_name) != 0) {
        /* Backward compatibility: reuse existing legacy "<username>" folder if present */
        if (!find_file_in_folder(cfg, cfg->root_folder_id, safe_name, folder_mime,
                                 out->user_folder_id, sizeof(out->user_folder_id), err_buf, err_sz)) {
            return false;
        }
    }
    if (out->user_folder_id[0] == '\0') {
        if (!create_file_metadata(cfg, cfg->root_folder_id, stable_name, folder_mime,
                                  out->user_folder_id, sizeof(out->user_folder_id), err_buf, err_sz)) {
            return false;
        }
    }

    if (!find_file_in_folder(cfg, out->user_folder_id, "manifest.json", NULL,
                             out->manifest_file_id, sizeof(out->manifest_file_id),
                             err_buf, err_sz)) {
        return false;
    }

    if (out->manifest_file_id[0] == '\0') {
        /* Fresh user on Drive: empty manifest is valid */
        return true;
    }
    if (!is_valid_drive_id(out->manifest_file_id)) {
        if (err_buf) snprintf(err_buf, err_sz, "ID de manifest.json inválido retornado pelo Drive.");
        return false;
    }

    char path[256];
    snprintf(path, sizeof(path), "/drive/v3/files/%s?alt=media", out->manifest_file_id);
    HttpResponse resp;
    if (!gdrive_api_request(cfg, "GET", path, NULL, NULL, 0, &resp, err_buf, err_sz)) {
        return false;
    }

    cJSON *root = cJSON_Parse(resp.body);
    if (!root || resp.status_code != 200) {
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao ler manifest.json no Drive (HTTP %d).", resp.status_code);
        cJSON_Delete(root);
        https_response_free(&resp);
        return false;
    }

    const cJSON *saves = cJSON_GetObjectItemCaseSensitive(root, "saves");
    if (cJSON_IsArray(saves)) {
        int n = cJSON_GetArraySize(saves);
        if (n > SMS_MAX_SAVES) out->truncated = true;
        for (int i = 0; i < n && out->count < SMS_MAX_SAVES; i++) {
            const cJSON *it = cJSON_GetArrayItem(saves, i);
            if (!cJSON_IsObject(it)) continue;
            CloudSaveEntry tmp;
            memset(&tmp, 0, sizeof(tmp));
            copy_str(it, "title_id", tmp.title_id, sizeof(tmp.title_id));
            copy_str(it, "drive_file_id", tmp.drive_file_id, sizeof(tmp.drive_file_id));
            /* Security: discard malformed title_id or drive_file_id from remote manifest */
            if (!saves_is_valid_title_id(tmp.title_id)) continue;
            if (tmp.drive_file_id[0] && !is_valid_drive_id(tmp.drive_file_id)) continue;

            copy_str(it, "title_name", tmp.title_name, sizeof(tmp.title_name));
            copy_str(it, "sha256", tmp.sha256, sizeof(tmp.sha256));
            copy_str(it, "source_console", tmp.source_console, sizeof(tmp.source_console));
            const cJSON *ps5 = cJSON_GetObjectItemCaseSensitive(it, "is_ps5");
            const cJSON *sz  = cJSON_GetObjectItemCaseSensitive(it, "size");
            const cJSON *mt  = cJSON_GetObjectItemCaseSensitive(it, "mtime");
            const cJSON *up  = cJSON_GetObjectItemCaseSensitive(it, "uploaded_at");
            tmp.is_ps5 = cJSON_IsBool(ps5) ? cJSON_IsTrue(ps5) : true;
            tmp.size = (cJSON_IsNumber(sz) && sz->valuedouble >= 0) ? (uint64_t)sz->valuedouble : 0;
            tmp.mtime = cJSON_IsNumber(mt) ? (int64_t)mt->valuedouble : 0;
            tmp.uploaded_at = cJSON_IsNumber(up) ? (int64_t)up->valuedouble : 0;
            out->items[out->count++] = tmp;
        }
    }

    cJSON_Delete(root);
    https_response_free(&resp);
    return true;
}

bool gdrive_save_manifest(AppConfig *cfg, CloudManifest *manifest,
                          char *err_buf, size_t err_sz) {
    if (manifest->truncated) {
        if (err_buf) snprintf(err_buf, err_sz, "Manifesto remoto excede o limite de %d jogos; gravação bloqueada para evitar perda de dados.", SMS_MAX_SAVES);
        return false;
    }
    if (!gdrive_ensure_token(cfg, err_buf, err_sz)) return false;

    if (manifest->manifest_file_id[0] == '\0') {
        if (!create_file_metadata(cfg, manifest->user_folder_id, "manifest.json",
                                  "application/json", manifest->manifest_file_id,
                                  sizeof(manifest->manifest_file_id), err_buf, err_sz)) {
            return false;
        }
    }
    if (!is_valid_drive_id(manifest->manifest_file_id)) {
        if (err_buf) snprintf(err_buf, err_sz, "ID de manifest.json inválido.");
        return false;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "version", 1);
    cJSON_AddStringToObject(root, "uid", manifest->uid);
    cJSON_AddStringToObject(root, "console", cfg->console_name);
    cJSON_AddNumberToObject(root, "updated_at", (double)time(NULL));
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < manifest->count; i++) {
        const CloudSaveEntry *e = &manifest->items[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "title_id", e->title_id);
        cJSON_AddStringToObject(o, "title_name", e->title_name);
        cJSON_AddBoolToObject(o, "is_ps5", e->is_ps5);
        cJSON_AddStringToObject(o, "sha256", e->sha256);
        cJSON_AddNumberToObject(o, "size", (double)e->size);
        cJSON_AddNumberToObject(o, "mtime", (double)e->mtime);
        cJSON_AddNumberToObject(o, "uploaded_at", (double)e->uploaded_at);
        cJSON_AddStringToObject(o, "drive_file_id", e->drive_file_id);
        cJSON_AddStringToObject(o, "source_console", e->source_console);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(root, "saves", arr);

    char *json = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json) {
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente ao serializar manifest.json.");
        return false;
    }

    char path[256];
    snprintf(path, sizeof(path), "/upload/drive/v3/files/%s?uploadType=media",
             manifest->manifest_file_id);

    HttpResponse resp;
    bool ok = gdrive_api_request(cfg, "PATCH", path, "application/json",
                                 json, strlen(json), &resp, err_buf, err_sz);
    if (ok && resp.status_code == 404) {
        /* Manifest deleted remotely: recreate and re-upload */
        https_response_free(&resp);
        manifest->manifest_file_id[0] = '\0';
        if (create_file_metadata(cfg, manifest->user_folder_id, "manifest.json",
                                 "application/json", manifest->manifest_file_id,
                                 sizeof(manifest->manifest_file_id), err_buf, err_sz)) {
            snprintf(path, sizeof(path), "/upload/drive/v3/files/%s?uploadType=media",
                     manifest->manifest_file_id);
            ok = gdrive_api_request(cfg, "PATCH", path, "application/json",
                                    json, strlen(json), &resp, err_buf, err_sz);
        } else {
            free(json);
            return false;
        }
    }
    free(json);
    if (!ok) return false;

    bool status_ok = (resp.status_code == 200);
    if (!status_ok && err_buf) {
        snprintf(err_buf, err_sz, "Erro ao atualizar manifest.json no Drive (HTTP %d).", resp.status_code);
    }
    https_response_free(&resp);
    return status_ok;
}

static bool parse_https_url(const char *url, char *host, size_t host_sz, char *path, size_t path_sz) {
    if (!url || strncmp(url, "https://", 8) != 0) return false;
    const char *h = url + 8;
    const char *sl = strchr(h, '/');
    if (!sl) return false;
    size_t hlen = (size_t)(sl - h);
    if (hlen == 0 || hlen >= host_sz) return false;
    memcpy(host, h, hlen);
    host[hlen] = '\0';
    snprintf(path, path_sz, "%s", sl);
    return true;
}

static bool parse_range_end(const char *range_hdr, uint64_t total_size, uint64_t *out_end) {
    if (!range_hdr || !range_hdr[0]) return false;
    const char *dash = strchr(range_hdr, '-');
    if (!dash || !isdigit((unsigned char)dash[1])) return false;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(dash + 1, &end, 10);
    if (errno == ERANGE || end == dash + 1) return false;
    if (total_size > 0 && (uint64_t)v >= total_size) return false;
    *out_end = (uint64_t)v;
    return true;
}

static bool gdrive_upload_resumable(AppConfig *cfg, const char *user_folder_id,
                                    char *file_id, size_t file_id_sz, const char *filename,
                                    const char *zip_path, uint64_t total_size,
                                    ProgressCb cb, void *ud, char *err_buf, size_t err_sz) {
    for (int session_try = 0; session_try < 2; session_try++) {
        char sess_host[128] = {0};
        char sess_path[1024] = {0};
        bool refreshed = false;
        bool recreated = false;
        bool got_session = false;

        for (int attempt = 0; attempt < 3; attempt++) {
            if (!is_valid_drive_id(file_id)) {
                if (err_buf) snprintf(err_buf, err_sz, "ID de arquivo do Drive inválido.");
                return false;
            }
            char init_path[256];
            snprintf(init_path, sizeof(init_path),
                     "/upload/drive/v3/files/%s?uploadType=resumable", file_id);
            char extra[256];
            snprintf(extra, sizeof(extra),
                     "X-Upload-Content-Type: application/zip\r\n"
                     "X-Upload-Content-Length: %llu\r\n",
                     (unsigned long long)total_size);

            HttpResponse resp;
            if (!https_request_with_headers("PATCH", G_API_HOST, init_path, cfg->access_token,
                                            "application/json; charset=UTF-8", extra,
                                            "{}", 2, &resp, err_buf, err_sz)) {
                if (attempt < 2) { sleep((unsigned)(1 << attempt)); continue; }
                return false;
            }
            if (resp.status_code == 200 &&
                parse_https_url(resp.location, sess_host, sizeof(sess_host), sess_path, sizeof(sess_path))) {
                https_response_free(&resp);
                if (!is_allowed_google_upload_host(sess_host)) {
                    if (err_buf) snprintf(err_buf, err_sz, "Host de upload retornado pelo Drive não permitido (%s).", sess_host);
                    return false;
                }
                got_session = true;
                break;
            }
            if (resp.status_code == 401 && !refreshed) {
                https_response_free(&resp);
                refreshed = true;
                if (!gdrive_refresh_token_force(cfg, err_buf, err_sz)) return false;
                attempt--;
                continue;
            }
            if (resp.status_code == 404 && !recreated) {
                https_response_free(&resp);
                recreated = true;
                file_id[0] = '\0';
                if (!create_file_metadata(cfg, user_folder_id, filename, "application/zip",
                                          file_id, file_id_sz, err_buf, err_sz)) {
                    return false;
                }
                continue;
            }
            if (is_retryable_status(resp.status_code) && attempt < 2) {
                https_response_free(&resp);
                sleep((unsigned)(1 << attempt));
                continue;
            }
            if (err_buf) snprintf(err_buf, err_sz, "Erro ao iniciar upload resumível no Drive (HTTP %d).", resp.status_code);
            https_response_free(&resp);
            return false;
        }
        if (!got_session) {
            if (err_buf && !err_buf[0]) snprintf(err_buf, err_sz, "Não foi possível iniciar sessão de upload no Drive.");
            return false;
        }

        uint64_t offset = 0;
        int consecutive_err = 0;
        int auth_retries = 0;
        bool restart_session = false;

        while (offset < total_size) {
            uint64_t slice = total_size - offset;
            if (slice > G_RESUMABLE_CHUNK) slice = G_RESUMABLE_CHUNK;

            HttpResponse resp;
            bool net_ok = https_upload_file_slice("PUT", sess_host, sess_path, cfg->access_token,
                                                  "application/zip", zip_path,
                                                  offset, slice, total_size,
                                                  &resp, cb, ud, err_buf, err_sz);
            if (net_ok) {
                if (resp.status_code == 200 || resp.status_code == 201) {
                    https_response_free(&resp);
                    return true;
                }
                if (resp.status_code == 308) {
                    uint64_t r_end = 0;
                    if (parse_range_end(resp.range, total_size, &r_end) && r_end + 1 > offset) {
                        offset = r_end + 1;
                    } else {
                        offset += slice;
                    }
                    consecutive_err = 0;
                    https_response_free(&resp);
                    continue;
                }
                if (resp.status_code == 401) {
                    https_response_free(&resp);
                    if (++auth_retries > 2) {
                        if (err_buf) snprintf(err_buf, err_sz, "Sessão de upload rejeitada (HTTP 401) após renovação de token.");
                        return false;
                    }
                    if (!gdrive_refresh_token_force(cfg, err_buf, err_sz)) return false;
                    continue;
                }
                if (resp.status_code == 404 || resp.status_code == 410) {
                    https_response_free(&resp);
                    restart_session = true;
                    break;
                }
                if (!is_retryable_status(resp.status_code)) {
                    if (err_buf) snprintf(err_buf, err_sz, "Erro no envio ao Drive (HTTP %d).", resp.status_code);
                    https_response_free(&resp);
                    return false;
                }
                https_response_free(&resp);
            }

            /* Transient network or 5xx/429 error: backoff and query server offset to resume */
            consecutive_err++;
            if (consecutive_err > 5) {
                if (err_buf && !err_buf[0]) {
                    snprintf(err_buf, err_sz, "Upload interrompido após várias falhas de rede.");
                }
                return false;
            }
            sleep((unsigned)(1 << (consecutive_err < 4 ? consecutive_err - 1 : 3)));

            char probe_hdr[128];
            snprintf(probe_hdr, sizeof(probe_hdr), "Content-Range: bytes */%llu\r\n",
                     (unsigned long long)total_size);
            HttpResponse presp;
            if (https_request_with_headers("PUT", sess_host, sess_path, cfg->access_token,
                                           NULL, probe_hdr, NULL, 0, &presp, NULL, 0)) {
                if (presp.status_code == 200 || presp.status_code == 201) {
                    https_response_free(&presp);
                    return true;
                }
                if (presp.status_code == 401) {
                    https_response_free(&presp);
                    if (++auth_retries > 2) {
                        if (err_buf) snprintf(err_buf, err_sz, "Sessão de upload expirada (HTTP 401).");
                        return false;
                    }
                    if (!gdrive_refresh_token_force(cfg, err_buf, err_sz)) return false;
                    continue;
                }
                if (presp.status_code == 308) {
                    uint64_t r_end = 0;
                    if (parse_range_end(presp.range, total_size, &r_end)) {
                        offset = r_end + 1;
                    } else {
                        offset = 0;
                    }
                    https_response_free(&presp);
                    continue;
                }
                if (presp.status_code == 404 || presp.status_code == 410) {
                    https_response_free(&presp);
                    restart_session = true;
                    break;
                }
                https_response_free(&presp);
            }
        }

        if (!restart_session) return false;
    }
    if (err_buf && !err_buf[0]) {
        snprintf(err_buf, err_sz, "Sessão de upload expirou repetidamente no Google Drive.");
    }
    return false;
}

static bool gdrive_upload_save_impl(AppConfig *cfg, const char *user_folder_id,
                                    const char *existing_file_id, bool force_new,
                                    const char *filename, const char *zip_path,
                                    char *out_file_id, size_t out_sz,
                                    ProgressCb cb, void *ud, char *err_buf, size_t err_sz) {
    if (!gdrive_ensure_token(cfg, err_buf, err_sz)) return false;

    struct stat st;
    if (stat(zip_path, &st) != 0) {
        if (err_buf) snprintf(err_buf, err_sz, "Arquivo temporário não encontrado para envio.");
        return false;
    }
    uint64_t total_size = (uint64_t)st.st_size;

    char file_id[128] = {0};
    if (!force_new && existing_file_id && existing_file_id[0]) {
        if (!is_valid_drive_id(existing_file_id)) {
            if (err_buf) snprintf(err_buf, err_sz, "ID de arquivo do Drive inválido.");
            return false;
        }
        snprintf(file_id, sizeof(file_id), "%s", existing_file_id);
    } else if (force_new) {
        if (!create_file_metadata(cfg, user_folder_id, filename, "application/zip",
                                  file_id, sizeof(file_id), err_buf, err_sz)) {
            return false;
        }
    } else {
        if (!find_file_in_folder(cfg, user_folder_id, filename, NULL,
                                 file_id, sizeof(file_id), err_buf, err_sz)) {
            return false;
        }
        if (file_id[0] == '\0') {
            if (!create_file_metadata(cfg, user_folder_id, filename, "application/zip",
                                      file_id, sizeof(file_id), err_buf, err_sz)) {
                return false;
            }
        }
    }

    if (total_size > G_RESUMABLE_THRESHOLD) {
        if (!gdrive_upload_resumable(cfg, user_folder_id, file_id, sizeof(file_id),
                                     filename, zip_path, total_size, cb, ud, err_buf, err_sz)) {
            return false;
        }
        if (out_file_id) snprintf(out_file_id, out_sz, "%s", file_id);
        return true;
    }

    bool refreshed = false;
    bool recreated = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!is_valid_drive_id(file_id)) {
            if (err_buf) snprintf(err_buf, err_sz, "ID de arquivo do Drive inválido.");
            return false;
        }
        char path[256];
        snprintf(path, sizeof(path), "/upload/drive/v3/files/%s?uploadType=media", file_id);

        HttpResponse resp;
        if (!https_upload_file("PATCH", G_API_HOST, path, cfg->access_token,
                               "application/zip", zip_path, &resp, cb, ud, err_buf, err_sz)) {
            if (attempt < 2) {
                sleep((unsigned)(1 << attempt));
                continue;
            }
            return false;
        }

        if (resp.status_code == 200) {
            https_response_free(&resp);
            if (out_file_id) snprintf(out_file_id, out_sz, "%s", file_id);
            return true;
        }
        if (resp.status_code == 401 && !refreshed) {
            https_response_free(&resp);
            refreshed = true;
            if (!gdrive_refresh_token_force(cfg, err_buf, err_sz)) return false;
            attempt--;
            continue;
        }
        if (resp.status_code == 404 && !recreated) {
            https_response_free(&resp);
            recreated = true;
            file_id[0] = '\0';
            if (!create_file_metadata(cfg, user_folder_id, filename, "application/zip",
                                      file_id, sizeof(file_id), err_buf, err_sz)) {
                return false;
            }
            continue;
        }
        if (is_retryable_status(resp.status_code) && attempt < 2) {
            https_response_free(&resp);
            sleep((unsigned)(1 << attempt));
            continue;
        }

        if (err_buf) snprintf(err_buf, err_sz, "Erro ao enviar save para o Drive (HTTP %d).", resp.status_code);
        https_response_free(&resp);
        return false;
    }
    return false;
}

bool gdrive_upload_save(AppConfig *cfg, const char *user_folder_id,
                        const char *existing_file_id, const char *filename,
                        const char *zip_path, char *out_file_id, size_t out_sz,
                        ProgressCb cb, void *ud, char *err_buf, size_t err_sz) {
    return gdrive_upload_save_impl(cfg, user_folder_id, existing_file_id, false,
                                   filename, zip_path, out_file_id, out_sz,
                                   cb, ud, err_buf, err_sz);
}

bool gdrive_upload_save_new(AppConfig *cfg, const char *user_folder_id,
                            const char *filename, const char *zip_path,
                            char *out_file_id, size_t out_sz,
                            ProgressCb cb, void *ud, char *err_buf, size_t err_sz) {
    return gdrive_upload_save_impl(cfg, user_folder_id, NULL, true,
                                   filename, zip_path, out_file_id, out_sz,
                                   cb, ud, err_buf, err_sz);
}

bool gdrive_delete_file(AppConfig *cfg, const char *file_id,
                        char *err_buf, size_t err_sz) {
    if (!is_valid_drive_id(file_id)) return false;
    if (!gdrive_ensure_token(cfg, err_buf, err_sz)) return false;
    char path[256];
    snprintf(path, sizeof(path), "/drive/v3/files/%s", file_id);
    HttpResponse resp;
    if (!gdrive_api_request(cfg, "DELETE", path, NULL, NULL, 0, &resp, err_buf, err_sz)) {
        return false;
    }
    bool ok = (resp.status_code == 200 || resp.status_code == 204 || resp.status_code == 404);
    https_response_free(&resp);
    return ok;
}

bool gdrive_download_save(AppConfig *cfg, const char *file_id, const char *dst_zip,
                          ProgressCb cb, void *ud, char *err_buf, size_t err_sz) {
    if (!is_valid_drive_id(file_id)) {
        if (err_buf) snprintf(err_buf, err_sz, "ID de arquivo do Drive inválido.");
        return false;
    }
    if (!gdrive_ensure_token(cfg, err_buf, err_sz)) return false;

    char path[256];
    snprintf(path, sizeof(path), "/drive/v3/files/%s?alt=media", file_id);

    bool refreshed = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        int status = 0;
        if (https_download_file(G_API_HOST, path, cfg->access_token, dst_zip,
                                &status, cb, ud, err_buf, err_sz)) {
            return true;
        }
        if (status == 401 && !refreshed) {
            refreshed = true;
            if (!gdrive_refresh_token_force(cfg, err_buf, err_sz)) return false;
            attempt--;
            continue;
        }
        if ((status == 0 || is_retryable_status(status)) && attempt < 2) {
            sleep((unsigned)(1 << attempt));
            continue;
        }
        return false;
    }
    return false;
}
