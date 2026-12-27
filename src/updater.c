#include "updater.h"
#include "cJSON.h"
#include "config.h"
#include "https.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <mbedtls/sha256.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define SMS_MAX_ELF_BYTES (16ULL * 1024 * 1024)
#define SMS_MIN_ELF_BYTES (64ULL * 1024)
#define SMS_UPD_IO_BUF    32768

static bool is_allowed_update_host(const char *host) {
    if (!host || !host[0]) return false;
    return strcmp(host, "github.com") == 0 ||
           strcmp(host, "raw.githubusercontent.com") == 0 ||
           strcmp(host, "objects.githubusercontent.com") == 0 ||
           strcmp(host, "release-assets.githubusercontent.com") == 0;
}

static void parse_semver(const char *s, int *maj, int *min, int *pat) {
    *maj = 0;
    *min = 0;
    *pat = 0;
    if (!s) return;
    while (*s == 'v' || *s == 'V' || *s == ' ') s++;
    sscanf(s, "%d.%d.%d", maj, min, pat);
}

static int compare_semver(const char *a, const char *b) {
    int am, an, ap, bm, bn, bp;
    parse_semver(a, &am, &an, &ap);
    parse_semver(b, &bm, &bn, &bp);
    if (am != bm) return am > bm ? 1 : -1;
    if (an != bn) return an > bn ? 1 : -1;
    if (ap != bp) return ap > bp ? 1 : -1;
    return 0;
}

static bool is_hex64(const char *s) {
    if (!s || strlen(s) != 64) return false;
    for (int i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static bool check_from_catalog(UpdateInfo *out, char *err_buf, size_t err_sz) {
    char path[256];
    snprintf(path, sizeof(path), "/%s/%s/main/pldmgr/payloads_v2.json?t=%lld",
             SMS_UPDATE_REPO_OWNER, SMS_UPDATE_REPO_NAME, (long long)time(NULL));

    HttpResponse resp;
    if (!https_request("GET", "raw.githubusercontent.com", path, NULL, NULL,
                       NULL, 0, &resp, err_buf, err_sz)) {
        return false;
    }
    if (resp.status_code != 200) {
        https_response_free(&resp);
        return false;
    }

    cJSON *root = cJSON_Parse(resp.body);
    https_response_free(&resp);
    if (!root) return false;

    bool found = false;
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "payloads");
    if (cJSON_IsArray(arr) && cJSON_GetArraySize(arr) > 0) {
        const cJSON *item = cJSON_GetArrayItem(arr, 0);
        int n = cJSON_GetArraySize(arr);
        for (int i = 0; i < n; i++) {
            const cJSON *cand = cJSON_GetArrayItem(arr, i);
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(cand, "id");
            if (cJSON_IsString(id) && id->valuestring &&
                strcmp(id->valuestring, "save-my-saves") == 0) {
                item = cand;
                break;
            }
        }
        const cJSON *ver = cJSON_GetObjectItemCaseSensitive(item, "version");
        const cJSON *url = cJSON_GetObjectItemCaseSensitive(item, "url");
        const cJSON *sha = cJSON_GetObjectItemCaseSensitive(item, "checksum");
        if (cJSON_IsString(ver) && ver->valuestring && ver->valuestring[0] &&
            cJSON_IsString(url) && url->valuestring && url->valuestring[0]) {
            snprintf(out->latest_version, sizeof(out->latest_version), "%s", ver->valuestring);
            snprintf(out->download_url, sizeof(out->download_url), "%s", url->valuestring);
            if (cJSON_IsString(sha) && sha->valuestring && is_hex64(sha->valuestring)) {
                snprintf(out->sha256, sizeof(out->sha256), "%s", sha->valuestring);
            }
            out->available = (compare_semver(out->latest_version, SMS_VERSION) > 0);
            found = true;
        }
    }

    cJSON_Delete(root);
    return found;
}

static bool check_from_github_release(UpdateInfo *out, char *err_buf, size_t err_sz) {
    char path[256];
    snprintf(path, sizeof(path), "/repos/%s/%s/releases/latest",
             SMS_UPDATE_REPO_OWNER, SMS_UPDATE_REPO_NAME);

    HttpResponse resp;
    if (!https_request("GET", "api.github.com", path, NULL, NULL,
                       NULL, 0, &resp, err_buf, err_sz)) {
        return false;
    }
    if (resp.status_code != 200) {
        if (err_buf && !err_buf[0]) {
            snprintf(err_buf, err_sz, "Nenhuma release publicada encontrada (HTTP %d).", resp.status_code);
        }
        https_response_free(&resp);
        return false;
    }

    cJSON *root = cJSON_Parse(resp.body);
    https_response_free(&resp);
    if (!root) return false;

    bool found = false;
    const cJSON *tag = cJSON_GetObjectItemCaseSensitive(root, "tag_name");
    const cJSON *assets = cJSON_GetObjectItemCaseSensitive(root, "assets");
    if (cJSON_IsString(tag) && tag->valuestring && tag->valuestring[0] && cJSON_IsArray(assets)) {
        int n = cJSON_GetArraySize(assets);
        for (int i = 0; i < n; i++) {
            const cJSON *a = cJSON_GetArrayItem(assets, i);
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(a, "name");
            const cJSON *dl = cJSON_GetObjectItemCaseSensitive(a, "browser_download_url");
            if (cJSON_IsString(name) && name->valuestring &&
                cJSON_IsString(dl) && dl->valuestring &&
                strstr(name->valuestring, ".elf") != NULL &&
                strstr(name->valuestring, "install-tile") == NULL) {
                snprintf(out->latest_version, sizeof(out->latest_version), "%s", tag->valuestring);
                snprintf(out->download_url, sizeof(out->download_url), "%s", dl->valuestring);
                out->available = (compare_semver(out->latest_version, SMS_VERSION) > 0);
                found = true;
                break;
            }
        }
    }

    cJSON_Delete(root);
    return found;
}

bool updater_check(UpdateInfo *out, char *err_buf, size_t err_sz) {
    memset(out, 0, sizeof(*out));
    if (check_from_catalog(out, err_buf, err_sz)) {
        return true;
    }
    if (err_buf) err_buf[0] = '\0';
    return check_from_github_release(out, err_buf, err_sz);
}

static bool compute_file_sha256(const char *path, char out_hex[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;

    unsigned char *buf = (unsigned char *)malloc(SMS_UPD_IO_BUF);
    if (!buf) {
        fclose(f);
        return false;
    }

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);

    size_t n;
    while ((n = fread(buf, 1, SMS_UPD_IO_BUF, f)) > 0) {
        mbedtls_sha256_update(&ctx, buf, n);
    }
    bool ferr = ferror(f) != 0;
    free(buf);
    fclose(f);
    if (ferr) {
        mbedtls_sha256_free(&ctx);
        return false;
    }

    unsigned char digest[32];
    mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2]     = hex[digest[i] >> 4];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out_hex[64] = '\0';
    return true;
}

static bool copy_file_bytes(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return false;
    }
    unsigned char *buf = (unsigned char *)malloc(SMS_UPD_IO_BUF);
    if (!buf) {
        fclose(out);
        fclose(in);
        remove(dst);
        return false;
    }
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, SMS_UPD_IO_BUF, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            ok = false;
            break;
        }
    }
    if (ferror(in)) ok = false;
    if (ok && fflush(out) != 0) ok = false;
    if (ok && fsync(fileno(out)) != 0) ok = false;
    if (fclose(out) != 0) ok = false;
    fclose(in);
    free(buf);
    if (!ok) remove(dst);
    return ok;
}

static bool trigger_local_elfldr(const char *elf_path) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;

    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(9021);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    FILE *f = fopen(elf_path, "rb");
    if (!f) {
        close(fd);
        return false;
    }

    unsigned char *buf = (unsigned char *)malloc(SMS_UPD_IO_BUF);
    if (!buf) {
        fclose(f);
        close(fd);
        return false;
    }
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, SMS_UPD_IO_BUF, f)) > 0) {
        size_t sent = 0;
        while (sent < n) {
            ssize_t w = send(fd, buf + sent, n - sent, 0);
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            if (w == 0) {
                ok = false;
                break;
            }
            sent += (size_t)w;
        }
        if (!ok) break;
    }
    if (ferror(f)) ok = false;
    free(buf);
    fclose(f);
    shutdown(fd, SHUT_WR);
    close(fd);
    return ok;
}

static void write_pldmgr_meta(const char *version) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON_AddStringToObject(root, "filename", "Save-My-Saves.elf");
    cJSON_AddStringToObject(root, "name", "Save My Saves");
    cJSON_AddStringToObject(root, "version", version && version[0] ? version : "v" SMS_VERSION);
    cJSON_AddStringToObject(root, "category", "Files & Saves");
    cJSON_AddStringToObject(root, "description", "Sync PS5 & PS4 saves with Google Drive");
    cJSON_AddStringToObject(root, "origin_detail", "local:save-my-saves");
    cJSON_AddNumberToObject(root, "schema", 2);
    cJSON_AddStringToObject(root, "kind", "local");
    cJSON_AddStringToObject(root, "origin", "self_update");

    char *out = cJSON_Print(root);
    cJSON_Delete(root);
    if (!out) return;

    char meta_path[256];
    snprintf(meta_path, sizeof(meta_path), "%s/meta.json", SMS_ELF_INSTALL_DIR);
    FILE *f = fopen(meta_path, "wb");
    if (f) {
        fwrite(out, 1, strlen(out), f);
        fclose(f);
    }
    free(out);
}

bool updater_apply(const UpdateInfo *info, bool *out_restarted,
                   ProgressCb cb, void *ud,
                   char *err_buf, size_t err_sz) {
    if (out_restarted) *out_restarted = false;
    if (!info || !info->download_url[0]) {
        if (err_buf) snprintf(err_buf, err_sz, "URL de atualização ausente.");
        return false;
    }
    if (!is_hex64(info->sha256)) {
        if (err_buf) snprintf(err_buf, err_sz, "Checksum SHA-256 ausente ou inválido; atualização recusada por segurança.");
        return false;
    }

    char tmp_path[256];
    snprintf(tmp_path, sizeof(tmp_path), "%s/Save-My-Saves.elf.new", SMS_TMP_DIR);
    remove(tmp_path);

    if (cb) cb("Baixando atualização...", 0, 0, ud);
    if (!https_download_url_follow(info->download_url, SMS_MAX_ELF_BYTES,
                                   is_allowed_update_host, tmp_path,
                                   cb, ud, err_buf, err_sz)) {
        remove(tmp_path);
        return false;
    }

    struct stat st;
    if (stat(tmp_path, &st) != 0 || (uint64_t)st.st_size < SMS_MIN_ELF_BYTES) {
        remove(tmp_path);
        if (err_buf) snprintf(err_buf, err_sz, "Arquivo de atualização inválido ou incompleto.");
        return false;
    }

    /* Validate ELF magic bytes */
    FILE *f = fopen(tmp_path, "rb");
    unsigned char magic[4] = {0};
    bool magic_ok = (f && fread(magic, 1, 4, f) == 4 &&
                     magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F');
    if (f) fclose(f);
    if (!magic_ok) {
        remove(tmp_path);
        if (err_buf) snprintf(err_buf, err_sz, "Arquivo baixado não é um ELF válido.");
        return false;
    }

    if (cb) cb("Instalando atualização...", 0, 0, ud);
    mkdir("/data/pldmgr", 0755);
    mkdir("/data/pldmgr/payloads", 0755);
    mkdir("/data/pldmgr/payloads/local", 0755);
    mkdir(SMS_ELF_INSTALL_DIR, 0755);

    char stage_dst[256];
    char bak_dst[256];
    snprintf(stage_dst, sizeof(stage_dst), "%s/Save-My-Saves.elf.stage", SMS_ELF_INSTALL_DIR);
    snprintf(bak_dst,   sizeof(bak_dst),   "%s/Save-My-Saves.elf.bak",   SMS_ELF_INSTALL_DIR);

    if (!copy_file_bytes(tmp_path, stage_dst)) {
        remove(tmp_path);
        if (err_buf) snprintf(err_buf, err_sz, "Falha ao gravar atualização em disco.");
        return false;
    }
    remove(tmp_path);
    chmod(stage_dst, 0755);

    /* Verify mandatory SHA-256 on staged binary right before atomic rename (avoids TOCTOU) */
    if (cb) cb("Verificando integridade (SHA-256)...", 0, 0, ud);
    char actual[65] = {0};
    if (!compute_file_sha256(stage_dst, actual) || strcasecmp(actual, info->sha256) != 0) {
        remove(stage_dst);
        if (err_buf) snprintf(err_buf, err_sz, "Falha na verificação SHA-256 da atualização.");
        return false;
    }

    struct stat cur_st;
    bool had_old = (stat(SMS_ELF_INSTALL_PATH, &cur_st) == 0);
    if (had_old) {
        remove(bak_dst);
        rename(SMS_ELF_INSTALL_PATH, bak_dst);
    }

    if (rename(stage_dst, SMS_ELF_INSTALL_PATH) != 0) {
        if (had_old) rename(bak_dst, SMS_ELF_INSTALL_PATH);
        remove(stage_dst);
        if (err_buf) snprintf(err_buf, err_sz, "Falha ao substituir o binário instalado.");
        return false;
    }

    write_pldmgr_meta(info->latest_version);

    /* Try live reload via local PS5 ELF loader (127.0.0.1:9021); fallback is next boot */
    bool restarted = trigger_local_elfldr(SMS_ELF_INSTALL_PATH);
    if (out_restarted) *out_restarted = restarted;
    return true;
}
