#include "meta_cache.h"
#include "https.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define SMS_MAX_ICON_BYTES (2 * 1024 * 1024)

static void html_decode(const char *src, char *dst, size_t dst_sz) {
    size_t w = 0;
    for (size_t i = 0; src[i] && w + 4 < dst_sz; ) {
        if (src[i] == '&') {
            if (strncmp(src + i, "&amp;", 5) == 0) { dst[w++] = '&'; i += 5; continue; }
            if (strncmp(src + i, "&quot;", 6) == 0) { dst[w++] = '"'; i += 6; continue; }
            if (strncmp(src + i, "&#039;", 6) == 0 || strncmp(src + i, "&#39;", 5) == 0) {
                dst[w++] = '\''; i += (src[i + 2] == '0' ? 6 : 5); continue;
            }
            if (strncmp(src + i, "&apos;", 6) == 0) { dst[w++] = '\''; i += 6; continue; }
            if (strncmp(src + i, "&reg;", 5) == 0) {
                dst[w++] = (char)0xC2; dst[w++] = (char)0xAE; i += 5; continue;
            }
            if (strncmp(src + i, "&trade;", 7) == 0) {
                dst[w++] = (char)0xE2; dst[w++] = (char)0x84; dst[w++] = (char)0xA2; i += 7; continue;
            }
        }
        dst[w++] = src[i++];
    }
    dst[w] = '\0';
}

bool meta_cache_read_title(const char *title_id, char *out, size_t out_sz) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s.txt", SMS_CACHE_DIR, title_id);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(out, 1, out_sz - 1, f);
    fclose(f);
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return n > 0;
}

bool meta_cache_has_icon(const char *title_id) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s.img", SMS_CACHE_DIR, title_id);
    struct stat st;
    return (stat(path, &st) == 0 && st.st_size > 64);
}

static bool extract_meta_content(const char *html, const char *attr_match,
                                 char *out, size_t out_sz) {
    const char *p = strstr(html, attr_match);
    if (!p) return false;
    const char *c = strstr(p, "content=");
    if (!c) return false;
    c += 8;
    char quote = (*c == '"' || *c == '\'') ? *c++ : '"';
    const char *end = strchr(c, quote);
    if (!end) return false;
    size_t len = (size_t)(end - c);
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, c, len);
    out[len] = '\0';
    return len > 0;
}

static bool parse_https_url(const char *url, char *host, size_t host_sz,
                            char *path, size_t path_sz) {
    const char *p = NULL;
    if (strncmp(url, "https://", 8) == 0) p = url + 8;
    else if (strncmp(url, "http://", 7) == 0) p = url + 7;
    else return false;

    const char *slash = strchr(p, '/');
    if (!slash) return false;
    size_t hlen = (size_t)(slash - p);
    if (hlen == 0 || hlen >= host_sz) return false;
    memcpy(host, p, hlen);
    host[hlen] = '\0';
    snprintf(path, path_sz, "%s", slash);
    return true;
}

static bool is_allowed_icon_host(const char *host) {
    return strcmp(host, "prosperopatches.com") == 0 ||
           strcmp(host, "cdn.prosperopatches.com") == 0 ||
           strcmp(host, "orbispatches.com") == 0 ||
           strcmp(host, "cdn.orbispatches.com") == 0;
}

bool meta_cache_fetch_online(const char *title_id, bool is_ps5, char *out_title, size_t out_sz) {
    mkdir(SMS_CACHE_DIR, 0700);

    char miss_path[256];
    snprintf(miss_path, sizeof(miss_path), "%s/%s.miss", SMS_CACHE_DIR, title_id);
    struct stat mst;
    if (stat(miss_path, &mst) == 0) {
        return false;
    }

    const char *host = is_ps5 ? "prosperopatches.com" : "orbispatches.com";
    char req_path[64];
    snprintf(req_path, sizeof(req_path), "/%s", title_id);

    HttpResponse resp;
    char err[128] = {0};
    if (!https_request("GET", host, req_path, NULL, NULL, NULL, 0, &resp, err, sizeof(err))) {
        return false;
    }

    int status_code = resp.status_code;
    if (status_code != 200 || !resp.body) {
        https_response_free(&resp);
        if (status_code == 404) {
            FILE *mf = fopen(miss_path, "wb");
            if (mf) fclose(mf);
        }
        return false;
    }

    bool updated = false;
    char raw_title[256] = {0};
    if (extract_meta_content(resp.body, "property=\"og:title\"", raw_title, sizeof(raw_title)) ||
        extract_meta_content(resp.body, "property='og:title'", raw_title, sizeof(raw_title))) {
        char decoded[256];
        html_decode(raw_title, decoded, sizeof(decoded));
        /* Strip "PPSA24662: " prefix if present */
        const char *clean = decoded;
        size_t tid_len = strlen(title_id);
        if (strncmp(clean, title_id, tid_len) == 0 && clean[tid_len] == ':') {
            clean += tid_len + 1;
            while (*clean == ' ') clean++;
        }
        if (clean[0] != '\0' && strcmp(clean, "PROSPEROPatches") != 0 &&
            strcmp(clean, "ORBISPatches") != 0) {
            char tpath[256];
            snprintf(tpath, sizeof(tpath), "%s/%s.txt", SMS_CACHE_DIR, title_id);
            FILE *tf = fopen(tpath, "wb");
            if (tf) {
                fwrite(clean, 1, strlen(clean), tf);
                fclose(tf);
            }
            if (out_title && out_sz > 0) {
                snprintf(out_title, out_sz, "%s", clean);
            }
            updated = true;
        }
    }

    if (!meta_cache_has_icon(title_id)) {
        char img_url[512] = {0};
        if (extract_meta_content(resp.body, "name=\"twitter:image\"", img_url, sizeof(img_url)) ||
            extract_meta_content(resp.body, "property=\"og:image\"", img_url, sizeof(img_url))) {
            char ihost[128], ipath[384];
            if (parse_https_url(img_url, ihost, sizeof(ihost), ipath, sizeof(ipath)) &&
                is_allowed_icon_host(ihost)) {
                char ip_dst[256];
                snprintf(ip_dst, sizeof(ip_dst), "%s/%s.img", SMS_CACHE_DIR, title_id);
                int st = 0;
                if (https_download_file_limited(ihost, ipath, NULL, ip_dst, SMS_MAX_ICON_BYTES,
                                                &st, NULL, NULL, err, sizeof(err)) && st == 200) {
                    updated = true;
                } else {
                    remove(ip_dst);
                }
            }
        }
    }

    https_response_free(&resp);
    if (!updated) {
        FILE *mf = fopen(miss_path, "wb");
        if (mf) fclose(mf);
    }
    return updated;
}
