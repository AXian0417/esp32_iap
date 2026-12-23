// SPDX-License-Identifier: MIT
#ifndef _logic_h_
#define _logic_h_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Values of the image format; core.c asserts them against the IDF definitions. */
#define IMAGE_MAGIC 0xE9
#define IMAGE_DESC_MAGIC 0xABCD5432u
#define IMAGE_NAME_LEN 32
#define IMAGE_SHA_LEN 32

typedef struct
{
    uint32_t major;
    uint32_t minor;
    uint32_t patch;
    bool test;
} image_ver_t;

typedef struct
{
    bool allow_downgrade;
    bool accept_test;
} image_policy_t;

/* What an image header and its app description say; strings are always NUL-terminated. */
typedef struct
{
    uint8_t magic;
    uint32_t desc_magic;
    uint16_t chip_id;
    char project[IMAGE_NAME_LEN + 1];
    char version[IMAGE_NAME_LEN + 1];
    uint8_t elf_sha[IMAGE_SHA_LEN];
} image_info_t;

typedef enum
{
    IMAGE_OK,
    IMAGE_NOT_APP,
    IMAGE_WRONG_CHIP,
    IMAGE_WRONG_PROJECT,
    IMAGE_SAME,
    IMAGE_FAILED_BEFORE,
    IMAGE_BAD_VERSION,
    IMAGE_RUNNING_BAD_VERSION,
    IMAGE_SAME_VERSION,
    IMAGE_OLDER,
    IMAGE_BELOW_FLOOR,
    IMAGE_TEST_REFUSED
} image_verdict_t;

typedef struct
{
    bool open;
    bool checked;
    size_t size;
    size_t limit;
    size_t written;
} image_sess_t;

typedef enum
{
    SESS_OK,
    SESS_BUSY,
    SESS_NOT_OPEN,
    SESS_TOO_LARGE,
    SESS_TRUNCATED
} sess_res_t;

bool iap_parse_version(const char* s, image_ver_t* out);
int iap_compare_version(const image_ver_t* a, const image_ver_t* b);
image_verdict_t iap_judge_version(const char* version, const char* running, const char* floor,
                                  const image_policy_t* pol);
image_verdict_t iap_judge_image(const image_info_t* img, const image_info_t* running,
                                const image_info_t* invalid, uint16_t chip_id, const char* floor,
                                const image_policy_t* pol);

sess_res_t iap_open_session(image_sess_t* s, size_t size, size_t limit);
sess_res_t iap_count_session_write(image_sess_t* s, size_t len);
bool iap_is_session_head_ready(const image_sess_t* s, size_t head_len);
void iap_mark_session_checked(image_sess_t* s);
sess_res_t iap_close_session(image_sess_t* s);
sess_res_t iap_cancel_session(image_sess_t* s);

typedef enum
{
    FETCH_IMAGE,
    FETCH_MANIFEST,
    FETCH_UNKNOWN
} fetch_kind_t;

typedef enum
{
    URL_OK,
    URL_BAD,
    URL_PLAIN,
    URL_TOO_LONG
} url_res_t;

typedef enum
{
    FETCH_NONE,
    FETCH_REPORT,
    FETCH_INSTALL,
    FETCH_SKIP,
    FETCH_WAITING
} fetch_action_t;

fetch_kind_t iap_classify_fetch(const uint8_t* data, size_t len);
url_res_t iap_check_url(const char* url, bool allow_plain);
url_res_t iap_resolve_url(const char* base, const char* ref, char* out, size_t size);
bool iap_is_same_origin(const char* url, const char* origin);
bool iap_is_json_bounded(const char* text, int max_depth, int max_items);
fetch_action_t iap_decide_fetch(bool newer, bool install, bool periodic, const char* version, const char* url,
                                const char* refused_version, const char* refused_url, const char* waiting_version);

#endif
