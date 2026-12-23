# esp32_iap Examples

Complete pieces of application code for [esp32_iap](README.md). Each one compiles as it stands; the functions
marked "the app's" are placeholders for what a product has.

- [The web plug-in on a plain esp_http_server](#the-web-plug-in-on-a-plain-esp_http_server)
- [A UART transport](#a-uart-transport)
- [Events, progress and a self-test](#events-progress-and-a-self-test)
- [An update server of your own](#an-update-server-of-your-own)

## The web plug-in on a plain esp_http_server

The library checks no logins: the app decides who reaches its routes. Without a web framework that does it, register
each route behind a small guard. Two policies are shown; keep one:

- **The device's own access point only** (`ACCESS_AP_ONLY`): a request that reached the device through its access
  point is served, one from the home network is refused. Whoever has joined the access point, and so knows its
  password, can update; nothing else is needed.
- **The access point, or a password on the home network**: the home network side gets HTTP Basic authentication; the
  browser asks for the user name and password itself.

Either way the guard refuses cross-site requests: without them a web page that a phone on the access point happens to
open could post a firmware to the device in the background.

```c
#include <string.h>
#include <sys/socket.h>
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_netif.h"
#include "mbedtls/base64.h"
#include "esp32_iap.h"

#define ACCESS_AP_ONLY 1
/* Basic authentication, user:password; in a product, from the app's settings. */
#define BASIC_USER_PASS "admin:change-me"

/* Whether the request reached the device through its access point: the address it was sent to. */
static bool from_ap(httpd_req_t* req)
{
    esp_netif_t* ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ip;
    struct sockaddr_storage local;
    socklen_t len = sizeof(local);
    uint32_t addr;

    if (ap == NULL || esp_netif_get_ip_info(ap, &ip) != ESP_OK ||
        getsockname(httpd_req_to_sockfd(req), (struct sockaddr*)&local, &len) != 0)
    {
        return false;
    }
    if (local.ss_family == AF_INET)
    {
        addr = ((struct sockaddr_in*)&local)->sin_addr.s_addr;
    }
#if CONFIG_LWIP_IPV6
    else if (local.ss_family == AF_INET6)
    {
        /* An IPv6 listening socket sees IPv4 clients as ::ffff:a.b.c.d. */
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
        const uint8_t* a6 = ((struct sockaddr_in6*)&local)->sin6_addr.s6_addr;

        if (memcmp(a6, mapped, sizeof(mapped)) != 0)
        {
            return false;
        }
        memcpy(&addr, a6 + 12, sizeof(addr));
    }
#endif
    else
    {
        return false;
    }
    return addr == ip.ip.addr;
}

/* A browser names the page a request comes from in Origin; it has to be this device. */
static bool cross_site(httpd_req_t* req)
{
    char origin[96];
    char host[64];

    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK)
    {
        return false;
    }

    const char* o = strstr(origin, "://");

    return o == NULL || httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK ||
           strcmp(o + 3, host) != 0;
}

#if !ACCESS_AP_ONLY
static bool basic_auth_ok(httpd_req_t* req)
{
    char given[96];
    unsigned char want[64];
    size_t n;

    if (httpd_req_get_hdr_value_str(req, "Authorization", given, sizeof(given)) != ESP_OK ||
        strncmp(given, "Basic ", 6) != 0 ||
        mbedtls_base64_encode(want, sizeof(want), &n, (const unsigned char*)BASIC_USER_PASS,
                              strlen(BASIC_USER_PASS)) != 0)
    {
        return false;
    }
    return strcmp(given + 6, (const char*)want) == 0;
}
#endif

/* In front of every route of the library: user_ctx holds the library's route. */
static esp_err_t guard(httpd_req_t* req)
{
    const httpd_uri_t* route = req->user_ctx;

    if (cross_site(req))
    {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Cross-site request");
    }
#if ACCESS_AP_ONLY
    if (!from_ap(req))
    {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Only on the device's own Wi-Fi");
    }
#else
    if (!from_ap(req) && !basic_auth_ok(req))
    {
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"device\"");
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Login required");
    }
#endif
    /* Some of the library's routes keep their own data in user_ctx. */
    req->user_ctx = route->user_ctx;
    return route->handler(req);
}

esp_err_t update_web_start(httpd_handle_t* server)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    size_t n;
    const httpd_uri_t* routes = iap_web_get_routes(&n);

    cfg.max_uri_handlers = n + 4;   /* the library's routes and the app's own */
    /* An upload in progress holds a socket. lwIP has CONFIG_LWIP_MAX_SOCKETS (10) and the server takes 3 of
       them itself: 5 leaves two for the rest of the app, such as the HTTP source. */
    cfg.max_open_sockets = 5;
    cfg.lru_purge_enable = true;
    ESP_RETURN_ON_ERROR(httpd_start(server, &cfg), "app", "server not started");
    for (size_t i = 0; i < n; i++)
    {
        httpd_uri_t r = routes[i];

        r.handler = guard;
        r.user_ctx = (void*)&routes[i];
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(*server, &r), "app", "%s not registered", r.uri);
    }
    return ESP_OK;
}
```

`iap_web_get_routes()` returns up to 10 routes, depending on the options; the default `max_uri_handlers` of 8 is too
few.
With `CONFIG_IAP_WEB_FALLBACK` the update page is at `http://<device>/iap`.

From a computer on the access point (`192.168.4.1` is ESP-IDF's default address of it); with Basic authentication
from the home network, add `-u admin:change-me` and use the device's address there:

```
curl http://192.168.4.1/api/iap
curl --data-binary @build/<project>.bin http://192.168.4.1/api/iap/upload
curl -X POST -d '' http://192.168.4.1/api/iap/apply
```

With the HTTP source, the update server and its token (the interval in minutes; only the keys given change):

```
curl -H 'Content-Type: application/json' -d '{"http_url": "https://updates.example.com/product/manifest.json", "http_interval": 720, "http_token": "<token>"}' http://192.168.4.1/api/iap
curl -X POST -d '' http://192.168.4.1/api/iap/check
curl -X POST -d '' http://192.168.4.1/api/iap/token_clear
```

Plain HTTP sends a Basic password readable to whoever listens on that network, as any login form over HTTP does. The
access point needs a WPA2 password either way, and signed apps keep out firmware that is not the product's (see
[Signing](README.md#signing)).

## A UART transport

A host sends the image length (4 bytes, little-endian) and then the image in blocks of `BLOCK` bytes. The device
answers `A` when it takes the length and after each block but the last; the result comes as one more `A` (installed)
or `E`, and an `E` at any point ends the transfer. The host waits up to 3 s for each answer: a block that reaches a
new 64 KB block of the partition waits for its erase (about 0.3 s, up to 2 s by the datasheets).

```c
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp32_iap.h"

#define PORT UART_NUM_1
#define BLOCK 1024

static void answer(bool ok)
{
    uart_write_bytes(PORT, ok ? "A" : "E", 1);
}

static void uart_update_task(void* arg)
{
    static uint8_t buf[BLOCK];

    for (;;)
    {
        uint32_t size;

        if (uart_read_bytes(PORT, &size, sizeof(size), portMAX_DELAY) != sizeof(size))
        {
            continue;
        }

        esp_err_t err = iap_begin(size);

        if (err == ESP_OK)
        {
            answer(true);
        }
        for (uint32_t left = size; err == ESP_OK && left > 0;)
        {
            int want = left < BLOCK ? (int)left : BLOCK;

            if (uart_read_bytes(PORT, buf, want, pdMS_TO_TICKS(2000)) != want)
            {
                /* The host went silent: free the session for the other sources at once. */
                iap_abort();
                err = ESP_ERR_TIMEOUT;
                break;
            }
            err = iap_write(buf, want);
            left -= want;
            if (err == ESP_OK && left > 0)
            {
                answer(true);
            }
        }
        if (err == ESP_OK)
        {
            err = iap_end();
        }
        answer(err == ESP_OK);
        uart_flush_input(PORT);
    }
}

void uart_update_start(void)
{
    uart_config_t cfg = {
        .baud_rate = 921600,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    /* Room for a whole block while the task waits on an erase. */
    ESP_ERROR_CHECK(uart_driver_install(PORT, 2 * BLOCK, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(PORT, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(PORT, 17, 18, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    xTaskCreate(uart_update_task, "uart_update", 4096, NULL, 5, NULL);
}
```

- A failed `iap_write()` or `iap_end()` has closed the session already (`IAP_EVENT_END` tells why): no `iap_abort()`
  then.
- The block needs no checksum of its own for the image to be safe: a wrong byte fails the check of the whole image in
  `iap_end()` (and its signature, with signing on). A checksum per block only lets the host send it again instead of
  starting over.
- The task needs no extra stack for the image check: the library runs it in its own task.

## Events, progress and a self-test

```c
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp32_iap.h"

void display_progress(unsigned percent);   /* the app's */
void display_text(const char* text);       /* the app's */
bool self_test(void);                      /* the app's: sensors answer, the network connects ... */

static wifi_ps_type_t s_ps = WIFI_PS_MIN_MODEM;
static volatile bool s_unconfirmed;

static void on_iap(iap_event_t event, const void* param)
{
    switch (event)
    {
        case IAP_EVENT_BEGIN:
            /* Power save slows a download down: off for the update. */
            esp_wifi_get_ps(&s_ps);
            esp_wifi_set_ps(WIFI_PS_NONE);
            break;
        case IAP_EVENT_PROGRESS:
        {
            const iap_progress_t* p = param;

            if (p->size != 0)
            {
                display_progress((unsigned)(p->written * 100 / p->size));
            }
            break;
        }
        case IAP_EVENT_END:
        {
            const iap_result_t* r = param;

            esp_wifi_set_ps(s_ps);
            display_text(r->reason == IAP_INSTALLED ? "Update installed" : iap_describe_reason(r->reason));
            break;
        }
        case IAP_EVENT_UNCONFIRMED:
            /* From iap_init(): the self-test runs after it, in app_main(). */
            s_unconfirmed = true;
            break;
        case IAP_EVENT_CONFIRMED:
            ESP_LOGI("app", "firmware confirmed");
            break;
        case IAP_EVENT_CHECKED:
        {
            const iap_check_t* c = param;

            if (c->err == ESP_OK && c->newer)
            {
                display_text(c->version);   /* with CONFIG_IAP_HTTP_AUTO_INSTALL off: offer iap_http_install() */
            }
            break;
        }
    }
}

void app_main(void)
{
    /* ... nvs_flash_init(), the network ... */
    esp_err_t err = iap_init(on_iap);

    if (err != ESP_OK)
    {
        ESP_LOGE("app", "updates off: %s", esp_err_to_name(err));
        return;
    }
    /* ... the rest of the app ... */

#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    if (s_unconfirmed)
    {
        /* iap_rollback() of unconfirmed firmware reboots into the previous one: it returns only on failure. */
        err = self_test() ? iap_confirm() : iap_rollback();
        if (err != ESP_OK)
        {
            ESP_LOGE("app", "self-test outcome not applied: %s", esp_err_to_name(err));
        }
    }
#endif
}
```

- The callback runs in the task that caused the event and holds up the transfer while it runs: hand longer work
  (redrawing a display over SPI) to a task of the app's.
- The library confirms by itself once the update path works (a page served, a server reached); a self-test that
  fails after that still goes back with `iap_rollback()`, which also works on confirmed firmware.

## An update server of your own

The device trusts the server through a CA of your own, embedded in the firmware. In `main/CMakeLists.txt`:

```cmake
idf_component_register(SRCS "main.c"
                       EMBED_TXTFILES "server_ca.pem"
                       PRIV_REQUIRES esp32_iap)
```

```c
#include "esp_log.h"
#include "esp32_iap.h"

extern const char server_ca_pem[] asm("_binary_server_ca_pem_start");

/* Once the network is up, for example on IP_EVENT_STA_GOT_IP. */
void updates_start(void)
{
    esp_err_t err = iap_http_set_ca(server_ca_pem);

    if (err == ESP_OK)
    {
        err = iap_http_start("https://updates.example.com/product/manifest.json", 12 * 3600);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE("app", "update checks not started: %s", esp_err_to_name(err));
    }
}
```

To publish a release, put the image on the server first and the manifest after it, so that no device reads a
manifest whose image is not there yet:

```sh
idf.py build
VER=$(python -c "import json; print(json.load(open('build/project_description.json'))['project_version'])")
cp build/<project>.bin dist/<project>-$VER.bin
printf '{"version": "%s", "url": "<project>-%s.bin"}\n' "$VER" "$VER" > dist/manifest.json
```

Upload `dist/<project>-$VER.bin`, then `dist/manifest.json`. Keeping each version under its own name leaves the
previous image in place for devices that are still downloading it.
