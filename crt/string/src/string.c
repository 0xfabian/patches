#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <wctype.h>
#include <stddef.h>
#include <string.h>

#include <iat_patch.h>
#include <log.h>

static int32_t PE_MS_ABI runtime_stricmp(const char *left, const char *right)
{
    while (*left != '\0' && *right != '\0') {
        int left_value = tolower((unsigned char)*left++);
        int right_value = tolower((unsigned char)*right++);

        if (left_value != right_value)
            return left_value - right_value;
    }

    return tolower((unsigned char)*left) - tolower((unsigned char)*right);
}

static char *PE_MS_ABI runtime_strcat(char *destination, const char *source)
{
    return strcat(destination, source);
}

static char *PE_MS_ABI runtime_strcpy(char *destination, const char *source)
{
    return strcpy(destination, source);
}

static size_t PE_MS_ABI runtime_strcspn(const char *text, const char *reject)
{
    return strcspn(text, reject);
}

static char *PE_MS_ABI runtime_strncat(char *destination, const char *source, size_t count)
{
    return strncat(destination, source, count);
}

static int32_t PE_MS_ABI runtime_strncmp(const char *left, const char *right, size_t count)
{
    int result = strncmp(left, right, count);

    if ((uintptr_t)__builtin_return_address(0) == 0x143dda74c ||
        (uintptr_t)__builtin_return_address(0) == 0x143dda6bc) {
        int len = count > 128 ? 128 : (int)count;

        log_info("strncmp: s1=\"%.*s\" s2=\"%.*s\" n=%zu result=%d",
                 len, left, len, right, count, result);
    }

    return result;
}

static char *PE_MS_ABI runtime_strncpy(char *destination, const char *source, size_t count)
{
    return strncpy(destination, source, count);
}

static int32_t PE_MS_ABI runtime_strncpy_s(char *destination, size_t destination_size, const char *source, size_t count)
{
    if (!destination || !destination_size)
        return EINVAL;
    if (!count) {
        destination[0] = 0;
        return 0;
    }
    if (!source) {
        destination[0] = 0;
        return EINVAL;
    }
    size_t limit = count == SIZE_MAX ? destination_size - 1 : count;
    size_t copied = 0;
    while (copied < limit && copied < destination_size - 1 && source[copied])
        ++copied;
    if (copied == destination_size - 1 && copied < count && source[copied]) {
        if (count == SIZE_MAX) {
            memcpy(destination, source, copied);
            destination[copied] = 0;
            return 80;
        }
        destination[0] = 0;
        return ERANGE;
    }
    memcpy(destination, source, copied);
    destination[copied] = 0;
    return 0;
}

static char *PE_MS_ABI runtime_strpbrk(const char *text, const char *accept)
{
    return (char *)strpbrk(text, accept);
}

static __attribute__((sysv_abi, noipa)) char *host_strtok(char *text, const char *delimiters)
{
    static _Thread_local char *context;
    return strtok_r(text, delimiters, &context);
}
static char *PE_MS_ABI runtime_strtok(char *text, const char *delimiters)
{
    return host_strtok(text, delimiters);
}

static char *PE_MS_ABI runtime_strtok_s(char *text, const char *delimiters, char **context)
{
    if (context == NULL)
        return NULL;

    return strtok_r(text, delimiters, context);
}

static int32_t PE_MS_ABI runtime_isalnum(int value)
{
    return value >= 0 && value <= 255 ? (isalpha(value) ? (0x100 | (isupper(value) ? 1 : 2)) : (isdigit(value) ? 4 : 0)) : 0;
}

static int32_t PE_MS_ABI runtime_isalpha(int value)
{
    return value >= 0 && value <= 255 ? (isalpha(value) ? (0x100 | (isupper(value) ? 1 : 2)) : 0) : 0;
}

static int32_t PE_MS_ABI runtime_isdigit(int value)
{
    return value >= 0 && value <= 255 ? (isdigit(value) ? 4 : 0) : 0;
}

static int32_t PE_MS_ABI runtime_islower(int value)
{
    return value >= 0 && value <= 255 ? (islower(value) ? 2 : 0) : 0;
}

static int32_t PE_MS_ABI runtime_isspace(int value)
{
    return value >= 0 && value <= 255 ? (isspace(value) ? 8 : 0) : 0;
}

static int32_t PE_MS_ABI runtime_isxdigit(int value)
{
    return value >= 0 && value <= 255 ? (isxdigit(value) ? 0x80 : 0) : 0;
}

static int32_t PE_MS_ABI runtime_tolower(int value)
{
    return value >= 0 && value <= 255 ? tolower(value) : value;
}

static int32_t PE_MS_ABI runtime_toupper(int value)
{
    return value >= 0 && value <= 255 ? toupper(value) : value;
}

int32_t PE_MS_ABI runtime_wcscmp(
    const uint16_t *a,
    const uint16_t *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }

    return (int32_t)*a - (int32_t)*b;
}

static int32_t PE_MS_ABI runtime_strcpy_s(char *d, size_t n, const char *s)
{
    if (!d || !n)
        return EINVAL;
    if (!s) {
        d[0] = 0;
        return EINVAL;
    }
    size_t len = strnlen(s, n);
    if (len == n) {
        d[0] = 0;
        return ERANGE;
    }
    memcpy(d, s, len + 1);
    return 0;
}
static int32_t PE_MS_ABI runtime_strcat_s(char *d, size_t n, const char *s)
{
    if (!d || !n)
        return EINVAL;
    size_t len = strnlen(d, n);
    if (!s || len == n) {
        d[0] = 0;
        return EINVAL;
    }
    int32_t rc = runtime_strcpy_s(d + len, n - len, s);
    if (rc)
        d[0] = 0;
    return rc;
}
static uint16_t *PE_MS_ABI runtime_wcsncpy(uint16_t *d, const uint16_t *s, size_t n)
{
    size_t i = 0;
    for (; i < n && s[i]; ++i)
        d[i] = s[i];
    for (; i < n; ++i)
        d[i] = 0;
    return d;
}
static int32_t PE_MS_ABI runtime_wcscat_s(uint16_t *d, size_t n, const uint16_t *s)
{
    if (!d || !n)
        return EINVAL;
    size_t i = 0, j = 0;
    while (i < n && d[i])
        ++i;
    if (!s || i == n) {
        d[0] = 0;
        return EINVAL;
    }
    while (j < n - i && s[j])
        ++j;
    if (j == n - i) {
        d[0] = 0;
        return ERANGE;
    }
    memcpy(d + i, s, (j + 1) * sizeof(*d));
    return 0;
}
static int32_t PE_MS_ABI runtime_wcsnicmp(const uint16_t *a, const uint16_t *b, size_t n)
{
    while (n--) {
        int32_t l = (int32_t)towlower(*a), r = (int32_t)towlower(*b);
        if (l != r || !*a)
            return l - r;
        ++a;
        ++b;
    }
    return 0;
}
/* C-locale approximation, not Windows linguistic collation. */
static int32_t PE_MS_ABI runtime_wcscoll(const uint16_t *a, const uint16_t *b)
{
    return runtime_wcscmp(a, b);
}
static int32_t PE_MS_ABI runtime_wcsicoll(const uint16_t *a, const uint16_t *b)
{
    return runtime_wcsnicmp(a, b, SIZE_MAX);
}

static size_t PE_MS_ABI runtime_strlen(const char *text)
{
    return strlen(text);
}

static size_t PE_MS_ABI runtime_wcslen(const uint16_t *text)
{
    const uint16_t *cursor = text;

    while (*cursor != 0)
        ++cursor;

    return (size_t)(cursor - text);
}

static int32_t PE_MS_ABI runtime_strnicmp(const char *left, const char *right, size_t count)
{
    for (size_t index = 0; index < count; ++index) {
        int left_value = tolower((unsigned char)left[index]);
        int right_value = tolower((unsigned char)right[index]);

        if (left_value != right_value)
            return left_value - right_value;

        if (left_value == '\0')
            return 0;
    }

    return 0;
}

static int32_t PE_MS_ABI runtime_strcmp(const char *left, const char *right)
{
    return strcmp(left, right);
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "_stricmp", runtime_stricmp, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "isalnum", runtime_isalnum, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "isalpha", runtime_isalpha, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "isdigit", runtime_isdigit, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "islower", runtime_islower, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "isspace", runtime_isspace, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "isxdigit", runtime_isxdigit, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strcat", runtime_strcat, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strcpy", runtime_strcpy, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strcspn", runtime_strcspn, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strncat", runtime_strncat, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strncmp", runtime_strncmp, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strncpy_s", runtime_strncpy_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strncpy", runtime_strncpy, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strpbrk", runtime_strpbrk, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strtok", runtime_strtok, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strtok_s", runtime_strtok_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "tolower", runtime_tolower, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "toupper", runtime_toupper, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "wcscmp", runtime_wcscmp, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strcpy_s", runtime_strcpy_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strcat_s", runtime_strcat_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "wcsncpy", runtime_wcsncpy, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "wcscat_s", runtime_wcscat_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "_wcsnicmp", runtime_wcsnicmp, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "wcscoll", runtime_wcscoll, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "_wcsicoll", runtime_wcsicoll, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strlen", runtime_strlen, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "wcslen", runtime_wcslen, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "_strnicmp", runtime_strnicmp, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strcmp", runtime_strcmp, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
