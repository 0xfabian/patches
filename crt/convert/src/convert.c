#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>

#include <iat_patch.h>
#include "patch_diagnostics.h"

static double PE_MS_ABI runtime_atof(const char *text)
{
    return atof(text);
}

static int32_t PE_MS_ABI runtime_atoi(const char *text)
{
    return atoi(text);
}

static int64_t PE_MS_ABI runtime_atoll(const char *text)
{
    return atoll(text);
}

static int64_t PE_MS_ABI runtime_strtoi64(const char *text, char **end, int base)
{
    return strtoll(text, end, base);
}

static uint64_t PE_MS_ABI runtime_strtoui64(const char *text, char **end, int base)
{
    return strtoull(text, end, base);
}

static double PE_MS_ABI runtime_strtod(const char *text, char **end)
{
    return strtod(text, end);
}

static float PE_MS_ABI runtime_strtof(const char *text, char **end)
{
    return strtof(text, end);
}

static int32_t PE_MS_ABI runtime_strtol(const char *text, char **end, int base)
{
    long long value = strtoll(text, end, base);

    if (value > INT32_MAX) {
        errno = ERANGE;
        return INT32_MAX;
    }

    if (value < INT32_MIN) {
        errno = ERANGE;
        return INT32_MIN;
    }

    return (int32_t)value;
}

static uint32_t PE_MS_ABI runtime_strtoul(const char *text, char **end, int base)
{
    const char *p = text;
    while (isspace((unsigned char)*p))
        ++p;
    int negative = *p == '-';
    char *local_end = NULL;
    int previous_errno = errno;
    errno = 0;
    unsigned long long value = strtoull(text, &local_end, base);
    int parse_errno = errno;
    if (!parse_errno)
        errno = previous_errno;
    if (end)
        *end = local_end;
    if (negative && local_end && local_end != text && parse_errno != ERANGE)
        value = 0ULL - value;
    if (value > UINT32_MAX) {
        errno = ERANGE;
        return UINT32_MAX;
    }

    return negative ? 0u - (uint32_t)value : (uint32_t)value;
}

static int64_t PE_MS_ABI runtime_strtoll(const char *text, char **end, int base)
{
    return strtoll(text, end, base);
}

static uint64_t PE_MS_ABI runtime_strtoull(const char *text, char **end, int base)
{
    return strtoull(text, end, base);
}

static char *PE_MS_ABI runtime_itoa(int value, char *buffer, int radix)
{
    if (buffer == NULL || radix < 2 || radix > 36) {
        errno = EINVAL;
        PATCH_RETURN_ERROR(NULL);
    }

    static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    char reversed[sizeof(unsigned int) * CHAR_BIT + 1];
    size_t length = 0;
    unsigned int magnitude;
    int negative = value < 0 && radix == 10;

    if (negative)
        magnitude = (unsigned int)(-(int64_t)value);
    else
        magnitude = (unsigned int)value;

    do {
        reversed[length++] = digits[magnitude % (unsigned int)radix];
        magnitude /= (unsigned int)radix;
    } while (magnitude != 0);

    if (negative)
        reversed[length++] = '-';

    for (size_t index = 0; index < length; ++index)
        buffer[index] = reversed[length - index - 1];

    buffer[length] = '\0';

    return buffer;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "_itoa", runtime_itoa, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "_strtoi64", runtime_strtoi64, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "_strtoui64", runtime_strtoui64, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "atof", runtime_atof, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "atoi", runtime_atoi, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "atoll", runtime_atoll, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "strtod", runtime_strtod, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "strtof", runtime_strtof, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "strtol", runtime_strtol, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "strtoll", runtime_strtoll, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "strtoul", runtime_strtoul, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-convert-l1-1-0.dll", "strtoull", runtime_strtoull, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
