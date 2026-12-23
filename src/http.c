// SPDX-License-Identifier: MIT
/**
 * @file http.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief HTTP source: checks an update server, on request or periodically, and installs a newer image.
 * @details The URL gives either the image itself or a JSON manifest (version, url, optional auth carrying the
 *          next access token), told apart by the content. A check reads only the image head or the manifest
 *          to judge the version; an install streams the image into the session. The server URL, the interval
 *          and the token are kept in NVS. Periodic checks run from the library task, with retries that
 *          double up to the interval after a failure. Requests use https unless plain http is allowed in
 *          Kconfig, follow a bounded number of redirects, and carry the token only to its own origin.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include "priv.h"

#ifdef CONFIG_IAP_HTTP

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "logic.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "freertos/semphr.h"
#include "cJSON.h"
#include "nvs.h"

/* cJSON parses nesting by recursion, about 64 bytes of stack per level: the default limit of 1000
 * lets a small manifest overflow the task stack. Manifests are checked first (iap_is_json_bounded());
 * this keeps every other parse in the firmware bounded too. */
#if CONFIG_CJSON_NESTING_LIMIT > 16
#error "Set CONFIG_CJSON_NESTING_LIMIT=16 (or less) in sdkconfig.defaults: deeper nesting can overflow the stack."
#endif

/* Room for members a manifest tool adds besides version, url and auth: a few levels, a few dozen values. */
#define MANIFEST_DEPTH_MAX 4
#define MANIFEST_ITEMS_MAX 64

#define TAG IAP_TAG "[http]"
#define URL_MAX CONFIG_IAP_HTTP_URL_MAX
#define VER_MAX IMAGE_NAME_LEN
/* The interval is set in minutes (web page, console); 0 checks on request only. */
#define MIN_INTERVAL_S 60
#define MAX_INTERVAL_S (IAP_HTTP_INTERVAL_MAX_MIN * 60)
/*
 * The first retry after a check that failed, doubling up to the interval: soon enough after a
 * short outage, and capped by the interval the app chose, so not a setting of its own.
 */
#define RETRY_FIRST_S 30
/*
 * A file host redirects once or twice (GitHub releases: once, to signed storage); more means a
 * loop or a misconfigured server.
 */
#define MAX_REDIRECTS 5
#define NVS_NAMESPACE "iap"
#define NVS_KEY_URL "http_url"
#define NVS_KEY_INTERVAL "http_int"
#define NVS_KEY_TOKEN "http_token"
#define TOKEN_MAX CONFIG_IAP_HTTP_TOKEN_MAX
#define AUTH_LEN (sizeof("Bearer ") + TOKEN_MAX)
/* The work block: target, work, next, origin, location (URL_MAX + 1 each), then the header value. */
#define BLOCK_LEN (5 * (URL_MAX + 1) + AUTH_LEN)

#ifdef CONFIG_IAP_HTTP_ALLOW_PLAIN
#define ALLOW_PLAIN true
#else
#define ALLOW_PLAIN false
#endif

/* What the last request of a check did with the access token. */
typedef enum
{
    AUTH_NONE,
    AUTH_SENT,
    AUTH_PLAIN,
    AUTH_OTHER_HOST
} auth_t;

/*
 * The API functions check and copy their arguments under lock and wake the library task; all
 * network work runs in that task (tick()), one check or install at a time.
 *
 * URLs are on the heap: the ones kept (url, once_url, found_url, refused_url) at their own
 * length, NULL for none; the five the task works with (target: where the work starts, work: the
 * current hop, next: a redirect or a manifest's image URL, origin: the server's URL the token
 * belongs to, location: the Location header) in one block of CONFIG_IAP_HTTP_URL_MAX each, with
 * the Authorization value after them, for the duration of the work. Those belong to the task
 * alone; the header value is wiped before the block is freed.
 */
static struct
{
    SemaphoreHandle_t lock;
    StaticSemaphore_t lock_buf;
    const char* ca;
    bool started;
    char* url;
    unsigned interval_s;
    char* app_url;
    unsigned app_interval_s;
    bool saved;
    TickType_t due;
    unsigned backoff_s;
    char* once_url;
    bool once_install;
    bool install_req;
    int64_t checked_at_us;
    esp_err_t err;
    int http_status;
    char version[VER_MAX + 1];
    bool newer;
    char* found_url;
    char* token;
    auth_t auth_last;
    unsigned gen;
    unsigned target_gen;
    char refused_version[VER_MAX + 1];
    char* refused_url;
    char* target;
    char* work;
    char* next;
    char* origin;
    char* location;
    char* auth;
    bool location_long;
    int status;
    auth_t auth_hop;
} h;

static void lock(void)
{
    xSemaphoreTake(h.lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(h.lock);
}

/**
 * @brief Replace *dst with a copy of src (NULL clears it). Under lock.
 *
 * @return false when out of memory; *dst is then cleared.
 */
static bool dup_into(char** dst, const char* src)
{
    free(*dst);
    *dst = src != NULL ? strdup(src) : NULL;
    return src == NULL || *dst != NULL;
}

static const char* or_empty(const char* s)
{
    return s != NULL ? s : "";
}

/**
 * @return ESP_OK, ESP_ERR_INVALID_ARG (empty, not https, http without CONFIG_IAP_HTTP_ALLOW_PLAIN,
 *         malformed) or ESP_ERR_INVALID_SIZE (longer than CONFIG_IAP_HTTP_URL_MAX).
 */
static esp_err_t url_ok(const char* url)
{
    if (url == NULL || url[0] == '\0')
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(url) > URL_MAX)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    url_res_t r = iap_check_url(url, ALLOW_PLAIN);

    if (r == URL_PLAIN)
    {
        ESP_LOGW(TAG, "Refused %s: plain http needs CONFIG_IAP_HTTP_ALLOW_PLAIN", url);
    }
    return r == URL_OK ? ESP_OK : ESP_ERR_INVALID_ARG;
}

/* The Location header of a redirect: esp_http_client does not hand response headers out. */
static esp_err_t on_event(esp_http_client_event_t* evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER && strcasecmp(evt->header_key, "Location") == 0)
    {
        h.location_long = strlcpy(h.location, evt->header_value, URL_MAX + 1) > URL_MAX;
    }
    return ESP_OK;
}

static bool is_redirect(int status)
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

static void close_url(esp_http_client_handle_t c)
{
    if (c != NULL)
    {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
    }
}

/**
 * @brief Open h.target for reading, with the response headers fetched. Redirects are followed by
 *        hand, each one checked like the URL itself, so that https cannot lead to plain http.
 *
 * @param length Receives the content length, 0 when the server gives none.
 *
 * @return The open client, h.work its final URL; or NULL with *err set. h.status: the status
 *         code of the last response, 0 without one.
 */
static esp_http_client_handle_t open_url(int64_t* length, esp_err_t* err)
{
    const char* ca;

    h.status = 0;
    h.auth_hop = AUTH_NONE;
    lock();
    ca = h.ca;
    unlock();
#ifndef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
    if (ca == NULL)
    {
        ESP_LOGE(TAG, "No CA: give one with iap_http_set_ca(), or turn on CONFIG_MBEDTLS_CERTIFICATE_BUNDLE");
        *err = ESP_ERR_INVALID_STATE;
        return NULL;
    }
#endif
    strlcpy(h.work, h.target, URL_MAX + 1);
    for (int hop = 0; hop <= MAX_REDIRECTS; hop++)
    {
        esp_http_client_config_t cfg = {
            .url = h.work,
            .timeout_ms = CONFIG_IAP_HTTP_TIMEOUT_MS,
            .buffer_size = CONFIG_IAP_HTTP_BUF,
            /*
             * The request line carries the URL and one header the token; each has to fit whole.
             * Signed URLs of storage services and long tokens do not fit the default 512 bytes.
             */
            .buffer_size_tx = (int)(strlen(h.work) + strlen(h.auth)) + 512,
            .disable_auto_redirect = true,
            .event_handler = on_event,
            .cert_pem = ca,
#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
            .crt_bundle_attach = ca == NULL ? esp_crt_bundle_attach : NULL,
#endif
        };
        esp_http_client_handle_t c = esp_http_client_init(&cfg);

        if (c == NULL)
        {
            *err = ESP_ERR_NO_MEM;
            return NULL;
        }
        if (h.auth[0] == '\0')
        {
            h.auth_hop = AUTH_NONE;
        }
        else if (iap_is_same_origin(h.work, h.origin))
        {
            h.auth_hop = esp_http_client_set_header(c, "Authorization", h.auth) == ESP_OK ? AUTH_SENT : AUTH_NONE;
        }
        else
        {
            h.auth_hop = strncasecmp(h.work, "http://", 7) == 0 ? AUTH_PLAIN : AUTH_OTHER_HOST;
        }
        h.location[0] = '\0';
        h.location_long = false;
        *err = esp_http_client_open(c, 0);
        if (*err != ESP_OK)
        {
            ESP_LOGW(TAG, "%s: %s", h.work, esp_err_to_name(*err));
            esp_http_client_cleanup(c);
            return NULL;
        }
        *length = esp_http_client_fetch_headers(c);

        int status = esp_http_client_get_status_code(c);

        h.status = status;
        if (status == 200)
        {
            if (*length < 0)
            {
                *length = 0;
            }
            return c;
        }
        close_url(c);
        if (!is_redirect(status))
        {
            ESP_LOGW(TAG, "%s: HTTP %d", h.work, status);
            *err = ESP_ERR_INVALID_RESPONSE;
            return NULL;
        }
        if (h.location_long || h.location[0] == '\0' ||
            iap_resolve_url(h.work, h.location, h.next, URL_MAX + 1) != URL_OK)
        {
            ESP_LOGW(TAG, "%s: HTTP %d with a missing, too long or bad Location", h.work, status);
            *err = h.location_long ? ESP_ERR_INVALID_SIZE : ESP_ERR_INVALID_RESPONSE;
            return NULL;
        }
        *err = url_ok(h.next);
        if (*err != ESP_OK)
        {
            ESP_LOGW(TAG, "%s: redirect to %s refused", h.work, h.next);
            return NULL;
        }
        ESP_LOGI(TAG, "HTTP %d to %s", status, h.next);
        strlcpy(h.work, h.next, URL_MAX + 1);
    }
    ESP_LOGW(TAG, "%s: more than %d redirects", h.target, MAX_REDIRECTS);
    *err = ESP_ERR_INVALID_RESPONSE;
    return NULL;
}

/**
 * @brief One read, with CONFIG_IAP_HTTP_TIMEOUT_MS as the longest silence.
 *
 * esp_http_client_read() returns what it got before a timeout as a normal read, and reports the
 * timeout only on the next call, so a stalled server would be waited for twice as long. A read
 * that took the whole timeout and came back short with the content incomplete counts as the
 * stall here. A slow server that keeps sending fills the buffer however long that takes, so it
 * is not taken for one.
 *
 * @return The bytes read, 0 at the end of the content, -1 on an error, a timeout or a stall.
 */
static int read_some(esp_http_client_handle_t c, char* buf, int size)
{
    int64_t t0 = esp_timer_get_time();
    int n = esp_http_client_read(c, buf, size);

    if (n < 0 || (n == 0 && !esp_http_client_is_complete_data_received(c)))
    {
        return -1;
    }
    if (n < size && esp_timer_get_time() - t0 >= CONFIG_IAP_HTTP_TIMEOUT_MS * 1000LL &&
        !esp_http_client_is_complete_data_received(c))
    {
        return -1;
    }
    return n;
}

/**
 * @brief Read until buf is full, the end of the content or an error.
 *
 * @return The bytes read, or -1 on an error (timeout, connection lost).
 */
static int read_full(esp_http_client_handle_t c, char* buf, int size)
{
    int got = 0;

    while (got < size)
    {
        int n = read_some(c, buf + got, size - got);

        if (n < 0)
        {
            return -1;
        }
        if (n == 0)
        {
            return got;
        }
        got += n;
    }
    return got;
}

/**
 * @return true for a result an image gets every time it is tried, so the periodic checks skip it
 *         until its version or URL changes; false for one a later try can change (transfer cut off
 *         or timed out, flash error, another session in the way).
 */
static bool refused_for_good(iap_reason_t reason)
{
    switch (reason)
    {
        case IAP_NOT_APP:
        case IAP_WRONG_CHIP:
        case IAP_WRONG_PROJECT:
        case IAP_SAME_BUILD:
        case IAP_FAILED_BEFORE:
        case IAP_BAD_VERSION:
        case IAP_OLDER:
        case IAP_BELOW_FLOOR:
        case IAP_TEST_REFUSED:
        case IAP_TOO_LARGE:
        case IAP_INVALID:
            return true;
        default:
            return false;
    }
}

/**
 * @brief Stream the rest of an open image into a session; buf already holds its first n bytes.
 *        The session ends whatever happens, with IAP_EVENT_END.
 *
 * A transfer that ends before the server said it would (or, without a length, before the end of
 * a chunked body) is aborted rather than ended, so it is not taken for a corrupt image, which
 * would count as refused for good.
 */
static void install(esp_http_client_handle_t c, char* buf, int n, int64_t length, const char* version)
{
    esp_err_t err = iap_begin((size_t)length);
    iap_status_t st;

    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "No session for %s: %s", version, esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "Installing %s from %s", version, h.work);
    for (;;)
    {
        if (n > 0 && iap_write(buf, (size_t)n) != ESP_OK)
        {
            /* Closed with its reason. */
            break;
        }
        n = read_some(c, buf, CONFIG_IAP_HTTP_BUF);
        if (n < 0)
        {
            ESP_LOGW(TAG, "Download of %s cut off", version);
            iap_abort();
            break;
        }
        if (n == 0)
        {
            iap_end();
            break;
        }
    }
    iap_get_status(&st);
    if (refused_for_good(st.last.reason))
    {
        lock();
        strlcpy(h.refused_version, version, sizeof(h.refused_version));
        if (!dup_into(&h.refused_url, h.found_url))
        {
            h.refused_version[0] = '\0';
        }
        unlock();
        ESP_LOGW(TAG, "%s refused (%s): the periodic checks skip it until its version or URL changes",
            version, iap_describe_reason(st.last.reason));
    }
}

/**
 * @brief Keep url as the image a check found (h.found_url).
 */
static esp_err_t set_found(const char* url)
{
    lock();

    bool ok = dup_into(&h.found_url, url);

    unlock();
    return ok ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t store_token(const char* token, bool from_manifest);

#if CONFIG_IAP_HTTP_TOKEN_ROTATE
/**
 * @brief Take the token a manifest gives ("auth"), so a fleet moves to a new token before the old
 *        one runs out: only from a manifest the current token was sent for (https, the server's
 *        own host), and only when it differs (no NVS write on every check). An empty or malformed
 *        value is ignored: a manifest never removes the token. A leaked old token reads the new
 *        one too, so this does not help after a leak.
 */
static void take_token(const cJSON* auth)
{
    if (auth == NULL)
    {
        return;
    }
    if (h.auth_hop != AUTH_SENT)
    {
        ESP_LOGW(TAG, "%s: \"auth\" ignored: the manifest was not read with the token", h.work);
        return;
    }
    if (!cJSON_IsString(auth) || auth->valuestring[0] == '\0' || iap_http_validate_token(auth->valuestring) != ESP_OK)
    {
        ESP_LOGW(TAG, "%s: \"auth\" ignored: not a token string", h.work);
        return;
    }
    lock();

    bool same = h.token != NULL && strcmp(h.token, auth->valuestring) == 0;

    unlock();
    if (!same)
    {
        esp_err_t err = store_token(auth->valuestring, true);

        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "New access token not kept: %s", esp_err_to_name(err));
        }
    }
}
#endif

/**
 * @brief Parse a manifest into its version and the absolute URL of its image (h.found_url).
 *
 * Only version, url and auth are read; other members are ignored, within MANIFEST_DEPTH_MAX levels of
 * nesting and MANIFEST_ITEMS_MAX values in all. A size or a digest would repeat
 * what the session checks anyway: the length against the partition, and esp_ota_end() on the
 * whole image.
 */
static esp_err_t parse_manifest(const char* text, char* version)
{
    if (!iap_is_json_bounded(text, MANIFEST_DEPTH_MAX, MANIFEST_ITEMS_MAX))
    {
        ESP_LOGW(TAG, "%s: not a JSON object, or nested deeper than %d levels or over %d values", h.work,
                 MANIFEST_DEPTH_MAX, MANIFEST_ITEMS_MAX);
        return ESP_ERR_INVALID_RESPONSE;
    }

    cJSON* root = cJSON_Parse(text);
    const cJSON* v = cJSON_GetObjectItemCaseSensitive(root, "version");
    const cJSON* u = cJSON_GetObjectItemCaseSensitive(root, "url");
    esp_err_t err;

#if CONFIG_IAP_HTTP_TOKEN_ROTATE
    if (cJSON_IsString(v) && cJSON_IsString(u))
    {
        take_token(cJSON_GetObjectItemCaseSensitive(root, "auth"));
    }
#endif

    if (!cJSON_IsString(v) || !cJSON_IsString(u) || v->valuestring[0] == '\0')
    {
        ESP_LOGW(TAG, "%s: not a manifest with \"version\" and \"url\" strings", h.work);
        err = ESP_ERR_INVALID_RESPONSE;
    }
    else if (strlen(v->valuestring) > VER_MAX)
    {
        ESP_LOGW(TAG, "%s: version longer than %d characters", h.work, VER_MAX);
        err = ESP_ERR_INVALID_SIZE;
    }
    else
    {
        strlcpy(version, v->valuestring, VER_MAX + 1);
        switch (iap_resolve_url(h.work, u->valuestring, h.next, URL_MAX + 1))
        {
            case URL_OK:
                err = url_ok(h.next);
                break;
            case URL_TOO_LONG:
                err = ESP_ERR_INVALID_SIZE;
                break;
            default:
                err = ESP_ERR_INVALID_ARG;
                break;
        }
        if (err == ESP_OK)
        {
            err = set_found(h.next);
        }
        else
        {
            ESP_LOGW(TAG, "%s: image URL \"%s\" refused (%s)", h.work, u->valuestring, esp_err_to_name(err));
        }
    }
    /* "auth" holds a token whether it was taken or not. */
    const cJSON* a = cJSON_GetObjectItemCaseSensitive(root, "auth");
    if (cJSON_IsString(a))
    {
        explicit_bzero(a->valuestring, strlen(a->valuestring));
    }
    cJSON_Delete(root);
    return err;
}

/**
 * @brief Read and judge a manifest whose first n bytes are in buf.
 */
static esp_err_t read_manifest(esp_http_client_handle_t c, const char* buf, int n, char* version, bool* newer)
{
    char* text = malloc(CONFIG_IAP_HTTP_MANIFEST_MAX + 1);
    esp_err_t err = ESP_OK;
    int rest = 0;
    char extra;

    if (text == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    /* The head read to tell a manifest from an image can be longer than the smallest setting. */
    if (n <= CONFIG_IAP_HTTP_MANIFEST_MAX)
    {
        memcpy(text, buf, n);
        rest = read_full(c, text + n, CONFIG_IAP_HTTP_MANIFEST_MAX - n);
    }
    if (rest < 0)
    {
        err = ESP_ERR_TIMEOUT;
    }
    else if (n > CONFIG_IAP_HTTP_MANIFEST_MAX ||
             (n + rest == CONFIG_IAP_HTTP_MANIFEST_MAX && read_full(c, &extra, 1) != 0))
    {
        ESP_LOGW(TAG, "%s: manifest larger than %d bytes", h.work, CONFIG_IAP_HTTP_MANIFEST_MAX);
        err = ESP_ERR_INVALID_SIZE;
    }
    else
    {
        text[n + rest] = '\0';
        err = parse_manifest(text, version);
        *newer = err == ESP_OK && iap_check_version(version);
    }
    /* A manifest may carry a token ("auth"). */
    explicit_bzero(text, CONFIG_IAP_HTTP_MANIFEST_MAX + 1);
    free(text);
    return err;
}

/**
 * @brief The periodic schedule after a check: the interval when the server was reached and
 *        understood, else 30 s doubling up to the interval. Under lock.
 */
static void schedule(esp_err_t err)
{
    if (err == ESP_OK)
    {
        h.backoff_s = 0;
    }
    else
    {
        h.backoff_s = h.backoff_s == 0 ? RETRY_FIRST_S : h.backoff_s * 2;
        if (h.backoff_s > h.interval_s)
        {
            h.backoff_s = h.interval_s;
        }
    }
    h.due = xTaskGetTickCount() + (TickType_t)(err == ESP_OK ? h.interval_s : h.backoff_s) * configTICK_RATE_HZ;
}

/**
 * @brief One check of h.target: fetch, judge, report (IAP_EVENT_CHECKED), then install when wanted.
 *
 * @param periodic A periodic check: skips an image refused before and sets the next one.
 * @param install_newer Install a newer version, else only report it.
 */
static void check(bool periodic, bool install_newer)
{
    char* buf = malloc(CONFIG_IAP_HTTP_BUF);
    char version[VER_MAX + 1] = "";
    int64_t length = 0;
    bool newer = false;
    bool image = false;
    esp_err_t err = ESP_ERR_NO_MEM;
    esp_http_client_handle_t c = NULL;
    int n = 0;

    if (buf != NULL)
    {
        c = open_url(&length, &err);
    }
    if (c != NULL)
    {
        n = read_full(c, buf, (int)iap_get_head_len());
        err = n < 0 ? ESP_ERR_TIMEOUT : ESP_OK;
    }
    if (c != NULL && err == ESP_OK)
    {
        switch (iap_classify_fetch((const uint8_t*)buf, (size_t)n))
        {
            case FETCH_IMAGE:
            {
                if (n < (int)iap_get_head_len())
                {
                    ESP_LOGW(TAG, "%s: an image shorter than its head", h.work);
                    err = ESP_ERR_INVALID_RESPONSE;
                    break;
                }
                image = true;

                iap_reason_t why = iap_check_head(buf, version, sizeof(version), &newer);

                if (why == IAP_NOT_APP || why == IAP_WRONG_CHIP || why == IAP_WRONG_PROJECT)
                {
                    /* Not this firmware's image: a mistake on the server, not "up to date". */
                    ESP_LOGW(TAG, "%s: %s", h.work, iap_describe_reason(why));
                    err = ESP_ERR_INVALID_RESPONSE;
                    break;
                }
                if (why != IAP_NONE)
                {
                    ESP_LOGI(TAG, "%s: %s %s", h.work, version, iap_describe_reason(why));
                }
                err = set_found(h.work);
                break;
            }
            case FETCH_MANIFEST:
            {
                err = read_manifest(c, buf, n, version, &newer);
                break;
            }
            default:
            {
                ESP_LOGW(TAG, "%s: neither an image nor a manifest", h.work);
                err = ESP_ERR_INVALID_RESPONSE;
                break;
            }
        }
    }

    /* Reached and understood: the update path works. */
    if (err == ESP_OK)
    {
        iap_mark_confirmed(IAP_BY_HTTP);
    }

    fetch_action_t act = FETCH_NONE;
    iap_check_t res = {.err = err, .http_status = h.status, .version = err == ESP_OK ? version : "",
                       .newer = err == ESP_OK && newer};
    char waiting[VER_MAX + 1];

    iap_get_pending_version(waiting, sizeof(waiting));
    lock();

    bool stale = h.gen != h.target_gen;

    if (stale)
    {
        dup_into(&h.found_url, NULL);
    }
    else
    {
        if (err == ESP_OK)
        {
            act = iap_decide_fetch(newer, install_newer, periodic, version, or_empty(h.found_url), h.refused_version,
                or_empty(h.refused_url), waiting);
        }
        h.checked_at_us = esp_timer_get_time();
        h.err = err;
        h.http_status = res.http_status;
        h.auth_last = h.auth_hop;
        strlcpy(h.version, res.version, sizeof(h.version));
        h.newer = res.newer;
        if (periodic)
        {
            schedule(err);
        }
    }
    unlock();

    if (stale)
    {
        ESP_LOGW(TAG, "%s: result dropped: the URL changed meanwhile", h.target);
    }
    else if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "%s: %s, %s", h.target, version, act == FETCH_SKIP ? "newer but refused before: skipped" :
            act == FETCH_WAITING ? "newer, installed already and waiting for a reboot" :
            res.newer ? "newer" : "nothing newer");
    }
    iap_emit_checked(&res);

    if (act == FETCH_INSTALL && !image)
    {
        /* A manifest: the image is at the URL it names. */
        close_url(c);
        lock();
        strlcpy(h.target, or_empty(h.found_url), URL_MAX + 1);
        unlock();
        n = 0;
        c = open_url(&length, &err);
        if (c == NULL)
        {
            ESP_LOGW(TAG, "Install of %s: %s", version, esp_err_to_name(err));
        }
    }
    if (act == FETCH_INSTALL && c != NULL)
    {
        install(c, buf, n, length, version);
    }
    close_url(c);
    if (buf != NULL && !image)
    {
        /* It held the start of a manifest, which may carry a token. */
        explicit_bzero(buf, CONFIG_IAP_HTTP_BUF);
    }
    free(buf);
}

/**
 * @brief The install iap_http_install() asked for: the image the last check found.
 */
static void install_found(void)
{
    char* buf = malloc(CONFIG_IAP_HTTP_BUF);
    char version[VER_MAX + 1];
    int64_t length = 0;
    esp_err_t err = ESP_ERR_NO_MEM;
    esp_http_client_handle_t c = NULL;

    lock();
    strlcpy(h.target, or_empty(h.found_url), URL_MAX + 1);
    strlcpy(version, h.version, sizeof(version));
    unlock();
    if (buf != NULL)
    {
        c = open_url(&length, &err);
    }
    if (c != NULL)
    {
        install(c, buf, 0, length, version);
    }
    else
    {
        ESP_LOGW(TAG, "Install of %s: %s", version, esp_err_to_name(err));
    }
    close_url(c);
    free(buf);
}

/**
 * @brief The work of the HTTP source in the library task: a check asked for, an install asked
 *        for, then the periodic check when due; one per turn.
 */
static bool tick(TickType_t now, TickType_t* wait)
{
    bool once;
    bool inst;
    bool due;
    bool install_newer;

    lock();
    once = h.once_url != NULL;
    install_newer = once ? h.once_install : AUTO_INSTALL;
    inst = !once && h.install_req;
    if (inst && !(h.err == ESP_OK && h.newer && h.found_url != NULL))
    {
        /* A check in between found nothing newer any more. */
        ESP_LOGW(TAG, "Install dropped: the last check found nothing newer");
        h.install_req = false;
        inst = false;
    }
    due = !once && !inst && h.started && (int32_t)(h.due - now) <= 0;
    if (h.started && (int32_t)(h.due - now) > 0 && (TickType_t)(h.due - now) < *wait)
    {
        *wait = h.due - now;
    }
    unlock();
    if (!once && !inst && !due)
    {
        return false;
    }

    char* block = malloc(BLOCK_LEN);

    lock();
    if (block != NULL)
    {
        h.target = block;
        h.work = block + (URL_MAX + 1);
        h.next = block + 2 * (URL_MAX + 1);
        h.origin = block + 3 * (URL_MAX + 1);
        h.location = block + 4 * (URL_MAX + 1);
        h.auth = block + 5 * (URL_MAX + 1);
        strlcpy(h.target, once ? h.once_url : inst ? or_empty(h.found_url) : h.url, URL_MAX + 1);
        strlcpy(h.origin, or_empty(h.url), URL_MAX + 1);
        if (h.token != NULL)
        {
            snprintf(h.auth, AUTH_LEN, "Bearer %s", h.token);
        }
        else
        {
            h.auth[0] = '\0';
        }
        h.target_gen = h.gen;
    }
    if (once)
    {
        dup_into(&h.once_url, NULL);
    }
    if (inst)
    {
        h.install_req = false;
    }
    if (block == NULL && due)
    {
        /* Tried again like a server not reached. */
        schedule(ESP_ERR_NO_MEM);
    }
    unlock();

    if (block == NULL)
    {
        ESP_LOGW(TAG, "No memory for a %s", inst ? "download" : "check");
        if (!inst)
        {
            iap_check_t res = {.err = ESP_ERR_NO_MEM, .version = "", .newer = false};

            iap_emit_checked(&res);
        }
    }
    else if (inst)
    {
        install_found();
    }
    else
    {
        check(due, install_newer);
    }
    if (block != NULL)
    {
        explicit_bzero(h.auth, AUTH_LEN);
    }
    free(block);
    h.target = h.work = h.next = h.origin = h.location = h.auth = NULL;
    return true;
}

static void load_saved(void);

void iap_http_init(void)
{
    h.lock = xSemaphoreCreateMutexStatic(&h.lock_buf);
    h.err = ESP_ERR_NOT_FOUND;
    load_saved();
    iap_set_tick(tick);
}

/**
 * @brief Drop the last result and the image it found: they came with another URL or token.
 *        A check still running drops its result (check()); an install already writing goes on.
 *        Under lock.
 */
static void forget_result(void)
{
    h.gen++;
    h.checked_at_us = 0;
    h.err = ESP_ERR_NOT_FOUND;
    h.http_status = 0;
    h.auth_last = AUTH_NONE;
    h.version[0] = '\0';
    h.newer = false;
    h.install_req = false;
    dup_into(&h.found_url, NULL);
}

/**
 * @brief Make url and interval_s the ones in use; with an interval, check at once. Under lock.
 *
 * @return false when out of memory (no URL then).
 */
static bool use(const char* url, unsigned interval_s)
{
    if (strcmp(or_empty(url), or_empty(h.url)) != 0)
    {
        forget_result();
    }

    bool ok = dup_into(&h.url, url);

    h.interval_s = interval_s;
    h.backoff_s = 0;
    h.due = xTaskGetTickCount();
    h.started = ok && url != NULL && interval_s != 0;
    return ok;
}

/**
 * @brief Write a string under key, or erase it for NULL (a key already gone is fine).
 */
static esp_err_t nvs_put(nvs_handle_t n, const char* key, const char* value)
{
    esp_err_t err = value != NULL ? nvs_set_str(n, key, value) : nvs_erase_key(n, key);

    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

static esp_err_t interval_ok(unsigned interval_s)
{
    return interval_s == 0 || (interval_s >= MIN_INTERVAL_S && interval_s <= MAX_INTERVAL_S) ? ESP_OK
                                                                                             : ESP_ERR_INVALID_ARG;
}

static esp_err_t setting_ok(const char* url, unsigned interval_s)
{
    esp_err_t err = url_ok(url);

    return err != ESP_OK ? err : interval_ok(interval_s);
}

/**
 * @brief Load the setting saved by iap_http_save(), which then applies, with the first check
 *        30 s later. Called by iap_init(), after NVS is up; an entry that no longer passes the
 *        checks is ignored.
 */
static void load_saved(void)
{
    nvs_handle_t n;
    size_t len = 0;
    uint32_t interval_s = 0;
    char* url = NULL;

    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &n) != ESP_OK)
    {
        return;
    }
    if (nvs_get_str(n, NVS_KEY_URL, NULL, &len) == ESP_OK && nvs_get_u32(n, NVS_KEY_INTERVAL, &interval_s) == ESP_OK &&
        (url = malloc(len)) != NULL && nvs_get_str(n, NVS_KEY_URL, url, &len) == ESP_OK &&
        setting_ok(url, interval_s) == ESP_OK)
    {
        lock();
        h.saved = use(url, interval_s);
        /* At boot the network is rarely up yet: a check now would wait out its timeout and fail. */
        h.due = xTaskGetTickCount() + (TickType_t)RETRY_FIRST_S * configTICK_RATE_HZ;
        unlock();
        ESP_LOGI(TAG, "Saved setting: %s, %s", url, interval_s != 0 ? "periodic" : "checks on request only");
    }
    free(url);

    char* token = NULL;

    len = 0;
    if (nvs_get_str(n, NVS_KEY_TOKEN, NULL, &len) == ESP_OK && len > 1 && len <= TOKEN_MAX + 1 &&
        (token = malloc(len)) != NULL && nvs_get_str(n, NVS_KEY_TOKEN, token, &len) == ESP_OK)
    {
        lock();
        dup_into(&h.token, token);
        unlock();
        ESP_LOGI(TAG, "Access token loaded");
    }
    else if (len > TOKEN_MAX + 1)
    {
        ESP_LOGW(TAG, "Saved access token longer than CONFIG_IAP_HTTP_TOKEN_MAX: not used");
    }
    if (token != NULL)
    {
        explicit_bzero(token, len);
        free(token);
    }
    nvs_close(n);
}

/**
 * @brief Set the server the app ships with: check url now and then every interval_s, in the
 *        library task (see CONFIG_IAP_HTTP).
 *
 * Each check ends with IAP_EVENT_CHECKED; its http_status is the status code of the last response
 * (of the last redirect hop: 401 for a token the server refused, 429 for a rate limit), 0 when
 * none came (not reached, TLS refused). A newer version is installed at once with
 * CONFIG_IAP_HTTP_AUTO_INSTALL, else iap_http_install() installs it. A server that cannot be
 * reached is tried again after 30 s, then twice as long each time up to interval_s. An image
 * refused for good (signature, project, version rules) is not fetched again by the periodic
 * checks until its version or URL changes, or the device restarts. Calling again replaces the URL
 * and the interval and checks at once.
 *
 * A setting saved from the web page (iap_http_save()) takes precedence and survives restarts:
 * while one is saved, this call only records url and interval_s as the ones to go back to when
 * it is cleared.
 *
 * @param url https:// (http:// with CONFIG_IAP_HTTP_ALLOW_PLAIN) URL of the image or of a
 *            manifest; copied.
 * @param interval_s From 60 to 604800 (a week), or 0: no periodic checks and none now, the URL
 *            serves the checks asked for (the web page's Check now).
 *
 * @return ESP_ERR_INVALID_STATE before iap_init(), ESP_ERR_INVALID_ARG (URL refused, interval out
 *         of range), ESP_ERR_INVALID_SIZE (URL longer than CONFIG_IAP_HTTP_URL_MAX),
 *         ESP_ERR_NO_MEM.
 */
esp_err_t iap_http_start(const char* url, unsigned interval_s)
{
    if (h.lock == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = setting_ok(url, interval_s);

    if (err != ESP_OK)
    {
        return err;
    }
    lock();

    bool ok = dup_into(&h.app_url, url);
    bool saved = h.saved;

    h.app_interval_s = interval_s;
    if (ok && !saved)
    {
        ok = use(url, interval_s);
    }
    unlock();
    if (!ok)
    {
        return ESP_ERR_NO_MEM;
    }
    if (saved)
    {
        ESP_LOGI(TAG, "Keeping the saved setting over %s", url);
    }
    iap_wake();
    return ESP_OK;
}

/**
 * @brief Save the server setting (the web page's), which applies at once and at every start,
 *        over the app's iap_http_start(); NULL or "" clears it and goes back to the app's.
 *
 * @return As iap_http_start(); NVS errors.
 */
esp_err_t iap_http_save(const char* url, unsigned interval_s)
{
    bool clear = url == NULL || url[0] == '\0';
    esp_err_t err = ESP_OK;
    nvs_handle_t n;

    if (h.lock == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!clear)
    {
        err = setting_ok(url, interval_s);
    }
    if (err == ESP_OK)
    {
        err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &n);
    }
    if (err != ESP_OK)
    {
        return err;
    }
    err = nvs_put(n, NVS_KEY_URL, clear ? NULL : url);
    if (err == ESP_OK)
    {
        err = clear ? nvs_put(n, NVS_KEY_INTERVAL, NULL) : nvs_set_u32(n, NVS_KEY_INTERVAL, interval_s);
    }
    if (err == ESP_OK)
    {
        err = nvs_commit(n);
    }
    nvs_close(n);
    if (err != ESP_OK)
    {
        return err;
    }
    lock();
    h.saved = !clear;

    bool ok = clear ? use(h.app_url, h.app_url != NULL ? h.app_interval_s : 0) : use(url, interval_s);

    unlock();
    ESP_LOGI(TAG, "%s", clear ? "Saved setting cleared: back to the app's" : "Setting saved");
    iap_wake();
    return ok ? ESP_OK : ESP_ERR_NO_MEM;
}

/**
 * @brief Check a token before it is set (iap_http_set_token()), so a caller can refuse a request
 *        whole before anything applies.
 *
 * @return ESP_OK, ESP_ERR_INVALID_SIZE (over CONFIG_IAP_HTTP_TOKEN_MAX), ESP_ERR_INVALID_ARG (a
 *         space or a control character, which could split the header).
 */
esp_err_t iap_http_validate_token(const char* token)
{
    if (strlen(token) > TOKEN_MAX)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    for (const char* c = token; *c != '\0'; c++)
    {
        if ((unsigned char)*c <= 0x20 || (unsigned char)*c >= 0x7F)
        {
            return ESP_ERR_INVALID_ARG;
        }
    }
    return ESP_OK;
}

/**
 * @brief Set the access token for the update server, kept in NVS (key "http_token" of the "iap"
 *        namespace, which production can also write); NULL or "" removes it. A changed token
 *        drops the last result like a changed URL (forget_result()) and, with periodic checks,
 *        checks at once.
 *
 * The token is sent as "Authorization: Bearer <token>", only over https and only to the host of
 * the URL set for the server (iap_is_same_origin()); it is never logged nor handed out.
 *
 * Always Bearer, with no header or prefix setting, and no expiry kept: an expiry comes only in
 * server-specific headers (GitHub's), and the source treats every server alike. There is no public
 * call for the app: the token belongs to the device's download setting, set on the device (web
 * page, console) or written into NVS in production.
 *
 * @return ESP_ERR_INVALID_STATE before iap_init(), the errors of iap_http_validate_token(), an NVS
 *         error, ESP_ERR_NO_MEM.
 */
esp_err_t iap_http_set_token(const char* token)
{
    if (h.lock == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (token != NULL && token[0] != '\0')
    {
        esp_err_t err = iap_http_validate_token(token);

        if (err != ESP_OK)
        {
            return err;
        }
    }
    return store_token(token, false);
}

/**
 * @brief Keep a checked token (NULL or "": none) in NVS and use it from the next request on.
 *
 * @param from_manifest Given by the server's manifest (CONFIG_IAP_HTTP_TOKEN_ROTATE): the check
 *        that read it keeps its result, since the old token served it.
 */
static esp_err_t store_token(const char* token, bool from_manifest)
{
    bool clear = token == NULL || token[0] == '\0';
    nvs_handle_t n;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &n);

    if (err != ESP_OK)
    {
        return err;
    }
    err = nvs_put(n, NVS_KEY_TOKEN, clear ? NULL : token);
    if (err == ESP_OK)
    {
        err = nvs_commit(n);
    }
    nvs_close(n);
    if (err != ESP_OK)
    {
        return err;
    }
    lock();

    bool changed = strcmp(or_empty(h.token), clear ? "" : token) != 0;

    if (h.token != NULL)
    {
        explicit_bzero(h.token, strlen(h.token));
    }

    bool ok = dup_into(&h.token, clear ? NULL : token);

    if (changed && !from_manifest)
    {
        forget_result();
        if (h.started)
        {
            h.backoff_s = 0;
            h.due = xTaskGetTickCount();
        }
    }
    unlock();
    ESP_LOGI(TAG, "%s", from_manifest ? "Access token replaced by the one the server's manifest gives" :
             clear ? "Access token removed" : changed ? "Access token set" : "Access token unchanged");
    if (!from_manifest)
    {
        iap_wake();
    }
    return ok ? ESP_OK : ESP_ERR_NO_MEM;
}

bool iap_http_has_token(void)
{
    if (h.lock == NULL)
    {
        return false;
    }
    lock();

    bool set = h.token != NULL;

    unlock();
    return set;
}

/**
 * @param auth What the request that got the status did with the access token.
 *
 * @return What an error status means to the person reading it; NULL for one without a
 *         common meaning.
 */
static const char* status_text(int status, auth_t auth)
{
    if (status == 401 || status == 403 || status == 404)
    {
        /* A token kept back explains the refusal better than the status itself. */
        if (auth == AUTH_PLAIN)
        {
            return "the token is not sent over plain http";
        }
        if (auth == AUTH_OTHER_HOST)
        {
            return "the token is only sent to the host of the server's URL";
        }
    }
    switch (status)
    {
        case 401: return auth == AUTH_SENT ? "unauthorized: the token was refused (expired or revoked)"
                                               : "unauthorized: the server wants a valid token";
        case 403: return auth == AUTH_SENT ? "forbidden: the token has no access here, or rate limited"
                                               : "forbidden: no access, or rate limited";
        case 404: return auth == AUTH_SENT ? "not found, or the token cannot read it" : "not found";
        case 429: return "rate limited: check less often";
        default: return status >= 500 ? "server error" : NULL;
    }
}

/**
 * @brief The last check in words, for the update page and the console: "" before any.
 *
 * @return true when the newer version it found is installed already and waits for a reboot (a
 *         second download would gain nothing).
 */
bool iap_http_describe_result(const iap_http_status_t* hs, char* buf, size_t size)
{
    char waiting[sizeof(hs->version)];
    bool installed = hs->err == ESP_OK && hs->newer && iap_get_pending_version(waiting, sizeof(waiting)) &&
                     strcmp(waiting, hs->version) == 0;

    buf[0] = '\0';
    if (hs->checked_at_us == 0)
    {
        return installed;
    }
    if (hs->err == ESP_OK)
    {
        snprintf(buf, size, installed ? "Version %s installed: runs after a reboot" :
                 hs->newer ? "Version %s available" : "Up to date (server has %s)", hs->version);
    }
    else if (hs->http_status >= 400)
    {
        lock();

        const char* why = status_text(hs->http_status, h.auth_last);

        unlock();
        snprintf(buf, size, "Failed: HTTP %d%s%s", hs->http_status, why != NULL ? ", " : "", why != NULL ? why : "");
    }
    else
    {
        snprintf(buf, size, "Failed: %s", esp_err_to_name(hs->err));
    }
    return installed;
}

/**
 * @brief Stop the periodic checks.
 *
 * A check or a download already running is not stopped: it completes, and may install. To stop
 * an install, call iap_abort(), which ends any session whatever its source.
 *
 * @return ESP_ERR_INVALID_STATE before iap_init().
 */
esp_err_t iap_http_stop(void)
{
    if (h.lock == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    h.started = false;
    unlock();
    return ESP_OK;
}

/**
 * @brief Check url once, now, in the library task; the periodic checks are left as they are.
 *
 * Unlike them it also tries an image refused before. A newer version is installed as with
 * iap_http_start(). The result is IAP_EVENT_CHECKED; a check asked for while another one waits
 * replaces it.
 *
 * @param url As for iap_http_start(); required.
 *
 * @return ESP_ERR_INVALID_STATE before iap_init(), ESP_ERR_INVALID_ARG (no URL, URL refused),
 *         ESP_ERR_INVALID_SIZE, ESP_ERR_NO_MEM.
 */
esp_err_t iap_http_check(const char* url)
{
    return iap_http_once(url, AUTO_INSTALL);
}

/**
 * @brief iap_http_check() with the choice made by the caller: install a newer version, or only
 *        report it.
 */
esp_err_t iap_http_once(const char* url, bool install)
{
    if (h.lock == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = url_ok(url);

    if (err != ESP_OK)
    {
        return err;
    }
    lock();

    bool ok = dup_into(&h.once_url, url);

    h.once_install = install;
    unlock();
    if (!ok)
    {
        return ESP_ERR_NO_MEM;
    }
    iap_wake();
    return ESP_OK;
}

/**
 * @brief Install the newer version the last check found, in the library task; for
 *        CONFIG_IAP_HTTP_AUTO_INSTALL off. The result is IAP_EVENT_END.
 *
 * It is dropped, with a log, when a check that runs before it finds nothing newer.
 *
 * @return ESP_ERR_INVALID_STATE before iap_init() or while an update runs (any source: pressing
 *         Install again during a download would fetch the same image again), ESP_ERR_NOT_FOUND
 *         when the last check found nothing newer (or failed).
 */
esp_err_t iap_http_install(void)
{
    iap_status_t st;

    if (h.lock == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    iap_get_status(&st);
    if (st.open)
    {
        return ESP_ERR_INVALID_STATE;
    }
    lock();

    bool found = h.err == ESP_OK && h.newer && h.found_url != NULL;

    if (found)
    {
        h.install_req = true;
    }
    unlock();
    if (!found)
    {
        return ESP_ERR_NOT_FOUND;
    }
    iap_wake();
    return ESP_OK;
}

/**
 * @brief Verify servers against this CA instead of ESP-IDF's certificate bundle; NULL goes back
 *        to the bundle. Takes effect from the next connection.
 *
 * @param pem PEM text, NUL-terminated. Not copied: it must stay valid, as a string constant or an
 *            embedded file does.
 *
 * @return ESP_ERR_INVALID_STATE before iap_init().
 */
esp_err_t iap_http_set_ca(const char* pem)
{
    if (h.lock == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    h.ca = pem;
    unlock();
    return ESP_OK;
}

/**
 * @brief The periodic setting and the result of the last check; the URL comes from
 *        iap_http_get_url().
 *
 * @param status Receives it; err is ESP_ERR_INVALID_STATE before iap_init().
 */
void iap_http_get_status(iap_http_status_t* status)
{
    if (h.lock == NULL)
    {
        *status = (iap_http_status_t){.err = ESP_ERR_INVALID_STATE};
        return;
    }
    lock();
    status->started = h.started;
    status->interval_s = h.interval_s;
    status->checked_at_us = h.checked_at_us;
    status->err = h.err;
    status->http_status = h.http_status;
    strlcpy(status->version, h.version, sizeof(status->version));
    status->newer = h.newer;
    unlock();
}

/**
 * @brief The URL of the periodic checks, as given to iap_http_start() (kept after a stop).
 *
 * @param buf Receives it, cut to size - 1 characters; may be NULL when size is 0.
 *
 * @return Its length, as snprintf() does: a result of size or more means buf was too small;
 *         0 without a URL.
 */
size_t iap_http_get_url(char* buf, size_t size)
{
    size_t n = 0;

    if (size > 0)
    {
        buf[0] = '\0';
    }
    if (h.lock == NULL)
    {
        return 0;
    }
    lock();
    if (h.url != NULL)
    {
        n = size > 0 ? strlcpy(buf, h.url, size) : strlen(h.url);
    }
    unlock();
    return n;
}

/**
 * @return A copy of the URL in use ("" for none) to free, or NULL when out of memory.
 */
char* iap_http_copy_url(void)
{
    size_t len = iap_http_get_url(NULL, 0);
    char* url = malloc(len + 1);

    if (url != NULL)
    {
        iap_http_get_url(url, len + 1);
    }
    return url;
}

#endif
