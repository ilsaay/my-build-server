
/*
 * CNet - Portable C17 HTTP/HTTPS Library
 *
 * Copyright (C) 2026
 * License: LGPL-3.0-or-later
 *
 * Build:
 *   Windows: x86_64-w64-mingw32-gcc
 *   Linux:   gcc
 *   macOS:   clang
 *
 * Dependency:
 *   OpenSSL 3.x
 */

#define _POSIX_C_SOURCE 200112L

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <time.h>
#include <limits.h>

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>
    typedef SOCKET cnet_socket;
    #define CNET_INVALID_SOCKET INVALID_SOCKET
    #define cnet_close_socket closesocket
    #define CNET_EXPORT __declspec(dllexport)
    #define CNET_CALL __cdecl
    #define CNET_THREAD_LOCAL __declspec(thread)
#else
    #include <sys/types.h>
    #include <sys/socket.h>
    #include <sys/time.h>
    #include <netdb.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <signal.h>
    typedef int cnet_socket;
    #define CNET_INVALID_SOCKET (-1)
    #define cnet_close_socket close
    #define CNET_EXPORT __attribute__((visibility("default")))
    #define CNET_CALL
    #define CNET_THREAD_LOCAL _Thread_local
#endif

#define CNET_VERSION "1.0.0"
#define CNET_MAX_HEADER 65536
#define CNET_MAX_BODY (8u * 1024u * 1024u)
#define CNET_MAX_HEADERS 64
#define CNET_DEFAULT_TIMEOUT 15000

typedef struct {
    char *name;
    char *value;
} cnet_header;

typedef struct cnet_response {
    int status;
    char *body;
    size_t body_size;
    cnet_header headers[CNET_MAX_HEADERS];
    size_t header_count;
} cnet_response;

typedef struct cnet_request {
    char method[16];
    char path[4096];
    char version[16];
    char *body;
    size_t body_size;
    cnet_header headers[CNET_MAX_HEADERS];
    size_t header_count;
} cnet_request;

typedef struct cnet_server {
    cnet_socket socket;
    SSL_CTX *tls;
    int secure;
    int running;
    int timeout_ms;
    size_t max_body;
    cnet_handler_placeholder *unused;
} cnet_server;

/* Forward declaration for callback. */
typedef int (CNET_CALL *cnet_handler)(
    const cnet_request *request,
    cnet_response *response,
    void *userdata
);

/* Internal server callback storage. */
typedef struct {
    cnet_socket socket;
    SSL_CTX *tls;
    int secure;
    int running;
    int timeout_ms;
    size_t max_body;
    cnet_handler handler;
    void *userdata;
} cnet_server_impl;

static CNET_THREAD_LOCAL char cnet_error[512];

static void cnet_set_error(const char *message)
{
    if (!message) message = "Unknown error";
    snprintf(cnet_error, sizeof(cnet_error), "%s", message);
}

static void cnet_set_ssl_error(const char *prefix)
{
    unsigned long code = ERR_get_error();
    char detail[256] = {0};

    if (code)
        ERR_error_string_n(code, detail, sizeof(detail));

    snprintf(cnet_error, sizeof(cnet_error), "%s: %s",
             prefix ? prefix : "TLS error",
             detail[0] ? detail : "unknown TLS error");
}

CNET_EXPORT const char *CNET_CALL cnet_version(void)
{
    return CNET_VERSION;
}

CNET_EXPORT const char *CNET_CALL cnet_last_error(void)
{
    return cnet_error;
}

CNET_EXPORT int CNET_CALL cnet_init(void)
{
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        cnet_set_error("WSAStartup failed");
        return -1;
    }
#else
    signal(SIGPIPE, SIG_IGN);
#endif

    if (OPENSSL_init_ssl(0, NULL) != 1) {
        cnet_set_ssl_error("OpenSSL initialization failed");
        return -1;
    }

    return 0;
}

CNET_EXPORT void CNET_CALL cnet_cleanup(void)
{
#ifdef _WIN32
    WSACleanup();
#endif
}

static int cnet_set_timeout(cnet_socket s, int timeout_ms)
{
#ifdef _WIN32
    DWORD timeout = (DWORD)timeout_ms;
    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
                   (const char *)&timeout, sizeof(timeout)) != 0)
        return -1;
    if (setsockopt(s, SOL_SOCKET, SO_SNDTIMEO,
                   (const char *)&timeout, sizeof(timeout)) != 0)
        return -1;
#else
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0)
        return -1;
    if (setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0)
        return -1;
#endif
    return 0;
}

static cnet_socket cnet_connect_host(
    const char *host,
    const char *port,
    int timeout_ms
)
{
    struct addrinfo hints;
    struct addrinfo *result = NULL;
    struct addrinfo *it;
    cnet_socket s = CNET_INVALID_SOCKET;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    if (getaddrinfo(host, port, &hints, &result) != 0) {
        cnet_set_error("DNS resolution failed");
        return CNET_INVALID_SOCKET;
    }

    for (it = result; it; it = it->ai_next) {
        s = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (s == CNET_INVALID_SOCKET)
            continue;

        cnet_set_timeout(s, timeout_ms);

        if (connect(s, it->ai_addr, (int)it->ai_addrlen) == 0)
            break;

        cnet_close_socket(s);
        s = CNET_INVALID_SOCKET;
    }

    freeaddrinfo(result);

    if (s == CNET_INVALID_SOCKET)
        cnet_set_error("TCP connection failed");

    return s;
}

static int cnet_send_all(cnet_socket s, const void *data, size_t size)
{
    const char *p = (const char *)data;

    while (size) {
#ifdef _WIN32
        int n = send(s, p, (int)(size > INT_MAX ? INT_MAX : size), 0);
#else
        ssize_t n = send(s, p, size, 0);
#endif
        if (n <= 0)
            return -1;
        p += n;
        size -= (size_t)n;
    }

    return 0;
}

static int cnet_ssl_send_all(SSL *ssl, const void *data, size_t size)
{
    const char *p = (const char *)data;

    while (size) {
        int chunk = size > INT_MAX ? INT_MAX : (int)size;
        int n = SSL_write(ssl, p, chunk);
        if (n <= 0)
            return -1;
        p += n;
        size -= (size_t)n;
    }

    return 0;
}

static int cnet_header_add(
    cnet_header *headers,
    size_t *count,
    const char *name,
    const char *value
)
{
    if (!headers || !count || !name || !value)
        return -1;
    if (*count >= CNET_MAX_HEADERS)
        return -1;

    headers[*count].name = strdup(name);
    headers[*count].value = strdup(value);

    if (!headers[*count].name || !headers[*count].value) {
        free(headers[*count].name);
        free(headers[*count].value);
        return -1;
    }

    (*count)++;
    return 0;
}

static void cnet_headers_free(cnet_header *headers, size_t count)
{
    size_t i;

    for (i = 0; i < count; i++) {
        free(headers[i].name);
        free(headers[i].value);
    }
}

CNET_EXPORT cnet_response *CNET_CALL cnet_response_create(int status)
{
    cnet_response *r = (cnet_response *)calloc(1, sizeof(*r));
    if (!r) return NULL;

    r->status = status;
    return r;
}

CNET_EXPORT int CNET_CALL cnet_response_set_header(
    cnet_response *r,
    const char *name,
    const char *value
)
{
    if (!r) return -1;

    return cnet_header_add(
        r->headers, &r->header_count, name, value
    );
}

CNET_EXPORT int CNET_CALL cnet_response_set_body(
    cnet_response *r,
    const void *body,
    size_t size
)
{
    char *p;

    if (!r || (!body && size) || size > CNET_MAX_BODY)
        return -1;

    p = (char *)malloc(size + 1);
    if (!p) return -1;

    if (size) memcpy(p, body, size);
    p[size] = '\0';

    free(r->body);
    r->body = p;
    r->body_size = size;

    return 0;
}

CNET_EXPORT int CNET_CALL cnet_response_status(
    const cnet_response *r
)
{
    return r ? r->status : 0;
}

CNET_EXPORT const void *CNET_CALL cnet_response_body(
    const cnet_response *r,
    size_t *size
)
{
    if (size) *size = r ? r->body_size : 0;
    return r ? r->body : NULL;
}

CNET_EXPORT void CNET_CALL cnet_response_free(cnet_response *r)
{
    if (!r) return;

    free(r->body);
    cnet_headers_free(r->headers, r->header_count);
    free(r);
}

static int cnet_url_parse(
    const char *url,
    int *secure,
    char *host,
    size_t host_size,
    char *port,
    size_t port_size,
    char *path,
    size_t path_size
)
{
    const char *p;
    const char *host_start;
    const char *host_end;
    const char *path_start;
    size_t n;

    if (!url || !secure || !host || !port || !path)
        return -1;

    if (strncmp(url, "https://", 8) == 0) {
        *secure = 1;
        p = url + 8;
        snprintf(port, port_size, "443");
    } else if (strncmp(url, "http://", 7) == 0) {
        *secure = 0;
        p = url + 7;
        snprintf(port, port_size, "80");
    } else {
        cnet_set_error("URL must start with http:// or https://");
        return -1;
    }

    host_start = p;

    if (*p == '[') {
        host_start = ++p;
        while (*p && *p != ']') p++;
        if (*p != ']') return -1;
        host_end = p;
        p++;
    } else {
        while (*p && *p != '/' && *p != '?' && *p != '#') p++;
        host_end = p;
    }

    if (host_end == host_start)
        return -1;

    n = (size_t)(host_end - host_start);
    if (n >= host_size) return -1;

    memcpy(host, host_start, n);
    host[n] = '\0';

    if (*p == ':') {
        const char *ps = ++p;
        while (*p && isdigit((unsigned char)*p)) p++;
        n = (size_t)(p - ps);
        if (!n || n >= port_size) return -1;
        memcpy(port, ps, n);
        port[n] = '\0';
    }

    path_start = p;

    if (*path_start == '\0' || *path_start == '#') {
        snprintf(path, path_size, "/");
    } else if (*path_start == '?') {
        if (snprintf(path, path_size, "/%s", path_start)
            >= (int)path_size)
            return -1;
    } else {
        if (snprintf(path, path_size, "%s", path_start)
            >= (int)path_size)
            return -1;
    }

    return 0;
}

static int cnet_read_response(
    cnet_socket s,
    SSL *ssl,
    cnet_response **out
)
{
    char *buffer = NULL;
    size_t used = 0;
    size_t capacity = 8192;
    char *header_end;
    char *line;
    char *save;
    size_t content_length = 0;
    int have_length = 0;
    int status = 0;
    cnet_response *r = NULL;

    buffer = (char *)malloc(capacity);
    if (!buffer) return -1;

    for (;;) {
        if (used == capacity) {
            size_t next = capacity * 2;
            char *tmp;

            if (next > CNET_MAX_HEADER + CNET_MAX_BODY + 4)
                goto fail;

            tmp = (char *)realloc(buffer, next);
            if (!tmp) goto fail;

            buffer = tmp;
            capacity = next;
        }

        int n;
        if (ssl) {
            n = SSL_read(ssl, buffer + used,
                         (int)(capacity - used > INT_MAX
                         ? INT_MAX : capacity - used));
        } else {
#ifdef _WIN32
            n = recv(s, buffer + used,
                     (int)(capacity - used > INT_MAX
                     ? INT_MAX : capacity - used), 0);
#else
            n = (int)recv(s, buffer + used, capacity - used, 0);
#endif
        }

        if (n <= 0) break;

        used += (size_t)n;
        buffer[used] = '\0';

        header_end = strstr(buffer, "\r\n\r\n");
        if (!header_end) {
            if (used > CNET_MAX_HEADER) goto fail;
            continue;
        }

        if (!status) {
            line = strtok_r(buffer, "\r\n", &save);
            if (!line || sscanf(line, "HTTP/%*s %d", &status) != 1)
                goto fail;

            while ((line = strtok_r(NULL, "\r\n", &save)) != NULL) {
                char *colon = strchr(line, ':');
                if (!colon) continue;

                *colon = '\0';
                char *value = colon + 1;
                while (*value == ' ' || *value == '\t') value++;

                if (strcasecmp(line, "Content-Length") == 0) {
                    content_length = (size_t)strtoull(value, NULL, 10);
                    have_length = 1;
                    break;
                }
            }
        }

        size_t header_size = (size_t)(header_end + 4 - buffer);
        if (have_length && used >= header_size + content_length)
            break;

        if (used > CNET_MAX_HEADER + CNET_MAX_BODY)
            goto fail;
    }

    header_end = strstr(buffer, "\r\n\r\n");
    if (!header_end || !status) goto fail;

    {
        size_t header_size = (size_t)(header_end + 4 - buffer);
        size_t body_size = used - header_size;

        if (have_length && body_size > content_length)
            body_size = content_length;

        r = cnet_response_create(status);
        if (!r) goto fail;

        if (cnet_response_set_body(
                r, buffer + header_size, body_size) != 0)
            goto fail;
    }

    free(buffer);
    *out = r;
    return 0;

fail:
    free(buffer);
    cnet_response_free(r);
    cnet_set_error("Invalid or incomplete HTTP response");
    return -1;
}

CNET_EXPORT int CNET_CALL cnet_request(
    const char *method,
    const char *url,
    const char *content_type,
    const void *body,
    size_t body_size,
    int timeout_ms,
    cnet_response **out
)
{
    char host[256], port[16], path[4096];
    char *request = NULL;
    size_t request_size;
    int secure;
    cnet_socket s = CNET_INVALID_SOCKET;
    SSL_CTX *ctx = NULL;
    SSL *ssl = NULL;
    int result = -1;

    if (!method || !url || !out || (!body && body_size))
        return -1;

    *out = NULL;

    if (body_size > CNET_MAX_BODY)
        return -1;

    if (timeout_ms <= 0)
        timeout_ms = CNET_DEFAULT_TIMEOUT;

    if (cnet_url_parse(url, &secure, host, sizeof(host),
                       port, sizeof(port), path, sizeof(path)) != 0) {
        cnet_set_error("Invalid URL");
        return -1;
    }

    s = cnet_connect_host(host, port, timeout_ms);
    if (s == CNET_INVALID_SOCKET)
        goto done;

    if (secure) {
        ctx = SSL_CTX_new(TLS_client_method());
        if (!ctx) {
            cnet_set_ssl_error("SSL_CTX_new failed");
            goto done;
        }

        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
        if (SSL_CTX_set_default_verify_paths(ctx) != 1) {
            cnet_set_ssl_error("Cannot load system CA certificates");
            goto done;
        }

        ssl = SSL_new(ctx);
        if (!ssl) goto done;

        SSL_set_tlsext_host_name(ssl, host);
        SSL_set1_host(ssl, host);
        SSL_set_fd(ssl, (int)s);

        if (SSL_connect(ssl) != 1) {
            cnet_set_ssl_error("TLS handshake failed");
            goto done;
        }
    }

    {
        const char *type = content_type ? content_type :
                           "application/octet-stream";
        const char *body_length = body_size ? "Content-Type" : "";

        (void)body_length;

        request_size = strlen(method) + strlen(path) +
            strlen(host) + strlen(type) + body_size + 512;

        request = (char *)malloc(request_size);
        if (!request) goto done;

        int n = snprintf(request, request_size,
            "%s %s HTTP/1.1\r\n"
            "Host: %s\r\n"
            "Connection: close\r\n"
            "Content-Length: %zu\r\n"
            "%s%s%s"
            "\r\n",
            method, path, host, body_size,
            body_size ? "Content-Type: " : "",
            body_size ? type : "",
            body_size ? "\r\n" : "");

        if (n < 0 || (size_t)n >= request_size)
            goto done;

        request_size = (size_t)n;

        if (ssl) {
            if (cnet_ssl_send_all(ssl, request, request_size) != 0)
                goto done;
            if (body_size &&
                cnet_ssl_send_all(ssl, body, body_size) != 0)
                goto done;
        } else {
            if (cnet_send_all(s, request, request_size) != 0)
                goto done;
            if (body_size && cnet_send_all(s, body, body_size) != 0)
                goto done;
        }
    }

    result = cnet_read_response(s, ssl, out);

done:
    free(request);
    if (ssl) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
    }
    if (ctx) SSL_CTX_free(ctx);
    if (s != CNET_INVALID_SOCKET) cnet_close_socket(s);

    return result;
}

CNET_EXPORT int CNET_CALL cnet_get(
    const char *url,
    int timeout_ms,
    cnet_response **out
)
{
    return cnet_request("GET", url, NULL, NULL, 0,
                        timeout_ms, out);
}

CNET_EXPORT int CNET_CALL cnet_post(
    const char *url,
    const char *content_type,
    const void *body,
    size_t body_size,
    int timeout_ms,
    cnet_response **out
)
{
    return cnet_request("POST", url, content_type, body,
                        body_size, timeout_ms, out);
}

static int cnet_find_header_end(
    const char *data,
    size_t size,
    size_t *position
)
{
    size_t i;

    if (size < 4) return 0;

    for (i = 0; i + 3 < size; i++) {
        if (data[i] == '\r' && data[i + 1] == '\n' &&
            data[i + 2] == '\r' && data[i + 3] == '\n') {
            *position = i + 4;
            return 1;
        }
    }

    return 0;
}

static int cnet_read_request(
    cnet_socket s,
    SSL *ssl,
    cnet_request *req,
    size_t max_body
)
{
    size_t capacity = 8192;
    size_t used = 0;
    size_t header_size = 0;
    size_t content_length = 0;
    int have_length = 0;
    char *buffer = (char *)malloc(capacity);
    int result = -1;

    if (!buffer) return -1;

    for (;;) {
        if (used == capacity) {
            size_t next = capacity * 2;
            char *tmp;

            if (next > CNET_MAX_HEADER + max_body + 4)
                goto done;

            tmp = (char *)realloc(buffer, next);
            if (!tmp) goto done;

            buffer = tmp;
            capacity = next;
        }

        int n;
        if (ssl) {
            n = SSL_read(ssl, buffer + used,
                         (int)(capacity - used > INT_MAX
                         ? INT_MAX : capacity - used));
        } else {
#ifdef _WIN32
            n = recv(s, buffer + used,
                     (int)(capacity - used > INT_MAX
                     ? INT_MAX : capacity - used), 0);
#else
            n = (int)recv(s, buffer + used, capacity - used, 0);
#endif
        }

        if (n <= 0) goto done;
        used += (size_t)n;

        if (!header_size) {
            if (!cnet_find_header_end(buffer, used, &header_size)) {
                if (used > CNET_MAX_HEADER) goto done;
                continue;
            }

            buffer[header_size - 2] = '\0';

            {
                char *save;
                char *line = strtok_r(buffer, "\r\n", &save);
                if (!line ||
                    sscanf(line, "%15s %4095s %15s",
                           req->method, req->path, req->version) != 3)
                    goto done;

                while ((line = strtok_r(NULL, "\r\n", &save)) != NULL) {
                    char *colon = strchr(line, ':');
                    if (!colon) continue;

                    *colon = '\0';
                    char *value = colon + 1;
                    while (*value == ' ' || *value == '\t') value++;

                    if (strcasecmp(line, "Content-Length") == 0) {
                        content_length =
                            (size_t)strtoull(value, NULL, 10);
                        have_length = 1;
                    } else if (req->header_count < CNET_MAX_HEADERS) {
                        cnet_header_add(req->headers,
                            &req->header_count, line, value);
                    }
                }
            }

            if (!have_length) content_length = 0;
            if (content_length > max_body) goto done;
        }

        if (header_size && used >= header_size + content_length)
            break;
    }

    req->body_size = content_length;
    req->body = (char *)malloc(content_length + 1);
    if (!req->body) goto done;

    if (content_length)
        memcpy(req->body, buffer + header_size, content_length);
    req->body[content_length] = '\0';

    result = 0;

done:
    free(buffer);
    return result;
}

static int cnet_send_response(
    cnet_socket s,
    SSL *ssl,
    const cnet_response *r
)
{
    static const char *reasons[] = {
        "Unknown", "OK", "Created", "Accepted", "No Content",
        "Bad Request", "Unauthorized", "Forbidden", "Not Found",
        "Method Not Allowed", "Request Timeout", "Payload Too Large",
        "Internal Server Error", "Not Implemented", "Bad Gateway",
        "Service Unavailable"
    };

    char header[16384];
    const char *reason = "Response";
    size_t i;
    int n;

    if (r->status == 200) reason = reasons[1];
    else if (r->status == 201) reason = reasons[2];
    else if (r->status == 202) reason = reasons[3];
    else if (r->status == 204) reason = reasons[4];
    else if (r->status == 400) reason = reasons[5];
    else if (r->status == 401) reason = reasons[6];
    else if (r->status == 403) reason = reasons[7];
    else if (r->status == 404) reason = reasons[8];
    else if (r->status == 405) reason = reasons[9];
    else if (r->status == 408) reason = reasons[10];
    else if (r->status == 413) reason = reasons[11];
    else if (r->status == 500) reason = reasons[12];
    else if (r->status == 501) reason = reasons[13];
    else if (r->status == 502) reason = reasons[14];
    else if (r->status == 503) reason = reasons[15];

    n = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n",
        r->status, reason, r->body_size);

    if (n < 0 || (size_t)n >= sizeof(header))
        return -1;

    for (i = 0; i < r->header_count; i++) {
        int m = snprintf(header + n, sizeof(header) - (size_t)n,
            "%s: %s\r\n",
            r->headers[i].name, r->headers[i].value);

        if (m < 0 || (size_t)m >= sizeof(header) - (size_t)n)
            return -1;

        n += m;
    }

    if ((size_t)n + 2 >= sizeof(header))
        return -1;

    memcpy(header + n, "\r\n", 2);
    n += 2;

    if (ssl) {
        if (cnet_ssl_send_all(ssl, header, (size_t)n) != 0)
            return -1;
        if (r->body_size &&
            cnet_ssl_send_all(ssl, r->body, r->body_size) != 0)
            return -1;
    } else {
        if (cnet_send_all(s, header, (size_t)n) != 0)
            return -1;
        if (r->body_size &&
            cnet_send_all(s, r->body, r->body_size) != 0)
            return -1;
    }

    return 0;
}

CNET_EXPORT void *CNET_CALL cnet_server_create(
    const char *host,
    unsigned short port,
    int timeout_ms,
    size_t max_body,
    cnet_handler handler,
    void *userdata
)
{
    struct addrinfo hints;
    struct addrinfo *result = NULL;
    struct addrinfo *it;
    char port_text[16];
    cnet_socket s = CNET_INVALID_SOCKET;
    cnet_server_impl *server;

    if (!handler) return NULL;

    snprintf(port_text, sizeof(port_text), "%u", port);

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    if (getaddrinfo(host, port_text, &hints, &result) != 0) {
        cnet_set_error("Server address resolution failed");
        return NULL;
    }

    for (it = result; it; it = it->ai_next) {
        int reuse = 1;

        s = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (s == CNET_INVALID_SOCKET) continue;

        setsockopt(s, SOL_SOCKET, SO_REUSEADDR,
                   (const char *)&reuse, sizeof(reuse));

        if (bind(s, it->ai_addr, (int)it->ai_addrlen) == 0 &&
            listen(s, 64) == 0)
            break;

        cnet_close_socket(s);
        s = CNET_INVALID_SOCKET;
    }

    freeaddrinfo(result);

    if (s == CNET_INVALID_SOCKET) {
        cnet_set_error("Cannot bind or listen on server socket");
        return NULL;
    }

    server = (cnet_server_impl *)calloc(1, sizeof(*server));
    if (!server) {
        cnet_close_socket(s);
        return NULL;
    }

    server->socket = s;
    server->timeout_ms = timeout_ms > 0 ?
        timeout_ms : CNET_DEFAULT_TIMEOUT;
    server->max_body = max_body > 0 && max_body <= CNET_MAX_BODY ?
        max_body : CNET_MAX_BODY;
    server->handler = handler;
    server->userdata = userdata;

    return server;
}

CNET_EXPORT int CNET_CALL cnet_server_enable_tls(
    void *ptr,
    const char *certificate,
    const char *private_key
)
{
    cnet_server_impl *server = (cnet_server_impl *)ptr;

    if (!server || !certificate || !private_key)
        return -1;

    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) {
        cnet_set_ssl_error("Cannot create TLS server context");
        return -1;
    }

    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);

    if (SSL_CTX_use_certificate_chain_file(ctx, certificate) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, private_key,
                                    SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1) {
        cnet_set_ssl_error("Invalid TLS certificate or private key");
        SSL_CTX_free(ctx);
        return -1;
    }

    server->tls = ctx;
    server->secure = 1;
    return 0;
}

CNET_EXPORT int CNET_CALL cnet_server_listen(void *ptr)
{
    cnet_server_impl *server = (cnet_server_impl *)ptr;

    if (!server) return -1;

    server->running = 1;

    while (server->running) {
        struct sockaddr_storage address;
#ifdef _WIN32
        int address_size = sizeof(address);
#else
        socklen_t address_size = sizeof(address);
#endif
        cnet_socket client = accept(
            server->socket,
            (struct sockaddr *)&address,
            &address_size
        );

        if (client == CNET_INVALID_SOCKET) {
            if (!server->running) break;
            continue;
        }

        cnet_set_timeout(client, server->timeout_ms);

        SSL *ssl = NULL;

        if (server->secure) {
            ssl = SSL_new(server->tls);
            if (!ssl) {
                cnet_close_socket(client);
                continue;
            }

            SSL_set_fd(ssl, (int)client);

            if (SSL_accept(ssl) != 1) {
                SSL_free(ssl);
                cnet_close_socket(client);
                continue;
            }
        }

        cnet_request req;
        memset(&req, 0, sizeof(req));

        cnet_response *response = cnet_response_create(200);

        if (response) {
            if (cnet_read_request(client, ssl, &req,
                                  server->max_body) == 0) {
                if (server->handler(&req, response,
                                    server->userdata) != 0) {
                    response->status = 500;
                }
            } else {
                response->status = 400;
                cnet_response_set_body(response,
                    "Bad Request", 11);
            }

            cnet_send_response(client, ssl, response);
            cnet_response_free(response);
        }

        free(req.body);
        cnet_headers_free(req.headers, req.header_count);

        if (ssl) {
            SSL_shutdown(ssl);
            SSL_free(ssl);
        }

        cnet_close_socket(client);
    }

    return 0;
}

CNET_EXPORT void CNET_CALL cnet_server_stop(void *ptr)
{
    cnet_server_impl *server = (cnet_server_impl *)ptr;

    if (!server) return;

    server->running = 0;

    if (server->socket != CNET_INVALID_SOCKET) {
        cnet_close_socket(server->socket);
        server->socket = CNET_INVALID_SOCKET;
    }
}

CNET_EXPORT void CNET_CALL cnet_server_free(void *ptr)
{
    cnet_server_impl *server = (cnet_server_impl *)ptr;

    if (!server) return;

    cnet_server_stop(server);

    if (server->tls)
        SSL_CTX_free(server->tls);

    free(server);
}
