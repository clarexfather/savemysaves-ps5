#include "https.h"
#include "ca_bundle.h"
#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define SMS_MAX_HTTP_RESP_BYTES (4 * 1024 * 1024)
#define SMS_IO_BUF_BYTES        (128 * 1024)
#define SMS_CB_THROTTLE_MS      200
#define SMS_TCP_CONNECT_TIMEOUT 15
#define SMS_TLS_IO_TIMEOUT_MS   30000ULL

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void tune_socket_buffers(int fd) {
    if (fd < 0) return;
    int nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

    struct timeval snd_tv;
    snd_tv.tv_sec = 30;
    snd_tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

    static const int sizes[] = { 2 * 1024 * 1024, 1024 * 1024, 512 * 1024, 256 * 1024 };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        int sz = sizes[i];
        if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) == 0) break;
    }
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        int sz = sizes[i];
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz)) == 0) break;
    }
}

typedef struct {
    mbedtls_net_context net;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    bool handshake_done;
} TlsConn;

static pthread_once_t g_ca_once = PTHREAD_ONCE_INIT;
static mbedtls_x509_crt g_ca_chain;
static bool g_ca_loaded = false;

static void init_ca_chain_once(void) {
    mbedtls_x509_crt_init(&g_ca_chain);
    int rc = mbedtls_x509_crt_parse(&g_ca_chain, SMS_CA_BUNDLE_PEM, sizeof(SMS_CA_BUNDLE_PEM));
    /* Ensure at least one valid root certificate was loaded into the chain */
    g_ca_loaded = (rc == 0) || (rc > 0 && g_ca_chain.raw.len > 0);
}

static bool is_valid_hostname(const char *s) {
    if (!s || !s[0]) return false;
    size_t len = 0;
    for (const char *p = s; *p; p++, len++) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '.' || c == '-')) return false;
        if (c == '.' && p[1] == '.') return false;
    }
    if (len == 0 || len > 253) return false;
    if (s[0] == '.' || s[0] == '-' || s[len - 1] == '.' || s[len - 1] == '-') return false;
    return true;
}

static bool is_valid_http_token(const char *s) {
    if (!s || !s[0]) return false;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c >= 0x7f) return false;
    }
    return true;
}

static bool is_valid_http_path(const char *s) {
    if (!s || s[0] != '/') return false;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c >= 0x7f) return false;
    }
    return true;
}

static bool is_safe_header_val(const char *s) {
    if (!s || !s[0]) return true;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\r' || c == '\n' || (c < 0x20 && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

static int tcp_connect_timeout(const char *host, const char *port, int timeout_sec, int *out_fd) {
    *out_fd = -1;
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) {
        return MBEDTLS_ERR_NET_UNKNOWN_HOST;
    }

    int last_rc = MBEDTLS_ERR_NET_CONNECT_FAILED;
    for (struct addrinfo *cur = res; cur; cur = cur->ai_next) {
        int fd = socket(cur->ai_family, cur->ai_socktype, cur->ai_protocol);
        if (fd < 0) continue;

        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

        int rc = connect(fd, cur->ai_addr, cur->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
            struct timeval tv;
            tv.tv_sec = timeout_sec;
            tv.tv_usec = 0;
            int sel = select(fd + 1, NULL, &wfds, NULL, &tv);
            if (sel > 0) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                    rc = 0;
                } else {
                    last_rc = MBEDTLS_ERR_NET_CONNECT_FAILED;
                }
            } else if (sel == 0) {
                last_rc = MBEDTLS_ERR_SSL_TIMEOUT;
            }
        }

        if (rc == 0) {
            if (flags >= 0) fcntl(fd, F_SETFL, flags);
            *out_fd = fd;
            freeaddrinfo(res);
            return 0;
        }
        close(fd);
    }

    freeaddrinfo(res);
    return last_rc;
}

static int ps5_entropy_source(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    arc4random_buf(output, len);
    *olen = len;
    return 0;
}

static void tls_set_err(char *err_buf, size_t err_sz, const char *ctx, int rc) {
    if (!err_buf || err_sz == 0) return;
    if (rc == MBEDTLS_ERR_NET_UNKNOWN_HOST) {
        snprintf(err_buf, err_sz, "Não foi possível resolver o servidor (verifique a internet/DNS).");
    } else if (rc == MBEDTLS_ERR_NET_CONNECT_FAILED) {
        snprintf(err_buf, err_sz, "Falha ao conectar ao servidor (verifique a conexão de rede).");
    } else if (rc == MBEDTLS_ERR_SSL_TIMEOUT) {
        snprintf(err_buf, err_sz, "Tempo esgotado na comunicação com o servidor.");
    } else if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
        snprintf(err_buf, err_sz, "Certificado TLS do servidor inválido ou relógio do PS5 incorreto.");
    } else {
        char mbuf[128];
        mbedtls_strerror(rc, mbuf, sizeof(mbuf));
        snprintf(err_buf, err_sz, "Erro de comunicação (%s: %s / -0x%04x).",
                 ctx, mbuf, (unsigned)(-rc));
    }
}

static bool buf_appendf(char *buf, size_t cap, size_t *pos, const char *fmt, ...) {
    if (*pos >= cap) return false;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *pos) return false;
    *pos += (size_t)n;
    return true;
}

static bool tls_connect(TlsConn *c, const char *host, char *err_buf, size_t err_sz) {
    memset(c, 0, sizeof(*c));
    mbedtls_net_init(&c->net);
    mbedtls_ssl_init(&c->ssl);
    mbedtls_ssl_config_init(&c->conf);
    mbedtls_entropy_init(&c->entropy);
    mbedtls_ctr_drbg_init(&c->drbg);

    pthread_once(&g_ca_once, init_ca_chain_once);
    if (!g_ca_loaded) {
        if (err_buf) snprintf(err_buf, err_sz, "Falha ao carregar certificados raiz TLS.");
        return false;
    }

    mbedtls_entropy_add_source(&c->entropy, ps5_entropy_source, NULL, 32,
                               MBEDTLS_ENTROPY_SOURCE_STRONG);

    const char *pers = "savemysave-ps5";
    int rc = mbedtls_ctr_drbg_seed(&c->drbg, mbedtls_entropy_func, &c->entropy,
                                   (const unsigned char *)pers, strlen(pers));
    if (rc != 0) {
        tls_set_err(err_buf, err_sz, "drbg_seed", rc);
        return false;
    }

    int sock_fd = -1;
    rc = tcp_connect_timeout(host, "443", SMS_TCP_CONNECT_TIMEOUT, &sock_fd);
    if (rc != 0 || sock_fd < 0) {
        tls_set_err(err_buf, err_sz, "connect", rc != 0 ? rc : MBEDTLS_ERR_NET_CONNECT_FAILED);
        return false;
    }
    c->net.fd = sock_fd;
    tune_socket_buffers(c->net.fd);

    rc = mbedtls_ssl_config_defaults(&c->conf, MBEDTLS_SSL_IS_CLIENT,
                                     MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) {
        tls_set_err(err_buf, err_sz, "ssl_defaults", rc);
        return false;
    }

    mbedtls_ssl_conf_ca_chain(&c->conf, &g_ca_chain, NULL);
    mbedtls_ssl_conf_authmode(&c->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_rng(&c->conf, mbedtls_ctr_drbg_random, &c->drbg);
    mbedtls_ssl_conf_read_timeout(&c->conf, 30000);

    rc = mbedtls_ssl_setup(&c->ssl, &c->conf);
    if (rc != 0) {
        tls_set_err(err_buf, err_sz, "ssl_setup", rc);
        return false;
    }

    rc = mbedtls_ssl_set_hostname(&c->ssl, host);
    if (rc != 0) {
        tls_set_err(err_buf, err_sz, "ssl_sni", rc);
        return false;
    }

    mbedtls_ssl_set_bio(&c->ssl, &c->net, mbedtls_net_send, mbedtls_net_recv,
                        mbedtls_net_recv_timeout);

    uint64_t hs_start = monotonic_ms();
    while ((rc = mbedtls_ssl_handshake(&c->ssl)) != 0) {
        if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
            tls_set_err(err_buf, err_sz, "tls_handshake", rc);
            return false;
        }
        if (monotonic_ms() - hs_start >= SMS_TLS_IO_TIMEOUT_MS) {
            tls_set_err(err_buf, err_sz, "tls_handshake", MBEDTLS_ERR_SSL_TIMEOUT);
            return false;
        }
    }

    c->handshake_done = true;
    return true;
}

static void tls_close(TlsConn *c) {
    if (c->handshake_done) {
        mbedtls_ssl_close_notify(&c->ssl);
    }
    mbedtls_net_free(&c->net);
    mbedtls_ssl_free(&c->ssl);
    mbedtls_ssl_config_free(&c->conf);
    mbedtls_ctr_drbg_free(&c->drbg);
    mbedtls_entropy_free(&c->entropy);
}

static bool tls_write_all(TlsConn *c, const void *buf, size_t len, char *err_buf, size_t err_sz) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    uint64_t last_progress = monotonic_ms();
    while (sent < len) {
        int rc = mbedtls_ssl_write(&c->ssl, p + sent, len - sent);
        if (rc > 0) {
            sent += (size_t)rc;
            last_progress = monotonic_ms();
        } else if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (monotonic_ms() - last_progress >= SMS_TLS_IO_TIMEOUT_MS) {
                tls_set_err(err_buf, err_sz, "ssl_write", MBEDTLS_ERR_SSL_TIMEOUT);
                return false;
            }
            continue;
        } else {
            tls_set_err(err_buf, err_sz, "ssl_write", rc);
            return false;
        }
    }
    return true;
}

static int tls_read_some(TlsConn *c, unsigned char *buf, size_t cap) {
    for (;;) {
        int rc = mbedtls_ssl_read(&c->ssl, buf, cap);
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            return 0;
        }
        return rc;
    }
}

void https_response_free(HttpResponse *resp) {
    if (!resp) return;
    free(resp->body);
    resp->body = NULL;
    resp->body_len = 0;
    resp->status_code = 0;
    resp->location[0] = '\0';
    resp->range[0] = '\0';
}

static void extract_header_value(const char *hdrs, const char *name, char *out, size_t out_sz) {
    out[0] = '\0';
    size_t nlen = strlen(name);
    const char *p = hdrs;
    while (p && *p) {
        const char *eol = strstr(p, "\r\n");
        size_t line_len = eol ? (size_t)(eol - p) : strlen(p);
        if (line_len > nlen && p[nlen] == ':') {
            size_t i = 0;
            while (i < nlen && tolower((unsigned char)p[i]) == tolower((unsigned char)name[i])) {
                i++;
            }
            if (i == nlen) {
                const char *v = p + nlen + 1;
                const char *end = p + line_len;
                while (v < end && (*v == ' ' || *v == '\t')) v++;
                size_t vlen = (size_t)(end - v);
                if (vlen >= out_sz) vlen = out_sz - 1;
                memcpy(out, v, vlen);
                out[vlen] = '\0';
                return;
            }
        }
        if (!eol) break;
        p = eol + 2;
    }
}

static char *strcasestr_local(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return (char *)hay;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return (char *)p;
    }
    return NULL;
}

static bool header_is_chunked(const char *hdrs) {
    char val[256];
    extract_header_value(hdrs, "Transfer-Encoding", val, sizeof(val));
    return val[0] != '\0' && strcasestr_local(val, "chunked") != NULL;
}

static bool parse_content_length_header(const char *hdrs, uint64_t *out_len) {
    char val[64];
    extract_header_value(hdrs, "Content-Length", val, sizeof(val));
    if (!val[0] || !isdigit((unsigned char)val[0])) return false;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(val, &end, 10);
    if (errno == ERANGE || end == val) return false;
    while (*end == ' ' || *end == '\t') end++;
    if (*end != '\0') return false;
    *out_len = (uint64_t)v;
    return true;
}

static char *decode_chunked(const char *raw, size_t raw_len, size_t *out_len) {
    char *out = (char *)malloc(raw_len + 1);
    if (!out) return NULL;
    size_t pos = 0, w = 0;
    while (pos < raw_len) {
        size_t line_end = pos;
        while (line_end + 1 < raw_len && !(raw[line_end] == '\r' && raw[line_end + 1] == '\n')) {
            line_end++;
        }
        if (line_end + 1 >= raw_len) break;
        char len_str[32];
        size_t l = line_end - pos;
        if (l >= sizeof(len_str)) l = sizeof(len_str) - 1;
        memcpy(len_str, raw + pos, l);
        len_str[l] = '\0';
        size_t chunk_sz = (size_t)strtoull(len_str, NULL, 16);
        pos = line_end + 2;
        if (chunk_sz == 0) break;
        if (chunk_sz > raw_len - pos) chunk_sz = raw_len - pos;
        memcpy(out + w, raw + pos, chunk_sz);
        w += chunk_sz;
        pos += chunk_sz;
        if (pos + 2 <= raw_len && raw[pos] == '\r' && raw[pos + 1] == '\n') {
            pos += 2;
        }
    }
    out[w] = '\0';
    *out_len = w;
    return out;
}

static bool read_full_http_response(TlsConn *c, HttpResponse *resp, char *err_buf, size_t err_sz) {
    memset(resp, 0, sizeof(*resp));
    size_t cap = 16384;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente ao ler resposta HTTP.");
        return false;
    }

    for (;;) {
        if (len + 4096 >= cap) {
            size_t ncap = cap * 2;
            if (ncap > SMS_MAX_HTTP_RESP_BYTES) {
                if (cap >= SMS_MAX_HTTP_RESP_BYTES) {
                    free(buf);
                    if (err_buf) snprintf(err_buf, err_sz, "Resposta HTTP excedeu o limite permitido.");
                    return false;
                }
                ncap = SMS_MAX_HTTP_RESP_BYTES;
            }
            char *nb = (char *)realloc(buf, ncap);
            if (!nb) {
                free(buf);
                if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente ao expandir resposta HTTP.");
                return false;
            }
            buf = nb;
            cap = ncap;
        }
        int n = tls_read_some(c, (unsigned char *)buf + len, cap - len - 1);
        if (n < 0) {
            tls_set_err(err_buf, err_sz, "ssl_read", n);
            free(buf);
            return false;
        }
        if (n == 0) break;
        len += (size_t)n;
    }
    buf[len] = '\0';

    char *hdr_end = strstr(buf, "\r\n\r\n");
    if (!hdr_end) {
        free(buf);
        if (err_buf) snprintf(err_buf, err_sz, "Resposta HTTP inválida do servidor.");
        return false;
    }

    *hdr_end = '\0';
    const char *sp = strchr(buf, ' ');
    if (sp) resp->status_code = atoi(sp + 1);
    extract_header_value(buf, "Location", resp->location, sizeof(resp->location));
    extract_header_value(buf, "Range", resp->range, sizeof(resp->range));

    bool is_chunked = header_is_chunked(buf);
    char *body_start = hdr_end + 4;
    size_t raw_body_len = len - (size_t)(body_start - buf);

    if (is_chunked) {
        resp->body = decode_chunked(body_start, raw_body_len, &resp->body_len);
    } else {
        resp->body = (char *)malloc(raw_body_len + 1);
        if (resp->body) {
            memcpy(resp->body, body_start, raw_body_len);
            resp->body[raw_body_len] = '\0';
            resp->body_len = raw_body_len;
        }
    }

    free(buf);
    if (!resp->body && err_buf) {
        snprintf(err_buf, err_sz, "Memória insuficiente ao processar resposta.");
    }
    return resp->body != NULL;
}

bool https_request_with_headers(const char *method,
                                const char *host,
                                const char *path,
                                const char *auth_bearer,
                                const char *content_type,
                                const char *extra_headers,
                                const void *req_body,
                                size_t req_body_len,
                                HttpResponse *resp,
                                char *err_buf, size_t err_sz) {
    if (resp) memset(resp, 0, sizeof(*resp));
    if (!is_valid_http_token(method) || !is_valid_hostname(host) || !is_valid_http_path(path) ||
        !is_safe_header_val(auth_bearer) || !is_safe_header_val(content_type)) {
        if (err_buf) snprintf(err_buf, err_sz, "Parâmetros de requisição HTTPS inválidos.");
        return false;
    }

    TlsConn *conn = (TlsConn *)calloc(1, sizeof(TlsConn));
    if (!conn) {
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente para conexão TLS.");
        return false;
    }
    if (!tls_connect(conn, host, err_buf, err_sz)) {
        tls_close(conn);
        free(conn);
        return false;
    }

    const size_t hdr_cap = 4096;
    char *hdr = (char *)malloc(hdr_cap);
    if (!hdr) {
        tls_close(conn);
        free(conn);
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente para cabeçalho HTTP.");
        return false;
    }

    size_t pos = 0;
    bool ok = buf_appendf(hdr, hdr_cap, &pos,
                          "%s %s HTTP/1.1\r\n"
                          "Host: %s\r\n"
                          "User-Agent: SaveMySave-PS5/" SMS_VERSION "\r\n"
                          "Accept: application/json\r\n"
                          "Connection: close\r\n",
                          method, path, host);
    if (ok && auth_bearer && auth_bearer[0]) {
        ok = buf_appendf(hdr, hdr_cap, &pos, "Authorization: Bearer %s\r\n", auth_bearer);
    }
    if (ok && content_type && content_type[0]) {
        ok = buf_appendf(hdr, hdr_cap, &pos, "Content-Type: %s\r\n", content_type);
    }
    if (ok && extra_headers && extra_headers[0]) {
        ok = buf_appendf(hdr, hdr_cap, &pos, "%s", extra_headers);
    }
    if (ok) {
        if (req_body && req_body_len > 0) {
            ok = buf_appendf(hdr, hdr_cap, &pos, "Content-Length: %zu\r\n", req_body_len);
        } else if (strcmp(method, "POST") == 0 || strcmp(method, "PATCH") == 0 || strcmp(method, "PUT") == 0) {
            ok = buf_appendf(hdr, hdr_cap, &pos, "Content-Length: 0\r\n");
        }
    }
    if (ok) {
        ok = buf_appendf(hdr, hdr_cap, &pos, "\r\n");
    }
    if (!ok) {
        free(hdr);
        tls_close(conn);
        free(conn);
        if (err_buf) snprintf(err_buf, err_sz, "Cabeçalho HTTP excedeu o limite interno.");
        return false;
    }

    ok = tls_write_all(conn, hdr, pos, err_buf, err_sz);
    free(hdr);
    if (ok && req_body && req_body_len > 0) {
        ok = tls_write_all(conn, req_body, req_body_len, err_buf, err_sz);
    }
    if (ok) {
        ok = read_full_http_response(conn, resp, err_buf, err_sz);
    }

    tls_close(conn);
    free(conn);
    return ok;
}

bool https_request(const char *method,
                   const char *host,
                   const char *path,
                   const char *auth_bearer,
                   const char *content_type,
                   const void *req_body,
                   size_t req_body_len,
                   HttpResponse *resp,
                   char *err_buf, size_t err_sz) {
    return https_request_with_headers(method, host, path, auth_bearer, content_type,
                                      NULL, req_body, req_body_len, resp, err_buf, err_sz);
}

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
                             char *err_buf, size_t err_sz) {
    if (resp) memset(resp, 0, sizeof(*resp));
    if (!is_valid_http_token(method) || !is_valid_hostname(host) || !is_valid_http_path(path) ||
        !is_safe_header_val(auth_bearer) || !is_safe_header_val(content_type)) {
        if (err_buf) snprintf(err_buf, err_sz, "Parâmetros de upload HTTPS inválidos.");
        return false;
    }

    FILE *f = fopen(file_path, "rb");
    if (!f) {
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao abrir arquivo para envio.");
        return false;
    }
    if (offset > 0 && fseeko(f, (off_t)offset, SEEK_SET) != 0) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao posicionar leitura do arquivo.");
        return false;
    }

    TlsConn *conn = (TlsConn *)calloc(1, sizeof(TlsConn));
    if (!conn) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente para conexão TLS.");
        return false;
    }
    if (!tls_connect(conn, host, err_buf, err_sz)) {
        fclose(f);
        tls_close(conn);
        free(conn);
        return false;
    }

    char hdr[4096];
    size_t pos = 0;
    bool ok = buf_appendf(hdr, sizeof(hdr), &pos,
                          "%s %s HTTP/1.1\r\n"
                          "Host: %s\r\n"
                          "User-Agent: SaveMySave-PS5/" SMS_VERSION "\r\n",
                          method, path, host);
    if (ok && auth_bearer && auth_bearer[0]) {
        ok = buf_appendf(hdr, sizeof(hdr), &pos, "Authorization: Bearer %s\r\n", auth_bearer);
    }
    if (ok && content_type && content_type[0]) {
        ok = buf_appendf(hdr, sizeof(hdr), &pos, "Content-Type: %s\r\n", content_type);
    }
    if (ok && total_size > 0 && slice_len > 0) {
        ok = buf_appendf(hdr, sizeof(hdr), &pos,
                         "Content-Range: bytes %llu-%llu/%llu\r\n",
                         (unsigned long long)offset,
                         (unsigned long long)(offset + slice_len - 1),
                         (unsigned long long)total_size);
    }
    if (ok) {
        ok = buf_appendf(hdr, sizeof(hdr), &pos,
                         "Content-Length: %llu\r\n"
                         "Connection: close\r\n\r\n",
                         (unsigned long long)slice_len);
    }
    if (!ok) {
        fclose(f);
        tls_close(conn);
        free(conn);
        if (err_buf) snprintf(err_buf, err_sz, "Cabeçalho HTTP excedeu o limite no upload.");
        return false;
    }

    ok = tls_write_all(conn, hdr, pos, err_buf, err_sz);
    unsigned char *chunk = (unsigned char *)malloc(SMS_IO_BUF_BYTES);
    if (!chunk) {
        ok = false;
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente durante o upload.");
    }

    uint64_t rem = slice_len;
    uint64_t sent = 0;
    uint64_t last_cb_ms = 0;
    while (ok && rem > 0) {
        size_t want = rem < SMS_IO_BUF_BYTES ? (size_t)rem : SMS_IO_BUF_BYTES;
        size_t r = fread(chunk, 1, want, f);
        if (r == 0) {
            ok = false;
            if (err_buf) snprintf(err_buf, err_sz, "Erro ao ler arquivo durante o upload.");
            break;
        }
        if (!tls_write_all(conn, chunk, r, err_buf, err_sz)) {
            ok = false;
            break;
        }
        sent += r;
        rem -= r;
        if (cb) {
            uint64_t now = monotonic_ms();
            if (rem == 0 || now - last_cb_ms >= SMS_CB_THROTTLE_MS) {
                last_cb_ms = now;
                cb("Enviando para o Google Drive...", offset + sent, total_size, ud);
            }
        }
    }

    free(chunk);
    fclose(f);

    if (ok) {
        ok = read_full_http_response(conn, resp, err_buf, err_sz);
    }
    tls_close(conn);
    free(conn);
    return ok;
}

bool https_upload_file(const char *method,
                       const char *host,
                       const char *path,
                       const char *auth_bearer,
                       const char *content_type,
                       const char *file_path,
                       HttpResponse *resp,
                       ProgressCb cb, void *ud,
                       char *err_buf, size_t err_sz) {
    if (resp) memset(resp, 0, sizeof(*resp));
    if (!is_valid_http_token(method) || !is_valid_hostname(host) || !is_valid_http_path(path) ||
        !is_safe_header_val(auth_bearer) || !is_safe_header_val(content_type)) {
        if (err_buf) snprintf(err_buf, err_sz, "Parâmetros de upload HTTPS inválidos.");
        return false;
    }

    struct stat st;
    if (stat(file_path, &st) != 0) {
        if (err_buf) snprintf(err_buf, err_sz, "Arquivo temporário não encontrado para envio.");
        return false;
    }
    uint64_t total = (uint64_t)st.st_size;

    FILE *f = fopen(file_path, "rb");
    if (!f) {
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao abrir arquivo para envio.");
        return false;
    }

    TlsConn *conn = (TlsConn *)calloc(1, sizeof(TlsConn));
    if (!conn) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente para conexão TLS.");
        return false;
    }
    if (!tls_connect(conn, host, err_buf, err_sz)) {
        fclose(f);
        tls_close(conn);
        free(conn);
        return false;
    }

    char hdr[4096];
    size_t pos = 0;
    bool ok = buf_appendf(hdr, sizeof(hdr), &pos,
                          "%s %s HTTP/1.1\r\n"
                          "Host: %s\r\n"
                          "User-Agent: SaveMySave-PS5/" SMS_VERSION "\r\n",
                          method, path, host);
    if (ok && auth_bearer && auth_bearer[0]) {
        ok = buf_appendf(hdr, sizeof(hdr), &pos, "Authorization: Bearer %s\r\n", auth_bearer);
    }
    if (ok && content_type && content_type[0]) {
        ok = buf_appendf(hdr, sizeof(hdr), &pos, "Content-Type: %s\r\n", content_type);
    }
    if (ok) {
        ok = buf_appendf(hdr, sizeof(hdr), &pos,
                         "Content-Length: %llu\r\n"
                         "Connection: close\r\n\r\n",
                         (unsigned long long)total);
    }
    if (!ok) {
        fclose(f);
        tls_close(conn);
        free(conn);
        if (err_buf) snprintf(err_buf, err_sz, "Cabeçalho HTTP excedeu o limite no upload.");
        return false;
    }

    ok = tls_write_all(conn, hdr, pos, err_buf, err_sz);
    unsigned char *chunk = (unsigned char *)malloc(SMS_IO_BUF_BYTES);
    if (!chunk) {
        ok = false;
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente durante o upload.");
    }

    uint64_t sent = 0;
    uint64_t last_cb_ms = 0;
    while (ok) {
        size_t r = fread(chunk, 1, SMS_IO_BUF_BYTES, f);
        if (r == 0) {
            if (ferror(f)) {
                ok = false;
                if (err_buf) snprintf(err_buf, err_sz, "Erro ao ler arquivo durante o upload.");
            }
            break;
        }
        if (!tls_write_all(conn, chunk, r, err_buf, err_sz)) {
            ok = false;
            break;
        }
        sent += r;
        if (cb) {
            uint64_t now = monotonic_ms();
            if (sent >= total || now - last_cb_ms >= SMS_CB_THROTTLE_MS) {
                last_cb_ms = now;
                cb("Enviando para o Google Drive...", sent, total, ud);
            }
        }
    }

    free(chunk);
    fclose(f);

    if (ok) {
        ok = read_full_http_response(conn, resp, err_buf, err_sz);
    }
    tls_close(conn);
    free(conn);
    return ok;
}

/* Streaming chunked transfer decoder for downloads */
typedef struct {
    int state; /* 0=size line, 1=data, 2=trailing CRLF, 3=done */
    char line[32];
    size_t line_len;
    uint64_t chunk_rem;
    int crlf_rem;
} ChunkedFileState;

static bool chunked_write_bytes(ChunkedFileState *st, const unsigned char *data, size_t len,
                                FILE *f, uint64_t *written, uint64_t max_bytes,
                                char *err_buf, size_t err_sz) {
    size_t i = 0;
    while (i < len && st->state != 3) {
        if (st->state == 0) {
            unsigned char c = data[i++];
            if (c == '\n') {
                st->line[st->line_len] = '\0';
                char *p = st->line;
                while (*p == ' ' || *p == '\t') p++;
                if (!isxdigit((unsigned char)*p)) {
                    if (err_buf) snprintf(err_buf, err_sz, "Resposta HTTP chunked inválida.");
                    return false;
                }
                errno = 0;
                char *end = NULL;
                unsigned long long csz = strtoull(p, &end, 16);
                if (errno == ERANGE || end == p || (*end != '\0' && *end != ';' && *end != ' ' && *end != '\t')) {
                    if (err_buf) snprintf(err_buf, err_sz, "Tamanho de chunk HTTP inválido.");
                    return false;
                }
                st->chunk_rem = (uint64_t)csz;
                st->line_len = 0;
                if (st->chunk_rem == 0) {
                    st->state = 3;
                } else {
                    st->state = 1;
                }
            } else if (c != '\r') {
                if (st->line_len + 1 >= sizeof(st->line)) {
                    if (err_buf) snprintf(err_buf, err_sz, "Linha de chunk HTTP excedeu o limite.");
                    return false;
                }
                st->line[st->line_len++] = (char)c;
            }
        } else if (st->state == 1) {
            size_t take = len - i;
            if ((uint64_t)take > st->chunk_rem) take = (size_t)st->chunk_rem;
            if (max_bytes > 0 && (*written + take) > max_bytes) {
                if (err_buf) snprintf(err_buf, err_sz, "Arquivo excedeu o tamanho máximo permitido.");
                return false;
            }
            if (fwrite(data + i, 1, take, f) != take) {
                if (err_buf) snprintf(err_buf, err_sz, "Erro ao gravar arquivo no disco (espaço insuficiente?).");
                return false;
            }
            *written += take;
            st->chunk_rem -= take;
            i += take;
            if (st->chunk_rem == 0) {
                st->state = 2;
                st->crlf_rem = 0;
            }
        } else if (st->state == 2) {
            unsigned char c = data[i++];
            if (c == '\n') {
                st->state = 0;
            } else if (c != '\r') {
                if (err_buf) snprintf(err_buf, err_sz, "Delimitador de chunk HTTP inválido.");
                return false;
            }
        }
    }
    return true;
}

static bool https_download_file_internal(const char *host,
                                         const char *path,
                                         const char *auth_bearer,
                                         const char *dst_path,
                                         uint64_t max_bytes,
                                         int *out_status,
                                         char *out_location, size_t out_loc_sz,
                                         ProgressCb cb, void *ud,
                                         char *err_buf, size_t err_sz) {
    if (out_status) *out_status = 0;
    if (out_location && out_loc_sz > 0) out_location[0] = '\0';
    if (!is_valid_hostname(host) || !is_valid_http_path(path) || !is_safe_header_val(auth_bearer)) {
        if (err_buf) snprintf(err_buf, err_sz, "Parâmetros de download HTTPS inválidos.");
        return false;
    }

    TlsConn *conn = (TlsConn *)calloc(1, sizeof(TlsConn));
    if (!conn) {
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente para conexão TLS.");
        return false;
    }
    if (!tls_connect(conn, host, err_buf, err_sz)) {
        tls_close(conn);
        free(conn);
        return false;
    }

    char hdr[4096];
    size_t pos = 0;
    bool ok = buf_appendf(hdr, sizeof(hdr), &pos,
                          "GET %s HTTP/1.1\r\n"
                          "Host: %s\r\n"
                          "User-Agent: SaveMySave-PS5/" SMS_VERSION "\r\n",
                          path, host);
    if (ok && auth_bearer && auth_bearer[0]) {
        ok = buf_appendf(hdr, sizeof(hdr), &pos, "Authorization: Bearer %s\r\n", auth_bearer);
    }
    if (ok) {
        ok = buf_appendf(hdr, sizeof(hdr), &pos, "Connection: close\r\n\r\n");
    }
    if (!ok) {
        tls_close(conn);
        free(conn);
        if (err_buf) snprintf(err_buf, err_sz, "Cabeçalho HTTP excedeu o limite no download.");
        return false;
    }

    if (!tls_write_all(conn, hdr, pos, err_buf, err_sz)) {
        tls_close(conn);
        free(conn);
        return false;
    }

    char hbuf[8192];
    size_t hlen = 0;
    char *hdr_end = NULL;
    while (hlen < sizeof(hbuf) - 1) {
        int r = tls_read_some(conn, (unsigned char *)hbuf + hlen, sizeof(hbuf) - 1 - hlen);
        if (r <= 0) break;
        hlen += (size_t)r;
        hbuf[hlen] = '\0';
        hdr_end = strstr(hbuf, "\r\n\r\n");
        if (hdr_end) break;
    }

    if (!hdr_end) {
        if (err_buf) snprintf(err_buf, err_sz, "Cabeçalho HTTP inválido no download.");
        tls_close(conn);
        free(conn);
        return false;
    }

    *hdr_end = '\0';
    int status = 0;
    const char *sp = strchr(hbuf, ' ');
    if (sp) status = atoi(sp + 1);
    if (out_status) *out_status = status;
    if (out_location && out_loc_sz > 0) {
        extract_header_value(hbuf, "Location", out_location, out_loc_sz);
    }

    uint64_t total = 0;
    bool has_cl = parse_content_length_header(hbuf, &total);
    bool is_chunked = header_is_chunked(hbuf);

    if (status != 200) {
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao baixar arquivo (HTTP %d).", status);
        tls_close(conn);
        free(conn);
        return false;
    }

    if (max_bytes > 0 && has_cl && total > max_bytes) {
        if (err_buf) snprintf(err_buf, err_sz, "Arquivo excedeu o tamanho máximo permitido.");
        tls_close(conn);
        free(conn);
        return false;
    }

    FILE *f = fopen(dst_path, "wb");
    if (!f) {
        if (err_buf) snprintf(err_buf, err_sz, "Erro ao criar arquivo temporário no disco.");
        tls_close(conn);
        free(conn);
        return false;
    }

    ChunkedFileState cstate;
    memset(&cstate, 0, sizeof(cstate));

    char *rem = hdr_end + 4;
    size_t rem_len = hlen - (size_t)(rem - hbuf);
    uint64_t written = 0;
    ok = true;

    if (rem_len > 0) {
        if (is_chunked) {
            ok = chunked_write_bytes(&cstate, (const unsigned char *)rem, rem_len, f,
                                     &written, max_bytes, err_buf, err_sz);
        } else {
            if (max_bytes > 0 && rem_len > max_bytes) {
                if (err_buf) snprintf(err_buf, err_sz, "Arquivo excedeu o tamanho máximo permitido.");
                ok = false;
            } else if (fwrite(rem, 1, rem_len, f) != rem_len) {
                if (err_buf) snprintf(err_buf, err_sz, "Erro ao gravar arquivo no disco (espaço insuficiente?).");
                ok = false;
            } else {
                written += rem_len;
            }
        }
        const char *dl_stage = (host && strstr(host, "googleapis.com"))
                                   ? "Baixando do Google Drive..."
                                   : "Baixando atualização...";
        if (ok && cb) cb(dl_stage, written, has_cl ? total : 0, ud);
    }

    unsigned char *buf = (unsigned char *)malloc(SMS_IO_BUF_BYTES);
    if (!buf) {
        ok = false;
        if (err_buf) snprintf(err_buf, err_sz, "Memória insuficiente durante o download.");
    }

    uint64_t last_dl_cb_ms = 0;
    while (ok) {
        if (is_chunked && cstate.state == 3) break;
        int r = tls_read_some(conn, buf, SMS_IO_BUF_BYTES);
        if (r < 0) {
            tls_set_err(err_buf, err_sz, "ssl_read", r);
            ok = false;
            break;
        }
        if (r == 0) break;
        if (is_chunked) {
            if (!chunked_write_bytes(&cstate, buf, (size_t)r, f, &written, max_bytes, err_buf, err_sz)) {
                ok = false;
                break;
            }
        } else {
            if (max_bytes > 0 && (written + (uint64_t)r) > max_bytes) {
                if (err_buf) snprintf(err_buf, err_sz, "Arquivo excedeu o tamanho máximo permitido.");
                ok = false;
                break;
            }
            if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) {
                if (err_buf) snprintf(err_buf, err_sz, "Erro ao gravar arquivo no disco (espaço insuficiente?).");
                ok = false;
                break;
            }
            written += (uint64_t)r;
        }
        if (cb) {
            uint64_t now = monotonic_ms();
            if ((has_cl && written >= total) || now - last_dl_cb_ms >= SMS_CB_THROTTLE_MS) {
                last_dl_cb_ms = now;
                const char *dl_stage = (host && strstr(host, "googleapis.com"))
                                           ? "Baixando do Google Drive..."
                                           : "Baixando atualização...";
                cb(dl_stage, written, has_cl ? total : 0, ud);
            }
        }
    }

    free(buf);
    if (fclose(f) != 0) {
        if (ok && err_buf) snprintf(err_buf, err_sz, "Erro ao finalizar gravação do arquivo no disco.");
        ok = false;
    }
    tls_close(conn);
    free(conn);

    if (ok && has_cl && !is_chunked && written != total) {
        if (err_buf) {
            snprintf(err_buf, err_sz, "Download incompleto (%llu de %llu bytes).",
                     (unsigned long long)written, (unsigned long long)total);
        }
        ok = false;
    } else if (ok && is_chunked && cstate.state != 3) {
        if (err_buf) snprintf(err_buf, err_sz, "Download interrompido antes do fim da transferência.");
        ok = false;
    } else if (ok && !has_cl && !is_chunked && written == 0) {
        if (err_buf) snprintf(err_buf, err_sz, "Download vazio ou encerrado prematuramente pelo servidor.");
        ok = false;
    }

    if (!ok) {
        remove(dst_path);
    }
    return ok;
}

bool https_download_file_limited(const char *host,
                                 const char *path,
                                 const char *auth_bearer,
                                 const char *dst_path,
                                 uint64_t max_bytes,
                                 int *out_status,
                                 ProgressCb cb, void *ud,
                                 char *err_buf, size_t err_sz) {
    return https_download_file_internal(host, path, auth_bearer, dst_path, max_bytes,
                                        out_status, NULL, 0, cb, ud, err_buf, err_sz);
}

static bool split_https_url(const char *url, char *host, size_t host_sz, char *path, size_t path_sz) {
    if (!url || strncmp(url, "https://", 8) != 0) return false;
    const char *h = url + 8;
    const char *sl = strchr(h, '/');
    size_t hlen = sl ? (size_t)(sl - h) : strlen(h);
    if (hlen == 0 || hlen >= host_sz) return false;
    memcpy(host, h, hlen);
    host[hlen] = '\0';
    if (!is_valid_hostname(host)) return false;
    int pn = snprintf(path, path_sz, "%s", sl ? sl : "/");
    if (pn < 0 || (size_t)pn >= path_sz) return false;
    return is_valid_http_path(path);
}

bool https_download_url_follow(const char *url,
                               uint64_t max_bytes,
                               HostAllowCb host_allow,
                               const char *dst_path,
                               ProgressCb cb, void *ud,
                               char *err_buf, size_t err_sz) {
    char cur_url[1024];
    snprintf(cur_url, sizeof(cur_url), "%s", url ? url : "");

    for (int hop = 0; hop < 5; hop++) {
        char host[256] = {0};
        char path[1024] = {0};
        if (!split_https_url(cur_url, host, sizeof(host), path, sizeof(path))) {
            if (err_buf) snprintf(err_buf, err_sz, "URL de download inválida.");
            return false;
        }
        if (host_allow && !host_allow(host)) {
            if (err_buf) snprintf(err_buf, err_sz, "Host de download não permitido (%s).", host);
            return false;
        }

        int status = 0;
        char loc[1024] = {0};
        if (https_download_file_internal(host, path, NULL, dst_path, max_bytes,
                                         &status, loc, sizeof(loc), cb, ud, err_buf, err_sz)) {
            return true;
        }
        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308) && loc[0]) {
            snprintf(cur_url, sizeof(cur_url), "%s", loc);
            if (err_buf) err_buf[0] = '\0';
            continue;
        }
        return false;
    }

    if (err_buf) snprintf(err_buf, err_sz, "Muitos redirecionamentos ao baixar atualização.");
    return false;
}

bool https_download_file(const char *host,
                         const char *path,
                         const char *auth_bearer,
                         const char *dst_path,
                         int *out_status,
                         ProgressCb cb, void *ud,
                         char *err_buf, size_t err_sz) {
    return https_download_file_limited(host, path, auth_bearer, dst_path, 0,
                                       out_status, cb, ud, err_buf, err_sz);
}

void url_encode(const char *src, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0) return;
    static const char hex[] = "0123456789ABCDEF";
    size_t w = 0;
    for (size_t i = 0; src && src[i] && w + 4 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[w++] = (char)c;
        } else {
            dst[w++] = '%';
            dst[w++] = hex[c >> 4];
            dst[w++] = hex[c & 0x0f];
        }
    }
    dst[w] = '\0';
}
