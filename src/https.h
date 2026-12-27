#ifndef SAVEMYSAVE_HTTPS_H
#define SAVEMYSAVE_HTTPS_H

#include "saves.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int status_code;
    char *body;
    size_t body_len;
    char location[1024];
    char range[128];
} HttpResponse;

void https_response_free(HttpResponse *resp);

bool https_request(const char *method,
                   const char *host,
                   const char *path,
                   const char *auth_bearer,
                   const char *content_type,
                   const void *req_body,
                   size_t req_body_len,
                   HttpResponse *resp,
                   char *err_buf, size_t err_sz);

bool https_request_with_headers(const char *method,
                                const char *host,
                                const char *path,
                                const char *auth_bearer,
                                const char *content_type,
                                const char *extra_headers,
                                const void *req_body,
                                size_t req_body_len,
                                HttpResponse *resp,
                                char *err_buf, size_t err_sz);

bool https_upload_file(const char *method,
                       const char *host,
                       const char *path,
                       const char *auth_bearer,
                       const char *content_type,
                       const char *file_path,
                       HttpResponse *resp,
                       ProgressCb cb, void *ud,
                       char *err_buf, size_t err_sz);

bool https_upload_file_slice(const char *method,
                             const char *host,
                             const char *path,
                             const char *auth_bearer,
                             const char *content_type,
                             const char *file_path,
                             uint64_t offset,
                             uint64_t slice_len,
                             uint64_t total_size,
                             HttpResponse *resp,
                             ProgressCb cb, void *ud,
                             char *err_buf, size_t err_sz);

bool https_download_file(const char *host,
                         const char *path,
                         const char *auth_bearer,
                         const char *dst_path,
                         int *out_status,
                         ProgressCb cb, void *ud,
                         char *err_buf, size_t err_sz);

bool https_download_file_limited(const char *host,
                                 const char *path,
                                 const char *auth_bearer,
                                 const char *dst_path,
                                 uint64_t max_bytes,
                                 int *out_status,
                                 ProgressCb cb, void *ud,
                                 char *err_buf, size_t err_sz);

typedef bool (*HostAllowCb)(const char *host);

bool https_download_url_follow(const char *url,
                               uint64_t max_bytes,
                               HostAllowCb host_allow,
                               const char *dst_path,
                               ProgressCb cb, void *ud,
                               char *err_buf, size_t err_sz);

void url_encode(const char *src, char *dst, size_t dst_sz);

#endif
