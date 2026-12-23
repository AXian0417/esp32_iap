// SPDX-License-Identifier: MIT
/**
 * @file logic.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief Platform-free decisions of esp32_iap: versions, image verdicts, session accounting, URLs and fetches.
 * @details Pure input-to-output logic without platform calls, so it is built and unit-tested on the host
 *          (test/main). The core and the HTTP source turn its results into flash and network work: parsing
 *          and comparing versions, the verdict on an image head against the running firmware and the
 *          policy, the byte accounting of a session, URL checks and same-origin tests, resolving a
 *          manifest's relative URL, and whether a check leads to a download.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include "logic.h"

/* Nine digits always fit in uint32_t; a longer part is rejected rather than wrapped. */
#define VER_DIGITS_MAX 9

/**
 * @brief Parse "[v|V|t|T]MAJOR[.MINOR[.PATCH]]", optionally followed by a suffix that starts with
 *        '-' or '+' and is ignored ("v1.2-3-gabc123" from git describe, "1.2.0-rc1").
 *
 * The prefix t or T marks a test build (a trial, possibly on devices in the field); v, V or none
 * a release.
 *
 * Anything else fails, among others a bare commit hash, four parts, a trailing '.' and spaces:
 * reading digits out of such a string would make the downgrade check arbitrary.
 * The same grammar is enforced on the project's own version at build time (CMakeLists.txt).
 */
bool iap_parse_version(const char* s, image_ver_t* out)
{
    uint32_t part[3] = {0, 0, 0};
    int n = 0;

    if (s == NULL || out == NULL)
    {
        return false;
    }
    bool test = (*s == 't' || *s == 'T');

    if (test || *s == 'v' || *s == 'V')
    {
        s++;
    }
    for (;;)
    {
        int digits = 0;
        uint32_t v = 0;

        while (*s >= '0' && *s <= '9')
        {
            if (++digits > VER_DIGITS_MAX)
            {
                return false;
            }
            v = v * 10 + (uint32_t)(*s - '0');
            s++;
        }
        if (digits == 0)
        {
            return false;
        }
        part[n++] = v;
        if (*s != '.' || n == 3)
        {
            break;
        }
        s++;
    }
    if (*s != '\0' && *s != '-' && *s != '+')
    {
        return false;
    }
    out->major = part[0];
    out->minor = part[1];
    out->patch = part[2];
    out->test = test;
    return true;
}

/**
 * @return Negative, zero or positive as a is older than, equal to or newer than b; the numbers
 *         only, a test build and a release with the same numbers compare equal.
 */
int iap_compare_version(const image_ver_t* a, const image_ver_t* b)
{
    if (a->major != b->major)
    {
        return a->major < b->major ? -1 : 1;
    }
    if (a->minor != b->minor)
    {
        return a->minor < b->minor ? -1 : 1;
    }
    if (a->patch != b->patch)
    {
        return a->patch < b->patch ? -1 : 1;
    }
    return 0;
}

/**
 * @brief Judge a version string against the running one, before anything is downloaded.
 *
 * @param floor The last release this device ran, used while a test build runs; NULL or
 *              unparsable: the running test build's own numbers (the safe side).
 *
 * The floor is the running version while a release runs. A new version below the floor is
 * refused unless allow_downgrade: a test build may go to any release or test build at or above
 * it, so a trial can always return to the release it started from, but a test build cannot be
 * the stepping stone from a release to an older release. Test builds are refused altogether
 * without accept_test.
 *
 * IMAGE_SAME_VERSION (same numbers, same kind) is not a rejection of an image (iap_judge_image()
 * lets a new build of the same version in); it tells a source that polls by version that there
 * is nothing else to fetch. An unparsable version is refused even with allow_downgrade.
 */
image_verdict_t iap_judge_version(const char* version, const char* running, const char* floor,
                                  const image_policy_t* pol)
{
    image_ver_t v;
    image_ver_t r;
    image_ver_t f;

    if (!iap_parse_version(version, &v))
    {
        return IMAGE_BAD_VERSION;
    }
    if (!iap_parse_version(running, &r))
    {
        return IMAGE_RUNNING_BAD_VERSION;
    }
    if (v.test && !pol->accept_test)
    {
        return IMAGE_TEST_REFUSED;
    }
    if (iap_compare_version(&v, &r) == 0 && v.test == r.test)
    {
        return IMAGE_SAME_VERSION;
    }
    if (pol->allow_downgrade)
    {
        return IMAGE_OK;
    }
    if (!r.test || floor == NULL || !iap_parse_version(floor, &f))
    {
        f = r;
    }
    if (iap_compare_version(&v, &f) < 0)
    {
        return r.test ? IMAGE_BELOW_FLOOR : IMAGE_OLDER;
    }
    return IMAGE_OK;
}

/**
 * @brief Decide whether an image may be installed, from its header and app description.
 *
 * @param invalid The image that last failed to boot and was rolled back, or NULL.
 * @param chip_id The chip this firmware runs on.
 * @param floor See iap_judge_version().
 *
 * Identity goes by the ELF SHA-256, not by the version string: a new build with an unchanged
 * version installs, the very same build does not, and neither does the build that already
 * failed (a fixed build of that version does).
 */
image_verdict_t iap_judge_image(const image_info_t* img, const image_info_t* running,
                                const image_info_t* invalid, uint16_t chip_id, const char* floor,
                                const image_policy_t* pol)
{
    if (img->magic != IMAGE_MAGIC || img->desc_magic != IMAGE_DESC_MAGIC)
    {
        return IMAGE_NOT_APP;
    }
    if (img->chip_id != chip_id)
    {
        return IMAGE_WRONG_CHIP;
    }
    if (strcmp(img->project, running->project) != 0)
    {
        return IMAGE_WRONG_PROJECT;
    }
    if (memcmp(img->elf_sha, running->elf_sha, IMAGE_SHA_LEN) == 0)
    {
        return IMAGE_SAME;
    }
    if (invalid != NULL && memcmp(img->elf_sha, invalid->elf_sha, IMAGE_SHA_LEN) == 0)
    {
        return IMAGE_FAILED_BEFORE;
    }

    image_verdict_t v = iap_judge_version(img->version, running->version, floor, pol);

    return v == IMAGE_SAME_VERSION ? IMAGE_OK : v;
}

/**
 * @brief Open a session.
 *
 * @param size Total length when the source knows it, else 0.
 * @param limit Size of the partition that receives the image.
 *
 * A known size over the limit is refused here, before anything is erased; the session stays closed.
 */
sess_res_t iap_open_session(image_sess_t* s, size_t size, size_t limit)
{
    if (s->open)
    {
        return SESS_BUSY;
    }
    if (size > limit)
    {
        return SESS_TOO_LARGE;
    }
    s->open = true;
    s->checked = false;
    s->size = size;
    s->limit = limit;
    s->written = 0;
    return SESS_OK;
}

/**
 * @brief Account for len more bytes; refuses bytes past the declared size or the partition.
 *
 * A refusal leaves the session open: the owner ends it with iap_cancel_session().
 */
sess_res_t iap_count_session_write(image_sess_t* s, size_t len)
{
    if (!s->open)
    {
        return SESS_NOT_OPEN;
    }

    size_t max = s->size != 0 ? s->size : s->limit;

    if (len > max - s->written)
    {
        return SESS_TOO_LARGE;
    }
    s->written += len;
    return SESS_OK;
}

/**
 * @return true once enough bytes arrived to judge the header and it has not been judged yet.
 */
bool iap_is_session_head_ready(const image_sess_t* s, size_t head_len)
{
    return s->open && !s->checked && s->written >= head_len;
}

void iap_mark_session_checked(image_sess_t* s)
{
    s->checked = true;
}

/**
 * @brief Close the session as complete; it is closed whatever the result.
 *
 * @return SESS_TRUNCATED when the header was never judged (too short to be an image) or fewer
 *         bytes than the declared size arrived.
 */
sess_res_t iap_close_session(image_sess_t* s)
{
    if (!s->open)
    {
        return SESS_NOT_OPEN;
    }
    s->open = false;
    if (!s->checked || (s->size != 0 && s->written != s->size))
    {
        return SESS_TRUNCATED;
    }
    return SESS_OK;
}

sess_res_t iap_cancel_session(image_sess_t* s)
{
    if (!s->open)
    {
        return SESS_NOT_OPEN;
    }
    s->open = false;
    return SESS_OK;
}

/**
 * @brief What a URL answered, from its first bytes.
 *
 * @return FETCH_IMAGE for the image magic; FETCH_MANIFEST when the first character other than
 *         white space (and a UTF-8 byte order mark, which some editors write) opens a JSON object;
 *         FETCH_UNKNOWN otherwise, an HTML error page for instance.
 */
fetch_kind_t iap_classify_fetch(const uint8_t* data, size_t len)
{
    size_t i = 0;

    if (len > 0 && data[0] == IMAGE_MAGIC)
    {
        return FETCH_IMAGE;
    }
    if (len >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF)
    {
        i = 3;
    }
    while (i < len && (data[i] == ' ' || data[i] == '\t' || data[i] == '\r' || data[i] == '\n'))
    {
        i++;
    }
    return i < len && data[i] == '{' ? FETCH_MANIFEST : FETCH_UNKNOWN;
}

/**
 * @brief Whether a URL may be fetched: https, or http when allow_plain; with a host; with no space
 *        or control character, which no well-formed URL has and which could split the request line.
 *
 * Applies to the URL a manifest names as well: a manifest fetched over https must not lead to an
 * image over http when plain http is not allowed.
 *
 * @return URL_OK, URL_PLAIN (http without allow_plain), or URL_BAD.
 */
url_res_t iap_check_url(const char* url, bool allow_plain)
{
    const char* host;

    for (const char* c = url; *c != '\0'; c++)
    {
        if ((unsigned char)*c <= 0x20 || *c == 0x7F)
        {
            return URL_BAD;
        }
    }
    if (strncasecmp(url, "https://", 8) == 0)
    {
        host = url + 8;
    }
    else if (strncasecmp(url, "http://", 7) == 0)
    {
        if (!allow_plain)
        {
            return URL_PLAIN;
        }
        host = url + 7;
    }
    else
    {
        return URL_BAD;
    }
    return *host == '\0' || strchr("/?#", *host) != NULL ? URL_BAD : URL_OK;
}

/**
 * @brief The host and port of an https URL; false for another scheme, user information
 *        (user@host), an empty host or a bad port.
 */
static bool https_authority(const char* url, const char** host, size_t* host_len, unsigned* port)
{
    if (url == NULL || strncasecmp(url, "https://", 8) != 0)
    {
        return false;
    }

    const char* a = url + 8;
    size_t len = strcspn(a, "/?#");
    const char* end = a + len;
    const char* p;

    if (memchr(a, '@', len) != NULL)
    {
        return false;
    }
    if (*a == '[')
    {
        const char* close = memchr(a, ']', len);

        if (close == NULL)
        {
            return false;
        }
        p = close + 1;
    }
    else
    {
        p = memchr(a, ':', len);
        if (p == NULL)
        {
            p = end;
        }
    }
    *host = a;
    *host_len = (size_t)(p - a);
    *port = 443;
    if (*host_len == 0)
    {
        return false;
    }
    if (p == end)
    {
        return true;
    }
    if (*p != ':')
    {
        return false;
    }

    unsigned v = 0;
    int digits = 0;

    for (p++; p < end; p++, digits++)
    {
        if (*p < '0' || *p > '9' || digits == 5)
        {
            return false;
        }
        v = v * 10 + (unsigned)(*p - '0');
    }
    if (digits > 0)
    {
        if (v == 0 || v > 65535)
        {
            return false;
        }
        *port = v;
    }
    return true;
}

/**
 * @brief Whether a request to url may carry the access token meant for origin, the URL set for
 *        the update server: both https, with the same host (letter case aside) and port (443
 *        when none is given). A token never goes over plain http, nor to another host a
 *        redirect or a manifest leads to.
 */
bool iap_is_same_origin(const char* url, const char* origin)
{
    const char* h1;
    const char* h2;
    size_t n1;
    size_t n2;
    unsigned p1;
    unsigned p2;

    return https_authority(url, &h1, &n1, &p1) && https_authority(origin, &h2, &n2, &p2) && n1 == n2 &&
           strncasecmp(h1, h2, n1) == 0 && p1 == p2;
}

/**
 * @return true when ref starts with a scheme (RFC 3986: a letter, then letters, digits, + - .,
 *         then a colon), so is absolute.
 */
static bool has_scheme(const char* ref)
{
    if (!isalpha((unsigned char)ref[0]))
    {
        return false;
    }
    for (const char* c = ref + 1; *c != '\0'; c++)
    {
        if (*c == ':')
        {
            return true;
        }
        if (!isalnum((unsigned char)*c) && *c != '+' && *c != '-' && *c != '.')
        {
            return false;
        }
    }
    return false;
}

/**
 * @brief The absolute URL of ref, a URL a manifest names, against base, the manifest's URL.
 *
 * Handles an absolute ref, one relative to the scheme (//host/path), to the host (/path) or to
 * the manifest's directory (fw.bin, with the manifest's query and fragment left out). Dot
 * segments (../) are passed on as they are, for the server to resolve. The result still goes
 * through iap_check_url().
 *
 * @return URL_OK, URL_BAD (base not absolute, ref empty) or URL_TOO_LONG (size counts the NUL).
 */
url_res_t iap_resolve_url(const char* base, const char* ref, char* out, size_t size)
{
    const char* sep = strstr(base, "://");

    if (sep == NULL || sep == base || ref[0] == '\0')
    {
        return URL_BAD;
    }

    size_t scheme = (size_t)(sep - base) + 1;
    size_t origin = scheme + 2 + strcspn(sep + 3, "/?#");
    size_t keep;
    bool slash = false;

    if (has_scheme(ref))
    {
        keep = 0;
    }
    else if (ref[0] == '/' && ref[1] == '/')
    {
        keep = scheme;
    }
    else if (ref[0] == '/')
    {
        keep = origin;
    }
    else
    {
        keep = origin + strcspn(base + origin, "?#");
        while (keep > origin && base[keep - 1] != '/')
        {
            keep--;
        }
        /* A manifest at the host's root, given without a path ("https://a.com"). */
        slash = keep == origin;
    }

    size_t ref_len = strlen(ref);

    if (keep + slash + ref_len + 1 > size)
    {
        return URL_TOO_LONG;
    }
    memcpy(out, base, keep);
    if (slash)
    {
        out[keep] = '/';
    }
    memcpy(out + keep + slash, ref, ref_len + 1);
    return URL_OK;
}

/**
 * @brief What to do with a check that reached the server.
 *
 * @param newer The image would be installed (logic of iap_judge_version() or iap_judge_image()).
 * @param install Install a newer one (CONFIG_IAP_HTTP_AUTO_INSTALL), else only report it.
 * @param periodic A periodic check, which skips an image refused before; a check asked for
 *                 tries again.
 * @param refused_version, refused_url The last image refused for good, "" for none: one that
 *                 fails every time (signature, project, version rules), unlike a transfer cut off.
 * @param waiting_version The version of the update that waits for a reboot, "" for none.
 *
 * @return FETCH_NONE (nothing newer), FETCH_WAITING (that version is installed already: a second
 *         download would only put the ready update at risk), FETCH_SKIP (refused before: not
 *         downloaded again until its version or URL changes), FETCH_INSTALL or FETCH_REPORT.
 */
fetch_action_t iap_decide_fetch(bool newer, bool install, bool periodic, const char* version, const char* url,
                                const char* refused_version, const char* refused_url, const char* waiting_version)
{
    if (!newer)
    {
        return FETCH_NONE;
    }
    if (waiting_version[0] != '\0' && strcmp(version, waiting_version) == 0)
    {
        return FETCH_WAITING;
    }
    if (periodic && refused_version[0] != '\0' && strcmp(version, refused_version) == 0 &&
        strcmp(url, refused_url) == 0)
    {
        return FETCH_SKIP;
    }
    return install ? FETCH_INSTALL : FETCH_REPORT;
}

/**
 * @brief Whether text is a JSON object nested at most max_depth deep with at most max_items values,
 *        checked before it reaches the parser.
 *
 * cJSON parses nesting by recursion on the caller's stack and allocates every value, so an
 * unchecked body of a few hundred bytes can overflow the stack or the heap. Only '[' and '{' nest
 * in JSON, so the check holds whatever else the text holds; strings are skipped, escapes included.
 * Anything else (syntax) is left to the parser.
 *
 * @param max_depth 1 for an object of plain values; one more for each level of nesting allowed.
 * @param max_items Most values in all: each ',' and each nested '[' or '{' counts one.
 */
bool iap_is_json_bounded(const char* text, int max_depth, int max_items)
{
    const char* s = text + strspn(text, " \t\r\n");
    int depth = 0;
    int items = 1;
    bool in_string = false;

    if (*s != '{')
    {
        return false;
    }
    for (; *s; s++)
    {
        if (in_string)
        {
            if (*s == '\\' && s[1])
            {
                s++;
            }
            else if (*s == '"')
            {
                in_string = false;
            }
        }
        else if (*s == '"')
        {
            in_string = true;
        }
        else if (*s == '{' || *s == '[')
        {
            if (++depth > max_depth || (depth > 1 && ++items > max_items))
            {
                return false;
            }
        }
        else if (*s == '}' || *s == ']')
        {
            depth--;
        }
        else if (*s == ',' && ++items > max_items)
        {
            return false;
        }
    }
    return true;
}
