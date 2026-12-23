// SPDX-License-Identifier: MIT
/**
 * @file console.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief The iap console command: runs the update sources and the session by hand.
 * @details Registered by iap_init() with CONFIG_IAP_CONSOLE. The subcommands follow the Kconfig selection:
 *          check, server and token with the HTTP source, install with the HTTP or the file source, and
 *          status, apply, abort and rollback always, and confirm when the bootloader's rollback is on.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include "priv.h"

#ifdef CONFIG_IAP_CONSOLE

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "argtable3/argtable3.h"
#include "esp_console.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "linenoise/linenoise.h"

/*
 * The "iap" console command. "iap <sub> ..." runs one subcommand; "iap" alone opens an iap> prompt
 * until "exit". Checks, downloads and installs run in the library task: a command that starts one
 * returns at once, and the log and "iap status" tell the outcome.
 */

#define TAG IAP_TAG "[console]"
#define SHELL_ARGS 8

#if CONFIG_IAP_HTTP && CONFIG_IAP_FS
#define INSTALL_SYNTAX "url|/path"
#define INSTALL_HELP "the update server, a URL (once; -s keeps it as the server) or a file"
#define INSTALL_SOURCES "an http(s):// URL or a file path that starts with /"
#elif CONFIG_IAP_HTTP
#define INSTALL_SYNTAX "url"
#define INSTALL_HELP "the update server or a URL (once; -s keeps it as the server)"
#define INSTALL_SOURCES "an http(s):// URL"
#else
#define INSTALL_SYNTAX "/path"
#define INSTALL_HELP "a file"
#define INSTALL_SOURCES "a file path that starts with /"
#endif

typedef struct
{
    const char* name;
    const char* help;
    void** argtable;
    int (*func)(int argc, char** argv);
} sub_t;

static int fail(const char* what, esp_err_t err)
{
    printf("%s: %s\n", what, esp_err_to_name(err));
    return 1;
}

#if CONFIG_IAP_HTTP || CONFIG_IAP_FS
static bool parse(void** table, struct arg_end* end, int argc, char** argv)
{
    if (arg_parse(argc, argv, table) != 0)
    {
        arg_print_errors(stdout, end, argv[0]);
        return false;
    }
    return true;
}
#endif

#if CONFIG_IAP_HTTP
static struct
{
    struct arg_lit* save;
    struct arg_str* url;
    struct arg_end* end;
} s_check_args;

static struct
{
    struct arg_int* minutes;
    struct arg_lit* clear;
    struct arg_end* end;
} s_server_args;

static struct
{
    struct arg_str* value;
    struct arg_end* end;
} s_token_args;

static bool is_url(const char* s)
{
    return strncasecmp(s, "http://", 7) == 0 || strncasecmp(s, "https://", 8) == 0;
}

static void print_server(void)
{
    iap_http_status_t hs;
    char result[IAP_HTTP_RESULT_MAX];
    char* url = iap_http_copy_url();

    iap_http_get_status(&hs);
    iap_http_describe_result(&hs, result, sizeof(result));
    printf("Update server: %s\n", url != NULL && url[0] != '\0' ? url : "none");
    if (hs.interval_s > 0)
    {
        printf("  Checks: every %u min\n", hs.interval_s / 60);
    }
    else
    {
        printf("  Checks: on request only\n");
    }
    printf("  Token: %s\n", iap_http_has_token() ? "set" : "not set");
    printf("  Last check: %s\n", result[0] != '\0' ? result : "none yet");
    free(url);
}

/**
 * @brief "check" and the URL half of "install": fetch from url (NULL: the server set).
 */
static int fetch(const char* url, bool save, bool install)
{
    char* own = url == NULL ? iap_http_copy_url() : NULL;
    const char* from = url != NULL ? url : own;
    esp_err_t err = ESP_OK;

    if (save && (url == NULL || !is_url(url)))
    {
        free(own);
        printf("-s needs a URL\n");
        return 1;
    }
    if (from == NULL || from[0] == '\0')
    {
        free(own);
        printf("No update server set: give a URL, with -s to keep it\n");
        return 1;
    }
    if (save)
    {
        iap_http_status_t hs;

        iap_http_get_status(&hs);
        err = iap_http_save(url, hs.interval_s);
    }
    if (err == ESP_OK)
    {
        err = iap_http_once(from, install);
    }
    if (err == ESP_OK)
    {
        printf("Checking %s: the log and \"iap status\" tell the result\n", from);
    }
    free(own);
    return err == ESP_OK ? 0 : fail("URL", err);
}

static int cmd_check(int argc, char** argv)
{
    if (!parse((void**)&s_check_args, s_check_args.end, argc, argv))
    {
        return 1;
    }

    const char* url = s_check_args.url->count ? s_check_args.url->sval[0] : NULL;

    if (url != NULL && !is_url(url))
    {
        printf("check takes an http(s):// URL; a file is checked when it is installed\n");
        return 1;
    }
    return fetch(url, s_check_args.save->count > 0, false);
}

static int cmd_server(int argc, char** argv)
{
    if (!parse((void**)&s_server_args, s_server_args.end, argc, argv))
    {
        return 1;
    }

    bool set = s_server_args.minutes->count > 0;
    bool clear = s_server_args.clear->count > 0;
    esp_err_t err = ESP_OK;

    if (set && clear)
    {
        printf("-t or -c, not both\n");
        return 1;
    }
    if (clear)
    {
        err = iap_http_save(NULL, 0);
    }
    else if (set)
    {
        int min = s_server_args.minutes->ival[0];
        char* url = iap_http_copy_url();

        if (url == NULL || url[0] == '\0')
        {
            free(url);
            printf("No update server set\n");
            return 1;
        }
        err = min < 0 || min > INT_MAX / 60 ? ESP_ERR_INVALID_ARG : iap_http_save(url, (unsigned)min * 60);
        free(url);
    }
    if (err != ESP_OK)
    {
        return fail("server (0-" STR(IAP_HTTP_INTERVAL_MAX_MIN) " minutes, 0: on request only)", err);
    }
    print_server();
    return 0;
}

static int cmd_token(int argc, char** argv)
{
    if (!parse((void**)&s_token_args, s_token_args.end, argc, argv))
    {
        return 1;
    }
    if (s_token_args.value->count)
    {
        const char* v = s_token_args.value->sval[0];
        esp_err_t err = iap_http_set_token(strcmp(v, "clear") == 0 ? NULL : v);

        if (err != ESP_OK)
        {
            return fail("token", err);
        }
    }
    printf("Token: %s\n", iap_http_has_token() ? "set" : "not set");
    return 0;
}
#endif

#if CONFIG_IAP_HTTP || CONFIG_IAP_FS
static struct
{
#if CONFIG_IAP_HTTP
    struct arg_lit* save;
#endif
    struct arg_str* source;
    struct arg_end* end;
} s_install_args;

/**
 * @brief Install from a URL, from a file, or (no argument) from the server set; only a newer image.
 */
static int cmd_install(int argc, char** argv)
{
    if (!parse((void**)&s_install_args, s_install_args.end, argc, argv))
    {
        return 1;
    }

    const char* source = s_install_args.source->count ? s_install_args.source->sval[0] : NULL;

#if CONFIG_IAP_HTTP
    bool save = s_install_args.save->count > 0;

    if (source == NULL || is_url(source) || save)
    {
        return fetch(source, save, true);
    }
#endif
#if CONFIG_IAP_FS
    if (source != NULL && source[0] == '/')
    {
        esp_err_t err = iap_fs_install(source);

        if (err != ESP_OK)
        {
            return fail(source, err);
        }
        printf("Installing %s: the log and \"iap status\" tell the result\n", source);
        return 0;
    }
#endif
    printf("install takes %s\n", INSTALL_SOURCES);
    return 1;
}
#endif

/**
 * @brief What a partition is for now. The version of one that is not in use says nothing about its
 *        image: a download cut off leaves a readable head.
 */
static const char* role(const esp_partition_t* p, const iap_status_t* st)
{
    if (p == esp_ota_get_running_partition())
    {
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
        esp_ota_img_states_t state;

        if (esp_ota_get_state_partition(p, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY)
        {
            return ", running, unconfirmed: a reboot goes back unless it is confirmed";
        }
#endif
        return ", running";
    }
    if (st->open && p == iap_get_next_partition())
    {
        return ", being written";
    }
    return st->pending && p == esp_ota_get_boot_partition() ? ", runs after a reboot" : ", not in use";
}

static int cmd_status(int argc, char** argv)
{
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
    iap_status_t st;

    iap_get_status(&st);
    for (; it != NULL; it = esp_partition_next(it))
    {
        const esp_partition_t* p = esp_partition_get(it);
        esp_app_desc_t d;

        if (esp_ota_get_partition_description(p, &d) != ESP_OK)
        {
            printf("%s: empty\n", p->label);
            continue;
        }
        printf("%s: %s, built %s %s, %02x%02x%02x%02x%s\n", p->label, d.version, d.date, d.time, d.app_elf_sha256[0],
               d.app_elf_sha256[1], d.app_elf_sha256[2], d.app_elf_sha256[3], role(p, &st));
    }
    if (st.open)
    {
        printf("Update running: %u of %u bytes\n", (unsigned)st.written, (unsigned)st.size);
    }
    printf("Last update: %s\n", st.last.reason == IAP_NONE ? "none since boot" : iap_describe_reason(st.last.reason));
#if CONFIG_IAP_HTTP
    print_server();
#endif
    return 0;
}

static int cmd_apply(int argc, char** argv)
{
    esp_err_t err = iap_apply();

    if (err != ESP_OK)
    {
        printf("%s\n", err == ESP_ERR_NOT_FOUND ? "No update waits for a reboot" : "An update is running");
        return 1;
    }
    printf("Rebooting into the update\n");
    return 0;
}

static int cmd_abort(int argc, char** argv)
{
    if (iap_abort() != ESP_OK)
    {
        printf("No update is running\n");
        return 1;
    }
    return 0;
}

#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
static int cmd_confirm(int argc, char** argv)
{
    esp_err_t err = iap_confirm();

    if (err != ESP_OK)
    {
        return fail("confirm", err);
    }
    printf("This firmware is confirmed\n");
    return 0;
}
#endif

static int cmd_rollback(int argc, char** argv)
{
    esp_err_t err = iap_rollback();

    if (err != ESP_OK)
    {
        return fail("rollback", err);
    }
#ifdef CONFIG_IAP_AUTO_REBOOT
    printf("Rolled back: rebooting into the previous firmware\n");
#else
    printf("Rolled back: \"iap apply\" reboots into the previous firmware\n");
#endif
    return 0;
}

static const sub_t s_subs[] = {
    { "status", "The firmware in each partition, the update in progress or waiting, the update server", NULL,
      cmd_status },
#if CONFIG_IAP_HTTP
    { "check", "Look for a newer version on the update server, or at a URL (once; -s keeps it as the server)",
      (void**)&s_check_args, cmd_check },
#endif
#if CONFIG_IAP_HTTP || CONFIG_IAP_FS
    { "install", "Install a newer version from " INSTALL_HELP, (void**)&s_install_args, cmd_install },
#endif
    { "apply", "Reboot into the update that waits for a reboot", NULL, cmd_apply },
    { "abort", "Stop the update in progress", NULL, cmd_abort },
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    { "confirm", "Keep this firmware: no rollback at the next reboot", NULL, cmd_confirm },
#endif
    { "rollback", "Go back to the previous firmware", NULL, cmd_rollback },
#if CONFIG_IAP_HTTP
    { "server", "Show the update server; -t sets the minutes between checks (0: on request), -c goes back to the app's",
      (void**)&s_server_args, cmd_server },
    { "token", "Show whether an access token is set, set one, or remove it with \"clear\"", (void**)&s_token_args,
      cmd_token },
#endif
};

static void print_help(void)
{
    printf("iap <command> [args]   or   iap   (iap> prompt, \"exit\" to leave)\n");
    for (size_t i = 0; i < sizeof(s_subs) / sizeof(s_subs[0]); i++)
    {
        printf("  %s", s_subs[i].name);
        if (s_subs[i].argtable != NULL)
        {
            arg_print_syntax(stdout, s_subs[i].argtable, "");
        }
        printf("\n      %s\n", s_subs[i].help);
    }
}

static int dispatch(int argc, char** argv)
{
    if (strcmp(argv[0], "help") == 0 || strcmp(argv[0], "?") == 0)
    {
        print_help();
        return 0;
    }
    for (size_t i = 0; i < sizeof(s_subs) / sizeof(s_subs[0]); i++)
    {
        if (strcmp(argv[0], s_subs[i].name) == 0)
        {
            return s_subs[i].func(argc, argv);
        }
    }
    printf("Unknown command: %s (\"help\" lists them)\n", argv[0]);
    return 1;
}

static void shell(void)
{
    printf("Firmware update console, \"help\" lists the commands, \"exit\" leaves.\n");
    for (;;)
    {
        char* line = linenoise("iap> ");

        if (line == NULL)
        {
            break;
        }

        /* Before the split, which cuts the line into words. */
        if (line[0] != '\0')
        {
            linenoiseHistoryAdd(line);
        }

        char* argv[SHELL_ARGS];
        int argc = (int)esp_console_split_argv(line, argv, SHELL_ARGS);
        bool leave = argc > 0 && (strcmp(argv[0], "exit") == 0 || strcmp(argv[0], "quit") == 0);

        if (argc > 0 && !leave)
        {
            dispatch(argc, argv);
        }
        linenoiseFree(line);
        if (leave)
        {
            break;
        }
    }
}

static int cmd_iap(int argc, char** argv)
{
    if (argc < 2)
    {
        shell();
        return 0;
    }
    return dispatch(argc - 1, argv + 1);
}

#if CONFIG_IAP_HTTP || CONFIG_IAP_FS
#define ARGS(a) {(void**)&(a), sizeof(a) / sizeof(void*)}

/**
 * @brief Allocate the argument tables, once; when one allocation fails all are freed, so that a
 *        later iap_init() starts over.
 */
static esp_err_t make_args(void)
{
    static const struct
    {
        void** table;
        size_t n;
    } tables[] = {
#if CONFIG_IAP_HTTP
        ARGS(s_check_args),
        ARGS(s_server_args),
        ARGS(s_token_args),
#endif
        ARGS(s_install_args),
    };
    bool missing = false;

    if (s_install_args.end != NULL)
    {
        return ESP_OK;
    }
#if CONFIG_IAP_HTTP
    s_check_args.save = arg_lit0("s", NULL, "keep the URL as the update server");
    s_check_args.url = arg_str0(NULL, NULL, "url", "instead of the update server");
    s_check_args.end = arg_end(2);
    s_server_args.minutes = arg_int0("t", NULL, "<min>", "minutes between checks, 0: on request");
    s_server_args.clear = arg_lit0("c", NULL, "back to the app's server");
    s_server_args.end = arg_end(2);
    s_token_args.value = arg_str0(NULL, NULL, "token|clear", "access token");
    s_token_args.end = arg_end(1);
    s_install_args.save = arg_lit0("s", NULL, "keep the URL as the update server");
#endif
    s_install_args.source = arg_str0(NULL, NULL, INSTALL_SYNTAX, "where the image is");
    s_install_args.end = arg_end(2);
    for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); i++)
    {
        missing |= arg_nullcheck(tables[i].table) != 0;
    }
    if (missing)
    {
        for (size_t i = 0; i < sizeof(tables) / sizeof(tables[0]); i++)
        {
            arg_freetable(tables[i].table, tables[i].n);
            memset(tables[i].table, 0, tables[i].n * sizeof(void*));
        }
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
#endif

/**
 * @brief Register the iap command (before or after esp_console_init(), either works).
 *
 * @return ESP_ERR_NO_MEM, or another esp_console_cmd_register() error.
 */
esp_err_t iap_console_init(void)
{
    const esp_console_cmd_t cmd = {
        .command = "iap",
        .help = "Firmware update; \"iap help\" lists the commands, \"iap\" alone opens an iap> prompt",
        .func = cmd_iap,
    };
    esp_err_t err = ESP_OK;

#if CONFIG_IAP_HTTP || CONFIG_IAP_FS
    err = make_args();
#endif
    if (err == ESP_OK)
    {
        err = esp_console_cmd_register(&cmd);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "iap command not registered: %s", esp_err_to_name(err));
    }
    return err;
}

#endif
