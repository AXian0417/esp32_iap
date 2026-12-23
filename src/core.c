// SPDX-License-Identifier: MIT
/**
 * @file core.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief Session core of esp32_iap: the update session, the library task, confirmation and rollback.
 * @details Every update source feeds the one session kept here: the app through iap_begin() / iap_write() /
 *          iap_end(), and the built-in HTTP, web, file and console sources selected in Kconfig, which
 *          iap_init() starts. The session holds back the image head until it can be judged against the
 *          running firmware (the policy is in logic.c, free of platform calls), erases the next OTA partition
 *          as the data arrives, and on iap_end() verifies the image and makes it the boot partition.
 *
 *          The library task does the slow and timed work: whole-image checks, the idle timeout of a session,
 *          the confirmation deadline of a new firmware, the reboot into an installed update, and the jobs
 *          the sources queue. The last release the device ran is kept in NVS as the floor below which a test
 *          build is refused. Events reach the app through the callback given to iap_init().
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include <string.h>
#include "priv.h"
#include "logic.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "bootloader_common.h"
#include "esp_flash_partitions.h"
#include "esp_image_format.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#define TAG IAP_TAG
#define NVS_NAMESPACE "iap"
#define NVS_KEY_FLOOR "floor"

/*
 * The library erases the partition itself, one 64 KB block at a time, the size the flash erases
 * fastest (and what OTA partitions are aligned to), with a task yield after each block: the CPUs
 * cannot run code from flash during an erase, and the yield keeps the idle tasks (and so the task
 * watchdog) served whatever CONFIG_SPI_FLASH_YIELD_DURING_ERASE says.
 */
#define ERASE_BLOCK 0x10000
#define SECTOR 0x1000
#define ALIGN_UP(x, a) (((x) + (a) - 1) / (a) * (a))

/* The image header, its first segment header and the app description: all the policy needs. */
#define HEAD_LEN (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

#ifdef CONFIG_IAP_ALLOW_DOWNGRADE
#define ALLOW_DOWNGRADE true
#else
#define ALLOW_DOWNGRADE false
#endif

#ifdef CONFIG_IAP_ACCEPT_TEST
#define ACCEPT_TEST true
#else
#define ACCEPT_TEST false
#endif

/*
 * Without the bootloader's rollback in this build the firmware never boots unconfirmed, except
 * under a bootloader flashed earlier with it on (an update does not replace the bootloader): such
 * firmware is confirmed at once (deadline 0, confirm), as nothing else would and the next reboot
 * would undo it.
 */
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
#define CONFIRM_MIN CONFIG_IAP_CONFIRM_TIMEOUT_MIN
#else
#define CONFIRM_MIN 0
#endif

#define CONFIRM_TICKS pdMS_TO_TICKS(CONFIRM_MIN * 60 * 1000)

#ifdef CONFIG_IAP_CONFIRM_ON_TIMEOUT_ROLLBACK
#define ROLLBACK_ON_TIMEOUT true
#else
#define ROLLBACK_ON_TIMEOUT false
#endif

/*
 * The most messages the task can be sent at once: a wake-up (only sent with room), a call waiting
 * for the task (one at a time), a web upload and a file install. Add one for a new source that
 * queues work.
 */
#define QUEUE_LEN 4

#if CONFIG_IAP_TASK_CORE_0
#define TASK_CORE 0
#elif CONFIG_IAP_TASK_CORE_1
#define TASK_CORE 1
#else
#define TASK_CORE tskNO_AFFINITY
#endif

typedef enum
{
    MSG_WAKE,
    MSG_JOB
} msg_type_t;

typedef struct
{
    msg_type_t type;
    iap_job_t job;
    void* arg;
} msg_t;

_Static_assert(IMAGE_MAGIC == ESP_IMAGE_HEADER_MAGIC, "logic.h out of step with esp_app_format.h");
_Static_assert(IMAGE_DESC_MAGIC == ESP_APP_DESC_MAGIC_WORD, "logic.h out of step with esp_app_desc.h");
_Static_assert(sizeof(((esp_app_desc_t*)0)->project_name) == IMAGE_NAME_LEN, "logic.h out of step with esp_app_desc.h");
_Static_assert(sizeof(((esp_app_desc_t*)0)->version) == IMAGE_NAME_LEN, "logic.h out of step with esp_app_desc.h");
_Static_assert(sizeof(((esp_app_desc_t*)0)->app_elf_sha256) == IMAGE_SHA_LEN, "logic.h out of step with esp_app_desc.h");

static const image_policy_t policy = { .allow_downgrade = ALLOW_DOWNGRADE, .accept_test = ACCEPT_TEST };

/*
 * Locking: lock guards the fields below and is only held to read or change them, never across
 * flash work or the event callback. A call that works on the OTA handle sets busy first; while
 * busy, begin, write and end from other tasks are refused and abort only leaves abort_req for the
 * busy call to act on when it is done. So no call waits on another one's flash work.
 *
 * confirm_lock is held across confirming the running firmware (one otadata write, once per boot)
 * and its floor record, so that a session opened right after another task's confirmation finds
 * both done; unconfirmed changes under both locks.
 *
 * Work that checks a whole image runs in the library task (in_task()); call_lock lets one caller
 * at a time hand it over. Neither lock above is held while handing over: the task takes them.
 */
static struct
{
    bool initialized;
    iap_event_cb_t cb;
    SemaphoreHandle_t lock;
    StaticSemaphore_t lock_buf;
    SemaphoreHandle_t confirm_lock;
    StaticSemaphore_t confirm_lock_buf;
    bool unconfirmed;
    bool confirm_timer;
    TickType_t confirm_at;
    image_sess_t sess;
    bool busy;
    bool ending;
    bool abort_req;
    bool reboot_req;
    bool pending_lost;
    TickType_t activity;
    esp_ota_handle_t handle;
    const esp_partition_t* part;
    size_t erase_end;
    size_t step;
    size_t next_progress;
    iap_result_t last;
    image_info_t run;
    char floor[IMAGE_NAME_LEN + 1];
    uint8_t head[HEAD_LEN];
    QueueHandle_t queue;
    StaticQueue_t queue_buf;
    uint8_t queue_storage[QUEUE_LEN * sizeof(msg_t)];
    TaskHandle_t task;
    StaticTask_t task_buf;
    StackType_t task_stack[CONFIG_IAP_TASK_STACK];
    SemaphoreHandle_t call_lock;
    StaticSemaphore_t call_lock_buf;
    SemaphoreHandle_t call_done;
    StaticSemaphore_t call_done_buf;
    iap_tick_t tick;
    esp_err_t (*call_fn)(void* arg);
    void* call_arg;
    esp_err_t call_err;
} s;

static void lock(void)
{
    xSemaphoreTake(s.lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s.lock);
}

/**
 * @brief An installed update waits for a reboot: the boot partition is not the running one and
 *        still holds what was installed there.
 *
 * otadata alone does not tell: a session that erased an update's partition and then failed, or a
 * boot partition the bootloader could not start (it then runs another one), leaves otadata on a
 * partition that will not run; pending_lost records both.
 */
static bool pending_update(void)
{
    lock();

    bool lost = s.pending_lost;

    unlock();
    return !lost && esp_ota_get_boot_partition() != esp_ota_get_running_partition();
}

static void wake(void)
{
    msg_t m = {.type = MSG_WAKE};

    /* A full queue already holds a message that wakes the task. */
    xQueueSend(s.queue, &m, 0);
}

/**
 * @brief Make the library task look at its state again, for a source that set a request.
 */
void iap_wake(void)
{
    wake();
}

/**
 * @brief Let a built-in source do its timed work in the library task: tick(now, &wait) runs on
 *        every turn of the task, may shorten wait to its next deadline, and returns true when
 *        it did work (the task then looks at its state again). One source can use it.
 */
void iap_set_tick(iap_tick_t tick)
{
    s.tick = tick;
    wake();
}

static void call_job(void* arg)
{
    s.call_err = s.call_fn(s.call_arg);
    xSemaphoreGive(s.call_done);
}

/**
 * @brief Run fn(arg) in the library task and wait for its result; at once when called from it.
 *
 * Checking a whole image (esp_ota_end(), esp_ota_set_boot_partition(), a rollback, the floor's
 * fallback) takes about 3.5 KB of stack more with signed apps, for the signature check. Done here,
 * it is sized once (CONFIG_IAP_TASK_STACK) rather than in every task that calls the library: a
 * console or a transport task of 4 KB overflowed. The wait is the check itself (some hundred ms)
 * plus what the task is doing at the time, which never waits on a caller.
 */
static esp_err_t in_task(esp_err_t (*fn)(void* arg), void* arg)
{
    if (xTaskGetCurrentTaskHandle() == s.task)
    {
        return fn(arg);
    }
    xSemaphoreTake(s.call_lock, portMAX_DELAY);
    s.call_fn = fn;
    s.call_arg = arg;

    msg_t m = {.type = MSG_JOB, .job = call_job, .arg = NULL};

    xQueueSend(s.queue, &m, portMAX_DELAY);
    xSemaphoreTake(s.call_done, portMAX_DELAY);

    esp_err_t err = s.call_err;

    xSemaphoreGive(s.call_lock);
    return err;
}

static void emit(iap_event_t event, const void* param)
{
    if (s.cb != NULL)
    {
        s.cb(event, param);
    }
}

static void desc_to_info(const esp_app_desc_t* d, image_info_t* i)
{
    memset(i, 0, sizeof(*i));
    i->desc_magic = d->magic_word;
    memcpy(i->project, d->project_name, IMAGE_NAME_LEN);
    memcpy(i->version, d->version, IMAGE_NAME_LEN);
    memcpy(i->elf_sha, d->app_elf_sha256, IMAGE_SHA_LEN);
}

/**
 * @return The partition an update goes into, or NULL when there is none.
 *
 * esp_ota_get_next_update_partition() returns the running partition itself when it is the only
 * OTA partition (IDF v6.1 falls back to the first OTA slot), which cannot be written.
 */
const esp_partition_t* iap_get_next_partition(void)
{
    const esp_partition_t* p = esp_ota_get_next_update_partition(NULL);

    return p == esp_ota_get_running_partition() ? NULL : p;
}

static bool is_release(const char* version)
{
    image_ver_t v;

    return iap_parse_version(version, &v) && !v.test;
}

/**
 * @brief The firmware this device ran before the running one, from otadata, the way IDF picks a
 *        rollback target: the slot of the entry that is not the active one, or factory when that
 *        entry was never written (the first update from factory).
 *
 * @param failed Set when that firmware failed to boot and was rolled back (marked invalid or
 *               aborted).
 *
 * @return NULL when there is none.
 */
static const esp_partition_t* previous_partition(bool* failed)
{
    const esp_partition_t* od = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
    esp_ota_select_entry_t e[2];

    *failed = false;
    if (od == NULL || esp_partition_read(od, 0, &e[0], sizeof(e[0])) != ESP_OK ||
        esp_partition_read(od, SECTOR, &e[1], sizeof(e[1])) != ESP_OK)
    {
        return NULL;
    }

    int active = bootloader_common_get_active_otadata(e);

    if (active < 0)
    {
        return NULL;
    }

    const esp_ota_select_entry_t* o = &e[active ^ 1];

    if (o->ota_seq == UINT32_MAX || o->crc != bootloader_common_ota_select_crc(o))
    {
        return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    }
    *failed = o->ota_state == ESP_OTA_IMG_INVALID || o->ota_state == ESP_OTA_IMG_ABORTED;
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP,
        ESP_PARTITION_SUBTYPE_APP_OTA_MIN + (o->ota_seq - 1) % esp_ota_get_app_partition_count(), NULL);
}

/**
 * @brief Check the image in partition arg (in the library task: see in_task()).
 *
 * @return ESP_OK when it passes the update check: complete (a session that failed midway leaves
 *         an image head with a valid app description over a missing or stale rest) and, with
 *         signed apps, signed with the running firmware's key.
 */
static esp_err_t verify_work(void* arg)
{
    const esp_partition_t* p = arg;
    const esp_partition_pos_t pos = {.offset = p->address, .size = p->size};
    esp_image_metadata_t md;

    return esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &md);
}

/**
 * @brief Record the running release as the floor for test builds, if it is not already.
 */
static void floor_record(void)
{
    if (!is_release(s.run.version) || strcmp(s.floor, s.run.version) == 0)
    {
        return;
    }
    strcpy(s.floor, s.run.version);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);

    if (err == ESP_OK)
    {
        err = nvs_set_str(h, NVS_KEY_FLOOR, s.floor);
        if (err == ESP_OK)
        {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Release %s not recorded as the floor (%s)", s.floor, esp_err_to_name(err));
    }
}

/**
 * @brief Load or record the floor for test builds: the last release this device ran.
 *
 * A release records itself, unless it is still unconfirmed (it might not stay); its confirmation
 * records it then. A test build reads the record; without one (NVS erased) it takes the previous
 * firmware when that is a release that booted and passes verification (once: the next
 * boot of a release records the floor again), else nothing (logic.c then uses the test build's
 * own numbers).
 */
static esp_err_t floor_init(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "NVS unavailable (%s): call nvs_flash_init() before iap_init()", esp_err_to_name(err));
        return err;
    }

    size_t len = sizeof(s.floor);

    if (nvs_get_str(h, NVS_KEY_FLOOR, s.floor, &len) != ESP_OK)
    {
        s.floor[0] = '\0';
    }
    nvs_close(h);
    if (is_release(s.run.version))
    {
        if (!s.unconfirmed)
        {
            floor_record();
        }
    }
    else if (s.floor[0] == '\0')
    {
        bool failed;
        const esp_partition_t* prev = previous_partition(&failed);
        esp_app_desc_t d;
        image_info_t i;

        if (prev != NULL && prev != esp_ota_get_running_partition() && !failed &&
            esp_ota_get_partition_description(prev, &d) == ESP_OK)
        {
            desc_to_info(&d, &i);
            if (is_release(i.version))
            {
                TickType_t t0 = xTaskGetTickCount();
                bool whole = in_task(verify_work, (void*)prev) == ESP_OK;

                ESP_LOGI(TAG, "Previous firmware '%s' (%s) %s, checked in %u ms", prev->label, i.version,
                    whole ? "verified" : "fails verification (incomplete, or not signed with this firmware's key)",
                    (unsigned)pdTICKS_TO_MS(xTaskGetTickCount() - t0));
                if (whole)
                {
                    strcpy(s.floor, i.version);
                }
            }
        }
        ESP_LOGW(TAG, "No release recorded; test build %s takes floor %s", s.run.version,
            s.floor[0] != '\0' ? s.floor : "(its own version)");
    }
    return ESP_OK;
}

static const char* by_str(iap_confirm_by_t by)
{
    switch (by)
    {
        case IAP_BY_APP: return "app";
        case IAP_BY_WEB: return "web";
        case IAP_BY_HTTP: return "HTTP";
        case IAP_BY_FS: return "file";
        case IAP_BY_SESSION: return "session";
        case IAP_BY_TIMEOUT: return "deadline";
    }
    return "?";
}

/**
 * @brief Confirm the running firmware when it is unconfirmed (CONFIG_IAP_CONFIRM_TIMEOUT_MIN);
 *        the built-in sources call it once they have shown the update path works.
 *
 * Writes otadata (one flash sector) and, for a release, the floor in NVS: some tens of ms in the
 * caller's task, once per boot. A call while another task confirms waits for it.
 *
 * @return ESP_OK, also when there is nothing to confirm; ESP_ERR_INVALID_STATE if not
 *         initialised; the error writing otadata (the firmware stays unconfirmed).
 */
esp_err_t iap_mark_confirmed(iap_confirm_by_t by)
{
    if (!s.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }

    bool done = false;
    esp_err_t err = ESP_OK;

    xSemaphoreTake(s.confirm_lock, portMAX_DELAY);
    if (s.unconfirmed)
    {
        err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK)
        {
            lock();
            s.unconfirmed = false;
            unlock();
            floor_record();
            done = true;
        }
    }
    xSemaphoreGive(s.confirm_lock);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Firmware not confirmed: %s", esp_err_to_name(err));
        return err;
    }
    if (done)
    {
        ESP_LOGI(TAG, "Firmware confirmed (%s)", by_str(by));
        emit(IAP_EVENT_CONFIRMED, &by);
    }
    return ESP_OK;
}

/**
 * @brief The deadline for the confirmation passed: roll back and reboot, or confirm.
 */
static void confirm_expired(void)
{
    if (ROLLBACK_ON_TIMEOUT)
    {
        xSemaphoreTake(s.confirm_lock, portMAX_DELAY);
        if (!s.unconfirmed)
        {
            xSemaphoreGive(s.confirm_lock);
            return;
        }
        ESP_LOGW(TAG, "Firmware not confirmed within %d min: rolling back", CONFIRM_MIN);

        /* Reboots when it succeeds. */
        esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();

        xSemaphoreGive(s.confirm_lock);
        ESP_LOGW(TAG, "No rollback (%s): confirming the firmware instead", esp_err_to_name(err));
    }
    if (iap_mark_confirmed(IAP_BY_TIMEOUT) != ESP_OK)
    {
        /* Not retried by the clock; the next confirming request tries again. */
        lock();
        s.confirm_timer = false;
        unlock();
    }
}

/**
 * @brief Act on the confirmation deadline, or shorten wait to it.
 *
 * @return true when the deadline passed (and was acted on).
 */
static bool expire_confirm(TickType_t now, TickType_t* wait)
{
    lock();

    bool timing = s.unconfirmed && s.confirm_timer;
    TickType_t left = s.confirm_at - now;

    unlock();
    if (!timing)
    {
        return false;
    }
    if ((int32_t)left > 0)
    {
        if (left < *wait)
        {
            *wait = left;
        }
        return false;
    }
    confirm_expired();
    return true;
}

static iap_reason_t verdict_reason(image_verdict_t v)
{
    switch (v)
    {
        case IMAGE_OK: return IAP_NONE;
        case IMAGE_NOT_APP: return IAP_NOT_APP;
        case IMAGE_WRONG_CHIP: return IAP_WRONG_CHIP;
        case IMAGE_WRONG_PROJECT: return IAP_WRONG_PROJECT;
        case IMAGE_SAME: return IAP_SAME_BUILD;
        case IMAGE_FAILED_BEFORE: return IAP_FAILED_BEFORE;
        case IMAGE_BAD_VERSION: return IAP_BAD_VERSION;
        case IMAGE_RUNNING_BAD_VERSION: return IAP_BAD_VERSION;
        case IMAGE_SAME_VERSION: return IAP_NONE;
        case IMAGE_OLDER: return IAP_OLDER;
        case IMAGE_BELOW_FLOOR: return IAP_BELOW_FLOOR;
        case IMAGE_TEST_REFUSED: return IAP_TEST_REFUSED;
    }
    return IAP_BAD_VERSION;
}

/**
 * @brief Judge an image head of HEAD_LEN bytes against the running firmware and the rules.
 */
static image_verdict_t judge(const uint8_t* bytes, image_info_t* img)
{
    const esp_image_header_t* head = (const esp_image_header_t*)bytes;
    const esp_partition_t* last_invalid = esp_ota_get_last_invalid_partition();
    const image_info_t* invalid = NULL;
    esp_app_desc_t desc;
    image_info_t bad;

    memcpy(&desc, &bytes[sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t)], sizeof(desc));
    desc_to_info(&desc, img);
    img->magic = head->magic;
    img->chip_id = (uint16_t)head->chip_id;
    if (last_invalid != NULL && esp_ota_get_partition_description(last_invalid, &desc) == ESP_OK)
    {
        desc_to_info(&desc, &bad);
        invalid = &bad;
    }
    /* The floor changes when the firmware is confirmed, under confirm_lock. */
    xSemaphoreTake(s.confirm_lock, portMAX_DELAY);

    image_verdict_t v = iap_judge_image(img, &s.run, invalid, CONFIG_IDF_FIRMWARE_CHIP_ID,
        s.floor[0] != '\0' ? s.floor : NULL, &policy);

    xSemaphoreGive(s.confirm_lock);
    return v;
}

/**
 * @brief Judge the buffered head of the image (policy in logic.c).
 *
 * @return IAP_NONE when the image may be installed.
 */
static iap_reason_t judge_head(void)
{
    image_info_t img;
    image_verdict_t v = judge(s.head, &img);
    iap_reason_t r = verdict_reason(v);

    if (r != IAP_NONE)
    {
        /* The floor iap_judge_image() applied: see iap_judge_version(). */
        const char* floor = !is_release(s.run.version) && s.floor[0] != '\0' ? s.floor : s.run.version;

        ESP_LOGW(TAG, "Image refused, %s%s: \"%s\" %s (running \"%s\" %s, floor %s)", iap_describe_reason(r),
            v == IMAGE_RUNNING_BAD_VERSION ? " (the running one)" : "", img.project, img.version,
            s.run.project, s.run.version, floor);
    }
    else
    {
        ESP_LOGI(TAG, "Image accepted: \"%s\" %s (running %s)", img.project, img.version, s.run.version);
    }
    return r;
}

#if CONFIG_IAP_HTTP
/**
 * @brief Send IAP_EVENT_CHECKED, for a source that checks a server.
 */
void iap_emit_checked(const iap_check_t* res)
{
    emit(IAP_EVENT_CHECKED, res);
}

/**
 * @return The length of the image head that iap_check_head() takes.
 */
size_t iap_get_head_len(void)
{
    return HEAD_LEN;
}

/**
 * @brief Judge an image whose head a source has fetched, for a source that checks by version.
 *
 * @param head iap_get_head_len() bytes.
 * @param version Receives the image's version (size bytes, NUL included).
 * @param newer Set when the image would be installed and is a new version (the same version is
 *              nothing new to such a source).
 *
 * @return IAP_NONE, or why the image would be refused (IAP_SAME_BUILD, IAP_OLDER ... and
 *         IAP_NOT_APP, IAP_WRONG_CHIP, IAP_WRONG_PROJECT for an image that is not this firmware's).
 */
iap_reason_t iap_check_head(const void* head, char* version, size_t size, bool* newer)
{
    image_info_t img;
    image_verdict_t v = judge(head, &img);

    strlcpy(version, img.version, size);
    *newer = false;
    if (v != IMAGE_OK)
    {
        return verdict_reason(v);
    }
    *newer = iap_check_version(img.version);
    return IAP_NONE;
}

/**
 * @brief Whether a version a source has been told of (a manifest) is new and would be installed.
 */
bool iap_check_version(const char* version)
{
    xSemaphoreTake(s.confirm_lock, portMAX_DELAY);

    image_verdict_t v = iap_judge_version(version, s.run.version, s.floor[0] != '\0' ? s.floor : NULL, &policy);

    xSemaphoreGive(s.confirm_lock);
    return v == IMAGE_OK;
}
#endif

/**
 * @brief Finish the busy call's session: record the result, clear busy, send END.
 *
 * The OTA handle is already ended or aborted, so a begin from the END callback can open the
 * same partition again.
 */
static esp_err_t finish(iap_reason_t reason, esp_err_t err)
{
    lock();
    iap_cancel_session(&s.sess);
    s.busy = false;
    s.ending = false;
    s.abort_req = false;
    s.last.reason = reason;
    s.last.err = err;
    if (reason == IAP_INSTALLED)
    {
        s.pending_lost = false;
    }
    if (reason == IAP_INSTALLED && AUTO_REBOOT)
    {
        s.reboot_req = true;
    }

    iap_result_t r = s.last;

    unlock();
    if (reason == IAP_INSTALLED)
    {
        ESP_LOGI(TAG, "Installed in '%s'; %s", s.part->label,
                 AUTO_REBOOT ? "rebooting into it shortly" : "it runs after a reboot");
    }
    else
    {
        ESP_LOGW(TAG, "Session ended: %s (%s)", iap_describe_reason(reason), esp_err_to_name(err));
    }
    emit(IAP_EVENT_END, &r);
    if (reason == IAP_INSTALLED && AUTO_REBOOT)
    {
        wake();
    }
    return err;
}

static esp_err_t fail(iap_reason_t reason, esp_err_t err)
{
    esp_ota_abort(s.handle);
    return finish(reason, err);
}

/**
 * @brief End the busy state of a call that went through; acts on an abort that came meanwhile.
 *
 * @return ESP_ERR_INVALID_STATE when the session was aborted.
 */
static esp_err_t release(void)
{
    lock();

    bool abort = s.abort_req;

    if (!abort)
    {
        s.busy = false;
        s.activity = xTaskGetTickCount();
    }
    unlock();
    if (abort)
    {
        fail(IAP_ABORTED, ESP_OK);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

/**
 * @brief Erase the partition up to end, 64 KB at a time with a yield after each block, in the
 *        busy call's task.
 *
 * @return ESP_ERR_INVALID_STATE when an abort came in between blocks; the flash error.
 */
static esp_err_t erase_to(size_t end)
{
    if (s.erase_end == 0 && end > 0 && s.part == esp_ota_get_boot_partition())
    {
        lock();

        bool was_pending = !s.pending_lost;

        s.pending_lost = true;
        unlock();
        if (was_pending)
        {
            ESP_LOGW(TAG, "The update waiting for a reboot in '%s' is being overwritten", s.part->label);
        }
    }
    while (s.erase_end < end)
    {
        size_t len = ERASE_BLOCK - s.erase_end % ERASE_BLOCK;

        if (len > end - s.erase_end)
        {
            len = end - s.erase_end;
        }

        esp_err_t err = esp_partition_erase_range(s.part, s.erase_end, len);

        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Erase at 0x%x failed: %s", (unsigned)s.erase_end, esp_err_to_name(err));
            return err;
        }
        s.erase_end += len;
        vTaskDelay(1);
        lock();

        bool abort = s.abort_req;

        unlock();
        if (abort)
        {
            return ESP_ERR_INVALID_STATE;
        }
    }
    return ESP_OK;
}

/**
 * @brief Abort the session when it got no write for CONFIG_IAP_IDLE_TIMEOUT_S.
 *
 * @param wait Set to the time until the session would be idle, when it is open and not yet idle;
 *             left alone otherwise.
 *
 * @return true when this call closed the session.
 */
static bool expire_idle(TickType_t* wait)
{
    bool idle = false;

    lock();
    if (s.sess.open)
    {
        TickType_t gone = xTaskGetTickCount() - s.activity;

        if (s.busy)
        {
            /* A call is working on the session: it is not idle; look again later. */
            *wait = IDLE_TICKS;
        }
        else if (gone >= IDLE_TICKS)
        {
            idle = true;
            s.busy = true;
        }
        else
        {
            *wait = IDLE_TICKS - gone;
        }
    }
    unlock();
    if (idle)
    {
        ESP_LOGW(TAG, "No data for %d s", CONFIG_IAP_IDLE_TIMEOUT_S);
        fail(IAP_TIMEOUT, ESP_ERR_TIMEOUT);
    }
    return idle;
}

#if CONFIG_IAP_WEB
/**
 * @brief The idle timeout for a job of the library task that feeds the session itself: the task
 *        cannot watch the session while the job runs, so the job calls this when it waited for data.
 *
 * @return true when the session was idle and is now closed (IAP_EVENT_END with IAP_TIMEOUT).
 */
bool iap_expire_idle(void)
{
    TickType_t wait;

    return expire_idle(&wait);
}
#endif

#if CONFIG_IAP_WEB || CONFIG_IAP_CONSOLE
/**
 * @brief Reboot into the update that waits for a reboot, CONFIG_IAP_REBOOT_DELAY_MS from now (by
 *        the library task, so the caller can still answer).
 *
 * @return ESP_ERR_NOT_FOUND without an update waiting, ESP_ERR_INVALID_STATE while a session is
 *         open or if not initialised.
 */
esp_err_t iap_apply(void)
{
    if (!s.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!pending_update())
    {
        return ESP_ERR_NOT_FOUND;
    }
    lock();

    bool open = s.sess.open;

    if (!open)
    {
        s.reboot_req = true;
    }
    unlock();
    if (open)
    {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "Applying the update: rebooting shortly");
    wake();
    return ESP_OK;
}
#endif

#if CONFIG_IAP_FS
bool iap_is_ready(void)
{
    return s.initialized;
}
#endif

#if CONFIG_IAP_HTTP
/**
 * @brief The version of the update that waits for a reboot.
 *
 * @return false (version "") when none waits.
 */
bool iap_get_pending_version(char* version, size_t size)
{
    esp_app_desc_t d;

    version[0] = '\0';
    if (!s.initialized || !pending_update() ||
        esp_ota_get_partition_description(esp_ota_get_boot_partition(), &d) != ESP_OK)
    {
        return false;
    }
    strlcpy(version, d.version, size);
    return true;
}
#endif

#if CONFIG_IAP_WEB || CONFIG_IAP_FS
/**
 * @brief Run job(arg) in the library task, after what is queued before it.
 *
 * @return ESP_ERR_INVALID_STATE if not initialised, ESP_ERR_NO_MEM when the queue is full.
 */
esp_err_t iap_run_job(iap_job_t job, void* arg)
{
    msg_t m = {.type = MSG_JOB, .job = job, .arg = arg};

    if (!s.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return xQueueSend(s.queue, &m, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}
#endif

/**
 * @brief The library task: aborts an idle session, reboots after an installed update and runs
 *        the jobs of the built-in sources.
 *
 * A wake message only makes it look at the state again; it sleeps until the next deadline.
 */
static void task_main(void* arg)
{
    bool rebooting = false;
    TickType_t reboot_at = 0;
    msg_t m;

    for (;;)
    {
        TickType_t now = xTaskGetTickCount();
        TickType_t wait = portMAX_DELAY;

        lock();
        if (s.reboot_req && !rebooting)
        {
            rebooting = true;
            reboot_at = now + pdMS_TO_TICKS(CONFIG_IAP_REBOOT_DELAY_MS);
        }
        unlock();
        if (expire_idle(&wait) || expire_confirm(now, &wait))
        {
            continue;
        }
        /* No new work once a reboot is decided. */
        if (!rebooting && s.tick != NULL && s.tick(now, &wait))
        {
            continue;
        }
        if (rebooting)
        {
            TickType_t left = reboot_at - now;

            if ((int32_t)left <= 0)
            {
                ESP_LOGI(TAG, "Rebooting into the new firmware");
                esp_restart();
            }
            if (left < wait)
            {
                wait = left;
            }
        }
        if (xQueueReceive(s.queue, &m, wait) == pdTRUE && m.type == MSG_JOB)
        {
            m.job(m.arg);
        }
    }
}

/**
 * @brief Initialise the library and the built-in sources selected in Kconfig.
 *
 * @param cb Event callback, or NULL. It is called synchronously from the task that opens, feeds
 *           or closes the session (the app's own for its transports; the library's own task for
 *           web uploads and idle timeouts), so it holds up the transfer while it runs: keep it
 *           short. It may call any iap function. A typical use is keeping Wi-Fi out of power save
 *           from IAP_EVENT_BEGIN to IAP_EVENT_END. IAP_EVENT_UNCONFIRMED comes from this call, before
 *           it returns; IAP_EVENT_CONFIRMED from the task that confirms (the server's for a web
 *           request, the library's for the deadline).
 *
 * The callback is called directly rather than posted to an esp_event loop: a posted
 * IAP_EVENT_BEGIN could arrive after the first flash write, and a handler of the default loop
 * cannot call functions that wait for that loop, as Wi-Fi control may.
 *
 * NVS must be initialised first: the library keeps the last release this device ran, the floor
 * for test builds (CONFIG_IAP_ACCEPT_TEST). A test build that finds none recorded has the
 * previous firmware checked whole (some hundred ms, in the library's task) before this returns.
 *
 * Firmware booted for the first time after an update, with the bootloader's rollback on, is
 * unconfirmed (IAP_EVENT_UNCONFIRMED) until the update path shows it works, see
 * CONFIG_IAP_CONFIRM_TIMEOUT_MIN.
 *
 * The partition table is checked first (the build checks it too): without otadata or an OTA
 * partition to write into, the library stays off and every call returns ESP_ERR_INVALID_STATE;
 * the rest of the firmware is not affected.
 *
 * With CONFIG_IAP_CONSOLE the iap command is registered here, before or after esp_console_init();
 * when that fails the library stays off.
 *
 * @return ESP_ERR_INVALID_STATE if already initialised, ESP_ERR_NOT_FOUND if the partition table
 *         cannot take an update, the NVS error if NVS is unavailable, the esp_console_cmd_register()
 *         error (ESP_ERR_NO_MEM).
 */
esp_err_t iap_init(iap_event_cb_t cb)
{
    if (s.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL) == NULL ||
        iap_get_next_partition() == NULL)
    {
        ESP_LOGE(TAG, "OTA off: the partition table needs otadata and an OTA app partition besides the "
                      "running one (with factory and a single OTA partition, boot factory to update)");
        return ESP_ERR_NOT_FOUND;
    }
    if (s.task == NULL)
    {
        /*
         * Whatever the sources: the idle timeout, the confirmation deadline and the reboot need a
         * task that may block and call the event callback, which an esp_timer callback may not.
         * Before floor_init(), which may check an image in the task; once, should a call fail.
         */
        s.lock = xSemaphoreCreateMutexStatic(&s.lock_buf);
        s.confirm_lock = xSemaphoreCreateMutexStatic(&s.confirm_lock_buf);
        s.call_lock = xSemaphoreCreateMutexStatic(&s.call_lock_buf);
        s.call_done = xSemaphoreCreateBinaryStatic(&s.call_done_buf);
        s.queue = xQueueCreateStatic(QUEUE_LEN, sizeof(msg_t), s.queue_storage, &s.queue_buf);
        s.task = xTaskCreateStaticPinnedToCore(task_main, "iap", CONFIG_IAP_TASK_STACK, NULL, CONFIG_IAP_TASK_PRIO,
                                               s.task_stack, &s.task_buf, TASK_CORE);
    }
    desc_to_info(esp_app_get_description(), &s.run);

    const esp_partition_t* boot = esp_ota_get_boot_partition();

    /* The bootloader runs the boot partition when it can: running another one means it could not. */
    s.pending_lost = boot != NULL && boot != esp_ota_get_running_partition();
    if (s.pending_lost)
    {
        ESP_LOGW(TAG, "Boot partition '%s' did not start; running '%s'", boot->label,
            esp_ota_get_running_partition()->label);
    }

    esp_ota_img_states_t state;

    s.unconfirmed = esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY;

    esp_err_t err = floor_init();

#ifdef CONFIG_IAP_CONSOLE
    /* Before any event, so that a failure leaves the library off and iap_init() can be retried. */
    if (err == ESP_OK)
    {
        err = iap_console_init();
    }
#endif
    if (err != ESP_OK)
    {
        return err;
    }
    s.cb = cb;
    lock();
    s.confirm_timer = s.unconfirmed;
    s.confirm_at = xTaskGetTickCount() + CONFIRM_TICKS;
    unlock();
    s.initialized = true;
    if (s.unconfirmed)
    {
        ESP_LOGW(TAG, "Firmware unconfirmed: the first update request confirms it, else %s in %d min",
            ROLLBACK_ON_TIMEOUT ? "a rollback" : "the deadline", CONFIRM_MIN);
        emit(IAP_EVENT_UNCONFIRMED, NULL);
    }
    /* After the event: the task acts on the deadline, which may already be due. */
    wake();

#ifdef CONFIG_IAP_HTTP
    iap_http_init();
#endif
    return ESP_OK;
}

/**
 * @brief Open a session that writes a new image into the next OTA partition.
 *
 * This is the single way in for every source: the built-in ones and any transport of the app's
 * own (UART, CAN, BLE ...), which handles its framing, checksums and flow control and feeds the
 * bytes in order with iap_write(). One session at a time; the call does not wait.
 *
 * The partition is not erased here but by iap_write() once the image head is judged acceptable,
 * so a refused image costs no erase (see iap_write() for when it erases). An update installed
 * earlier but not run yet (boot partition differs from the running one, whichever source
 * installed it) is overwritten; IAP_EVENT_BEGIN reports it in overwrite.
 * Unconfirmed firmware (see iap_init()) is confirmed first, before any check: no update can start
 * while it is unconfirmed, and a source that reaches this call has shown the update path works.
 *
 * @param size Total image length when known (checked against the partition here), else 0.
 *
 * @return ESP_OK and IAP_EVENT_BEGIN sent; no event on failure:
 *         ESP_ERR_INVALID_STATE (not initialised, or a session is open),
 *         ESP_ERR_NOT_FOUND (no partition to update: the partition table has no OTA slot),
 *         ESP_ERR_INVALID_SIZE (size exceeds the partition),
 *         ESP_ERR_OTA_ALREADY_IN_PROGRESS (an OTA that does not go through this library holds
 *         the partition), another esp_ota_resume() error, or the error confirming the firmware.
 */
esp_err_t iap_begin(size_t size)
{
    if (!s.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = iap_mark_confirmed(IAP_BY_SESSION);

    if (err != ESP_OK)
    {
        return err;
    }

    const esp_partition_t* part = iap_get_next_partition();

    if (part == NULL)
    {
        ESP_LOGE(TAG, "No partition to update: the partition table needs otadata and two OTA app partitions");
        return ESP_ERR_NOT_FOUND;
    }

    lock();
    if (s.busy)
    {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }

    sess_res_t r = iap_open_session(&s.sess, size, part->size);

    if (r != SESS_OK)
    {
        unlock();
        if (r == SESS_TOO_LARGE)
        {
            ESP_LOGW(TAG, "Image of %u bytes does not fit '%s' (%u bytes)", (unsigned)size, part->label,
                (unsigned)part->size);
            return ESP_ERR_INVALID_SIZE;
        }
        return ESP_ERR_INVALID_STATE;
    }
    s.busy = true;
    s.abort_req = false;
    s.erase_end = 0;
    unlock();

    /*
     * Unlike esp_ota_begin(), esp_ota_resume() erases nothing (iap_write() does, once the head is
     * accepted) yet registers the partition the same way, so other OTAs are kept out alike.
     */
    esp_ota_handle_t h;

    /*
     * An OTA outside this library is detected by IDF's own check (ESP_ERR_OTA_ALREADY_IN_PROGRESS).
     * A global lock around esp_ota_* (linker --wrap) was left out: it would change those calls for
     * every component of the build.
     */
    err = esp_ota_resume(part, 0, 0, &h);

    if (err != ESP_OK)
    {
        lock();
        iap_cancel_session(&s.sess);
        s.busy = false;
        unlock();
        ESP_LOGW(TAG, "Session not opened: %s%s", esp_err_to_name(err),
            err == ESP_ERR_OTA_ALREADY_IN_PROGRESS ? " (another OTA holds the partition)" : "");
        return err;
    }
    s.handle = h;
    s.part = part;
    s.step = (size != 0 ? size : part->size) / 100 * CONFIG_IAP_PROGRESS_PERCENT;
    if (s.step == 0)
    {
        s.step = 1;
    }
    s.next_progress = s.step;

    iap_begin_info_t info = {
        .size = size,
        .overwrite = pending_update(),
    };

    ESP_LOGI(TAG, "Session opened on '%s', %u bytes%s", part->label, (unsigned)size,
        info.overwrite ? ", overwriting an update that waits for a reboot" : "");
    emit(IAP_EVENT_BEGIN, &info);
    release();
    wake();
    return ESP_OK;
}

/**
 * @brief Write the next len bytes of the image, synchronously in the caller's task.
 *
 * Nothing is written before the image head (its first 288 bytes) is judged acceptable. From then
 * on, a write that reaches a new 64 KB block of the partition erases that block first: around
 * 300 ms (measured on a Winbond 128 Mbit flash; datasheets allow up to 2 s), so a call blocks for
 * that per block it reaches, about 0.4 s at most in practice; with the size from iap_begin() the
 * erase stops at the image end, without it the last block may reach past it. A transport with acknowledgements sizes its timeouts by that. Very small blocks work
 * but cost a flash call each: gather a few hundred bytes or more.
 *
 * Any failure closes the session (IAP_EVENT_END with the reason); later calls then return
 * ESP_ERR_INVALID_STATE until a new iap_begin(). So does CONFIG_IAP_IDLE_TIMEOUT_S without a
 * write.
 *
 * @return ESP_ERR_INVALID_STATE (no session, another call on it is running, or it was aborted),
 *         ESP_ERR_INVALID_SIZE (beyond the declared size or the partition),
 *         ESP_ERR_OTA_VALIDATE_FAILED (not an app image, or built for another chip),
 *         ESP_ERR_INVALID_VERSION (refused by the version policy), or a flash error.
 */
esp_err_t iap_write(const void* data, size_t len)
{
    if (!s.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (data == NULL && len != 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    lock();
    if (!s.sess.open || s.busy)
    {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s.busy = true;

    size_t before = s.sess.written;
    sess_res_t r = iap_count_session_write(&s.sess, len);

    unlock();
    if (r != SESS_OK)
    {
        return fail(IAP_TOO_LARGE, ESP_ERR_INVALID_SIZE);
    }

    const uint8_t* p = data;
    size_t n = len;
    bool head_now = false;
    esp_err_t err;

    if (before < HEAD_LEN)
    {
        size_t take = HEAD_LEN - before < n ? HEAD_LEN - before : n;

        memcpy(&s.head[before], p, take);
        p += take;
        n -= take;
        if (iap_is_session_head_ready(&s.sess, HEAD_LEN))
        {
            iap_reason_t reason = judge_head();

            if (reason != IAP_NONE)
            {
                bool bad_image = reason == IAP_NOT_APP || reason == IAP_WRONG_CHIP;

                return fail(reason, bad_image ? ESP_ERR_OTA_VALIDATE_FAILED : ESP_ERR_INVALID_VERSION);
            }
            iap_mark_session_checked(&s.sess);
            head_now = true;
        }
    }
    if (!s.sess.checked)
    {
        return release();
    }
    /* Erase the blocks this write reaches, no further than the image end when the size is known. */
    size_t end = ALIGN_UP(s.sess.written, ERASE_BLOCK);
    size_t limit = s.sess.size != 0 ? ALIGN_UP(s.sess.size, SECTOR) : s.part->size;

    err = erase_to(end < limit ? end : limit);
    if (err == ESP_ERR_INVALID_STATE)
    {
        return release();
    }
    if (err != ESP_OK)
    {
        return fail(IAP_FLASH_ERROR, err);
    }
    if (head_now)
    {
        err = esp_ota_write(s.handle, s.head, HEAD_LEN);
        if (err != ESP_OK)
        {
            return fail(IAP_FLASH_ERROR, err);
        }
    }
    if (n > 0)
    {
        err = esp_ota_write(s.handle, p, n);
        if (err != ESP_OK)
        {
            return fail(IAP_FLASH_ERROR, err);
        }
    }
    if (s.sess.written >= s.next_progress)
    {
        iap_progress_t pr = { .written = s.sess.written, .size = s.sess.size };

        while (s.next_progress <= s.sess.written)
        {
            s.next_progress += s.step;
        }
        emit(IAP_EVENT_PROGRESS, &pr);
    }
    return release();
}

/**
 * @brief Verify the written image and make it the boot partition (in the library task).
 */
static esp_err_t end_work(void* arg)
{
    esp_err_t err = esp_ota_end(s.handle);

    if (err == ESP_OK)
    {
        err = esp_ota_set_boot_partition(s.part);
    }
    return err;
}

/**
 * @brief Close the session as complete: verify the image and make it the boot partition.
 *
 * Verification reads the whole image back (and checks its signature when the project requires
 * signed apps), so it takes a while; it runs in the library's task, and the call waits for it.
 * The event callback still runs in the caller's task. The session is closed whatever the
 * outcome. The new image runs after a reboot: with CONFIG_IAP_AUTO_REBOOT the library's task
 * reboots CONFIG_IAP_REBOOT_DELAY_MS after this returns, so the caller can still report the
 * result.
 *
 * @return ESP_OK (installed), ESP_ERR_INVALID_STATE (no session, or another call on it is
 *         running), ESP_ERR_INVALID_SIZE (fewer bytes than declared, or too short for an image),
 *         ESP_ERR_OTA_VALIDATE_FAILED (corrupt, or the signature check failed), or another error.
 */
esp_err_t iap_end(void)
{
    if (!s.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    if (!s.sess.open || s.busy)
    {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s.busy = true;
    s.ending = true;

    sess_res_t r = iap_close_session(&s.sess);

    unlock();
    if (r != SESS_OK)
    {
        return fail(IAP_TRUNCATED, ESP_ERR_INVALID_SIZE);
    }

    esp_err_t err = in_task(end_work, NULL);

    if (err != ESP_OK)
    {
        return finish(err == ESP_ERR_OTA_VALIDATE_FAILED ? IAP_INVALID : IAP_FLASH_ERROR, err);
    }
    return finish(IAP_INSTALLED, ESP_OK);
}

/**
 * @brief Abort the session from any task, without waiting.
 *
 * With no call running on the session it closes at once; otherwise the running iap_write()
 * closes it when its block is written. An iap_end() already running completes regardless.
 *
 * @return ESP_ERR_INVALID_STATE without an open session.
 */
esp_err_t iap_abort(void)
{
    if (!s.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    if (!s.sess.open)
    {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (s.busy)
    {
        s.abort_req = true;
        unlock();
        return ESP_OK;
    }
    s.busy = true;
    unlock();
    fail(IAP_ABORTED, ESP_OK);
    return ESP_OK;
}

/**
 * @brief Snapshot of the session and of the last result since boot.
 *
 * @param status Receives it; all zero before iap_init().
 */
void iap_get_status(iap_status_t* status)
{
    if (!s.initialized)
    {
        memset(status, 0, sizeof(*status));
        return;
    }
    lock();
    /* The image is checked after its last byte: the session is still on until the result. */
    status->open = s.sess.open || s.ending;
    status->written = s.sess.written;
    status->size = s.sess.size;
    status->last = s.last;
    unlock();
    status->pending = pending_update();
}

/**
 * @brief Describe why a session ended.
 *
 * @return A short English description, for logs and user interfaces.
 */
const char* iap_describe_reason(iap_reason_t reason)
{
    switch (reason)
    {
        case IAP_NONE: return "no session ended yet";
        case IAP_INSTALLED: return "installed";
        case IAP_ABORTED: return "aborted";
        case IAP_TIMEOUT: return "no data for too long";
        case IAP_NOT_APP: return "not an app image";
        case IAP_WRONG_CHIP: return "built for another chip";
        case IAP_WRONG_PROJECT: return "another project";
        case IAP_SAME_BUILD: return "the running build";
        case IAP_FAILED_BEFORE: return "the build that failed to boot and was rolled back";
        case IAP_BAD_VERSION: return "version cannot be parsed";
        case IAP_OLDER: return "older version";
        case IAP_BELOW_FLOOR: return "below the last release this device ran";
        case IAP_TEST_REFUSED: return "test build not accepted";
        case IAP_TOO_LARGE: return "larger than declared or than the partition";
        case IAP_TRUNCATED: return "shorter than declared or than an image";
        case IAP_INVALID: return "image corrupt or signature invalid";
        case IAP_FLASH_ERROR: return "flash error";
    }
    return "?";
}

#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
/**
 * @brief Confirm the running firmware, which cancels the rollback a reboot would otherwise do.
 *
 * The library confirms by itself once the update path works (see CONFIG_IAP_CONFIRM_TIMEOUT_MIN);
 * call this when the app has proof of its own, for example a self-test. Confirming a release also
 * records it as the floor for test builds. Returns at once when there is nothing to confirm.
 *
 * @return ESP_ERR_INVALID_STATE if not initialised, else the error writing otadata.
 */
esp_err_t iap_confirm(void)
{
    return iap_mark_confirmed(IAP_BY_APP);
}
#endif

/**
 * @brief The rollback itself, in the library task (both ways check the previous image whole).
 *
 * confirm_lock is taken here, not by the caller: the task takes it for the deadline too, and a
 * caller holding it while it waits for the task would never be served.
 */
static esp_err_t rollback_work(void* arg)
{
    const esp_partition_t* run = esp_ota_get_running_partition();
    esp_err_t err;

    xSemaphoreTake(s.confirm_lock, portMAX_DELAY);
    if (s.unconfirmed)
    {
        ESP_LOGW(TAG, "Rolling back the unconfirmed firmware");
        err = esp_ota_mark_app_invalid_rollback_and_reboot();
        xSemaphoreGive(s.confirm_lock);
        ESP_LOGE(TAG, "Rollback failed: %s", esp_err_to_name(err));
        return err;
    }
    xSemaphoreGive(s.confirm_lock);

    bool failed;
    const esp_partition_t* prev = previous_partition(&failed);
    esp_app_desc_t d;

    if (prev == NULL || prev == run || failed || esp_ota_get_partition_description(prev, &d) != ESP_OK)
    {
        ESP_LOGW(TAG, "No rollback: %s", failed ? "the previous firmware failed to boot" : "no previous firmware");
        return ESP_ERR_NOT_FOUND;
    }
    if (strncmp(d.project_name, s.run.project, IMAGE_NAME_LEN) != 0)
    {
        ESP_LOGW(TAG, "No rollback: '%s' holds another project (%.32s)", prev->label, d.project_name);
        return ESP_ERR_OTA_VALIDATE_FAILED;
    }
    err = esp_ota_set_boot_partition(prev);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "No rollback to '%s': %s", prev->label, esp_err_to_name(err));
        return err;
    }
    lock();
    s.pending_lost = false;
    unlock();
    ESP_LOGI(TAG, "Rolled back to '%s' (%.32s); %s", prev->label, d.version,
        AUTO_REBOOT ? "rebooting into it shortly" : "it runs after a reboot");
    return ESP_OK;
}

/**
 * @brief Go back to the firmware this device ran before the running one.
 *
 * Meant for the app and the console, not for a web page (where the setup AP may let anyone in).
 * Unconfirmed firmware (see iap_init()) is marked invalid and the device reboots into the
 * previous one at once, by the bootloader's rollback. Otherwise the previous firmware, if of the
 * same project, becomes the boot partition (IDF verifies its image first, reading it whole) and
 * the device reboots into it like into an installed update: CONFIG_IAP_AUTO_REBOOT, else
 * iap_get_status().pending until the app reboots. The running firmware stays as it is and can
 * be installed again later.
 *
 * The check of the previous image runs in the library's task, and the call waits for it.
 *
 * No version check applies: this is the way back that IAP_ALLOW_DOWNGRADE leaves out. Going back
 * can still be refused by anti-rollback (secure_version), and the older firmware may not read
 * data a newer one stored in a new format.
 *
 * @return ESP_ERR_INVALID_STATE (not initialised, a session open, or an installed update waits for
 *         a reboot: it overwrote the previous firmware), ESP_ERR_NOT_FOUND (no previous firmware:
 *         running factory, none recorded, no image there, or it is the one that failed to boot and
 *         was rolled back), ESP_ERR_OTA_VALIDATE_FAILED (another project, or the image is corrupt),
 *         or another error; returns only on failure when the firmware was unconfirmed.
 */
esp_err_t iap_rollback(void)
{
    if (!s.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (pending_update())
    {
        ESP_LOGW(TAG, "No rollback: an installed update waits for a reboot");
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    if (s.sess.open || s.busy)
    {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    /* Keeps sessions out: in a two-slot table the previous firmware is what a session writes. */
    s.busy = true;
    unlock();

    esp_err_t err = in_task(rollback_work, NULL);

    lock();
    s.busy = false;
    if (err == ESP_OK && AUTO_REBOOT)
    {
        s.reboot_req = true;
    }
    unlock();
    if (err == ESP_OK && AUTO_REBOOT)
    {
        wake();
    }
    return err;
}
