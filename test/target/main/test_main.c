// SPDX-License-Identifier: MIT
/**
 * @file test_main.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief On-device tests of the esp32_iap session API.
 * @details Prints one IAPTEST PASS or FAIL line per check and a summary line for a script to read. Covers
 *          refusals, declared and sent sizes, call order, an abort from another task, the idle timeout, the
 *          other OTA partition, the floor for test builds and write speed.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "esp32_iap.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

/*
 * On-device test of the esp32_iap session core. The image fed in is this firmware itself, read
 * from the running partition; header bytes are changed to make each refusal. A full install is
 * left to the HTTP upload test (a different build is needed for that).
 */

#define BLOCK 4096
#define DESC_OFF (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t))

static int passed;
static int failed;
static int n_begin;
static int n_end;
static int n_progress;
static iap_begin_info_t last_begin;
static iap_result_t last_end;
static char end_task[16];
static const esp_partition_t* run_part;
static size_t img_len;
static uint8_t buf[BLOCK];

#define CHECK(name, cond) check(name, (cond), __LINE__)

static void check(const char* name, bool ok, int line)
{
    if (ok)
    {
        passed++;
        printf("IAPTEST PASS %s\n", name);
    }
    else
    {
        failed++;
        printf("IAPTEST FAIL %s (line %d) last_end=%s/%s\n", name, line, iap_describe_reason(last_end.reason),
               esp_err_to_name(last_end.err));
    }
}

static void on_event(iap_event_t event, const void* param)
{
    switch (event)
    {
        case IAP_EVENT_BEGIN:
            n_begin++;
            last_begin = *(const iap_begin_info_t*)param;
            break;
        case IAP_EVENT_PROGRESS:
            n_progress++;
            break;
        case IAP_EVENT_END:
            n_end++;
            last_end = *(const iap_result_t*)param;
            strlcpy(end_task, pcTaskGetName(NULL), sizeof(end_task));
            break;
        case IAP_EVENT_UNCONFIRMED:
        case IAP_EVENT_CONFIRMED:
        case IAP_EVENT_CHECKED:
            break;
    }
}

typedef void (*mutate_t)(uint8_t* head);

static void m_version_99_new_sha(uint8_t* h)
{
    strcpy((char*)&h[DESC_OFF + offsetof(esp_app_desc_t, version)], "9.9");
    h[DESC_OFF + offsetof(esp_app_desc_t, app_elf_sha256)] ^= 0xFF;
}

static void m_not_app(uint8_t* h)
{
    h[0] = 0x00;
}

static void m_wrong_chip(uint8_t* h)
{
    h[offsetof(esp_image_header_t, chip_id)] ^= 0x01;
}

static void m_wrong_project(uint8_t* h)
{
    h[DESC_OFF + offsetof(esp_app_desc_t, project_name)] ^= 0x01;
}

static void m_older(uint8_t* h)
{
    m_version_99_new_sha(h);
    strcpy((char*)&h[DESC_OFF + offsetof(esp_app_desc_t, version)], "0.1");
}

static void m_bad_version(uint8_t* h)
{
    m_version_99_new_sha(h);
    strcpy((char*)&h[DESC_OFF + offsetof(esp_app_desc_t, version)], "abc");
}

static void m_test_below(uint8_t* h)
{
    m_version_99_new_sha(h);
    strcpy((char*)&h[DESC_OFF + offsetof(esp_app_desc_t, version)], "t0.9");
}

typedef struct
{
    esp_err_t begin;
    esp_err_t write;
    esp_err_t end;
    size_t sent;
} run_t;

/* Feed send bytes of the running image (the first block changed by m) in 4 KB blocks. */
static run_t run(size_t declared, size_t send, mutate_t m, bool end)
{
    run_t r = {.begin = ESP_OK, .write = ESP_OK, .end = ESP_FAIL, .sent = 0};

    r.begin = iap_begin(declared);
    if (r.begin != ESP_OK)
    {
        return r;
    }
    for (size_t off = 0; off < send; off += BLOCK)
    {
        size_t n = send - off < BLOCK ? send - off : BLOCK;

        ESP_ERROR_CHECK(esp_partition_read(run_part, off, buf, n));
        if (off == 0 && m != NULL)
        {
            m(buf);
        }
        r.write = iap_write(buf, n);
        if (r.write != ESP_OK)
        {
            return r;
        }
        r.sent += n;
    }
    if (end)
    {
        r.end = iap_end();
    }
    return r;
}

static void read_next_head(uint8_t* out, size_t n)
{
    ESP_ERROR_CHECK(esp_partition_read(esp_ota_get_next_update_partition(NULL), 0, out, n));
}

static void test_corrupt_full_image(void)
{
    int b = n_begin;
    int e = n_end;

    n_progress = 0;

    run_t r = run(img_len, img_len, m_version_99_new_sha, true);

    CHECK("corrupt: begin", r.begin == ESP_OK);
    CHECK("corrupt: BEGIN overwrite=false (no update pending)", n_begin == b + 1 && !last_begin.overwrite);
    CHECK("corrupt: head accepted, every block written", r.write == ESP_OK && r.sent == img_len);
    CHECK("corrupt: end fails validation", r.end == ESP_ERR_OTA_VALIDATE_FAILED);
    CHECK("corrupt: END reason INVALID once", n_end == e + 1 && last_end.reason == IAP_INVALID);
    CHECK("corrupt: 9-10 progress events at 10 %", n_progress >= 9 && n_progress <= 10);

    iap_status_t st;

    iap_get_status(&st);
    CHECK("corrupt: closed, nothing pending", !st.open && !st.pending && st.last.reason == IAP_INVALID);
}

static void test_refusal(const char* name, mutate_t m, iap_reason_t reason, esp_err_t err)
{
    uint8_t before[64];
    uint8_t after[64];
    char label[96];
    int e = n_end;

    read_next_head(before, sizeof(before));

    run_t r = run(img_len, img_len, m, true);

    read_next_head(after, sizeof(after));
    snprintf(label, sizeof(label), "%s: first write refused with %s", name, esp_err_to_name(err));
    CHECK(label, r.begin == ESP_OK && r.sent == 0 && r.write == err);
    snprintf(label, sizeof(label), "%s: END reason %s once", name, iap_describe_reason(reason));
    CHECK(label, n_end == e + 1 && last_end.reason == reason);
    snprintf(label, sizeof(label), "%s: nothing erased or written", name);
    CHECK(label, memcmp(before, after, sizeof(before)) == 0);
    snprintf(label, sizeof(label), "%s: later write refused (session closed)", name);
    CHECK(label, iap_write(buf, 16) == ESP_ERR_INVALID_STATE);
}

static void test_sizes(void)
{
    int b = n_begin;
    int e = n_end;
    const esp_partition_t* next = esp_ota_get_next_update_partition(NULL);

    CHECK("size: begin over the partition refused, no event",
          iap_begin(next->size + 1) == ESP_ERR_INVALID_SIZE && n_begin == b && n_end == e);

    run_t r = run(img_len, img_len / 2, m_version_99_new_sha, true);

    CHECK("size: end before the declared size is truncated",
          r.end == ESP_ERR_INVALID_SIZE && last_end.reason == IAP_TRUNCATED);

    r = run(1000, BLOCK, NULL, false);
    CHECK("size: write past the declared size refused",
          r.write == ESP_ERR_INVALID_SIZE && last_end.reason == IAP_TOO_LARGE);

    CHECK("size: empty session ends truncated", iap_begin(0) == ESP_OK && iap_end() == ESP_ERR_INVALID_SIZE &&
                                                last_end.reason == IAP_TRUNCATED);

    r = run(0, 200, m_version_99_new_sha, true);
    CHECK("size: shorter than a header ends truncated", r.end == ESP_ERR_INVALID_SIZE && last_end.reason == IAP_TRUNCATED);
}

static void test_calls(void)
{
    CHECK("calls: second iap_init refused", iap_init(on_event) == ESP_ERR_INVALID_STATE);
    CHECK("calls: abort without a session", iap_abort() == ESP_ERR_INVALID_STATE);
    CHECK("calls: write without a session", iap_write(buf, 1) == ESP_ERR_INVALID_STATE);
    CHECK("calls: end without a session", iap_end() == ESP_ERR_INVALID_STATE);
    CHECK("calls: first begin", iap_begin(0) == ESP_OK);
    CHECK("calls: second begin refused", iap_begin(0) == ESP_ERR_INVALID_STATE);
    CHECK("calls: write(NULL, n) refused", iap_write(NULL, 5) == ESP_ERR_INVALID_ARG);

    int e = n_end;

    CHECK("calls: abort", iap_abort() == ESP_OK && n_end == e + 1 && last_end.reason == IAP_ABORTED);
    CHECK("calls: write after abort refused", iap_write(buf, 1) == ESP_ERR_INVALID_STATE);
    CHECK("calls: a new session opens after abort", iap_begin(0) == ESP_OK && iap_abort() == ESP_OK);
}

static volatile esp_err_t writer_result;
static volatile bool writer_done;

static void writer_task(void* arg)
{
    run_t r = run(0, img_len, m_version_99_new_sha, false);

    writer_result = r.write;
    writer_done = true;
    vTaskDelete(NULL);
}

static void test_abort_from_another_task(void)
{
    int e = n_end;
    iap_status_t st;

    writer_done = false;
    xTaskCreate(writer_task, "writer", 4096, NULL, 5, NULL);
    do
    {
        vTaskDelay(1);
        iap_get_status(&st);
    } while (!writer_done && st.written < 64 * 1024);
    CHECK("abort mid-transfer: returns at once", iap_abort() == ESP_OK);
    while (!writer_done)
    {
        vTaskDelay(1);
    }
    CHECK("abort mid-transfer: writer told the session is gone", writer_result == ESP_ERR_INVALID_STATE);
    CHECK("abort mid-transfer: END ABORTED once", n_end == e + 1 && last_end.reason == IAP_ABORTED);
}

static void test_idle_timeout(void)
{
    int e = n_end;

    CHECK("idle: begin", iap_begin(0) == ESP_OK);
    vTaskDelay(pdMS_TO_TICKS((CONFIG_IAP_IDLE_TIMEOUT_S + 2) * 1000));

    iap_status_t st;

    iap_get_status(&st);
    CHECK("idle: END TIMEOUT from the iap task", n_end == e + 1 && last_end.reason == IAP_TIMEOUT &&
                                                 last_end.err == ESP_ERR_TIMEOUT && strcmp(end_task, "iap") == 0);
    CHECK("idle: session closed", !st.open);

    /* Writes keep the session alive past the timeout. */
    e = n_end;
    CHECK("idle: begin again", iap_begin(0) == ESP_OK);
    for (int i = 0; i < CONFIG_IAP_IDLE_TIMEOUT_S * 2; i++)
    {
        ESP_ERROR_CHECK(esp_partition_read(run_part, (size_t)i * 512, buf, 512));
        if (i == 0)
        {
            m_version_99_new_sha(buf);
        }
        if (iap_write(buf, 512) != ESP_OK)
        {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    iap_get_status(&st);
    CHECK("idle: writes every second keep it open", st.open && n_end == e);
    iap_abort();
}

static void test_other_ota(void)
{
    const esp_partition_t* next = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t h;
    int b = n_begin;

    ESP_ERROR_CHECK(esp_ota_begin(next, OTA_WITH_SEQUENTIAL_WRITES, &h));
    CHECK("other OTA: iap_begin refused, no event", iap_begin(0) == ESP_ERR_OTA_ALREADY_IN_PROGRESS && n_begin == b);
    esp_ota_abort(h);
    CHECK("other OTA: iap session opens once it is gone", iap_begin(0) == ESP_OK);
    CHECK("other OTA: refused while an iap session is open",
          esp_ota_begin(next, OTA_WITH_SEQUENTIAL_WRITES, &h) == ESP_ERR_OTA_ALREADY_IN_PROGRESS);
    iap_abort();
}

static void test_floor(void)
{
    nvs_handle_t h;
    char floor[33] = "";
    size_t len = sizeof(floor);

    if (nvs_open("iap", NVS_READONLY, &h) == ESP_OK)
    {
        nvs_get_str(h, "floor", floor, &len);
        nvs_close(h);
    }
    CHECK("floor: running release recorded", strcmp(floor, esp_app_get_description()->version) == 0);
}

static uint8_t perf_buf[64 * 1024];

/*
 * Throughput of a full image through iap_write() in blocks of a given size (the session is
 * aborted at the end), against erasing the same range at once and then writing it raw.
 */
static void test_perf(void)
{
    static const size_t blocks[] = {1024, 4096, 16384, 65536};

    for (size_t i = 0; i < sizeof(blocks) / sizeof(blocks[0]); i++)
    {
        size_t blk = blocks[i];
        int64_t t = esp_timer_get_time();
        int64_t longest = 0;
        bool ok = iap_begin(img_len) == ESP_OK;

        for (size_t off = 0; ok && off < img_len; off += blk)
        {
            size_t n = img_len - off < blk ? img_len - off : blk;

            ESP_ERROR_CHECK(esp_partition_read(run_part, off, perf_buf, n));
            if (off == 0)
            {
                m_version_99_new_sha(perf_buf);
            }
            int64_t c = esp_timer_get_time();

            ok = iap_write(perf_buf, n) == ESP_OK;
            c = esp_timer_get_time() - c;
            if (c > longest)
            {
                longest = c;
            }
        }
        t = esp_timer_get_time() - t;
        iap_abort();
        printf("IAPTEST PERF iap_write %u-byte blocks: %s, %u bytes in %lld ms = %lld KB/s, longest call %lld ms\n",
               (unsigned)blk, ok ? "ok" : "FAILED", (unsigned)img_len, t / 1000,
               (long long)img_len * 1000000 / t / 1024, longest / 1000);
    }

    const esp_partition_t* next = esp_ota_get_next_update_partition(NULL);
    size_t range = (img_len + 4095) / 4096 * 4096;
    int64_t t = esp_timer_get_time();

    ESP_ERROR_CHECK(esp_partition_erase_range(next, 0, range));

    int64_t t_erase = esp_timer_get_time() - t;

    for (size_t off = 0; off < img_len; off += sizeof(perf_buf))
    {
        size_t n = img_len - off < sizeof(perf_buf) ? img_len - off : sizeof(perf_buf);

        ESP_ERROR_CHECK(esp_partition_read(run_part, off, perf_buf, n));
        ESP_ERROR_CHECK(esp_partition_write(next, off, perf_buf, n));
    }
    t = esp_timer_get_time() - t;
    printf("IAPTEST PERF raw: erase %u bytes at once %lld ms, then write: total %lld ms = %lld KB/s\n",
           (unsigned)range, t_erase / 1000, t / 1000, (long long)img_len * 1000000 / t / 1024);

    /*
     * For comparison, esp_ota_begin() erasing the whole partition in one call. A watchdog report
     * during it shows in the log as task_wdt lines.
     */
    esp_ota_handle_t h;

    t = esp_timer_get_time();
    ESP_ERROR_CHECK(esp_ota_begin(next, OTA_SIZE_UNKNOWN, &h));
    t = esp_timer_get_time() - t;
    esp_ota_abort(h);
    printf("IAPTEST PERF esp_ota_begin erasing the whole %u-byte partition: %lld ms\n", (unsigned)next->size,
           t / 1000);
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();

    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        printf("IAPTEST ABORT NVS needs erasing (%s); not done here, to keep the board's data\n", esp_err_to_name(err));
        return;
    }
    ESP_ERROR_CHECK(err);
    printf("IAPTEST START %s %s\n", esp_app_get_description()->project_name, esp_app_get_description()->version);

    err = iap_init(on_event);
    CHECK("init", err == ESP_OK);
    if (err != ESP_OK)
    {
        printf("IAPTEST SUMMARY pass=%d fail=%d (iap_init: %s)\n", passed, failed, esp_err_to_name(err));
        return;
    }

    run_part = esp_ota_get_running_partition();

    esp_image_metadata_t meta;
    const esp_partition_pos_t pos = {.offset = run_part->address, .size = run_part->size};

    ESP_ERROR_CHECK(esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta));
    img_len = meta.image_len;
    printf("IAPTEST INFO running '%s', image %u bytes\n", run_part->label, (unsigned)img_len);

    test_floor();
    test_calls();
    test_corrupt_full_image();
    test_refusal("same build", NULL, IAP_SAME_BUILD, ESP_ERR_INVALID_VERSION);
    test_refusal("not an app", m_not_app, IAP_NOT_APP, ESP_ERR_OTA_VALIDATE_FAILED);
    test_refusal("wrong chip", m_wrong_chip, IAP_WRONG_CHIP, ESP_ERR_OTA_VALIDATE_FAILED);
    test_refusal("wrong project", m_wrong_project, IAP_WRONG_PROJECT, ESP_ERR_INVALID_VERSION);
    test_refusal("older", m_older, IAP_OLDER, ESP_ERR_INVALID_VERSION);
    test_refusal("bad version", m_bad_version, IAP_BAD_VERSION, ESP_ERR_INVALID_VERSION);
    test_refusal("test build below the floor", m_test_below, IAP_OLDER, ESP_ERR_INVALID_VERSION);
    test_sizes();
    test_abort_from_another_task();
    test_idle_timeout();
    test_other_ota();
    test_perf();
    CHECK("every BEGIN had one END", n_begin == n_end);

    iap_status_t st;

    iap_get_status(&st);
    CHECK("finally: no session, nothing pending", !st.open && !st.pending);
    printf("IAPTEST SUMMARY pass=%d fail=%d\n", passed, failed);
}
