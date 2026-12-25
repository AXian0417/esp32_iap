# esp32_iap

`esp32_iap` updates the firmware of ESP32-family chips from inside the running application. Every update source (the
web plug-in, the HTTP source, a file on a mounted file system, or the app's own transport through `iap_begin()` /
`iap_write()` / `iap_end()`) feeds the same session, which checks the image, writes it to the next app partition and
makes it the boot image. The `iap` console command drives the same sources by hand.

It is an ESP-IDF component and depends on ESP-IDF throughout: the OTA API (`app_update`) and the partition table, NVS,
FreeRTOS for its own task, and, per source, `esp_http_client` with mbedTLS (HTTP source), `esp_http_server` (web
plug-in), `esp_console` (console) and the VFS through POSIX file calls (file source).

Complete application code for further cases is in [EXAMPLES.md](EXAMPLES.md).

## Features

- **One session for every source**: the app's own transport (UART, CAN, BLE ...), a web plug-in for the app's
  `esp_http_server`, an HTTP source that checks a server on request or periodically (the image itself or a JSON
  manifest), a file source and a console command. One update runs at a time.
- **Image checks before anything is erased**: chip, project name, build (ELF SHA-256) and a version policy with test
  builds and a floor; the whole image is verified, with ESP-IDF's signature check when it is on, before it becomes the
  boot image.
- **Confirmation and rollback** on top of the bootloader's app rollback: new firmware is confirmed once the update path
  is shown to work, a deadline confirms or rolls back, and `iap_rollback()` goes back on request.
- **Flash work kept off the callers**: the partition is erased in 64 KB blocks as the data arrives, with a task yield
  after each block; whole-image checks, TLS and web uploads run in the library's own task.
- **Build-time checks**: the partition table, the project version format and the signing key are checked on every
  build, and a network source without the signature check gives a build warning.

## Requirements

- **A partition table that can take an update**: otadata and two OTA app partitions, each large enough for the
  firmware. On 4 MB of flash, menuconfig → Partition Table → "Two large size OTA partitions" gives two of 1700 KB;
  with more flash, a CSV of your own, for 8 MB for example:

  ```
  # Name,   Type, SubType, Offset,   Size
  nvs,      data, nvs,     0x9000,   0x5000
  otadata,  data, ota,     0xe000,   0x2000
  app0,     app,  ota_0,   0x10000,  0x300000
  app1,     app,  ota_1,   0x310000, 0x300000
  storage,  data, fat,     0x610000, 0x1F0000
  ```

  The build fails without otadata or without a partition to write into; a factory partition with a single OTA one
  builds with a warning, as the device then has to boot factory again before each next update.
- **NVS initialised before `iap_init()`** (`nvs_flash_init()`): the library keeps the last release the device ran there,
  and the HTTP source its settings. Without it `iap_init()` returns the NVS error (`ESP_ERR_NVS_NOT_INITIALIZED`) and
  the library stays off.
- **A version the library can compare**: `[v|t]MAJOR[.MINOR[.PATCH]]`, at most 9 digits per part, optionally followed
  by `-suffix` or `+suffix` (`1.2`, `v1.2.3`, `1.2.0-rc1`, `v1.2-3-gabc123` from `git describe`, `t1.3` for a test
  build). The suffix takes no part in comparisons: `1.2.0-rc1` and `1.2.0` are the same version. Any other form fails
  the build, as such firmware would refuse every update. ESP-IDF takes the version from the first of:
  `CONFIG_APP_PROJECT_VER` (with "Get the project version from Kconfig" on), `set(PROJECT_VER "1.0.0")` before
  `project()`, a `version.txt` in the project directory, `git describe`. With git, tag the release (`v1.2`): without
  a tag `git describe` gives a commit hash, which fails the build.
- **HTTP source**: cJSON (`espressif/cjson`, fetched by the component manager only when `CONFIG_IAP_HTTP` is on), and
  either ESP-IDF's certificate bundle (`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE`, on by default) or a CA given with
  `iap_http_set_ca()`. With neither, every check fails with `ESP_ERR_INVALID_STATE` and a log line that names both.
  The build also requires `CONFIG_CJSON_NESTING_LIMIT=16` or less in the project's `sdkconfig.defaults` (cJSON's
  default 1000 lets a short, deeply nested body overflow a task stack: about 64 bytes per level); without it the
  build stops with an `#error` that says so. The component manager decides on cJSON from the previous configure run, so
  turning `CONFIG_IAP_HTTP` on in a project already configured without it stops the next build at configure time
  with "build again"; the build after it fetches cJSON.
- **Console**: `esp_console`; `iap_init()` registers the command (before or after `esp_console_init()`). If that
  fails (out of memory), `iap_init()` returns the error and the library stays off.
- **Web plug-in**: an HTTP server run by the app (`esp_http_server`), with room for the library's routes in
  `max_uri_handlers` (otherwise `httpd_register_uri_handler()` returns `ESP_ERR_HTTPD_HANDLERS_FULL`) and one more open
  socket per upload in progress.

## Installation & Integration

The component's `Kconfig.projbuild` adds the "IAP Config" menu to menuconfig as soon as the component is part of the
build, by any of these three ways:

1. **In the project's `components/` directory**: copy or clone the `esp32_iap` directory there.

   ```
   my_project/
   ├── CMakeLists.txt
   ├── components/
   │   └── esp32_iap/
   │       ├── CMakeLists.txt
   │       ├── Kconfig.projbuild
   │       ├── idf_component.yml
   │       ├── LICENSE
   │       ├── include/
   │       │   └── esp32_iap.h
   │       ├── src/
   │       ├── tools/
   │       └── web/
   ├── main/
   │   ├── CMakeLists.txt
   │   └── main.c
   ├── partitions.csv
   └── sdkconfig.defaults
   ```

2. **Elsewhere on disk**: name the directory that contains `esp32_iap` in the project's top-level `CMakeLists.txt`,
   before `project()`:

   ```cmake
   cmake_minimum_required(VERSION 3.22)
   set(EXTRA_COMPONENT_DIRS "../shared/components")
   include($ENV{IDF_PATH}/tools/cmake/project.cmake)
   project(my_project)
   ```

3. **Through the component manager**: declare it in `main/idf_component.yml`, as a local path or from a git
   repository:

   ```yaml
   dependencies:
     esp32_iap:
       path: ../../shared/components/esp32_iap
   ```

   ```yaml
   dependencies:
     esp32_iap:
       git: https://github.com/AXian0417/esp32_iap.git
   ```

   or add it with `idf.py add-dependency --git https://github.com/AXian0417/esp32_iap.git esp32_iap`. Without a
   version the default branch is used; `version:` (or `--git-ref`) with a tag or a commit pins it.

The component that calls the library names it in its `CMakeLists.txt`:

```cmake
idf_component_register(SRCS "main.c"
                       PRIV_REQUIRES esp32_iap nvs_flash esp_http_server esp_event esp_netif)
```

The commands in this README name the component's tools as `components/esp32_iap/tools/...`; with another location,
use that directory instead. The build's signing key check prints the path that applies.

## Usage Example

The web plug-in on the app's HTTP server and the HTTP source checking a server every 6 hours, with
`CONFIG_IAP_WEB` and `CONFIG_IAP_HTTP` on. The callback reports each step of an update:

```c
#include "esp32_iap.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"

#define TAG "app"
#define UPDATE_URL "https://example.com/firmware/manifest.json"

void wifi_connect(void);   /* the app's: starts Wi-Fi in station mode */

static void on_iap(iap_event_t event, const void* param)
{
    switch (event)
    {
        case IAP_EVENT_BEGIN:
        {
            const iap_begin_info_t* b = param;

            ESP_LOGI(TAG, "update started, %u bytes", (unsigned)b->size);
            break;
        }
        case IAP_EVENT_PROGRESS:
        {
            const iap_progress_t* p = param;

            ESP_LOGI(TAG, "update: %u bytes written", (unsigned)p->written);
            break;
        }
        case IAP_EVENT_END:
        {
            const iap_result_t* r = param;

            ESP_LOGI(TAG, "update ended: %s (%s)", iap_describe_reason(r->reason), esp_err_to_name(r->err));
            break;
        }
        case IAP_EVENT_CHECKED:
        {
            const iap_check_t* c = param;

            if (c->err != ESP_OK)
            {
                ESP_LOGW(TAG, "update check failed: %s, HTTP %d", esp_err_to_name(c->err), c->http_status);
            }
            else
            {
                ESP_LOGI(TAG, "server has %s%s", c->version, c->newer ? ", newer" : "");
            }
            break;
        }
        default:
            break;
    }
}

/* Each time the station gets an address: check the server now, then every 6 hours. */
static void on_got_ip(void* arg, esp_event_base_t base, int32_t id, void* data)
{
    esp_err_t err = iap_http_start(UPDATE_URL, 6 * 3600);

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "update checks not started: %s", esp_err_to_name(err));
    }
}

/* The library's routes on the app's server. Registered like this they are open to anyone on the network;
   EXAMPLES.md shows them behind an access check. */
static esp_err_t web_start(void)
{
    httpd_handle_t server = NULL;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    size_t n;
    const httpd_uri_t* routes = iap_web_get_routes(&n);

    cfg.max_uri_handlers = n + 4;   /* the library's routes and the app's own */
    /* lwIP has CONFIG_LWIP_MAX_SOCKETS (10) and the server takes 3 of them itself: 5 leaves two for the
       HTTP source. */
    cfg.max_open_sockets = 5;
    esp_err_t err = httpd_start(&server, &cfg);

    for (size_t i = 0; err == ESP_OK && i < n; i++)
    {
        err = httpd_register_uri_handler(server, &routes[i]);
    }
    return err;
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();

    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    err = iap_init(on_iap);
    if (err != ESP_OK)
    {
        /* The rest of the firmware runs; every iap_ call returns ESP_ERR_INVALID_STATE. */
        ESP_LOGE(TAG, "updates off: %s", esp_err_to_name(err));
    }
    else
    {
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_got_ip, NULL));
        err = web_start();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "update page not served: %s", esp_err_to_name(err));
        }
    }
    wifi_connect();
}
```

What makes the library call `on_iap()`:

- `iap_http_start()` checks the server in the library's task and sends `IAP_EVENT_CHECKED` with the result. When the
  server has a newer version, the library downloads it (`CONFIG_IAP_HTTP_AUTO_INSTALL`, on by default): one
  `IAP_EVENT_BEGIN`, `IAP_EVENT_PROGRESS` every 10 % of the image (`CONFIG_IAP_PROGRESS_PERCENT`), and one
  `IAP_EVENT_END`.
- An upload to `POST /api/iap/upload` on the server, for example
  `curl --data-binary @build/<project>.bin http://<device>/api/iap/upload`, gives the same `BEGIN`, `PROGRESS` and
  `END` sequence.
- After `IAP_EVENT_END` with `IAP_INSTALLED` the library reboots into the new firmware 2 s later
  (`CONFIG_IAP_AUTO_REBOOT`, `CONFIG_IAP_REBOOT_DELAY_MS`).

[EXAMPLES.md](EXAMPLES.md) has complete code for:

- [The web plug-in on a plain esp_http_server](EXAMPLES.md#the-web-plug-in-on-a-plain-esp_http_server): the routes
  behind an access check (the device's access point only, or a password on the home network) and a cross-site guard.
- [A UART transport](EXAMPLES.md#a-uart-transport): the app's own transport through `iap_begin()` / `iap_write()` /
  `iap_end()`.
- [Events, progress and a self-test](EXAMPLES.md#events-progress-and-a-self-test): every event, a progress display, and
  confirming or rolling back new firmware after a self-test.
- [An update server of your own](EXAMPLES.md#an-update-server-of-your-own): a server with a CA of your own and a release
  script that writes the manifest.

## Configuration

menuconfig → IAP Config. Each option's help in menuconfig gives the details and the measurements behind the defaults.

### General

| Option | Default | Range | Effect |
|---|---|---|---|
| `CONFIG_IAP_AUTO_REBOOT` | y | | reboot into an installed update by itself; off: the update runs after the next reboot the app makes |
| `CONFIG_IAP_REBOOT_DELAY_MS` | 2000 | 100–60000 | from the decision to reboot to the reboot, so the answer reaches the client |
| `CONFIG_IAP_IDLE_TIMEOUT_S` | 30 | 3–3600 | a session without `iap_write()` for this long is aborted (`IAP_TIMEOUT`) |
| `CONFIG_IAP_PROGRESS_PERCENT` | 10 | 1–100 | step of `IAP_EVENT_PROGRESS`, of the image size (of the partition when the size is unknown) |
| `CONFIG_IAP_CONSOLE` | n | | the `iap` console command |

### Library task

| Option | Default | Range | Effect |
|---|---|---|---|
| `CONFIG_IAP_TASK_STACK` | 8192 with `CONFIG_IAP_HTTP`, else 6144 with `CONFIG_SECURE_SIGNED_ON_UPDATE`, else 4096 | 6144–16384 with either of those, else 3072–16384 | the task's stack; it also runs the event callback for the sources it serves |
| `CONFIG_IAP_TASK_PRIO` | 5 | 1–24 | the task's priority |
| `CONFIG_IAP_TASK_CORE` | no affinity | no affinity, core 0, core 1 (core 1 not with `CONFIG_FREERTOS_UNICORE`) | the core the task is pinned to |

### Which images are accepted

| Option | Default | Effect |
|---|---|---|
| `CONFIG_IAP_ALLOW_DOWNGRADE` | n | accept versions older than the running one |
| `CONFIG_IAP_ACCEPT_TEST` | y | accept test builds (`t1.3`), down to the floor (see [Test builds](#test-builds)) |

### Confirmation (shown with `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`)

| Option | Default | Range | Effect |
|---|---|---|---|
| `CONFIG_IAP_CONFIRM_TIMEOUT_MIN` | 10 | 1–60 | deadline to confirm new firmware, from `iap_init()` |
| `CONFIG_IAP_CONFIRM_ON_TIMEOUT` | confirm (`_ACCEPT`) | confirm, or roll back and reboot (`_ROLLBACK`) | what happens at the deadline |

### HTTP source

| Option | Default | Range | Effect |
|---|---|---|---|
| `CONFIG_IAP_HTTP` | n | | the HTTP source; the options below are shown with it |
| `CONFIG_IAP_HTTP_ALLOW_PLAIN` | n | | accept `http://` URLs (tests on a local network) |
| `CONFIG_IAP_HTTP_AUTO_INSTALL` | y | | install what a check finds; off: only report it |
| `CONFIG_IAP_HTTP_TIMEOUT_MS` | 10000 | 1000–60000 | connect and read timeout |
| `CONFIG_IAP_HTTP_BUF` | 4096 | 512–16384 | receive buffer, allocated for a check or a download |
| `CONFIG_IAP_HTTP_URL_MAX` | 2048 | 256–8192 | longest URL, redirects and manifest URLs included |
| `CONFIG_IAP_HTTP_MANIFEST_MAX` | 1024 | 256–4096 | largest manifest |
| `CONFIG_IAP_HTTP_TOKEN_MAX` | 256 | 32–2048 | longest access token |
| `CONFIG_IAP_HTTP_TOKEN_ROTATE` | y | | take the next token from the manifest's `auth` |

### File source

| Option | Default | Range | Effect |
|---|---|---|---|
| `CONFIG_IAP_FS` | n | | the file source; the options below are shown with it |
| `CONFIG_IAP_FS_BUF` | 4096 | 512–16384 | read buffer, allocated for an install |
| `CONFIG_IAP_FS_PATH_MAX` | 128 | 16–512 | longest path |
| `CONFIG_IAP_FS_DELETE_INSTALLED` | y | | delete the file once installed; a refused file stays |

### Web plug-in

| Option | Default | Range | Effect |
|---|---|---|---|
| `CONFIG_IAP_WEB` | n | | the web plug-in; the options below are shown with it |
| `CONFIG_IAP_WEB_BUF` | 4096 | 512–16384 | upload receive buffer, allocated for an upload |
| `CONFIG_IAP_WEB_FALLBACK` | y | | the built-in update page `/iap` (about 1.9 KB) |
| `CONFIG_IAP_WEB_API` | n | | the upload element `/iap/upload.js` for a page of the app's own, and the UI description `/api/iap/ui` for a web shell (about 2.5 KB) |

## API Reference

```c
#include "esp32_iap.h"
```

Before a successful `iap_init()`, every other function that returns `esp_err_t` returns `ESP_ERR_INVALID_STATE`.

### Initialization and status

```c
esp_err_t iap_init(iap_event_cb_t cb);
```

Initialises the library and the sources selected in Kconfig: checks the partition table, reads the floor for test
builds from NVS, registers the console command (`CONFIG_IAP_CONSOLE`) and starts the library's task. `cb` receives the
events (see [Events](#events)); it may be `NULL`. `IAP_EVENT_UNCONFIRMED` is sent from this call, before it returns.
Returns `ESP_OK`, `ESP_ERR_INVALID_STATE` (already initialised), `ESP_ERR_NOT_FOUND` (the partition table cannot take
an update), the NVS error (NVS not initialised), or `ESP_ERR_NO_MEM` (the console command not registered). After a
failure the library stays off and `iap_init()` can be called again.

```c
void iap_get_status(iap_status_t* status);
```

A snapshot: `open` (a session runs), `written`, `size`, `pending` (an installed update waits for a reboot, whichever
source installed it) and `last` (the result of the last session since boot). All zero before `iap_init()`.

```c
const char* iap_describe_reason(iap_reason_t reason);
```

A short English description of a reason (`"installed"`, `"older version"` ...), for logs and user interfaces.

### Session (the app's own transport)

```c
esp_err_t iap_begin(size_t size);
```

Opens a session that writes a new image into the next OTA partition. `size` is the total image length when known
(checked against the partition here), else 0. Does not wait; nothing is erased yet. Confirms unconfirmed firmware
first. Overwrites an installed update that waits for a reboot (`overwrite` in `IAP_EVENT_BEGIN`). Returns `ESP_OK`
with `IAP_EVENT_BEGIN` sent; on failure no event: `ESP_ERR_INVALID_STATE` (a session is open),
`ESP_ERR_INVALID_SIZE` (`size` exceeds the partition), `ESP_ERR_NOT_FOUND` (no partition to update),
`ESP_ERR_OTA_ALREADY_IN_PROGRESS` (an OTA outside the library holds the partition), another `esp_ota_resume()`
error, or the error confirming the firmware.

```c
esp_err_t iap_write(const void* data, size_t len);
```

Writes the next `len` bytes of the image, synchronously in the caller's task. Nothing is written before the image head
(288 bytes) is accepted; from then on, a write that reaches a new 64 KB block erases it first (about 300 ms). Any
failure closes the session with `IAP_EVENT_END`. Returns `ESP_ERR_INVALID_STATE` (no session, another call on it is
running, or it was aborted), `ESP_ERR_INVALID_SIZE` (beyond the declared size or the partition),
`ESP_ERR_OTA_VALIDATE_FAILED` (not an app image, or built for another chip), `ESP_ERR_INVALID_VERSION` (refused by the
version policy), or a flash error.

```c
esp_err_t iap_end(void);
```

Closes the session as complete: reads the whole image back (with the signature check when it is on) in the library's
task, waits for it, and makes the image the boot partition. The session is closed whatever the outcome. Returns
`ESP_OK` (installed), `ESP_ERR_INVALID_STATE`, `ESP_ERR_INVALID_SIZE` (fewer bytes than declared, or too short for an
image), `ESP_ERR_OTA_VALIDATE_FAILED` (corrupt, or the signature check failed), or another error.

```c
esp_err_t iap_abort(void);
```

Aborts the session of any source, from any task, without waiting: at once when no call on it runs, otherwise when the
running `iap_write()` has written its block. An `iap_end()` already running completes. Returns
`ESP_ERR_INVALID_STATE` without an open session.

### Confirmation and rollback

```c
esp_err_t iap_confirm(void);   /* requires CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE */
```

Confirms the running firmware, which cancels the rollback a reboot would otherwise do; for an app with proof of its
own, such as a self-test. Confirming a release also records it as the floor for test builds. Returns `ESP_OK` at once
when there is nothing to confirm, else the error writing otadata.

```c
esp_err_t iap_rollback(void);
```

Goes back to the firmware the device ran before. Unconfirmed firmware is marked invalid and the device reboots into
the previous one at once (the call returns only on failure). Otherwise the previous firmware, if of the same project,
is verified and becomes the boot partition, and runs after a reboot as an installed update does. No version check
applies. Returns `ESP_ERR_INVALID_STATE` (a session open, or an installed update waits for a reboot),
`ESP_ERR_NOT_FOUND` (no previous firmware), `ESP_ERR_OTA_VALIDATE_FAILED` (another project, or the image is corrupt),
or another error.

### HTTP source (requires `CONFIG_IAP_HTTP`)

```c
esp_err_t iap_http_start(const char* url, unsigned interval_s);
```

Sets the server the app ships with: checks `url` now and then every `interval_s` seconds (60 to 604800, or 0: no
periodic checks, the URL only serves the checks asked for). Calling again replaces both and checks at once. A setting
saved on the device (web page, console) takes precedence. Returns `ESP_ERR_INVALID_ARG` (URL refused, interval out of
range), `ESP_ERR_INVALID_SIZE` (URL longer than `CONFIG_IAP_HTTP_URL_MAX`), `ESP_ERR_NO_MEM`.

```c
esp_err_t iap_http_stop(void);
```

Stops the periodic checks. A check or a download already running completes; `iap_abort()` stops a download.

```c
esp_err_t iap_http_check(const char* url);
```

Checks `url` once, now, in the library's task, also when its image was refused before; a newer version installs as
with `iap_http_start()`. The result comes as `IAP_EVENT_CHECKED`. Returns `ESP_ERR_INVALID_ARG` (no URL, URL refused),
`ESP_ERR_INVALID_SIZE`, `ESP_ERR_NO_MEM`.

```c
esp_err_t iap_http_install(void);
```

Installs the newer version the last check found, in the library's task (for `CONFIG_IAP_HTTP_AUTO_INSTALL` off); the
result comes as `IAP_EVENT_END`. Returns `ESP_ERR_INVALID_STATE` (an update runs), `ESP_ERR_NOT_FOUND` (the last check
found nothing newer, or failed).

```c
esp_err_t iap_http_set_ca(const char* pem);
```

Verifies servers against this CA instead of ESP-IDF's certificate bundle, from the next connection; `NULL` goes back
to the bundle. The PEM text is not copied: it must stay valid (a string constant or an embedded file).

```c
void iap_http_get_status(iap_http_status_t* status);
```

The periodic setting and the result of the last check: `started`, `interval_s`, `checked_at_us`, `err`
(`ESP_ERR_NOT_FOUND` before any check, `ESP_ERR_INVALID_STATE` before `iap_init()`), `http_status`, `version`, `newer`.

```c
size_t iap_http_get_url(char* buf, size_t size);
```

Copies the URL of the periodic checks into `buf`, cut to `size - 1` characters (`buf` may be `NULL` when `size` is 0).
Returns its full length, as `snprintf()` does; 0 without a URL.

### File source (requires `CONFIG_IAP_FS`)

```c
esp_err_t iap_fs_install(const char* path);
```

Installs the image in a file on a file system the app has mounted. The file is opened and the session opened in the
caller's task; the library's task then reads the file, and `IAP_EVENT_END` gives the result. Returns `ESP_OK`
(started), `ESP_ERR_INVALID_ARG` (path empty, or not a regular file), `ESP_ERR_INVALID_SIZE` (path longer than
`CONFIG_IAP_FS_PATH_MAX`, file empty or larger than the partition), `ESP_ERR_NOT_FOUND` (no such file, or its file
system not mounted), `ESP_ERR_INVALID_STATE` (an update runs), `ESP_ERR_NO_MEM`, or `ESP_FAIL` (another file system
error).

### Web plug-in (requires `CONFIG_IAP_WEB`)

```c
const httpd_uri_t* iap_web_get_routes(size_t* count);
```

The route table for the app's HTTP server, up to 10 routes depending on the options; `*count` receives their number.
The library starts no server and checks no logins. See [Web plug-in](#web-plug-in) for the routes.

### Types

| Type | Content |
|---|---|
| `iap_event_cb_t` | `void (*)(iap_event_t event, const void* param)`: the callback given to `iap_init()` |
| `iap_event_t` | `IAP_EVENT_BEGIN`, `_PROGRESS`, `_END`, `_UNCONFIRMED`, `_CONFIRMED`, `_CHECKED` (see [Events](#events)) |
| `iap_reason_t` | how a session ended: `IAP_NONE` (none yet), `IAP_INSTALLED`, `IAP_ABORTED`, `IAP_TIMEOUT`, the refusals of [Which images are installed](#which-images-are-installed), `IAP_TOO_LARGE`, `IAP_TRUNCATED`, `IAP_INVALID`, `IAP_FLASH_ERROR` |
| `iap_confirm_by_t` | who confirmed firmware: `IAP_BY_APP`, `IAP_BY_WEB`, `IAP_BY_HTTP`, `IAP_BY_FS`, `IAP_BY_SESSION`, `IAP_BY_TIMEOUT` |
| `iap_begin_info_t` | `size` (0 when unknown), `overwrite` |
| `iap_progress_t` | `written`, `size` (0 when unknown) |
| `iap_result_t` | `reason`, `err` (`ESP_OK` when installed or aborted) |
| `iap_check_t` | `err`, `http_status`, `version` (`""` on error), `newer` |
| `iap_status_t` | see `iap_get_status()` |
| `iap_http_status_t` | see `iap_http_get_status()` (`CONFIG_IAP_HTTP`) |

## Console Commands

`CONFIG_IAP_CONSOLE`. The `iap` command; `iap` alone opens an `iap>` prompt (`exit` leaves it), `iap help` lists the
commands. Whoever reaches the console can use all of them.

| Command | Does |
|---|---|
| `iap status` | the firmware in each partition (version, build time, ELF hash, running / unconfirmed / runs after a reboot / being written / not in use), the update in progress, the update server |
| `iap check [-s] [url]` | look for a newer version on the update server, or at `url`; only reports, whatever `CONFIG_IAP_HTTP_AUTO_INSTALL` says |
| `iap install [-s] [url \| /path]` | install a newer version from the update server, a URL or a file |
| `iap apply` | reboot into the update that waits for a reboot |
| `iap abort` | stop the update in progress |
| `iap confirm` | keep this firmware: no rollback at the next reboot (with the bootloader's rollback) |
| `iap rollback` | go back to the previous firmware |
| `iap server [-t min] [-c]` | show the update server; `-t` sets the minutes between checks (0: on request only), `-c` goes back to the app's |
| `iap token [value \| clear]` | show whether an access token is set, set one, or remove it |

The source follows from the argument: `http://` or `https://` is a URL, a path starting with `/` is a file, none is the
update server set. A URL is used once; `-s` keeps it as the update server. Commands that start a check or an install
return at once; the log and `iap status` tell the result. `check`, `server` and `token` come with `CONFIG_IAP_HTTP`,
files with `CONFIG_IAP_FS`, `confirm` with the bootloader's rollback.

```
esp32s3> iap install https://example.com/firmware/manifest.json
esp32s3> iap status
app0: 1.0, built Dec  5 2026 22:06:16, 298204bc, running
app1: 1.1, built Dec  4 2026 23:05:28, 13aabfc1, runs after a reboot
Last update: installed
esp32s3> iap apply
```

## Sources

| Source | Turned on by | Started with | Runs in |
|---|---|---|---|
| The app's own transport (UART, CAN, BLE ...) | always there | `iap_begin()`, `iap_write()`, `iap_end()` | the app's task |
| Web plug-in | `CONFIG_IAP_WEB` | an upload to `POST /api/iap/upload` | the library's task |
| HTTP source | `CONFIG_IAP_HTTP` | `iap_http_start()`, `iap_http_check()`, the web page, the console | the library's task |
| File | `CONFIG_IAP_FS` | `iap_fs_install(path)` | opened in the caller's task, read in the library's |

One update runs at a time: while a session is open, every other source is refused (`ESP_ERR_INVALID_STATE`, or 409 on
the web). `iap_abort()` ends a session of any source. Two limits of that guard: other code that writes the update
partition directly (`esp_partition_write()`, not `esp_ota_*`) is not stopped at all, and an OTA of other code started
in the same instant as a session can slip past ESP-IDF's own check. Updates fed through `iap_begin()` are covered by
the guard; updates written by other code are not.

### The app's own transport

The transport handles its own framing, checksums and flow control, and feeds the image bytes in order:

```c
esp_err_t err = iap_begin(total);   /* total length when known, else 0 */

while (err == ESP_OK && have_more())
{
    err = iap_write(buf, receive(buf, sizeof(buf)));
}
if (err == ESP_OK)
{
    err = iap_end();   /* checks the whole image, then makes it the boot image */
}
```

- Nothing is written before the image head (its first 288 bytes) is accepted, so a refused image costs no erase.
- From then on, a write that reaches a new 64 KB block of the partition erases it first: about 300 ms on common flash
  chips (datasheets allow up to 2 s). A transport with acknowledgements sizes its timeouts by that. Very small writes
  work but cost a flash call each: gather a few hundred bytes or more.
- A session that gets no `iap_write()` for `CONFIG_IAP_IDLE_TIMEOUT_S` is aborted (`IAP_TIMEOUT`), so a transport that
  vanishes midway does not block every other source.
- `iap_end()` reads the whole image back (and checks its signature when signing is on). It runs in the library's task
  and the call waits for it.
- Any failure closes the session with `IAP_EVENT_END`; later calls return `ESP_ERR_INVALID_STATE` until the next
  `iap_begin()`. There is no need to call `iap_abort()` after a failed `iap_write()`.

A whole UART transport is in [EXAMPLES.md](EXAMPLES.md#a-uart-transport).

### Events

The callback given to `iap_init()` is called as `cb(event, param)`, synchronously in the task that caused the event. It
holds up the transfer while it runs, so keep it short; it may call any `iap_` function.

| Event | `param` | When | From |
|---|---|---|---|
| `IAP_EVENT_BEGIN` | `const iap_begin_info_t*`: `size` (0 when unknown), `overwrite` (replaces an update that waited for a reboot) | a session opens | the task that called `iap_begin()` |
| `IAP_EVENT_PROGRESS` | `const iap_progress_t*`: `written`, `size` | every `CONFIG_IAP_PROGRESS_PERCENT` of the image (of the partition when the size is unknown) | the writing task |
| `IAP_EVENT_END` | `const iap_result_t*`: `reason`, `err` | the session closes; exactly once after each `IAP_EVENT_BEGIN` | the closing task |
| `IAP_EVENT_UNCONFIRMED` | `NULL` | firmware booted unconfirmed after an update | `iap_init()`, before it returns |
| `IAP_EVENT_CONFIRMED` | `const iap_confirm_by_t*`: who confirmed | unconfirmed firmware is confirmed | the confirming task |
| `IAP_EVENT_CHECKED` | `const iap_check_t*`: `err`, `http_status`, `version`, `newer` | a check of the HTTP source ends | the library's task |

The library's task sends the events of web uploads, of the HTTP source, of file installs (after `IAP_EVENT_BEGIN`) and
of idle timeouts. `iap_describe_reason()` gives a short English text for a reason, for logs and user interfaces.

[EXAMPLES.md](EXAMPLES.md#events-progress-and-a-self-test) handles each event, with a progress display and a
self-test.

`iap_get_status()` gives a snapshot at any time: `open` (a session runs), `written` and `size`, `pending` (an installed
update waits for a reboot, whichever source installed it) and `last` (the result of the last session since boot).

## Which images are installed

The image head is checked before anything is erased, in this order:

| Check | Refused with |
|---|---|
| An app image for this chip | `IAP_NOT_APP`, `IAP_WRONG_CHIP` |
| The same project name | `IAP_WRONG_PROJECT` |
| Not the running build (same ELF SHA-256) | `IAP_SAME_BUILD` |
| Not the build that failed to boot and was rolled back | `IAP_FAILED_BEFORE` |
| A version that can be compared | `IAP_BAD_VERSION`, also with downgrades allowed |
| Not older than the running version | `IAP_OLDER`, unless `CONFIG_IAP_ALLOW_DOWNGRADE` |
| Test builds accepted | `IAP_TEST_REFUSED`, without `CONFIG_IAP_ACCEPT_TEST` |
| A test build may not lead below the last release | `IAP_BELOW_FLOOR` |

Once the image has arrived in full, it is verified whole, with its signature when signing is on (`IAP_INVALID`). A
session refuses more bytes than declared or than the partition (`IAP_TOO_LARGE`) and fewer than declared
(`IAP_TRUNCATED`).

A new build of the same version installs: the build is told apart by its ELF SHA-256, not by its version. The HTTP
source, which decides by version before downloading, treats the same version as up to date. Version suffixes do not
count: `1.2.0-rc1` and `1.2.0` are the same version.

### Test builds

A version that starts with `t` (`t1.3`) is a test build, for trials that may run on devices in the field
(`CONFIG_IAP_ACCEPT_TEST`, on by default). A test build installs when it is not below the floor: the running release,
or, while a test build runs, the last release this device ran (kept in NVS). So a trial can always go back to the
release it started from, but cannot be a stepping stone to an older release:

| Running | Last release | `1.1` | `1.2` | `t1.2` | `1.3` | `t1.4` |
|---|---|---|---|---|---|---|
| `1.2` | `1.2` | refused | another build only | installs | installs | installs |
| `t1.3` | `1.2` | refused | installs | installs | installs | installs |

`CONFIG_IAP_ALLOW_DOWNGRADE` is a convenience check: protection against installing an old, vulnerable build needs the
bootloader's anti-rollback (`secure_version`).

## After an install

The new image becomes the boot image and runs after a reboot:

- `CONFIG_IAP_AUTO_REBOOT` on (default): the library reboots `CONFIG_IAP_REBOOT_DELAY_MS` later, so the source can still
  answer and the app handle `IAP_EVENT_END`. To tidy up before (save state, stop peripherals), register
  `esp_register_shutdown_handler()`.
- Off: `iap_get_status().pending` is true until the app reboots when it chooses, or until "Apply now" on the web page
  or `iap apply` on the console. A newer install meanwhile replaces the waiting one (`overwrite` in `IAP_EVENT_BEGIN`).

### Confirmation and rollback

With the bootloader's app rollback on (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`, the app's choice in the bootloader
menu), firmware that boots for the first time after an update is unconfirmed (`IAP_EVENT_UNCONFIRMED`): a reboot before
it is confirmed goes back to the previous firmware. The library confirms it as soon as the update path is shown to work:

- any request to the web plug-in's routes,
- a check of the HTTP source that reached the server,
- `iap_fs_install()` finding its file,
- a new session (`iap_begin()`), which confirms before anything else,
- or `iap_confirm()`, for an app that has proof of its own (a self-test).

The deadline is `CONFIG_IAP_CONFIRM_TIMEOUT_MIN` from `iap_init()`; what happens then is
`CONFIG_IAP_CONFIRM_ON_TIMEOUT`: confirm (for devices updated by hand) or roll back (for fleets updated from a server,
where firmware that cannot reach the server again is undone). Without the bootloader's rollback the firmware is never
unconfirmed.

`iap_rollback()` goes back to the firmware the device ran before: at once when the running one is unconfirmed,
otherwise like an installed update (`CONFIG_IAP_AUTO_REBOOT`, or pending until a reboot). No version check applies;
the bootloader's anti-rollback (`secure_version`) can still refuse the older firmware, and the older firmware may not
read data that the newer one stored in a new format.
It fails when an installed update waits for a reboot (it overwrote the previous firmware), when there is no previous
firmware of the same project, or when that image is corrupt. It is meant for the app and the console; the web
plug-in does not offer it, as a setup access point may let anyone reach the page.

## HTTP source

`CONFIG_IAP_HTTP`. The device fetches newer firmware from a server, in the library's task.

### The URL

The URL gives either the image itself or a JSON manifest; the library tells them apart by the content:

- **The image** (`.../firmware.bin`): a check reads its first few hundred bytes (the head with the version) and
  closes the connection; an install downloads it.
- **A manifest**:

  ```json
  {"version": "1.2", "url": "firmware-1.2.bin"}
  ```

  `url` is absolute or relative to the manifest, and may point to another host (a storage service, a signed URL).
  `version` decides whether to download; the image's own head is still checked as for any other source. The manifest
  is at most `CONFIG_IAP_HTTP_MANIFEST_MAX` bytes; other members are ignored, up to 4 levels of nesting and 64 values
  in all (a deeper or larger manifest is refused before it is parsed). An optional `auth` member carries the next
  access token (see
  [Replacing the token before it expires](#replacing-the-token-before-it-expires)).

### HTTPS

Only `https://` URLs, with the server's certificate checked against ESP-IDF's certificate bundle or the CA given with
`iap_http_set_ca(pem)` (the PEM text must stay valid: a string constant or an embedded file). There is no way to skip
the check. `http://` is accepted only with `CONFIG_IAP_HTTP_ALLOW_PLAIN`, for tests on a local network; signed apps
still keep out images not signed with the product's key. Redirects are followed up to 5 times, under the same rules.

### Checks

```c
iap_http_start(url, interval_s);   /* the server the app ships with: check now, then every interval_s */
iap_http_check(url);               /* once, now */
iap_http_install();                /* install what the last check found (CONFIG_IAP_HTTP_AUTO_INSTALL off) */
iap_http_stop();                   /* stop the periodic checks */
```

- `interval_s` is from 60 s to a week, or 0: no periodic checks, the URL only serves checks asked for (the web page's
  Check now, the console). Call `iap_http_start()` once the network is up: a check without network fails.
- A check that fails is tried again after 30 s, then twice as long each time, up to the interval.
- Each check ends with `IAP_EVENT_CHECKED`. `http_status` is the status code of the last response (of the last
  redirect), 0 when none came (no connection, TLS refused).
- A newer version installs at once with `CONFIG_IAP_HTTP_AUTO_INSTALL` (default); without it, the check only reports it
  (`newer`), and `iap_http_install()` installs it.
- An image refused for good (signature, project, version rules) is not fetched again by the periodic checks until its
  version or URL changes, or the device restarts; `iap_http_check()` tries it again. A version that already waits for
  a reboot is not downloaded again.
- `iap_http_stop()` leaves a check or a download already running to complete; `iap_abort()` stops a download.
- `iap_http_get_status()` and `iap_http_get_url()` give the setting and the result of the last check.

The TLS handshakes run in the library's task, hence the larger default `CONFIG_IAP_TASK_STACK` (8192) with the HTTP
source. A check allocates `CONFIG_IAP_HTTP_BUF` and five times `CONFIG_IAP_HTTP_URL_MAX` for its duration.

### Access token

A server that wants a token, such as a private GitHub repository, gets it as `Authorization: Bearer <token>`, only
over https and only from the host of the server's URL. The token is set on the web page or with `iap token`, or
written into NVS in production; the app has no call for it, and it is never shown or logged. Moving devices to a new
token through the manifest (`auth`), what to do after a leak, and storage services: see
[Updating from a private server](#updating-from-a-private-server).

### Changing the server on the device

The web page (its Update server card) and the console (`iap check -s`, `iap install -s`, `iap server`) save a setting
in NVS that takes precedence over `iap_http_start()` and survives restarts; clearing it goes back to the app's URL.
After a restart, the first check of a saved setting comes 30 s after boot, when the network is usually up. Whoever can
reach the upload page or the console can change the server: give them the same access. For setting it in production,
see [Setting it in production](#setting-it-in-production).

[EXAMPLES.md](EXAMPLES.md#an-update-server-of-your-own) has a server with a CA of your own and a release script that
writes the manifest.

## File source

`CONFIG_IAP_FS`. `iap_fs_install(path)` installs an image file from a file system the app has mounted (FAT on an SD
card, SPIFFS, LittleFS ...), whether mounted before or after `iap_init()`:

```c
static void on_card_mounted(void)
{
    esp_err_t err = iap_fs_install("/sdcard/firmware.bin");

    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND)
    {
        ESP_LOGW("app", "firmware on the card: %s", esp_err_to_name(err));
    }
}
```

- The file is opened, its size checked and the session opened in the caller's task: a failure up to there is the
  return value, with no event (`ESP_ERR_NOT_FOUND`: no such file, or its file system not mounted). After `ESP_OK` the
  library's task reads the file, and `IAP_EVENT_END` tells the result.
- Keep the file system mounted until `IAP_EVENT_END`. Before an unmount or an eject the app asks the user for, check
  `iap_get_status().open`. A card pulled out midway ends as `IAP_TRUNCATED`; nothing is installed.
- Exactly the size seen at the start is read, even when the file grows meanwhile.
- Finding the file confirms unconfirmed firmware: a card with firmware on it shows the update path works.
- With `CONFIG_IAP_FS_DELETE_INSTALLED` (default) the file is deleted once installed, before the reboot; a refused file
  stays. Turn it off when one card updates several devices: a device that already runs that build refuses it
  (`IAP_SAME_BUILD`) without writing anything.
- On FAT with long file names off (`CONFIG_FATFS_LFN_NONE`), names follow 8.3: `firmware.bin` works, a project name
  such as `My_Project_v1.bin` does not.
- The path is at most `CONFIG_IAP_FS_PATH_MAX` characters.

## Web plug-in

`CONFIG_IAP_WEB`. `iap_web_get_routes(&n)` returns a route table for the app's HTTP server; the library starts no server
and checks no logins. Add the routes with the access the app wants: behind a web framework's login, or with an access
check of the app's own, such as "only from the device's access point" or a password from the home network
([EXAMPLES.md](EXAMPLES.md#the-web-plug-in-on-a-plain-esp_http_server) shows both).

The update page `/iap` (`CONFIG_IAP_WEB_FALLBACK`) comes with the library and needs nothing else: it shows the running
version, uploads the chosen file with its progress, gives the result, and offers Apply now while an update waits for
a reboot (with `CONFIG_IAP_AUTO_REBOOT` off). It refuses a file that is no firmware, too large, or the running build
before sending it. When the server answers that a login is needed, it says so and leaves the login to the app.

![The update page](doc/fallback_page.png)

![The update page after an upload, with Apply now](doc/fallback_installed.png)

| Route | With | Does |
|---|---|---|
| `POST /api/iap/upload` | always | install the raw `.bin` in the body (`Content-Length` required) |
| `GET /api/iap` | always | state: versions, update in progress or waiting, the update server |
| `POST /api/iap/apply` | always | reboot into the update that waits for a reboot |
| `POST /api/iap` | `CONFIG_IAP_HTTP` | save the update server: `http_url`, `http_interval` (minutes), `http_token` |
| `POST /api/iap/check`, `POST /api/iap/install`, `POST /api/iap/token_clear` | `CONFIG_IAP_HTTP` | the update server's actions |
| `GET /iap` | `CONFIG_IAP_WEB_FALLBACK` | a plain update page that needs no web shell |
| `GET /api/iap/ui`, `/iap/upload.js` | `CONFIG_IAP_WEB_API` | the UI description for a web shell; the upload element for any page |

- `iap_web_get_routes()` returns up to 10 routes; raise the server's `max_uri_handlers` (8 by default) to make room for
  them and the app's own.
- An upload answers `{"ok":true,"reboot":true|false}`, or `{"ok":false,"error":"..."}` with 400 (refused, truncated,
  corrupt), 408, 409 (another update is running), 413 (larger than the partition), 500 or 503.
- The upload runs in the library's task through the server's async request support, so every other page keeps
  answering meanwhile. The server needs one more open socket (`max_open_sockets`) per upload in progress.
- `GET /api/iap` gives `version`, `project`, `sha` (the first 4 bytes of the ELF SHA-256), `running` and `next`
  (partitions), `max` (the largest image), `state` (`idle` or `receiving`), `written`, `size`, `pending`, `last` (the
  last result, as text) and `reboot` (`CONFIG_IAP_AUTO_REBOOT`). With the HTTP source also `http_url`,
  `http_interval` (minutes), `http_checked`, `http_status`, `http_result`, `http_version`, `http_next`,
  `http_token_state` and `http_token_next`.
- The token is never sent back: `GET /api/iap` says only whether one is set.
- `/iap/upload.js` defines `<iap-upload api="/api/iap">` for a page of the app's own. It takes that page's style sheet and
  works without one. It dispatches two bubbling events: `refresh` after a result (the values of `GET /api/iap` have
  changed) and `unauthorized` when a request is answered with 401, so that the page can lead to its login.
- The body of `POST /api/iap` must arrive within 10 s, or the connection is closed: it is read in the server's task,
  so a client sending a byte just within each receive timeout would otherwise hold every other page.
- Any request to these routes confirms unconfirmed firmware.
- There is no rollback on the web: see [Confirmation and rollback](#confirmation-and-rollback).

From a computer, with the app's login if it has one:

```
curl --data-binary @build/<project>.bin http://<device>/api/iap/upload
```

[EXAMPLES.md](EXAMPLES.md#the-web-plug-in-on-a-plain-esp_http_server) also sets the update server and its token with
curl.

Where the device's setup access point lets anyone in without a login (as a web framework may do for it), the access
point needs a WPA2 password in a product, and signing should be on: whoever joins can upload.

## Signing

### What signing checks

A signed image carries a signature block after the image itself, made at build time with a private key. When a
session ends, `iap_end()` calls `esp_ota_end()`, and with signing on, ESP-IDF checks that block against the public key
of the firmware that is running. An image that fails the check is refused (`IAP_EVENT_END` with `IAP_INVALID`, "image
corrupt or signature invalid"; `ESP_ERR_OTA_VALIDATE_FAILED`) and never becomes the boot image. The image is checked
once it has been received in full, because the signature is at its end.

The check is on the device and covers every source alike. It answers "was this image built by us", which a secure
connection does not: TLS tells the HTTP source that it talks to the right server, not that the file on that server is
genuine, and a web upload has no server to check at all.

Without signing, a session accepts any image for the same chip and project name with a newer version. Both are plain
fields in the image header that anyone can set in an image of their own.

The library has no signing code and does not change any setting: signing is ESP-IDF's, turned on in the project's
configuration. What the library adds:

- A build warning when `CONFIG_IAP_WEB` or `CONFIG_IAP_HTTP` is on without the signature check on
  update (`CONFIG_SECURE_SIGNED_ON_UPDATE`). There is no setting to silence it.
- A check on every build that the signing key is there, with the way to get it back (below).
- `tools/signing_key.py`, which creates the key and keeps an encrypted copy of it in the repository.

What signing alone does not do:

- It does not encrypt the firmware.
- It does not stop flashing over the serial port: anyone with the board in hand and a USB cable can still flash
  anything. Stopping that takes hardware Secure Boot (see the end of this section).
- The bootloader does not check the signature at boot, except on ESP32 with the ECDSA (V1) scheme and "Bootloader
  verifies app signatures". The check happens when an image is installed.

### Do you need it

| The device is updated | Signing |
|---|---|
| Only from an SD card, the console or another wired source | Seldom worth it: whoever reaches that source can usually reach the serial port too. No build warning. |
| From the web plug-in on a closed network | Your call. The build warns on every build while it is off. |
| From the web plug-in where others can reach the page | Recommended. The plug-in has no login of its own: it takes an upload from whoever the app's access rules let through, and a setup access point often lets in everyone in range. |
| From a server (HTTP source) | Recommended. It also covers a server or name lookup that someone else took over. |

Signing can be turned on later: firmware that does not check signatures installs a signed image like any other, and
from then on the device requires the signature. See [Rules that come with a key](#rules-that-come-with-a-key) for the
way back.

### Set up a product (once)

1. Turn signing on, in `sdkconfig.defaults` or in menuconfig (Security features → Require signed app images, and the
   signing key path):

   ```
   CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=y
   CONFIG_SECURE_BOOT_SIGNING_KEY="keys.nosync/signing_key.pem"
   ```

   "Verify app signature on update" is on by default; leave it on. The path is relative to the project directory.
   If you change only `sdkconfig.defaults` and an `sdkconfig` already exists, delete `sdkconfig` (the next build makes
   it again from the defaults) or set the same in menuconfig: an existing `sdkconfig` keeps the old values.

   The signature check takes about 3.5 KB of stack. The library runs every check of a whole image in its own task,
   so the tasks that call it need nothing extra, but that task needs 6144 bytes (`CONFIG_IAP_TASK_STACK`, measured on
   ESP32-S3: an upload used 3.8 KB, a rollback 4.3 KB). With signing on that is also the least it accepts: an
   `sdkconfig` made before, which keeps its 4096, is raised to 6144 by the next build, which prints a NOTE.

2. Make sure git never takes the plain key: add `*.nosync/` to `.gitignore` before the first commit.

3. Create the key and its encrypted copy:

   ```
   python components/esp32_iap/tools/signing_key.py init
   ```

   It asks twice for a password (at least 8 characters) and writes `keys.nosync/signing_key.pem` (the plain key) and
   `keys/signing_key.pem.enc` (the encrypted copy), and prints the key's fingerprint. The key type follows the chip
   and its minimum revision (RSA-3072 on most chips; ECDSA on ESP32-C2, ESP32-C61, ESP32-C5 before revision 1 and
   ESP32 before revision 3), which only the generated `sdkconfig` tells: on a project that has `sdkconfig.defaults`
   but was never configured, `init` stops and asks you to run `idf.py reconfigure` first.

4. Put the password in a password manager, with the fingerprint, and commit the encrypted copy:

   ```
   git add keys/signing_key.pem.enc
   ```

   The repository now holds the backup of the key; the password is the one thing to keep.

`init` and `unlock` touch the project's `CMakeLists.txt` (its time, not its content) after writing the plain key, so
the next build runs CMake again. ESP-IDF looks for the key only when CMake runs: after a menuconfig, a reconfigure or a
build while the key was missing, the next build would otherwise fail with ESP-IDF's "does not exist" even though the
key is there.

`init` refuses when:

- `keys/signing_key.pem.enc` exists: the product has a key already (use `unlock`).
- git would track the plain key, for example when the path is left at ESP-IDF's default
  `secure_boot_signing_key.pem` in the project root and `.gitignore` does not list it. A key once committed stays in
  the history for good. Outside a git repository this is not checked.
- signing is off in the configuration: it prints the two settings above.

A plain key that is there without an encrypted copy (a project that had a key before) is encrypted rather than
replaced.

### Everyday builds

Nothing changes: `idf.py build` signs the image. Upload or publish `build/<project>.bin`; next to it,
`<project>-unsigned.bin` is the same image without the signature. The signed image is the build padded to a multiple of
the flash MMU page (64 KB by default) plus a 4 KB signature sector, and has to fit in the app partition. The partition
size itself needs only 4 KB alignment (64 KB with Secure Boot V1): a 1700 KB partition, as in "Two large size OTA
partitions", takes a signed image of up to 1668 KB.

Every version of a product, test builds included, is signed with the same key. Two signings of the same build differ
in their bytes (the signature scheme is randomized); the library tells builds apart by the ELF SHA-256 in the app
description, which signing does not touch.

To check which key signed an image:

```
python -m espsecure verify-signature --version 2 --keyfile keys.nosync/signing_key.pem build/<project>.bin
```

It exits with 0 for this key and 2 for another key or none (`--version 1` for the ECDSA V1 scheme).

### A new machine or a fresh clone

The plain key is not in the repository, so the first build fails:

```
esp32_iap: the signing key keys.nosync/signing_key.pem is missing, but its encrypted copy keys/signing_key.pem.enc is here.
Decrypt it with
	python components/esp32_iap/tools/signing_key.py unlock
Do NOT generate a new key as IDF suggests: devices running firmware signed with this key
refuse images signed with any other.
```

ESP-IDF prints its own message next to it, advising `idf.py secure-generate-signing-key`. **Do not follow it.** A new
key signs images that every device already running your firmware refuses, and there is no remote way to fix those
devices. Run `unlock` instead; it asks for the password and writes the plain key. A wrong password writes nothing. When
a different key is already at the path, `unlock` leaves it and stops.

The check runs on every build, so a key deleted after the project was configured is reported the same way.

### Changing the password

```
python components/esp32_iap/tools/signing_key.py passwd
```

It asks for the current password, then twice for the new one, and replaces `keys/signing_key.pem.enc` with a copy
under the new password; commit it. The key does not change, so devices are not affected, and the plain key is not
needed or touched. A wrong current password changes nothing. When the current password is forgotten, see
[Lost password or lost key](#lost-password-or-lost-key).

### Without the script

The encrypted copy is in the format of `openssl enc`, so the key can be recovered with OpenSSL (or LibreSSL) alone:

```
openssl enc -d -aes-256-cbc -pbkdf2 -iter 600000 -md sha256 -in keys/signing_key.pem.enc -out keys.nosync/signing_key.pem
```

and encrypted by hand with:

```
openssl enc -aes-256-cbc -pbkdf2 -iter 600000 -md sha256 -salt -in keys.nosync/signing_key.pem -out keys/signing_key.pem.enc
```

`signing_key.py` reads and writes this format; it runs in the ESP-IDF Python environment and needs no OpenSSL.

### Rules that come with a key

- **One key per product, for good.** Without hardware Secure Boot, a device trusts the key in the first signature
  block of the firmware it runs, and a new image has to be signed with that same key. A key therefore cannot be
  changed over the air, and a second (backup) key cannot be added. Changing the key means flashing over the serial
  port. Different products use different keys.
- **Turning signing on** takes one update: the firmware that does not check signatures installs the signed one.
- **Turning signing off** also takes the key: the running firmware still checks, so the unsigned build has to be
  signed once (`espsecure sign-data`, as in [Teams and CI](#teams-and-ci)) before it installs. Or flash it over the
  serial port.
- **Going back to an unsigned build.** After the first signed firmware, the previous firmware (unsigned) fails the
  check:
  - `iap_rollback()` on a confirmed firmware returns `ESP_ERR_OTA_VALIDATE_FAILED`.
  - `iap_rollback()` on an unconfirmed firmware returns `ESP_ERR_OTA_ROLLBACK_FAILED`; with
    `CONFIG_IAP_CONFIRM_ON_TIMEOUT_ROLLBACK` the deadline confirms the firmware instead.
  - A reboot while the firmware is unconfirmed still goes back: that is the bootloader, which does not check
    signatures.
  - For a test build without a recorded release, an unsigned previous release does not count as the floor, so the
    test build's own version is the floor.

### Lost password or lost key

Sooner or later a password is forgotten or a machine is wiped. What can be recovered depends on what is left:

| Kept where | Recoverable |
|---|---|
| The password | Nowhere but your memory or password manager. It cannot be recovered from the encrypted copy: it is not stored, and the copy is AES-256 under a key derived from it (PBKDF2, 600 000 rounds). |
| The plain key | `keys.nosync/signing_key.pem` on every machine that ran `init` or `unlock`, and in that machine's local backups (`.nosync` keeps it out of iCloud, not out of Time Machine or other backups). Readable at any time without the password. |
| The encrypted copy | The repository and every clone of it. |
| The public key | Every signed image, which makes a released image the test of whether a key is the right one. |

Two ways to tell whether a key file is the product's key, neither needing the password:

```
python -m espsecure verify-signature --version 2 --keyfile <key>.pem <released image>.bin
```

exits with 0 when `<key>.pem` signed that image, so it is the key the devices trust. The fingerprint that `init` and
`unlock` print is the first 8 bytes of the SHA-256 of the public key:

```
openssl pkey -in <key>.pem -pubout -outform DER | shasum -a 256 | cut -c1-16
```

Keep the fingerprint next to the password, and keep at least one released image.

**The password is forgotten, the plain key is still on a machine.** Make a new encrypted copy now, before that machine
goes too:

1. Check that the plain key is the product's (above).
2. Delete the old copy: `keys/signing_key.pem.enc`.
3. Run `signing_key.py init`. With a plain key and no copy it encrypts that key under the new password; it does not
   generate a new one.
4. Commit the new copy. The old one stays in the git history, of no use without the old password.

**The plain key is gone, the password is known.** Run `signing_key.py unlock`.

**Both are gone from this machine.**

1. Look for a plain key elsewhere: `keys.nosync/` on other machines that built the product, the signing machine or
   the CI secret store, local backups of those machines.
2. Test each candidate against a released image (above). When one passes, copy it to `keys.nosync/signing_key.pem`
   and handle it as in the first case.
3. Try the passwords you might have used with `unlock`: a wrong one writes nothing, and there is no limit on tries.

**Nothing is found: the key is lost.** Every update through the library is then refused on every device that runs
firmware signed with it, whatever the source. There is no remote fix, and the library offers no path around the
check, as that would be a back door. To go on:

1. Start over on purpose: delete `keys/signing_key.pem.enc` (and `keys.nosync/`), and run `init` for a new key.
2. Flash each device in the field over the serial port with firmware signed with the new key (possible as long as
   hardware Secure Boot is off). No device moves from the old key to the new one over the air.

### Keeping the plain key off cloud sync

`.nosync` is the iCloud Drive convention: a file or folder whose name ends with it is not synced. On other systems
`keys.nosync/` is an ordinary folder, still kept out of git by `*.nosync/`.

| Where the project is | The plain key |
|---|---|
| Not in a synced folder | Stays on the machine. |
| iCloud Drive (macOS) | `keys.nosync/` is not synced. |
| OneDrive, Dropbox, Google Drive and the like | Synced to the account unless excluded: each service has its own way (folder exclusion in its settings, or Dropbox's ignored-file attribute), and names do not help. Simplest is to keep the project outside the synced folder. |

A synced plain key is a copy in the cloud account, readable by whoever gets into that account.

### Teams and CI

- **Everyone shares the key**: hand over the repository and the password. Everyone can then sign firmware that
  shipped devices accept.
- **Sign outside the build**: set `CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=n`. Builds then need no key and produce an
  unsigned image, signed on the machine that holds the key:

  ```
  python -m espsecure sign-data --version 2 --keyfile signing_key.pem --output <project>.bin <project>-unsigned.bin
  ```

  The library's key check does not apply to such builds.
- **A development key and a production key**: development boards are flashed over the serial port with firmware
  signed with the development key; production firmware is signed only with the production key, kept on the signing
  machine. Development builds then never install on production devices. Moving a device from one key to the other
  takes a serial flash.

### Hardware Secure Boot

Secure Boot V2 with flash encryption also stops serial flashing and reading the firmware out of flash. It burns
eFuses, which cannot be undone, and losing every registered key then leaves no way to update the device at all.
The library works the same with it (the keys come from eFuse instead of the running firmware); it is outside what this
section covers. See ESP-IDF's Secure Boot V2 and Flash Encryption guides.

## Updating from a private server

The HTTP source needs only a URL when the server lets anyone download. When it asks for an access token, as a private
GitHub repository does, set the token next to the URL on the update page of the web plug-in, or with `iap token` on
the console. Nothing else has to be configured.

### A private GitHub repository

1. Commit the image (signed, when signing is on) and a manifest to the repository:

   ```json
   {"version": "1.1", "url": "firmware.bin"}
   ```

   `version` is the version the image was built with, and `url` is relative to the manifest.

2. Create a fine-grained token (GitHub: Settings → Developer settings). Under "Repository access" choose "Only select
   repositories" and pick this one (the default covers public repositories only), and under "Permissions" give
   **Contents: Read-only**.

3. On the device's update page, enter the manifest's URL and the token (on the console: `iap check -s <URL>` and
   `iap token <token>`):

   ```
   https://raw.githubusercontent.com/<owner>/<repository>/<branch>/manifest.json
   ```

   To copy it from the browser, open the file on GitHub, press **Raw**, and remove `?token=` and everything after it
   from the address: that is a temporary token of the browser's.

The token reads the whole repository, and whoever has a device can get it out of the flash unless NVS is encrypted.
Keep the images in a repository of their own, without the source code.

GitHub's API URLs (`api.github.com`) do not work as an update URL: they answer with a description of the file instead
of the file. This also rules out the release attachments of a private repository.

### When a check fails

| The page says | What to do |
|---|---|
| HTTP 404, not found, or the token cannot read it | Check the URL, then the token: expired, revoked, or without access to this repository. GitHub answers 404 to all of these. |
| HTTP 401, the token was refused | The token expired or was revoked. |
| HTTP 403 or 429 | The token has no access, or the devices check too often. Devices that share a token may share its limit; an interval of some hours is enough. |
| the token is not sent over plain http | Use an `https://` URL. |
| the token is only sent to the host of the server's URL | The server redirects to another host that also wants a login. Use a URL that host accepts without one. |

The device does not know when the token expires: note the date, and replace the token before it.

### Replacing the token before it expires

Add the new token to the manifest as `auth` while the old one still works:

```json
{"version": "1.1", "url": "firmware.bin", "auth": "<new token>"}
```

Each device stores it at its next check (`CONFIG_IAP_HTTP_TOKEN_ROTATE`, on by default). Revoke the old token once every
device has checked; a device that was off until then needs the new token entered on its page or console.

### When the token leaks

Do not use `auth`: whoever has the old token can read the new one there. Revoke the token, then enter a new one on each
device. GitHub may keep serving files to a revoked token for a few minutes.

### Setting it in production

Write the setting into the NVS partition, in the namespace `iap`:

```
key,type,encoding,value
iap,namespace,,
http_url,data,string,https://raw.githubusercontent.com/<owner>/<repository>/<branch>/manifest.json
http_int,data,u32,21600
http_token,data,string,<token>
```

`http_int` is the time between checks in seconds (0: only on request). Generate the image with ESP-IDF's
`nvs_partition_gen.py`. It replaces the whole partition, so add the product's other settings to the same file.

### Amazon S3, Google Cloud Storage, Azure

Their credentials are not meant to be kept on a device: S3 signs every request, and Google's access tokens last about an
hour. Use signed URLs instead, which carry the permission themselves and need no token on the device. They expire, so
have your own server generate the manifest with a fresh signed URL in `url`. The token is not sent to the storage host.

## Compatibility

- **Developed with**: ESP-IDF v6.1. Other ESP-IDF versions: not yet tested.
- **Tested on hardware**: ESP32-S3 (every source, confirmation and rollback, signed and unsigned images).
- **Build verified only**: ESP32, ESP32-S2, ESP32-C2, ESP32-C3, ESP32-C5, ESP32-C6 and ESP32-C61, each with no
  built-in source, with every source, and with the HTTP source, the file source or the console on its own.
- **Other targets**: not yet tested.

How to build and run the library's host and on-device tests: [test/README.md](test/README.md).

## License

MIT — see [LICENSE](LICENSE).
