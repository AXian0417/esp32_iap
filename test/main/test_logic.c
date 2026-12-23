// SPDX-License-Identifier: MIT
/**
 * @file test_logic.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief Host unit tests of logic.c.
 * @details Built for the host (ESP-IDF linux target) and run with Unity: version grammar and order, image
 *          verdicts, session accounting, URL checks and resolution, and fetch decisions.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include <stdlib.h>
#include <string.h>
#include "unity.h"
#include "logic.h"

#define CHIP 9
#define PART_SIZE 0x200000
#define HEAD_LEN 288

static const image_policy_t STRICT = {.allow_downgrade = false, .accept_test = true};
static const image_policy_t DOWN = {.allow_downgrade = true, .accept_test = true};
static const image_policy_t NOTEST = {.allow_downgrade = false, .accept_test = false};

static image_info_t make(const char* project, const char* version, uint8_t sha)
{
    image_info_t i;

    memset(&i, 0, sizeof(i));
    i.magic = IMAGE_MAGIC;
    i.desc_magic = IMAGE_DESC_MAGIC;
    i.chip_id = CHIP;
    strncpy(i.project, project, IMAGE_NAME_LEN);
    strncpy(i.version, version, IMAGE_NAME_LEN);
    memset(i.elf_sha, sha, IMAGE_SHA_LEN);
    return i;
}

static void expect_ver(const char* s, uint32_t major, uint32_t minor, uint32_t patch)
{
    image_ver_t v;

    TEST_ASSERT_TRUE_MESSAGE(iap_parse_version(s, &v), s);
    TEST_ASSERT_EQUAL_UINT32(major, v.major);
    TEST_ASSERT_EQUAL_UINT32(minor, v.minor);
    TEST_ASSERT_EQUAL_UINT32(patch, v.patch);
}

TEST_CASE("version: accepted forms", "[ver]")
{
    expect_ver("1", 1, 0, 0);
    expect_ver("1.0", 1, 0, 0);
    expect_ver("1.2.3", 1, 2, 3);
    expect_ver("v1.2.3", 1, 2, 3);
    expect_ver("V2", 2, 0, 0);
    expect_ver("0.0.0", 0, 0, 0);
    expect_ver("01.002", 1, 2, 0);
    expect_ver("v1.2-3-gabc123", 1, 2, 0);
    expect_ver("v1.2.0-3-gabc123-dirty", 1, 2, 0);
    expect_ver("1.2.0-rc1", 1, 2, 0);
    expect_ver("1.2.3+build.7", 1, 2, 3);
    expect_ver("999999999.0", 999999999, 0, 0);
}

TEST_CASE("version: t marks a test build", "[ver]")
{
    image_ver_t v;

    TEST_ASSERT_TRUE(iap_parse_version("t1.3", &v));
    TEST_ASSERT_TRUE(v.test);
    TEST_ASSERT_EQUAL_UINT32(1, v.major);
    TEST_ASSERT_EQUAL_UINT32(3, v.minor);
    TEST_ASSERT_TRUE(iap_parse_version("T2.0.1-2-gabc", &v));
    TEST_ASSERT_TRUE(v.test);
    TEST_ASSERT_TRUE(iap_parse_version("v1.3", &v));
    TEST_ASSERT_FALSE(v.test);
    TEST_ASSERT_TRUE(iap_parse_version("1.3", &v));
    TEST_ASSERT_FALSE(v.test);

    const char* bad[] = {"t", "tt1", "vt1", "tv1", "t.1", "T-1", "test1"};

    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        TEST_ASSERT_FALSE_MESSAGE(iap_parse_version(bad[i], &v), bad[i]);
    }
}

TEST_CASE("test builds while a release runs", "[ver]")
{
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("t1.3", "v1.2", NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("t1.2", "1.2", NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OLDER, iap_judge_version("t1.1", "1.2", NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("t1.1", "1.2", NULL, &DOWN));
    TEST_ASSERT_EQUAL(IMAGE_TEST_REFUSED, iap_judge_version("t1.3", "1.2", NULL, &NOTEST));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("1.3", "1.2", NULL, &NOTEST));
    /* The floor only applies while a test build runs. */
    TEST_ASSERT_EQUAL(IMAGE_OLDER, iap_judge_version("1.1", "1.2", "1.0", &STRICT));
}

TEST_CASE("test builds go anywhere at or above the last release", "[ver]")
{
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("v1.2", "t1.3", "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("t1.2.5", "t1.3", "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("t1.2", "t1.3", "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("1.3", "t1.3", "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("2.0", "t1.3", "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_SAME_VERSION, iap_judge_version("t1.3", "t1.3", "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_BELOW_FLOOR, iap_judge_version("v1.0", "t1.3", "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_BELOW_FLOOR, iap_judge_version("t1.1", "t1.3", "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("v1.0", "t1.3", "1.2", &DOWN));
}

TEST_CASE("without a known floor a test build is its own floor", "[ver]")
{
    TEST_ASSERT_EQUAL(IMAGE_BELOW_FLOOR, iap_judge_version("1.2", "t1.3", NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_BELOW_FLOOR, iap_judge_version("1.2", "t1.3", "garbage", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("1.3", "t1.3", NULL, &STRICT));
}

TEST_CASE("a test build is not a stepping stone to an older release", "[ver]")
{
    /* Release 1.2 takes the high test build... */
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("t9.9", "1.2", NULL, &STRICT));
    /* ...which, remembering 1.2, refuses to go below it. */
    TEST_ASSERT_EQUAL(IMAGE_BELOW_FLOOR, iap_judge_version("1.0", "t9.9", "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("1.2", "t9.9", "1.2", &STRICT));
}

TEST_CASE("image: test policy reaches the image check", "[image]")
{
    image_info_t run = make("p", "t1.3", 0x11);
    image_info_t back = make("p", "1.2", 0x22);
    image_info_t old = make("p", "1.0", 0x22);
    image_info_t test = make("p", "t1.4", 0x22);

    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_image(&back, &run, NULL, CHIP, "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_BELOW_FLOOR, iap_judge_image(&old, &run, NULL, CHIP, "1.2", &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_TEST_REFUSED, iap_judge_image(&test, &run, NULL, CHIP, "1.2", &NOTEST));
}

TEST_CASE("version: rejected forms", "[ver]")
{
    const char* bad[] = {
        "", "v", "V.1", "a0d3fa7", "abc", "1.", "1.2.3.", "1.2.3.4", "1..2", ".1",
        "1.2rc", "1.2 ", " 1.2", "1,2", "vv1", "1234567890", "1.1234567890", "-1", "+1"
    };
    image_ver_t v;

    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        TEST_ASSERT_FALSE_MESSAGE(iap_parse_version(bad[i], &v), bad[i]);
    }
    TEST_ASSERT_FALSE(iap_parse_version(NULL, &v));
    TEST_ASSERT_FALSE(iap_parse_version("1.0", NULL));
}

TEST_CASE("version: comparison", "[ver]")
{
    image_ver_t a;
    image_ver_t b;

    iap_parse_version("1.2.3", &a);
    iap_parse_version("1.2.3", &b);
    TEST_ASSERT_EQUAL(0, iap_compare_version(&a, &b));
    iap_parse_version("1.2.4", &b);
    TEST_ASSERT_LESS_THAN(0, iap_compare_version(&a, &b));
    TEST_ASSERT_GREATER_THAN(0, iap_compare_version(&b, &a));
    iap_parse_version("1.10", &b);
    TEST_ASSERT_LESS_THAN(0, iap_compare_version(&a, &b));
    iap_parse_version("2", &b);
    TEST_ASSERT_LESS_THAN(0, iap_compare_version(&a, &b));
    iap_parse_version("1.2.3-rc1", &b);
    TEST_ASSERT_EQUAL(0, iap_compare_version(&a, &b));
}

TEST_CASE("version check before a download", "[ver]")
{
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("1.1", "1.0", NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_SAME_VERSION, iap_judge_version("1.0", "1.0", NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_SAME_VERSION, iap_judge_version("v1.0.0", "1", NULL, &DOWN));
    TEST_ASSERT_EQUAL(IMAGE_OLDER, iap_judge_version("0.9", "1.0", NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_version("0.9", "1.0", NULL, &DOWN));
    TEST_ASSERT_EQUAL(IMAGE_BAD_VERSION, iap_judge_version("a0d3fa7", "1.0", NULL, &DOWN));
    TEST_ASSERT_EQUAL(IMAGE_RUNNING_BAD_VERSION, iap_judge_version("1.0", "a0d3fa7", NULL, &DOWN));
}

TEST_CASE("image: identity and target", "[image]")
{
    image_info_t run = make("T_Dongle_S3", "1.0", 0x11);
    image_info_t img = make("T_Dongle_S3", "1.0", 0x22);

    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_image(&img, &run, NULL, CHIP, NULL, &STRICT));

    img.magic = 0x7F;
    TEST_ASSERT_EQUAL(IMAGE_NOT_APP, iap_judge_image(&img, &run, NULL, CHIP, NULL, &STRICT));
    img.magic = IMAGE_MAGIC;
    img.desc_magic = 0;
    TEST_ASSERT_EQUAL(IMAGE_NOT_APP, iap_judge_image(&img, &run, NULL, CHIP, NULL, &STRICT));
    img.desc_magic = IMAGE_DESC_MAGIC;

    TEST_ASSERT_EQUAL(IMAGE_WRONG_CHIP, iap_judge_image(&img, &run, NULL, CHIP + 1, NULL, &STRICT));

    image_info_t other = make("T_Dongle_S2", "9.0", 0x22);
    TEST_ASSERT_EQUAL(IMAGE_WRONG_PROJECT, iap_judge_image(&other, &run, NULL, CHIP, NULL, &STRICT));

    image_info_t same = make("T_Dongle_S3", "1.0", 0x11);
    TEST_ASSERT_EQUAL(IMAGE_SAME, iap_judge_image(&same, &run, NULL, CHIP, NULL, &DOWN));
}

TEST_CASE("image: a full-length project name compares by all 32 characters", "[image]")
{
    const char* name = "abcdefghijklmnopqrstuvwxyz012345";
    image_info_t run = make(name, "1.0", 0x11);
    image_info_t img = make(name, "1.0", 0x22);

    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_image(&img, &run, NULL, CHIP, NULL, &STRICT));
    img.project[31] = '6';
    TEST_ASSERT_EQUAL(IMAGE_WRONG_PROJECT, iap_judge_image(&img, &run, NULL, CHIP, NULL, &STRICT));
}

TEST_CASE("image: the build that failed is refused, a fixed build of its version is not", "[image]")
{
    image_info_t run = make("p", "1.0", 0x11);
    image_info_t bad = make("p", "1.1", 0x33);
    image_info_t fixed = make("p", "1.1", 0x44);

    TEST_ASSERT_EQUAL(IMAGE_FAILED_BEFORE, iap_judge_image(&bad, &run, &bad, CHIP, NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_image(&fixed, &run, &bad, CHIP, NULL, &STRICT));
}

TEST_CASE("image: version policy", "[image]")
{
    image_info_t run = make("p", "1.2.0", 0x11);
    image_info_t older = make("p", "1.1.9", 0x22);
    image_info_t newer = make("p", "1.2.1", 0x22);
    image_info_t rc = make("p", "1.2.0-rc1", 0x22);
    image_info_t hash = make("p", "a0d3fa7", 0x22);

    TEST_ASSERT_EQUAL(IMAGE_OLDER, iap_judge_image(&older, &run, NULL, CHIP, NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_image(&older, &run, NULL, CHIP, NULL, &DOWN));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_image(&newer, &run, NULL, CHIP, NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_OK, iap_judge_image(&rc, &run, NULL, CHIP, NULL, &STRICT));
    TEST_ASSERT_EQUAL(IMAGE_BAD_VERSION, iap_judge_image(&hash, &run, NULL, CHIP, NULL, &DOWN));

    image_info_t run_hash = make("p", "a0d3fa7", 0x11);
    TEST_ASSERT_EQUAL(IMAGE_RUNNING_BAD_VERSION, iap_judge_image(&newer, &run_hash, NULL, CHIP, NULL, &DOWN));
}

TEST_CASE("session: begin", "[sess]")
{
    image_sess_t s = {0};

    TEST_ASSERT_EQUAL(SESS_TOO_LARGE, iap_open_session(&s, PART_SIZE + 1, PART_SIZE));
    TEST_ASSERT_FALSE(s.open);
    TEST_ASSERT_EQUAL(SESS_OK, iap_open_session(&s, PART_SIZE, PART_SIZE));
    TEST_ASSERT_EQUAL(SESS_BUSY, iap_open_session(&s, 0, PART_SIZE));
    TEST_ASSERT_TRUE(s.open);
    TEST_ASSERT_EQUAL(PART_SIZE, s.size);
}

TEST_CASE("session: calls without a session", "[sess]")
{
    image_sess_t s = {0};

    TEST_ASSERT_EQUAL(SESS_NOT_OPEN, iap_count_session_write(&s, 1));
    TEST_ASSERT_EQUAL(SESS_NOT_OPEN, iap_close_session(&s));
    TEST_ASSERT_EQUAL(SESS_NOT_OPEN, iap_cancel_session(&s));
    TEST_ASSERT_FALSE(iap_is_session_head_ready(&s, 0));
}

TEST_CASE("session: header becomes ready once, at its length", "[sess]")
{
    image_sess_t s = {0};

    iap_open_session(&s, 0, PART_SIZE);
    TEST_ASSERT_FALSE(iap_is_session_head_ready(&s, HEAD_LEN));
    iap_count_session_write(&s, HEAD_LEN - 1);
    TEST_ASSERT_FALSE(iap_is_session_head_ready(&s, HEAD_LEN));
    iap_count_session_write(&s, 1);
    TEST_ASSERT_TRUE(iap_is_session_head_ready(&s, HEAD_LEN));
    iap_mark_session_checked(&s);
    TEST_ASSERT_FALSE(iap_is_session_head_ready(&s, HEAD_LEN));
    iap_count_session_write(&s, 4096);
    TEST_ASSERT_FALSE(iap_is_session_head_ready(&s, HEAD_LEN));
}

TEST_CASE("session: declared size bounds the writes and the end", "[sess]")
{
    image_sess_t s = {0};

    iap_open_session(&s, 1000, PART_SIZE);
    TEST_ASSERT_EQUAL(SESS_OK, iap_count_session_write(&s, 600));
    TEST_ASSERT_EQUAL(SESS_TOO_LARGE, iap_count_session_write(&s, 401));
    TEST_ASSERT_TRUE(s.open);
    TEST_ASSERT_EQUAL(600, s.written);
    iap_mark_session_checked(&s);
    TEST_ASSERT_EQUAL(SESS_TRUNCATED, iap_close_session(&s));
    TEST_ASSERT_FALSE(s.open);

    iap_open_session(&s, 1000, PART_SIZE);
    iap_count_session_write(&s, 1000);
    iap_mark_session_checked(&s);
    TEST_ASSERT_EQUAL(SESS_OK, iap_close_session(&s));
    TEST_ASSERT_FALSE(s.open);
}

TEST_CASE("session: unknown size is bounded by the partition", "[sess]")
{
    image_sess_t s = {0};

    iap_open_session(&s, 0, PART_SIZE);
    TEST_ASSERT_EQUAL(SESS_OK, iap_count_session_write(&s, PART_SIZE));
    TEST_ASSERT_EQUAL(SESS_TOO_LARGE, iap_count_session_write(&s, 1));
    iap_mark_session_checked(&s);
    TEST_ASSERT_EQUAL(SESS_OK, iap_close_session(&s));
}

TEST_CASE("session: a length that would wrap the counter is refused", "[sess]")
{
    image_sess_t s = {0};

    iap_open_session(&s, 0, PART_SIZE);
    iap_count_session_write(&s, 10);
    TEST_ASSERT_EQUAL(SESS_TOO_LARGE, iap_count_session_write(&s, SIZE_MAX - 5));
    TEST_ASSERT_EQUAL(10, s.written);
}

TEST_CASE("session: ending before the header was judged is truncated, and closes", "[sess]")
{
    image_sess_t s = {0};

    iap_open_session(&s, 0, PART_SIZE);
    iap_count_session_write(&s, 100);
    TEST_ASSERT_EQUAL(SESS_TRUNCATED, iap_close_session(&s));
    TEST_ASSERT_FALSE(s.open);

    iap_open_session(&s, 0, PART_SIZE);
    TEST_ASSERT_EQUAL(SESS_TRUNCATED, iap_close_session(&s));
}

TEST_CASE("session: abort closes, and a new session starts clean", "[sess]")
{
    image_sess_t s = {0};

    iap_open_session(&s, 5000, PART_SIZE);
    iap_count_session_write(&s, 4000);
    iap_mark_session_checked(&s);
    TEST_ASSERT_EQUAL(SESS_OK, iap_cancel_session(&s));
    TEST_ASSERT_FALSE(s.open);
    TEST_ASSERT_EQUAL(SESS_OK, iap_open_session(&s, 0, PART_SIZE));
    TEST_ASSERT_EQUAL(0, s.written);
    TEST_ASSERT_FALSE(s.checked);
    TEST_ASSERT_EQUAL(0, s.size);
}

TEST_CASE("fetch: kind from the first bytes", "[fetch]")
{
    const uint8_t img[] = {0xE9, 0x03, 0x02};
    const uint8_t bom[] = {0xEF, 0xBB, 0xBF, ' ', '{', '"'};

    TEST_ASSERT_EQUAL(FETCH_IMAGE, iap_classify_fetch(img, sizeof(img)));
    TEST_ASSERT_EQUAL(FETCH_MANIFEST, iap_classify_fetch((const uint8_t*)"{\"version\":\"1\"}", 15));
    TEST_ASSERT_EQUAL(FETCH_MANIFEST, iap_classify_fetch((const uint8_t*)" \r\n\t{", 5));
    TEST_ASSERT_EQUAL(FETCH_MANIFEST, iap_classify_fetch(bom, sizeof(bom)));
    TEST_ASSERT_EQUAL(FETCH_UNKNOWN, iap_classify_fetch((const uint8_t*)"<html>", 6));
    TEST_ASSERT_EQUAL(FETCH_UNKNOWN, iap_classify_fetch((const uint8_t*)"[1]", 3));
    TEST_ASSERT_EQUAL(FETCH_UNKNOWN, iap_classify_fetch((const uint8_t*)"   ", 3));
    TEST_ASSERT_EQUAL(FETCH_UNKNOWN, iap_classify_fetch(img, 0));
}

TEST_CASE("url: scheme, host and characters", "[url]")
{
    TEST_ASSERT_EQUAL(URL_OK, iap_check_url("https://a.com/fw.bin", false));
    TEST_ASSERT_EQUAL(URL_OK, iap_check_url("HTTPS://a.com", false));
    TEST_ASSERT_EQUAL(URL_OK, iap_check_url("https://10.0.0.2:8443/x?y=1", false));
    TEST_ASSERT_EQUAL(URL_PLAIN, iap_check_url("http://a.com/fw.bin", false));
    TEST_ASSERT_EQUAL(URL_OK, iap_check_url("http://a.com/fw.bin", true));
    TEST_ASSERT_EQUAL(URL_BAD, iap_check_url("ftp://a.com/fw.bin", true));
    TEST_ASSERT_EQUAL(URL_BAD, iap_check_url("a.com/fw.bin", true));
    TEST_ASSERT_EQUAL(URL_BAD, iap_check_url("https://", false));
    TEST_ASSERT_EQUAL(URL_BAD, iap_check_url("https:///fw.bin", false));
    TEST_ASSERT_EQUAL(URL_BAD, iap_check_url("https://?x", false));
    TEST_ASSERT_EQUAL(URL_BAD, iap_check_url("https://a.com/f w.bin", false));
    TEST_ASSERT_EQUAL(URL_BAD, iap_check_url("https://a.com/fw.bin\r\nHost: b", false));
    TEST_ASSERT_EQUAL(URL_BAD, iap_check_url("", true));
}

static const char* resolved(const char* base, const char* ref)
{
    static char out[128];

    return iap_resolve_url(base, ref, out, sizeof(out)) == URL_OK ? out : "(error)";
}

TEST_CASE("url: a manifest's URL made absolute", "[url]")
{
    const char* m = "https://a.com/ota/latest.json?k=1#top";

    TEST_ASSERT_EQUAL_STRING("https://b.com/fw.bin", resolved(m, "https://b.com/fw.bin"));
    TEST_ASSERT_EQUAL_STRING("http://b.com/fw.bin", resolved(m, "http://b.com/fw.bin"));
    TEST_ASSERT_EQUAL_STRING("https://cdn.a.com/fw.bin", resolved(m, "//cdn.a.com/fw.bin"));
    TEST_ASSERT_EQUAL_STRING("https://a.com/fw/1.2.bin", resolved(m, "/fw/1.2.bin"));
    TEST_ASSERT_EQUAL_STRING("https://a.com/ota/fw-1.2.bin", resolved(m, "fw-1.2.bin"));
    TEST_ASSERT_EQUAL_STRING("https://a.com/ota/1.2/fw.bin?s=x", resolved(m, "1.2/fw.bin?s=x"));
    TEST_ASSERT_EQUAL_STRING("https://a.com/ota/../fw/1.2.bin", resolved(m, "../fw/1.2.bin"));
    TEST_ASSERT_EQUAL_STRING("https://a.com:8443/fw.bin", resolved("https://a.com:8443/m.json", "fw.bin"));
    TEST_ASSERT_EQUAL_STRING("https://a.com/fw.bin", resolved("https://a.com", "fw.bin"));
    TEST_ASSERT_EQUAL_STRING("https://a.com/fw.bin", resolved("https://a.com?x=/y", "fw.bin"));
    TEST_ASSERT_EQUAL_STRING("https://a.com/d/fw.bin", resolved("https://a.com/d/", "fw.bin"));
    TEST_ASSERT_EQUAL_STRING("https://a.com/fw.bin", resolved("https://a.com/m.json", "/fw.bin"));
    /* No scheme: a colon after a slash or a dot first is part of a path. */
    TEST_ASSERT_EQUAL_STRING("https://a.com/ota/1.2/a:b.bin", resolved(m, "1.2/a:b.bin"));
    TEST_ASSERT_EQUAL_STRING("https://a.com/ota/.x:y", resolved(m, ".x:y"));
}

TEST_CASE("url: resolve errors and the length limit", "[url]")
{
    char out[24];

    TEST_ASSERT_EQUAL(URL_BAD, iap_resolve_url("a.com/m.json", "fw.bin", out, sizeof(out)));
    TEST_ASSERT_EQUAL(URL_BAD, iap_resolve_url("://a.com/m.json", "fw.bin", out, sizeof(out)));
    TEST_ASSERT_EQUAL(URL_BAD, iap_resolve_url("https://a.com/m.json", "", out, sizeof(out)));
    /* "https://a.com/fw.bin" is 20 characters: 21 bytes fit, 20 do not. */
    TEST_ASSERT_EQUAL(URL_OK, iap_resolve_url("https://a.com/m.json", "fw.bin", out, 21));
    TEST_ASSERT_EQUAL_STRING("https://a.com/fw.bin", out);
    TEST_ASSERT_EQUAL(URL_TOO_LONG, iap_resolve_url("https://a.com/m.json", "fw.bin", out, 20));
    TEST_ASSERT_EQUAL(URL_TOO_LONG, iap_resolve_url("https://a.com", "fw.bin", out, 20));
    /* The result of a relative ref still goes through iap_check_url(). */
    TEST_ASSERT_EQUAL(URL_OK, iap_resolve_url("http://a.com/m.json", "fw.bin", out, sizeof(out)));
    TEST_ASSERT_EQUAL(URL_PLAIN, iap_check_url(out, false));
}

TEST_CASE("fetch: install, report, skip a refused image", "[fetch]")
{
    TEST_ASSERT_EQUAL(FETCH_NONE, iap_decide_fetch(false, true, true, "1.2", "u", "", "", ""));
    TEST_ASSERT_EQUAL(FETCH_INSTALL, iap_decide_fetch(true, true, true, "1.2", "u", "", "", ""));
    TEST_ASSERT_EQUAL(FETCH_REPORT, iap_decide_fetch(true, false, true, "1.2", "u", "", "", ""));
    TEST_ASSERT_EQUAL(FETCH_SKIP, iap_decide_fetch(true, true, true, "1.2", "u", "1.2", "u", ""));
    TEST_ASSERT_EQUAL(FETCH_SKIP, iap_decide_fetch(true, false, true, "1.2", "u", "1.2", "u", ""));
    /* A new version, or the same one at another URL, is tried. */
    TEST_ASSERT_EQUAL(FETCH_INSTALL, iap_decide_fetch(true, true, true, "1.3", "u", "1.2", "u", ""));
    TEST_ASSERT_EQUAL(FETCH_INSTALL, iap_decide_fetch(true, true, true, "1.2", "v", "1.2", "u", ""));
    /* A check asked for tries again. */
    TEST_ASSERT_EQUAL(FETCH_INSTALL, iap_decide_fetch(true, true, false, "1.2", "u", "1.2", "u", ""));
    TEST_ASSERT_EQUAL(FETCH_REPORT, iap_decide_fetch(true, false, false, "1.2", "u", "1.2", "u", ""));
}

TEST_CASE("url: the token goes only to the server's own https host", "[url]")
{
    const char* o = "https://api.github.com/repos/a/b/contents/m.json";

    TEST_ASSERT_TRUE(iap_is_same_origin("https://api.github.com/repos/a/b/contents/fw.bin", o));
    TEST_ASSERT_TRUE(iap_is_same_origin("HTTPS://API.GitHub.com:443/x", o));
    TEST_ASSERT_TRUE(iap_is_same_origin("https://api.github.com?x=1", o));
    TEST_ASSERT_TRUE(iap_is_same_origin("https://api.github.com#f", o));
    /* Another host: a redirect to a storage service's signed URL. */
    TEST_ASSERT_FALSE(iap_is_same_origin("https://objects.githubusercontent.com/x", o));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://github.com/a/b", o));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://api.github.com.evil.io/x", o));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://evil.io/api.github.com", o));
    /* Plain http, another port, user information. */
    TEST_ASSERT_FALSE(iap_is_same_origin("http://api.github.com/x", o));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://api.github.com:8443/x", o));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://user@api.github.com/x", o));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://api.github.com@evil.io/x", o));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://api.github.com/x", "http://api.github.com/x"));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://api.github.com/x", ""));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://api.github.com/x", NULL));
    /* Ports and bad authorities. */
    TEST_ASSERT_TRUE(iap_is_same_origin("https://h:8443/a", "https://h:8443/b"));
    TEST_ASSERT_TRUE(iap_is_same_origin("https://h:/a", "https://h/b"));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://h:0/a", "https://h/b"));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://h:65536/a", "https://h:65536/b"));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://h:44x/a", "https://h/b"));
    TEST_ASSERT_FALSE(iap_is_same_origin("https:///a", "https:///a"));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://:443/a", "https://:443/a"));
    /* IPv6 literals. */
    TEST_ASSERT_TRUE(iap_is_same_origin("https://[fe80::1]/a", "https://[FE80::1]:443/b"));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://[fe80::1]:8443/a", "https://[fe80::1]/b"));
    TEST_ASSERT_FALSE(iap_is_same_origin("https://[fe80::1/a", "https://[fe80::1/a"));
}

TEST_CASE("fetch: the version that waits for a reboot is not fetched again", "[fetch]")
{
    TEST_ASSERT_EQUAL(FETCH_WAITING, iap_decide_fetch(true, true, true, "1.2", "u", "", "", "1.2"));
    TEST_ASSERT_EQUAL(FETCH_WAITING, iap_decide_fetch(true, true, false, "1.2", "u", "", "", "1.2"));
    TEST_ASSERT_EQUAL(FETCH_WAITING, iap_decide_fetch(true, false, false, "1.2", "u", "", "", "1.2"));
    /* A newer one than the waiting one is installed over it. */
    TEST_ASSERT_EQUAL(FETCH_INSTALL, iap_decide_fetch(true, true, true, "1.3", "u", "", "", "1.2"));
    TEST_ASSERT_EQUAL(FETCH_REPORT, iap_decide_fetch(true, false, true, "1.3", "u", "", "", "1.2"));
    /* The server went back (1.2 withdrawn): its version is the one to run, older or not. */
    TEST_ASSERT_EQUAL(FETCH_INSTALL, iap_decide_fetch(true, true, true, "1.1", "u", "", "", "1.2"));
    TEST_ASSERT_EQUAL(FETCH_NONE, iap_decide_fetch(false, true, true, "1.2", "u", "", "", "1.2"));
}

static char* repeat(const char* unit, int n, const char* tail)
{
    size_t len = strlen(unit);
    char* s = malloc(len * n + strlen(tail) + 1);
    for (int i = 0; i < n; i++)
    {
        memcpy(s + len * i, unit, len);
    }
    strcpy(s + len * n, tail);
    return s;
}

TEST_CASE("json: flat requests pass, nesting fails whatever the brackets", "[json]")
{
    TEST_ASSERT_TRUE(iap_is_json_bounded("{\"http_url\":\"https://a/m.json\",\"http_interval\":60}", 1, 16));
    TEST_ASSERT_TRUE(iap_is_json_bounded(" \r\n{}", 1, 16));
    TEST_ASSERT_FALSE(iap_is_json_bounded("{\"a\":{}}", 1, 16));
    TEST_ASSERT_FALSE(iap_is_json_bounded("{\"a\":[1]}", 1, 16));
    /* Not an object at the top. */
    TEST_ASSERT_FALSE(iap_is_json_bounded("[1]", 4, 16));
    TEST_ASSERT_FALSE(iap_is_json_bounded("\"{}\"", 4, 16));
    TEST_ASSERT_FALSE(iap_is_json_bounded("", 4, 16));

    char* deep = repeat("[", 1000, "");
    TEST_ASSERT_FALSE(iap_is_json_bounded(deep, 4, 64));
    free(deep);
    deep = repeat("{\"\":", 250, "1");
    TEST_ASSERT_FALSE(iap_is_json_bounded(deep, 4, 64));
    free(deep);
    deep = repeat("{\"a\":[", 2, "1]}]}");
    TEST_ASSERT_FALSE(iap_is_json_bounded(deep, 3, 64));
    TEST_ASSERT_TRUE(iap_is_json_bounded(deep, 4, 64));
    free(deep);
}

TEST_CASE("json: brackets and quotes inside strings do not count", "[json]")
{
    TEST_ASSERT_TRUE(iap_is_json_bounded("{\"a\":\"[[[{{{,,,\"}", 1, 1));
    TEST_ASSERT_TRUE(iap_is_json_bounded("{\"a\":\"x\\\"[[[\\\\\"}", 1, 1));
    /* An escaped backslash ends before the quote, which closes the string: the '[' after it counts. */
    TEST_ASSERT_FALSE(iap_is_json_bounded("{\"a\":\"\\\\\",\"b\":[1]}", 1, 16));
}

TEST_CASE("json: values are counted across levels", "[json]")
{
    TEST_ASSERT_TRUE(iap_is_json_bounded("{\"a\":1,\"b\":2,\"c\":3}", 1, 3));
    TEST_ASSERT_FALSE(iap_is_json_bounded("{\"a\":1,\"b\":2,\"c\":3,\"d\":4}", 1, 3));
    TEST_ASSERT_TRUE(iap_is_json_bounded("{\"a\":{\"b\":1}}", 2, 2));
    TEST_ASSERT_FALSE(iap_is_json_bounded("{\"a\":{\"b\":1,\"c\":2}}", 2, 2));
    char* wide = repeat("1,", 300, "1]}");
    char* body = malloc(strlen(wide) + 8);
    strcpy(body, "{\"a\":[");
    strcat(body, wide);
    TEST_ASSERT_FALSE(iap_is_json_bounded(body, 4, 64));
    free(wide);
    free(body);
}

void app_main(void)
{
    UNITY_BEGIN();
    unity_run_all_tests();
    exit(UNITY_END());
}
