/* The browser's port_net.h (instead of ref_net.c): one exchange = one fetch()
 * on the page's thread (web/net.js, which also decides what may be sent),
 * while the core's worker waits here. No WebSockets yet: the core falls back
 * to asking for what is new. */
#include "port/port.h"
#include "port/port_net.h"

#include <emscripten.h>
#include <emscripten/threading.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ── Cancel ────────────────────────────────────────────────────────────── */

struct port_cancel {
    atomic_int flag;
};

int port_cancel_create(port_cancel **out) {
    *out = (port_cancel *)calloc(1, sizeof **out);
    return *out ? PORT_OK : PORT_E_NOMEM;
}

void port_cancel_set(port_cancel *c) {
    atomic_store(&c->flag, 1);
}

int port_cancel_is_set(const port_cancel *c) {
    return c && atomic_load(&((port_cancel *)c)->flag);
}

void port_cancel_destroy(port_cancel *c) {
    free(c);
}

/* ── HTTP ──────────────────────────────────────────────────────────────── */

typedef struct exchange {
    pthread_mutex_t lock;
    pthread_cond_t  cond;
    int             done, status; /* status 0: no answer, `head` says why */
    char           *head, *body;  /* "name: value\n"… / the whole body */
    size_t          len;
} exchange;

/* The page's thread: the answer is there (head and body are ours now). */
EMSCRIPTEN_KEEPALIVE void
web_http_done(exchange *x, int status, char *head, char *body, size_t len) {
    pthread_mutex_lock(&x->lock);
    x->status = status, x->head = head, x->body = body, x->len = len, x->done = 1;
    pthread_cond_signal(&x->cond);
    pthread_mutex_unlock(&x->lock);
}

static char *joinHeaders(const port_http_request *req) {
    size_t n = 1;
    for (size_t i = 0; i < req->header_count; ++i)
        n += req->headers[i].name_len + req->headers[i].value_len + 3;
    char *s = (char *)malloc(n), *p = s;
    if (!s)
        return NULL;
    for (size_t i = 0; i < req->header_count; ++i) {
        const port_header *h = &req->headers[i];
        memcpy(p, h->name, h->name_len), p += h->name_len;
        *p++ = ':', *p++ = ' ';
        memcpy(p, h->value, h->value_len), p += h->value_len;
        *p++ = '\n';
    }
    *p = 0;
    return s;
}

/* "name: value\n"… to headers; they point into `text`. */
static size_t splitHeaders(char *text, port_header *out, size_t cap) {
    size_t n = 0;
    for (char *p = text; *p && n < cap;) {
        char *end = strchr(p, '\n'), *colon = strstr(p, ": ");
        if (!end)
            break;
        if (colon && colon < end) {
            out[n].name = p, out[n].name_len = (size_t)(colon - p);
            out[n].value = colon + 2, out[n].value_len = (size_t)(end - colon - 2);
            ++n;
        }
        p = end + 1;
    }
    return n;
}

int port_http_perform(
    const port_http_request *req, const port_http_handler *h, char *detail, size_t detail_cap
) {
    if (detail && detail_cap)
        detail[0] = 0;
    if (port_cancel_is_set(req->cancel))
        return PORT_E_CANCELLED;
    char *headers = joinHeaders(req);
    if (!headers)
        return PORT_E_NOMEM;
    exchange x = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, NULL, NULL, 0};
    MAIN_THREAD_EM_ASM(
        { Module.httpStart($0, UTF8ToString($1), UTF8ToString($2), UTF8ToString($3), $4, $5); },
        &x,
        req->method,
        req->url,
        headers,
        req->body,
        req->body_len
    );
    free(headers);

    const double end = req->timeout_ms > 0 ? emscripten_get_now() + req->timeout_ms : 0;
    int          rc  = PORT_OK;
    pthread_mutex_lock(&x.lock);
    while (!x.done && rc == PORT_OK) {
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        t.tv_nsec += 100 * 1000000;
        if (t.tv_nsec >= 1000000000)
            t.tv_nsec -= 1000000000, ++t.tv_sec;
        pthread_cond_timedwait(&x.cond, &x.lock, &t);
        if (!x.done && port_cancel_is_set(req->cancel))
            rc = PORT_E_CANCELLED;
        else if (!x.done && end && emscripten_get_now() > end)
            rc = PORT_E_TIMEOUT;
    }
    pthread_mutex_unlock(&x.lock);
    if (rc != PORT_OK) /* after this the page never touches x again */
        MAIN_THREAD_EM_ASM({ Module.httpStop($0); }, &x);

    if (rc == PORT_OK && !x.status) {
        rc = PORT_E_CONNECT;
        if (detail && detail_cap)
            snprintf(detail, detail_cap, "%s", x.head ? x.head : "");
    } else if (rc == PORT_OK) {
        port_header  list[64];
        const size_t n = x.head ? splitHeaders(x.head, list, 64) : 0;
        if (h->on_head && h->on_head(h->user, x.status, list, n))
            rc = PORT_E_ABORTED;
        else if (x.len && h->on_body && h->on_body(h->user, x.body, x.len))
            rc = PORT_E_ABORTED;
    }
    free(x.head);
    free(x.body);
    pthread_cond_destroy(&x.cond);
    pthread_mutex_destroy(&x.lock);
    return rc;
}

/* ── WebSocket ─────────────────────────────────────────────────────────── */

int port_ws_connect(
    const char        *url,
    const port_header *headers,
    size_t             header_count,
    int32_t            timeout_ms,
    port_cancel       *cancel,
    port_ws          **out,
    char              *detail,
    size_t             detail_cap
) {
    (void)url, (void)headers, (void)header_count, (void)timeout_ms, (void)cancel;
    *out = NULL;
    if (detail && detail_cap)
        snprintf(detail, detail_cap, "no live connection in the browser");
    return PORT_E_UNSUPPORTED;
}

int port_ws_recv(port_ws *ws, port_ws_message *out) {
    (void)ws, (void)out;
    return PORT_E_CLOSED;
}

void port_ws_message_free(port_ws_message *m) {
    free(m->data);
    m->data = NULL;
}

int port_ws_send(port_ws *ws, const void *data, size_t n, int text) {
    (void)ws, (void)data, (void)n, (void)text;
    return PORT_E_CLOSED;
}

int port_ws_ping(port_ws *ws, const void *data, size_t n) {
    (void)ws, (void)data, (void)n;
    return PORT_E_NOSYS;
}

int port_ws_close(port_ws *ws, int code) {
    (void)ws, (void)code;
    return PORT_OK;
}

void port_ws_abort(port_ws *ws) {
    (void)ws;
}

void port_ws_destroy(port_ws *ws) {
    (void)ws;
}

int port_net_loopback_port(void) {
    return 0;
}

void port_net_release(void) {}
