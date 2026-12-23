// SPDX-License-Identifier: MIT
/**
 * @file fs.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief File source: installs an image from a file on a mounted file system.
 * @details iap_fs_install() opens the file and the session in the caller's task, so every failure before
 *          the copy is its return value; the library task then streams the file into the session and, with
 *          CONFIG_IAP_FS_DELETE_INSTALLED, deletes the file once it is installed.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include "priv.h"

#ifdef CONFIG_IAP_FS

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_log.h"

#define TAG IAP_TAG "[fs]"

#ifdef CONFIG_IAP_FS_DELETE_INSTALLED
#define DELETE_INSTALLED true
#else
#define DELETE_INSTALLED false
#endif

/*
 * iap_fs_install() takes everything an install needs (the open file, the buffer, the session)
 * in the caller's task, so every failure before the session is its return value; the library
 * task then streams the file. active is held until the file is deleted: the path must not
 * change between iap_end() and remove().
 */
static struct
{
    atomic_bool active;
    int fd;
    size_t size;
    char* buf;
    char path[CONFIG_IAP_FS_PATH_MAX + 1];
} f = {.fd = -1};

static esp_err_t errno_err(int e)
{
    return e == ENOENT || e == ENOTDIR ? ESP_ERR_NOT_FOUND : ESP_FAIL;
}

static esp_err_t open_file(const char* path)
{
    struct stat sb;

    if (stat(path, &sb) != 0)
    {
        int e = errno;

        ESP_LOGW(TAG, "%s: %s", path, strerror(e));
        return errno_err(e);
    }
    if (!S_ISREG(sb.st_mode))
    {
        ESP_LOGW(TAG, "%s: not a file", path);
        return ESP_ERR_INVALID_ARG;
    }
    if (sb.st_size <= 0)
    {
        ESP_LOGW(TAG, "%s: empty", path);
        return ESP_ERR_INVALID_SIZE;
    }
    f.fd = open(path, O_RDONLY);
    if (f.fd < 0)
    {
        int e = errno;

        ESP_LOGW(TAG, "%s: %s", path, strerror(e));
        return errno_err(e);
    }
    f.size = (size_t)sb.st_size;
    return ESP_OK;
}

static void release(void)
{
    if (f.fd >= 0)
    {
        close(f.fd);
        f.fd = -1;
    }
    free(f.buf);
    f.buf = NULL;
    atomic_store(&f.active, false);
}

/**
 * @brief Stream the file into the open session, in the library task.
 *
 * Exactly the size seen when the install started is read: a file that grows meanwhile is not
 * read past it, one that ends early (a card pulled out, a read error) goes to iap_end() short and
 * ends as IAP_TRUNCATED.
 */
static void install_job(void* arg)
{
    size_t left = f.size;
    bool closed = false;

    while (left > 0)
    {
        ssize_t n = read(f.fd, f.buf, left < CONFIG_IAP_FS_BUF ? left : CONFIG_IAP_FS_BUF);

        if (n <= 0)
        {
            ESP_LOGW(TAG, "%s: %s with %u bytes left", f.path, n < 0 ? strerror(errno) : "ended",
                (unsigned)left);
            break;
        }
        left -= (size_t)n;
        if (iap_write(f.buf, (size_t)n) != ESP_OK)
        {
            /* Closed with its reason (refused, aborted, flash error). */
            closed = true;
            break;
        }
    }
    close(f.fd);
    f.fd = -1;
    if (!closed && iap_end() == ESP_OK && DELETE_INSTALLED && remove(f.path) != 0)
    {
        ESP_LOGW(TAG, "Installed, but %s not deleted: %s", f.path, strerror(errno));
    }
    release();
}

/**
 * @brief Install the image in a file, such as /sdcard/fw.bin on a file system the app has
 *        mounted (FAT on an SD card, SPIFFS, LittleFS ...); returns without waiting for it.
 *
 * The file is opened, its size checked and the session opened here, in the caller's task: a
 * failure before the session is the return value, with no event. Once this returns ESP_OK,
 * IAP_EVENT_BEGIN has been sent from this task and the library task reads the file into the
 * session, with IAP_EVENT_PROGRESS and finally IAP_EVENT_END; iap_abort() stops it. Unconfirmed
 * firmware is confirmed (IAP_BY_FS) once the file is found and before the session opens.
 *
 * With CONFIG_IAP_FS_DELETE_INSTALLED, the file is deleted once installed, before the reboot of
 * CONFIG_IAP_AUTO_REBOOT; a refused file stays.
 *
 * @param path Path of the file; copied.
 *
 * @return ESP_OK (started), ESP_ERR_INVALID_ARG (path NULL or empty, or not a regular file),
 *         ESP_ERR_INVALID_SIZE (path longer than CONFIG_IAP_FS_PATH_MAX, file empty or larger than
 *         the partition), ESP_ERR_NOT_FOUND (no such file, or its file system not mounted),
 *         ESP_FAIL (another file system error, logged), ESP_ERR_INVALID_STATE (not initialised,
 *         or an update runs: a session of any source, or a file install still finishing),
 *         ESP_ERR_NO_MEM (no memory for the buffer; or the library task's queue full, in which
 *         case the session just opened is aborted and IAP_EVENT_END follows), or the error of
 *         iap_begin().
 */
esp_err_t iap_fs_install(const char* path)
{
    if (path == NULL || path[0] == '\0')
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(path) > CONFIG_IAP_FS_PATH_MAX)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    if (!iap_is_ready() || atomic_exchange(&f.active, true))
    {
        return ESP_ERR_INVALID_STATE;
    }

    iap_status_t st;

    /* Spares opening the file when the session is sure to be refused. */
    iap_get_status(&st);

    esp_err_t err = st.open ? ESP_ERR_INVALID_STATE : open_file(path);

    if (err == ESP_OK)
    {
        err = iap_mark_confirmed(IAP_BY_FS);
    }
    if (err == ESP_OK)
    {
        f.buf = malloc(CONFIG_IAP_FS_BUF);
        err = f.buf == NULL ? ESP_ERR_NO_MEM : iap_begin(f.size);
    }
    if (err != ESP_OK)
    {
        release();
        return err;
    }
    strcpy(f.path, path);
    ESP_LOGI(TAG, "Installing %s (%u bytes)", f.path, (unsigned)f.size);
    err = iap_run_job(install_job, NULL);
    if (err != ESP_OK)
    {
        iap_abort();
        release();
    }
    return err;
}

#endif
