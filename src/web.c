// SPDX-License-Identifier: MIT
/**
 * @file web.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief Web plug-in: the routes an app registers on its own esp_http_server for browser updates.
 * @details iap_web_get_routes() hands out the routes; the app registers them, behind its own access check
 *          when needed. They serve a minimal fallback upload page, a JSON API (status, upload, server
 *          settings, check, install, apply) and the upload element for a web shell. An upload is handed to
 *          the library task as an asynchronous request, one at a time, so no server handler waits on flash
 *          work; a second upload meanwhile is refused.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include <inttypes.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include "priv.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if CONFIG_IAP_HTTP
#include "esp_timer.h"
#include "cJSON.h"
#include "logic.h"
#endif

#if CONFIG_IAP_HTTP
/* cJSON parses nesting by recursion, about 64 bytes of stack per level: the default limit of 1000
 * lets a small body overflow any task stack. Bodies are checked first (iap_is_json_bounded()); this
 * keeps every other parse in the firmware bounded too. */
#if CONFIG_CJSON_NESTING_LIMIT > 16
#error "Set CONFIG_CJSON_NESTING_LIMIT=16 (or less) in sdkconfig.defaults: deeper nesting can overflow the stack."
#endif
#endif

#define TAG IAP_TAG "[web]"

/*
 * How long linger() reads what the client still sends after the answer; enough on a local network
 * for the answer to arrive and be acknowledged. A setting only if a product needs another.
 */
#define LINGER_MS 2000

#if CONFIG_IAP_HTTP
/* Room for a URL whose every character is escaped, and the rest of the body. */
#define HTTP_BODY_MAX (2 * CONFIG_IAP_HTTP_URL_MAX + 2 * CONFIG_IAP_HTTP_TOKEN_MAX + 160)
/* Members of a POST /api/iap object at most; it knows three keys. */
#define HTTP_BODY_ITEMS_MAX 8
/* Time for the whole settings body, which comes with the headers. */
#define BODY_US (10 * 1000000LL)
#define GET_BODY_MAX (768 + HTTP_BODY_MAX)
#ifdef CONFIG_IAP_HTTP_ALLOW_PLAIN
#define URL_RULE "not an http:// or https:// URL"
#else
#define URL_RULE "not an https:// URL"
#endif
#else
#define GET_BODY_MAX 768
#endif

#define ST_OK "200 OK"
#define ST_BAD "400 Bad Request"
#define ST_TIMEOUT "408 Request Timeout"
#define ST_CONFLICT "409 Conflict"
#define ST_TOO_LARGE "413 Content Too Large"
#define ST_ERROR "500 Internal Server Error"
#define ST_UNAVAILABLE "503 Service Unavailable"

/* A web upload was handed to the library task and has not finished: until then no other starts. */
static atomic_bool s_active;

typedef struct
{
    char* p;
    size_t size;
    size_t n;
} out_t;

static void put(out_t* o, const char* fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);

    int r = vsnprintf(o->p + o->n, o->size - o->n, fmt, ap);

    va_end(ap);
    if (r > 0)
    {
        o->n += (size_t)r < o->size - o->n ? (size_t)r : o->size - o->n - 1;
    }
}

/* A JSON string, quotes included: versions and project names are whatever the build was given. */
static void put_str(out_t* o, const char* s)
{
    put(o, "\"");
    for (; *s != '\0'; s++)
    {
        unsigned char c = (unsigned char)*s;

        if (c == '"' || c == '\\')
        {
            put(o, "\\%c", c);
        }
        else if (c < 0x20)
        {
            put(o, "\\u%04x", c);
        }
        else
        {
            put(o, "%c", c);
        }
    }
    put(o, "\"");
}

static esp_err_t send_json(httpd_req_t* req, const char* status, const char* body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t send_ok(httpd_req_t* req)
{
    return send_json(req, ST_OK, "{\"ok\":true}");
}

static esp_err_t send_error(httpd_req_t* req, const char* status, const char* msg)
{
    char body[128];
    out_t o = {.p = body, .size = sizeof(body)};

    put(&o, "{\"ok\":false,\"error\":");
    put_str(&o, msg);
    put(&o, "}");
    return send_json(req, status, body);
}

static const char* result_status(iap_reason_t reason)
{
    switch (reason)
    {
        case IAP_INSTALLED: return ST_OK;
        case IAP_TOO_LARGE: return ST_TOO_LARGE;
        case IAP_ABORTED: return ST_CONFLICT;
        case IAP_TIMEOUT: return ST_TIMEOUT;
        case IAP_FLASH_ERROR: return ST_ERROR;
        default: return ST_BAD;
    }
}

static void send_begin_error(httpd_req_t* req, esp_err_t err)
{
    switch (err)
    {
        case ESP_ERR_INVALID_STATE:
            send_error(req, ST_CONFLICT, "another update is running");
            break;
        case ESP_ERR_OTA_ALREADY_IN_PROGRESS:
            send_error(req, ST_CONFLICT, "another OTA holds the partition");
            break;
        case ESP_ERR_INVALID_SIZE:
            send_error(req, ST_TOO_LARGE, "larger than the partition");
            break;
        default:
            send_error(req, ST_ERROR, esp_err_to_name(err));
            break;
    }
}

/**
 * @param err The iap_begin() result; with ESP_OK the session's outcome is answered.
 */
static void answer(httpd_req_t* req, esp_err_t err)
{
    iap_status_t st;

    if (err != ESP_OK)
    {
        send_begin_error(req, err);
        return;
    }
    iap_get_status(&st);
    if (st.last.reason == IAP_INSTALLED)
    {
        send_json(req, ST_OK, AUTO_REBOOT ? "{\"ok\":true,\"reboot\":true}" : "{\"ok\":true,\"reboot\":false}");
    }
    else
    {
        send_error(req, result_status(st.last.reason), iap_describe_reason(st.last.reason));
    }
}

/*
 * Leaves the connection to the server: shutting the socket down makes the server see it end and
 * close it itself. Closing it by descriptor from here could hit another connection that took the
 * same descriptor meanwhile.
 */
static void drop(httpd_req_t* req)
{
    shutdown(httpd_req_to_sockfd(req), SHUT_RDWR);
}

/*
 * Ends a connection whose body is not read to its end, after the answer was sent. Closing with
 * unread data makes the stack reset the connection, and a client that gets the reset while still
 * sending drops the answer it had received. So: stop sending (the client sees the end of the
 * answer), read and discard for LINGER_MS or until the client closes, then drop().
 */
static void linger(httpd_req_t* req)
{
    int fd = httpd_req_to_sockfd(req);
    char sink[128];
    TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(LINGER_MS);

    shutdown(fd, SHUT_WR);
    for (;;)
    {
        int32_t left_ms = (int32_t)pdTICKS_TO_MS(end - xTaskGetTickCount());

        if (left_ms <= 0)
        {
            break;
        }

        struct timeval tv = {.tv_sec = left_ms / 1000, .tv_usec = (left_ms % 1000) * 1000};
        fd_set rd;

        FD_ZERO(&rd);
        FD_SET(fd, &rd);
        if (select(fd + 1, &rd, NULL, NULL, &tv) <= 0 || recv(fd, sink, sizeof(sink), 0) <= 0)
        {
            break;
        }
    }
    drop(req);
}

/**
 * @brief The upload, in the library task: receive the body into the session, answer, hand the
 *        connection back to the server.
 *
 * The body is read to its end even after the image was refused, so the browser gets the answer
 * (see linger()) and the connection stays usable; a body longer than any image is not drained but
 * answered and lingered. A sender that goes silent for CONFIG_IAP_IDLE_TIMEOUT_S, or a connection
 * that breaks, ends the upload without an answer.
 */
static void upload_job(void* arg)
{
    httpd_req_t* req = arg;
    const esp_partition_t* part = iap_get_next_partition();
    size_t left = req->content_len;
    char* buf = malloc(CONFIG_IAP_WEB_BUF);

    if (buf == NULL || part == NULL)
    {
        send_error(req, ST_UNAVAILABLE, buf == NULL ? "out of memory" : "no partition to update");
        linger(req);
        free(buf);
        atomic_store(&s_active, false);
        httpd_req_async_handler_complete(req);
        return;
    }

    esp_err_t err = iap_begin(left);
    bool open = err == ESP_OK;
    bool gone = false;
    bool too_long = false;
    TickType_t last = xTaskGetTickCount();

    while (left > 0)
    {
        if (!open && left > part->size)
        {
            too_long = true;
            break;
        }

        int n = httpd_req_recv(req, buf, left < CONFIG_IAP_WEB_BUF ? left : CONFIG_IAP_WEB_BUF);

        if (n == HTTPD_SOCK_ERR_TIMEOUT)
        {
            if (open ? iap_expire_idle() : xTaskGetTickCount() - last >= IDLE_TICKS)
            {
                /* The session, if any, is closed already: do not abort one opened since. */
                open = false;
                gone = true;
                break;
            }
            continue;
        }
        if (n <= 0)
        {
            gone = true;
            break;
        }
        last = xTaskGetTickCount();
        left -= (size_t)n;
        if (open && iap_write(buf, (size_t)n) != ESP_OK)
        {
            open = false;
        }
    }
    free(buf);

    if (gone)
    {
        if (open)
        {
            iap_abort();
        }
        ESP_LOGW(TAG, "Upload ended by the sender, %u bytes not received", (unsigned)left);
        drop(req);
    }
    else
    {
        if (open)
        {
            iap_end();
        }
        answer(req, err);
        if (too_long)
        {
            linger(req);
        }
    }
    atomic_store(&s_active, false);
    httpd_req_async_handler_complete(req);
}

/**
 * @brief POST /api/iap/upload, in the server task: hand the request to the library task and
 *        return, so the server goes on serving every other request during the upload.
 *
 * An update starts only when none runs: with a session open (any source) or a web upload not
 * finished, the request is refused at once with 409 and its connection closed (ESP_FAIL), as
 * reading the body would hold the server task. A client still sending then sees the connection
 * reset rather than the 409, so a page checks GET /api/iap before it sends.
 */
static esp_err_t upload_post(httpd_req_t* req)
{
    iap_status_t st;
    httpd_req_t* copy;

    iap_mark_confirmed(IAP_BY_WEB);
    if (req->content_len == 0)
    {
        return send_error(req, ST_BAD, "empty body");
    }
    iap_get_status(&st);
    if (st.open || atomic_exchange(&s_active, true))
    {
        send_error(req, ST_CONFLICT, "another update is running");
        return ESP_FAIL;
    }
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK)
    {
        atomic_store(&s_active, false);
        send_error(req, ST_UNAVAILABLE, "out of memory");
        return ESP_FAIL;
    }

    esp_err_t err = iap_run_job(upload_job, copy);

    if (err != ESP_OK)
    {
        /* Closed without reading the body: the server task must not wait for it. */
        send_error(copy, ST_UNAVAILABLE, err == ESP_ERR_INVALID_STATE ? "firmware update unavailable" : "busy");
        drop(copy);
        atomic_store(&s_active, false);
        httpd_req_async_handler_complete(copy);
    }
    return ESP_OK;
}

#if CONFIG_IAP_HTTP
/**
 * @brief The HTTP source's part of GET /api/iap (CONFIG_IAP_HTTP).
 *
 * The token itself never leaves the device: http_token_state says whether one is set, and
 * http_token_next names the form's Remove token action while one is.
 *
 * http_next names the action the page's single button runs: "install" when the last check found
 * a newer version to install by hand (CONFIG_IAP_HTTP_AUTO_INSTALL off) other than the one that
 * waits for a reboot, "check" when a URL is set, null (no button) without a URL or while an
 * update runs.
 */
static void put_http(out_t* o, const iap_status_t* st)
{
    iap_http_status_t hs;
    char* url = iap_http_copy_url();
    char result[IAP_HTTP_RESULT_MAX];

    iap_http_get_status(&hs);

    bool installed = iap_http_describe_result(&hs, result, sizeof(result));

    put(o, ",\"http_url\":");
    put_str(o, url != NULL ? url : "");
    put(o, ",\"http_interval\":%u,\"http_checked\":", hs.interval_s / 60);
    if (hs.checked_at_us == 0)
    {
        put(o, "\"\"");
    }
    else
    {
        static const struct
        {
            unsigned s;
            const char* unit;
        } units[] = {{86400, "d"}, {3600, "h"}, {60, "min"}, {1, "s"}};
        unsigned ago = (unsigned)((esp_timer_get_time() - hs.checked_at_us) / 1000000);
        size_t i = 0;

        while (ago < units[i].s && units[i].s > 1)
        {
            i++;
        }
        put(o, "\"%u %s ago\"", ago / units[i].s, units[i].unit);
    }
    put(o, ",\"http_result\":");
    put_str(o, result);
    put(o, ",\"http_status\":%d,\"http_version\":", hs.http_status);
    put_str(o, hs.version);

    bool install = !AUTO_INSTALL && hs.err == ESP_OK && hs.newer && !installed;
    bool token_set = iap_http_has_token();

    put(o, ",\"http_token_state\":\"%s\",\"http_token_next\":%s", token_set ? "Set" : "Not set",
        token_set ? "\"token_clear\"" : "null");
    put(o, ",\"http_next\":%s",
        url == NULL || url[0] == '\0' || st->open ? "null" : install ? "\"install\"" : "\"check\"");
    free(url);
}

static esp_err_t send_key_error(httpd_req_t* req, const char* key, const char* msg)
{
    char body[160];
    out_t o = {.p = body, .size = sizeof(body)};

    put(&o, "{\"ok\":false,\"key\":");
    put_str(&o, key);
    put(&o, ",\"error\":");
    put_str(&o, msg);
    put(&o, "}");
    return send_json(req, ST_BAD, body);
}

/* The request may carry a token: its strings are wiped before the memory goes back to the heap.
 * The object is flat (iap_is_json_bounded()), so its members are all there is to wipe. */
static void delete_json(cJSON* json)
{
    for (cJSON* item = json ? json->child : NULL; item; item = item->next)
    {
        if (cJSON_IsString(item) && item->valuestring)
        {
            explicit_bzero(item->valuestring, strlen(item->valuestring));
        }
    }
    cJSON_Delete(json);
}

/**
 * @brief POST /api/iap: { "http_url", "http_interval" (minutes) }, saved over the app's setting
 *        (iap_http_save()); an empty http_url clears the saved setting. A key left out keeps
 *        the value in use.
 */
static esp_err_t api_post(httpd_req_t* req)
{
    iap_mark_confirmed(IAP_BY_WEB);
    if (req->content_len == 0 || req->content_len > HTTP_BODY_MAX)
    {
        send_error(req, req->content_len == 0 ? ST_BAD : ST_TOO_LARGE, "body empty or too large");
        /* Closed without reading the body, which would hold the server task. */
        return req->content_len == 0 ? ESP_OK : ESP_FAIL;
    }

    char* text = malloc(req->content_len + 1);
    int64_t deadline = esp_timer_get_time() + BODY_US;
    size_t got = 0;

    if (text == NULL)
    {
        return send_error(req, ST_UNAVAILABLE, "out of memory");
    }
    while (got < req->content_len)
    {
        int n = esp_timer_get_time() < deadline ? httpd_req_recv(req, text + got, req->content_len - got) : -1;

        /* One receive timeout ends it, as the server does for headers, and so does the time for the
         * whole body: a stalled sender, or one sending a byte just within each timeout, must not hold
         * the server task, which serves every other request. */
        if (n <= 0)
        {
            explicit_bzero(text, got);
            free(text);
            return ESP_FAIL;
        }
        got += (size_t)n;
    }
    text[got] = '\0';

    cJSON* j = iap_is_json_bounded(text, 1, HTTP_BODY_ITEMS_MAX) ? cJSON_Parse(text) : NULL;

    /* The body may hold a token: wiped, not only freed. */
    explicit_bzero(text, got);
    free(text);
    if (!cJSON_IsObject(j))
    {
        delete_json(j);
        return send_error(req, ST_BAD, "not a flat JSON object");
    }

    iap_http_status_t hs;
    char* url = iap_http_copy_url();
    unsigned minutes;
    const cJSON* item;
    const char* token = NULL;
    bool setting = false;
    esp_err_t err = ESP_OK;

    iap_http_get_status(&hs);
    minutes = hs.interval_s / 60;
    cJSON_ArrayForEach(item, j)
    {
        const char* bad = NULL;

        if (strcmp(item->string, "http_url") == 0 && cJSON_IsString(item))
        {
            free(url);
            url = strdup(item->valuestring);
            setting = true;
        }
        else if (strcmp(item->string, "http_interval") == 0 && cJSON_IsNumber(item) && item->valuedouble >= 0 &&
                 item->valuedouble <= IAP_HTTP_INTERVAL_MAX_MIN && item->valuedouble == (int)item->valuedouble)
        {
            minutes = (unsigned)item->valueint;
            setting = true;
        }
        else if (strcmp(item->string, "http_token") == 0 && cJSON_IsString(item))
        {
            switch (iap_http_validate_token(item->valuestring))
            {
                case ESP_OK: token = item->valuestring; break;
                case ESP_ERR_INVALID_SIZE: bad = "too long"; break;
                default: bad = "no spaces or control characters"; break;
            }
        }
        else
        {
            bool known = strcmp(item->string, "http_url") == 0 || strcmp(item->string, "http_interval") == 0 ||
                         strcmp(item->string, "http_token") == 0;

            bad = known ? "invalid value" : "unknown key";
        }
        if (bad != NULL)
        {
            err = send_key_error(req, item->string, bad);
            delete_json(j);
            free(url);
            return err;
        }
    }
    if (url == NULL)
    {
        delete_json(j);
        return send_error(req, ST_UNAVAILABLE, "out of memory");
    }
    /* Only what the request names: a token alone must not save the app's URL as the page's. */
    if (setting)
    {
        err = iap_http_save(url, minutes * 60);
    }
    free(url);
    if (err == ESP_OK && token != NULL)
    {
        /* "" removes it, like POST /api/iap/token_clear. */
        err = iap_http_set_token(token);
    }
    delete_json(j);
    switch (err)
    {
        case ESP_OK: return send_ok(req);
        case ESP_ERR_INVALID_SIZE: return send_key_error(req, "http_url", "too long");
        case ESP_ERR_INVALID_ARG: return send_key_error(req, "http_url", URL_RULE);
        case ESP_ERR_NO_MEM: return send_error(req, ST_UNAVAILABLE, "out of memory");
        default: return send_error(req, ST_ERROR, esp_err_to_name(err));
    }
}

/**
 * @brief POST /api/iap/token_clear: remove the update server's access token.
 */
static esp_err_t api_token_clear(httpd_req_t* req)
{
    iap_mark_confirmed(IAP_BY_WEB);

    esp_err_t err = iap_http_set_token(NULL);

    return err == ESP_OK ? send_ok(req) : send_error(req, ST_ERROR, esp_err_to_name(err));
}

/**
 * @brief POST /api/iap/check: check the URL in use now (iap_http_check()); the result shows in
 *        GET /api/iap.
 */
static esp_err_t api_check(httpd_req_t* req)
{
    iap_mark_confirmed(IAP_BY_WEB);

    char* url = iap_http_copy_url();
    esp_err_t err = url == NULL ? ESP_ERR_NO_MEM : url[0] == '\0' ? ESP_ERR_NOT_FOUND : iap_http_check(url);

    free(url);
    switch (err)
    {
        case ESP_OK: return send_ok(req);
        case ESP_ERR_NOT_FOUND: return send_error(req, ST_CONFLICT, "no update server set");
        default: return send_error(req, ST_UNAVAILABLE, esp_err_to_name(err));
    }
}

/**
 * @brief POST /api/iap/install: install the newer version the last check found
 *        (iap_http_install()); the progress and result show in GET /api/iap.
 */
static esp_err_t api_install(httpd_req_t* req)
{
    iap_mark_confirmed(IAP_BY_WEB);

    esp_err_t err = atomic_load(&s_active) ? ESP_ERR_INVALID_STATE : iap_http_install();

    switch (err)
    {
        case ESP_OK: return send_ok(req);
        case ESP_ERR_NOT_FOUND: return send_error(req, ST_CONFLICT, "no newer version found");
        default: return send_error(req, ST_CONFLICT, "another update is running");
    }
}
#endif

/**
 * @brief GET /api/iap: the running firmware, the session and the last result.
 *
 * sha (the first 4 bytes of the ELF SHA-256, as the boot log shows them) tells builds of one
 * version apart: a page compares it with the file's to refuse the running build before sending.
 */
static esp_err_t api_get(httpd_req_t* req)
{
    const esp_app_desc_t* d = esp_app_get_description();
    const esp_partition_t* next = iap_get_next_partition();
    iap_status_t st;
    char* body = malloc(GET_BODY_MAX);
    out_t o = {.p = body, .size = GET_BODY_MAX};

    if (body == NULL)
    {
        return send_error(req, ST_UNAVAILABLE, "out of memory");
    }

    iap_mark_confirmed(IAP_BY_WEB);
    iap_get_status(&st);
    put(&o, "{\"version\":");
    put_str(&o, d->version);
    put(&o, ",\"project\":");
    put_str(&o, d->project_name);
    put(&o, ",\"sha\":\"%02x%02x%02x%02x\",\"running\":",
        d->app_elf_sha256[0], d->app_elf_sha256[1], d->app_elf_sha256[2], d->app_elf_sha256[3]);
    put_str(&o, esp_ota_get_running_partition()->label);
    put(&o, ",\"next\":");
    put_str(&o, next != NULL ? next->label : "");
    put(&o, ",\"max\":%u,\"state\":\"%s\",\"written\":%u,\"size\":%u,\"pending\":%s,\"last\":",
        next != NULL ? (unsigned)next->size : 0u, st.open ? "receiving" : "idle", (unsigned)st.written,
        (unsigned)st.size, st.pending ? "true" : "false");
    put_str(&o, iap_describe_reason(st.last.reason));
    put(&o, ",\"reboot\":%s", AUTO_REBOOT ? "true" : "false");
#if CONFIG_IAP_HTTP
    put_http(&o, &st);
#endif
    put(&o, "}");

    esp_err_t err = send_json(req, ST_OK, body);

    free(body);
    return err;
}

/**
 * @brief POST /api/iap/apply: reboot into the update that waits for a reboot, for products without
 *        CONFIG_IAP_AUTO_REBOOT (the pages offer it only then).
 */
static esp_err_t api_apply(httpd_req_t* req)
{
    iap_mark_confirmed(IAP_BY_WEB);

    esp_err_t err = atomic_load(&s_active) ? ESP_ERR_INVALID_STATE : iap_apply();

    switch (err)
    {
        case ESP_OK: return send_ok(req);
        case ESP_ERR_NOT_FOUND: return send_error(req, ST_CONFLICT, "no update waiting for a reboot");
        default: return send_error(req, ST_CONFLICT, "another update is running");
    }
}

#if CONFIG_IAP_WEB_FALLBACK || CONFIG_IAP_WEB_API
typedef struct
{
    const uint8_t* start;
    const uint8_t* end;
    const char* type;
    char etag[11];
} asset_t;

/**
 * @brief GET of a web file gzipped at build time.
 *
 * It changes with the firmware: the browser revalidates (no-cache) and the ETag (CRC of the gzip
 * data, which the build makes reproducible) answers 304 while it is the same. Only the server
 * task runs this.
 */
static esp_err_t asset_get(httpd_req_t* req)
{
    asset_t* a = req->user_ctx;
    char seen[64];

    iap_mark_confirmed(IAP_BY_WEB);
    if (a->etag[0] == '\0')
    {
        snprintf(a->etag, sizeof(a->etag), "\"%08" PRIx32 "\"", esp_rom_crc32_le(0, a->start, a->end - a->start));
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "ETag", a->etag);
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", seen, sizeof(seen)) == ESP_OK && strstr(seen, a->etag))
    {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_type(req, a->type);
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char*)a->start, a->end - a->start);
}
#endif

#if CONFIG_IAP_WEB_FALLBACK
extern const uint8_t fallback_start[] asm("_binary_fallback_html_gz_start");
extern const uint8_t fallback_end[] asm("_binary_fallback_html_gz_end");

static asset_t s_fallback = {.start = fallback_start, .end = fallback_end, .type = "text/html"};
#endif

#if CONFIG_IAP_WEB_API
static const char UI[] =
    "{\"schema\":1,\"sections\":["
    "{\"type\":\"status\",\"title\":\"Update status\",\"poll\":5000,\"fields\":["
    "{\"key\":\"version\",\"label\":\"Version\",\"summary\":true},"
    "{\"key\":\"running\",\"label\":\"Running partition\"},"
    "{\"key\":\"pending\",\"label\":\"Update pending\"},"
    "{\"key\":\"last\",\"label\":\"Last update\"}]},"
    "{\"type\":\"custom\",\"tag\":\"iap-upload\",\"src\":\"/iap/upload.js\",\"title\":\"Upload firmware\"}"
#if CONFIG_IAP_HTTP
    ",{\"type\":\"status\",\"title\":\"Update server\",\"poll\":5000,\"fields\":["
    "{\"key\":\"http_url\",\"label\":\"URL\"},"
    "{\"key\":\"http_interval\",\"label\":\"Checks\",\"unit\":\"min\",\"options\":[[0,\"On request only\"]]},"
    "{\"key\":\"http_checked\",\"label\":\"Last check\"},"
    "{\"key\":\"http_result\",\"label\":\"Result\"},"
    "{\"key\":\"http_token_state\",\"label\":\"Token\"}],"
    "\"actions\":[{\"key\":\"http\",\"state\":\"http_next\","
    "\"states\":[[\"check\",\"Check now\"],[\"install\",\"Install {http_version}\"]]}]},"
    "{\"type\":\"form\",\"title\":\"Update server settings\",\"fields\":["
    "{\"key\":\"http_url\",\"label\":\"URL (empty: the product's own)\",\"widget\":\"text\","
    "\"maxlength\":" STR(CONFIG_IAP_HTTP_URL_MAX) ",\"group\":\"http\"},"
    "{\"key\":\"http_interval\",\"label\":\"Check every (0: on request only)\",\"widget\":\"number\","
    "\"min\":0,\"max\":" STR(IAP_HTTP_INTERVAL_MAX_MIN) ",\"unit\":\"min\",\"group\":\"http\"},"
    "{\"key\":\"http_token\",\"label\":\"Token (empty: keep the one set)\",\"widget\":\"password\",\"secret\":true,"
    "\"maxlength\":" STR(CONFIG_IAP_HTTP_TOKEN_MAX) "}],"
    "\"actions\":[{\"key\":\"token_clear\",\"confirm\":true,\"state\":\"http_token_next\","
    "\"states\":[[\"token_clear\",\"Remove token\"]]}]}"
#endif
    "]}";

/**
 * @brief GET /api/iap/ui: the UI description of the HTTP/JSON contract (schema 1).
 */
static esp_err_t api_ui(httpd_req_t* req)
{
    iap_mark_confirmed(IAP_BY_WEB);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, UI, sizeof(UI) - 1);
}

extern const uint8_t upload_js_start[] asm("_binary_upload_js_gz_start");
extern const uint8_t upload_js_end[] asm("_binary_upload_js_gz_end");

static asset_t s_upload_js = {.start = upload_js_start, .end = upload_js_end, .type = "text/javascript"};
#endif

static const httpd_uri_t routes[] =
{
    { .uri = "/api/iap/upload", .method = HTTP_POST, .handler = upload_post },
    { .uri = "/api/iap", .method = HTTP_GET, .handler = api_get },
    { .uri = "/api/iap/apply", .method = HTTP_POST, .handler = api_apply },
#if CONFIG_IAP_HTTP
    { .uri = "/api/iap", .method = HTTP_POST, .handler = api_post },
    { .uri = "/api/iap/check", .method = HTTP_POST, .handler = api_check },
    { .uri = "/api/iap/install", .method = HTTP_POST, .handler = api_install },
    { .uri = "/api/iap/token_clear", .method = HTTP_POST, .handler = api_token_clear },
#endif
#if CONFIG_IAP_WEB_FALLBACK
    { .uri = "/iap", .method = HTTP_GET, .handler = asset_get, .user_ctx = &s_fallback },
#endif
#if CONFIG_IAP_WEB_API
    { .uri = "/api/iap/ui", .method = HTTP_GET, .handler = api_ui },
    { .uri = "/iap/upload.js", .method = HTTP_GET, .handler = asset_get, .user_ctx = &s_upload_js },
#endif
};

/**
 * @brief The web plug-in's routes, for the app's HTTP server; the library starts no server.
 *
 * Always: POST /api/iap/upload, GET /api/iap (state), POST /api/iap/apply. CONFIG_IAP_HTTP adds
 * the update server's setting POST /api/iap ({"http_url", "http_interval"} in minutes, saved over
 * the app's iap_http_start() and kept across restarts; an empty URL goes back to the app's;
 * "http_token" sets the access token, "" removes it, and only the keys given apply) and the
 * actions POST /api/iap/check, /api/iap/install and /api/iap/token_clear. The token is never
 * sent back: GET /api/iap has http_token_state ("Set" / "Not set") only. CONFIG_IAP_WEB_FALLBACK
 * adds the update page GET /iap, CONFIG_IAP_WEB_API the web shell's GET /api/iap/ui and
 * /iap/upload.js (with CONFIG_IAP_HTTP, the update server's cards too).
 *
 * POST /api/iap/upload takes the raw .bin as the body (Content-Length required) and answers
 * {"ok":true,"reboot":bool} or {"ok":false,"error":"..."} with 400 (image refused, truncated,
 * corrupt), 408, 409 (another update is running), 413 (larger than the partition), 500 or 503.
 * The upload runs in the library task (the server's async request support), so the server keeps
 * serving every other request meanwhile; the events come from the library task too. An update
 * starts only when none runs: during one, any upload is refused with 409 (see upload_post()).
 *
 * Any request to these routes confirms firmware that is unconfirmed after an update (see
 * iap_init()): a page served here shows the device can be updated again. It runs in the server
 * task, once per boot: one otadata write, some tens of ms. An upload is confirmed before it
 * starts, as no update can start while the firmware is unconfirmed.
 *
 * Logins are the app's: add the routes with the access it wants (for example behind a web
 * framework's login). The server must allow one more open socket per upload in progress.
 *
 * @param count Set to the number of routes.
 *
 * @return The route table (static).
 */
const httpd_uri_t* iap_web_get_routes(size_t* count)
{
    *count = sizeof(routes) / sizeof(routes[0]);
    return routes;
}
