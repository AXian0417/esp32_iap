// SPDX-License-Identifier: MIT
#ifndef _esp32_iap_h_
#define _esp32_iap_h_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sdkconfig.h"
#include "esp_err.h"
#if CONFIG_IAP_HTTP
#include "esp_app_desc.h"
#endif
#if CONFIG_IAP_WEB
#include "esp_http_server.h"
#endif

typedef enum
{
    IAP_EVENT_BEGIN, /* param: const iap_begin_info_t* */
    IAP_EVENT_PROGRESS, /* param: const iap_progress_t* */
    IAP_EVENT_END, /* param: const iap_result_t*; follows every BEGIN exactly once */
    IAP_EVENT_UNCONFIRMED, /* param: NULL */
    IAP_EVENT_CONFIRMED, /* param: const iap_confirm_by_t* */
    IAP_EVENT_CHECKED /* param: const iap_check_t* */
} iap_event_t;

typedef enum
{
    IAP_BY_APP,
    IAP_BY_WEB,
    IAP_BY_HTTP,
    IAP_BY_FS,
    IAP_BY_SESSION,
    IAP_BY_TIMEOUT
} iap_confirm_by_t;

typedef enum
{
    IAP_NONE,
    IAP_INSTALLED,
    IAP_ABORTED,
    IAP_TIMEOUT,
    IAP_NOT_APP,
    IAP_WRONG_CHIP,
    IAP_WRONG_PROJECT,
    IAP_SAME_BUILD,
    IAP_FAILED_BEFORE,
    IAP_BAD_VERSION,
    IAP_OLDER,
    IAP_BELOW_FLOOR,
    IAP_TEST_REFUSED,
    IAP_TOO_LARGE,
    IAP_TRUNCATED,
    IAP_INVALID,
    IAP_FLASH_ERROR
} iap_reason_t;

typedef struct
{
    size_t size; /* total image length given to iap_begin(); 0 when unknown */
    bool overwrite; /* an installed update that waits for a reboot is being overwritten */
} iap_begin_info_t;

typedef struct
{
    size_t written; /* bytes taken so far */
    size_t size; /* total image length; 0 when unknown */
} iap_progress_t;

typedef struct
{
    iap_reason_t reason; /* how the session ended */
    esp_err_t err; /* the error behind it; ESP_OK when installed or aborted */
} iap_result_t;

typedef struct
{
    esp_err_t err; /* ESP_OK when the server was reached and its answer understood */
    int http_status; /* status code of the last response (the last redirect hop); 0 without one */
    const char* version; /* the version the server has; "" on error */
    bool newer; /* that version is newer and would be installed */
} iap_check_t;

typedef struct
{
    bool open; /* a session runs, until its result is known */
    size_t written; /* bytes taken by the session */
    size_t size; /* the session's total image length; 0 when unknown */
    bool pending; /* an installed update waits for a reboot, whichever source installed it */
    iap_result_t last; /* the last session's result since boot; reason IAP_NONE before any */
} iap_status_t;

typedef void (*iap_event_cb_t)(iap_event_t event, const void* param);

esp_err_t iap_init(iap_event_cb_t cb);
esp_err_t iap_begin(size_t size);
esp_err_t iap_write(const void* data, size_t len);
esp_err_t iap_end(void);
esp_err_t iap_abort(void);
void iap_get_status(iap_status_t* status);
const char* iap_describe_reason(iap_reason_t reason);
esp_err_t iap_rollback(void);
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
esp_err_t iap_confirm(void);
#endif
#if CONFIG_IAP_HTTP
typedef struct
{
    bool started; /* periodic checks are on */
    unsigned interval_s; /* seconds between checks; 0: on request only */
    int64_t checked_at_us; /* esp_timer_get_time() of the last check; 0 before any */
    esp_err_t err; /* result of the last check; ESP_ERR_NOT_FOUND before any */
    int http_status; /* as in iap_check_t */
    char version[sizeof(((esp_app_desc_t*)0)->version) + 1]; /* the version the server has */
    bool newer; /* that version is newer and would be installed */
} iap_http_status_t;

esp_err_t iap_http_start(const char* url, unsigned interval_s);
esp_err_t iap_http_stop(void);
esp_err_t iap_http_check(const char* url);
esp_err_t iap_http_install(void);
esp_err_t iap_http_set_ca(const char* pem);
void iap_http_get_status(iap_http_status_t* status);
size_t iap_http_get_url(char* buf, size_t size);
#endif
#if CONFIG_IAP_FS
esp_err_t iap_fs_install(const char* path);
#endif
#if CONFIG_IAP_WEB
const httpd_uri_t* iap_web_get_routes(size_t* count);
#endif

#endif
