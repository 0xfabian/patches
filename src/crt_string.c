#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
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
    if (destination == NULL || source == NULL || destination_size == 0) {
        if (destination != NULL && destination_size != 0)
            destination[0] = '\0';
        return 22;
    }

    size_t source_length = strnlen(source, destination_size);
    size_t copy_length = count < source_length ? count : source_length;

    if (source_length == destination_size || copy_length >= destination_size) {
        destination[0] = '\0';
        return 34;
    }

    memcpy(destination, source, copy_length);
    destination[copy_length] = '\0';
    return 0;
}

static char *PE_MS_ABI runtime_strpbrk(const char *text, const char *accept)
{
    return (char *)strpbrk(text, accept);
}

static char *PE_MS_ABI runtime_strtok(char *text, const char *delimiters)
{
    return strtok(text, delimiters);
}

static char *PE_MS_ABI runtime_strtok_s(char *text, const char *delimiters, char **context)
{
    if (context == NULL)
        return NULL;

    return strtok_r(text, delimiters, context);
}

static int32_t PE_MS_ABI runtime_isalnum(int value)
{
    return isalnum((unsigned char)value);
}

static int32_t PE_MS_ABI runtime_isalpha(int value)
{
    return isalpha((unsigned char)value);
}

static int32_t PE_MS_ABI runtime_isdigit(int value)
{
    return isdigit((unsigned char)value);
}

static int32_t PE_MS_ABI runtime_islower(int value)
{
    return islower((unsigned char)value);
}

static int32_t PE_MS_ABI runtime_isspace(int value)
{
    return isspace((unsigned char)value);
}

static int32_t PE_MS_ABI runtime_isxdigit(int value)
{
    return isxdigit((unsigned char)value);
}

static int32_t PE_MS_ABI runtime_tolower(int value)
{
    return tolower((unsigned char)value);
}

static int32_t PE_MS_ABI runtime_toupper(int value)
{
    return toupper((unsigned char)value);
}

static int32_t PE_MS_ABI runtime_wcscmp(
    const uint16_t *a,
    const uint16_t *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }

    return (int32_t)*a - (int32_t)*b;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "_stricmp", runtime_stricmp, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "isalnum", runtime_isalnum, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "isalpha", runtime_isalpha, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "isdigit", runtime_isdigit, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "islower", runtime_islower, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "isspace", runtime_isspace, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "isxdigit", runtime_isxdigit, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strcat", runtime_strcat, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strcpy", runtime_strcpy, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strcspn", runtime_strcspn, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strncat", runtime_strncat, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strncmp", runtime_strncmp, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strncpy_s", runtime_strncpy_s, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strncpy", runtime_strncpy, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strpbrk", runtime_strpbrk, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strtok", runtime_strtok, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strtok_s", runtime_strtok_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "tolower", runtime_tolower, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "toupper", runtime_toupper, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "wcscmp", runtime_wcscmp, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
