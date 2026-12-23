// SPDX-License-Identifier: MIT
#ifndef _priv_h_
#define _priv_h_

#include <stdbool.h>
#include "esp32_iap.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"

#ifdef CONFIG_IAP_AUTO_REBOOT
#define AUTO_REBOOT true
#else
#define AUTO_REBOOT false
#endif

#define IDLE_TICKS pdMS_TO_TICKS(CONFIG_IAP_IDLE_TIMEOUT_S * 1000)

#define STR_(x) #x
#define STR(x) STR_(x)

/* Module part of the log tags: each file defines TAG as IAP_TAG "[<feature>]", the core as IAP_TAG. */
#define IAP_TAG "[iap]"

typedef void (*iap_job_t)(void* arg);
typedef bool (*iap_tick_t)(TickType_t now, TickType_t* wait);

const esp_partition_t* iap_get_next_partition(void);
esp_err_t iap_mark_confirmed(iap_confirm_by_t by);
void iap_wake(void);
void iap_set_tick(iap_tick_t tick);

#ifdef CONFIG_IAP_CONSOLE
esp_err_t iap_console_init(void);
#endif

#if CONFIG_IAP_WEB || CONFIG_IAP_FS
esp_err_t iap_run_job(iap_job_t job, void* arg);
#endif

#if CONFIG_IAP_WEB
bool iap_expire_idle(void);
#endif

#if CONFIG_IAP_WEB || CONFIG_IAP_CONSOLE
esp_err_t iap_apply(void);
#endif

#if CONFIG_IAP_FS
bool iap_is_ready(void);
#endif

#if CONFIG_IAP_HTTP
#ifdef CONFIG_IAP_HTTP_AUTO_INSTALL
#define AUTO_INSTALL true
#else
#define AUTO_INSTALL false
#endif

#define IAP_HTTP_RESULT_MAX 96
/*
 * The longest check interval, a week: keeps every deadline under 2^31 ticks, which the task
 * compares as a signed difference. A plain number: the web UI quotes it into JSON.
 */
#define IAP_HTTP_INTERVAL_MAX_MIN 10080

size_t iap_get_head_len(void);
iap_reason_t iap_check_head(const void* head, char* version, size_t size, bool* newer);
bool iap_check_version(const char* version);
void iap_emit_checked(const iap_check_t* res);
bool iap_get_pending_version(char* version, size_t size);
void iap_http_init(void);
esp_err_t iap_http_save(const char* url, unsigned interval_s);
esp_err_t iap_http_validate_token(const char* token);
esp_err_t iap_http_set_token(const char* token);
bool iap_http_has_token(void);
esp_err_t iap_http_once(const char* url, bool install);
bool iap_http_describe_result(const iap_http_status_t* hs, char* buf, size_t size);
char* iap_http_copy_url(void);
#endif

#endif
