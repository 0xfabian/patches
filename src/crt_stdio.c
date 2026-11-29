#define _GNU_SOURCE

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#include <wchar.h>
#include <log.h>

#include <iat_patch.h>
#include "patch_diagnostics.h"

struct format_output {
    char *buffer;
    size_t capacity;
    size_t length;
};

union format_argument {
    uint64_t bits;
    int64_t signed_value;
    uint64_t unsigned_value;
    void *pointer;
    double floating_value;
};

static void output_append(struct format_output *output, const char *text, size_t length)
{
    if (output->length < output->capacity) {
        size_t available = output->capacity - output->length;
        size_t copied = length < available ? length : available;
        memcpy(output->buffer + output->length, text, copied);
    }

    output->length = length > SIZE_MAX - output->length ? SIZE_MAX : output->length + length;
}

static size_t utf16_to_utf8(char *output, size_t capacity, const uint16_t *input)
{
    size_t length = 0;

    if (input == NULL) {
        if (capacity) output[0] = 0;
        return 0;
    }

    while (*input != 0) {
        uint32_t codepoint = *input++;

        if (codepoint >= 0xd800 && codepoint <= 0xdbff && *input >= 0xdc00 && *input <= 0xdfff) {
            codepoint = 0x10000 + ((codepoint - 0xd800) << 10) + (*input++ - 0xdc00);
        } else if (codepoint >= 0xd800 && codepoint <= 0xdfff) {
            codepoint = 0xfffd;
        }

        char encoded[4];
        size_t encoded_length;

        if (codepoint <= 0x7f) {
            encoded[0] = (char)codepoint;
            encoded_length = 1;
        } else if (codepoint <= 0x7ff) {
            encoded[0] = (char)(0xc0 | (codepoint >> 6));
            encoded[1] = (char)(0x80 | (codepoint & 0x3f));
            encoded_length = 2;
        } else if (codepoint <= 0xffff) {
            encoded[0] = (char)(0xe0 | (codepoint >> 12));
            encoded[1] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
            encoded[2] = (char)(0x80 | (codepoint & 0x3f));
            encoded_length = 3;
        } else {
            encoded[0] = (char)(0xf0 | (codepoint >> 18));
            encoded[1] = (char)(0x80 | ((codepoint >> 12) & 0x3f));
            encoded[2] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
            encoded[3] = (char)(0x80 | (codepoint & 0x3f));
            encoded_length = 4;
        }

        if (capacity == 0 || length + encoded_length >= capacity)
            break;

        memcpy(output + length, encoded, encoded_length);
        length += encoded_length;
    }

    if (capacity != 0)
        output[length < capacity ? length : capacity - 1] = '\0';

    return length;
}

static int format_conversion(struct format_output *output, const char *specification, char conversion, char length_modifier, union format_argument argument)
{
    char temporary[4096];
    int result;

    if (conversion == 's' && length_modifier == 'l') {
        char wide_string[4096];
        (void)utf16_to_utf8(wide_string, sizeof(wide_string), argument.pointer);

        char narrow_specification[128];
        size_t narrow_length = 0;

        for (const char *cursor = specification; *cursor != '\0'; ++cursor) {
            if (*cursor == 'l' && cursor[1] == 's')
                continue;

            narrow_specification[narrow_length++] = *cursor;
        }

        narrow_specification[narrow_length] = '\0';
        result = snprintf(temporary, sizeof(temporary), narrow_specification, wide_string);

        if (result < 0)
            return result;

        if ((size_t)result >= sizeof(temporary)) return -1;
        output_append(output, temporary, (size_t)result);
        return result;
    }

    if (conversion == 's') {
        result = snprintf(temporary, sizeof(temporary), specification, (const char *)argument.pointer);
    } else if (conversion == 'c') {
        result = snprintf(temporary, sizeof(temporary), specification, (int)argument.bits);
    } else if (conversion == 'p') {
        result = snprintf(temporary, sizeof(temporary), specification, argument.pointer);
    } else if (strchr("di", conversion) != NULL) {
        if (length_modifier == 'q' || length_modifier == 'z' || length_modifier == 'j' || length_modifier == 't')
            result = snprintf(temporary, sizeof(temporary), specification, (long long)argument.signed_value);
        else
            result = snprintf(temporary, sizeof(temporary), specification, (int)argument.signed_value);
    } else if (strchr("uoxX", conversion) != NULL) {
        if (length_modifier == 'q' || length_modifier == 'z' || length_modifier == 'j' || length_modifier == 't')
            result = snprintf(temporary, sizeof(temporary), specification, (unsigned long long)argument.unsigned_value);
        else
            result = snprintf(temporary, sizeof(temporary), specification, (unsigned int)argument.unsigned_value);
    } else if (strchr("fFeEgGaA", conversion) != NULL) {
        result = snprintf(temporary, sizeof(temporary), specification, argument.floating_value);
    } else {
        return -1;
    }

    if (result < 0)
        return result;

    if ((size_t)result >= sizeof(temporary)) return -1;
    output_append(output, temporary, (size_t)result);

    return result;
}

static int32_t PE_MS_ABI runtime_stdio_common_vsprintf(uint64_t options, char *buffer, size_t buffer_count, const char *format, void *locale, const uint64_t *arguments)
{
    (void)options;
    (void)locale;

    if (buffer == NULL || format == NULL || arguments == NULL || buffer_count == 0 || locale != NULL)
        PATCH_RETURN_ERROR(-1);

    struct format_output output = {
        .buffer = buffer,
        .capacity = buffer_count - 1,
        .length = 0,
    };
    size_t argument_index = 0;

    for (const char *cursor = format; *cursor != '\0';) {
        if (*cursor != '%') {
            output_append(&output, cursor, 1);
            ++cursor;
            continue;
        }

        const char *token_start = cursor++;

        if (*cursor == '%') {
            output_append(&output, "%", 1);
            ++cursor;
            continue;
        }

        char specification[128];
        size_t spec_length = 0;
        specification[spec_length++] = '%';

        /* Reserve enough room for width, precision, length and conversion.
         * Repeated flags are redundant; bound the parser before appending. */
        while (*cursor && strchr("-+ #0'", *cursor)) {
            if (spec_length >= sizeof(specification) - 32) goto invalid_format;
            specification[spec_length++] = *cursor++;
        }

        if (*cursor == '*') {
            int32_t width = (int32_t)arguments[argument_index++];
            ++cursor;

            if (width < 0) {
                specification[spec_length++] = '-';
                width = width == INT32_MIN ? 4096 : -width;
            }

            if (width > 4096)
                width = 4096;

            spec_length += (size_t)snprintf(specification + spec_length, sizeof(specification) - spec_length, "%d", width);
        } else {
            while (isdigit((unsigned char)*cursor)) {
                if (spec_length >= sizeof(specification) - 32) goto invalid_format;
                specification[spec_length++] = *cursor++;
            }
        }

        if (*cursor == '.') {
            specification[spec_length++] = *cursor++;

            if (*cursor == '*') {
                int32_t precision = (int32_t)arguments[argument_index++];
                ++cursor;

                if (precision < 0) {
                    --spec_length;
                } else {
                    if (precision > 4096)
                        precision = 4096;
                    spec_length += (size_t)snprintf(specification + spec_length, sizeof(specification) - spec_length, "%d", precision);
                }
            } else {
                while (isdigit((unsigned char)*cursor)) {
                    if (spec_length >= sizeof(specification) - 32) goto invalid_format;
                    specification[spec_length++] = *cursor++;
                }
            }
        }

        /* Limit numeric width/precision to avoid pathological libc work.
         * Dynamic values are already limited above. */
        unsigned number = 0;
        for (size_t i = 1; i < spec_length; ++i) {
            if (isdigit((unsigned char)specification[i])) {
                number = number * 10u + (unsigned)(specification[i] - '0');
                if (number > 4096) goto invalid_format;
            } else number = 0;
        }
        char length_modifier = '\0';

        if (cursor[0] == 'h' && cursor[1] == 'h') {
            length_modifier = 'H';
            cursor += 2;
        } else if (cursor[0] == 'l' && cursor[1] == 'l') {
            length_modifier = 'q';
            cursor += 2;
        } else if (cursor[0] == 'I' && cursor[1] == '6' && cursor[2] == '4') {
            length_modifier = 'q';
            cursor += 3;
        } else if (cursor[0] == 'I' && cursor[1] == '3' && cursor[2] == '2') {
            length_modifier = '\0';
            cursor += 3;
        } else if (strchr("hlzjtLw", *cursor) != NULL && *cursor != '\0') {
            length_modifier = *cursor++;
        }

        char conversion = *cursor;

        if (conversion == '\0') {
            output_append(&output, token_start, strlen(token_start));
            break;
        }

        ++cursor;
        if (!strchr("diuoxXfFeEgGaAcCsSpn", conversion)) goto invalid_format;
        if (conversion == 'n') goto invalid_format; /* UCRT disables printf %n by default. */
        if (strchr("sScC", conversion) && length_modifier && !strchr("hlw", length_modifier)) goto invalid_format;
        if (strchr("cC", conversion) && (conversion == 'C' || length_modifier == 'l' || length_modifier == 'w')) goto invalid_format;
        if (strchr("fFeEgGaA", conversion) && length_modifier && length_modifier != 'l' && length_modifier != 'L') goto invalid_format;
        if (conversion == 'p' && length_modifier) goto invalid_format;
        if (strchr("diuoxX", conversion) && (length_modifier == 'L' || length_modifier == 'w')) goto invalid_format;
        if (spec_length > sizeof(specification) - 4) goto invalid_format;

        if (length_modifier == 'q') {
            specification[spec_length++] = 'l';
            specification[spec_length++] = 'l';
        } else if (length_modifier == 'H') {
            specification[spec_length++] = 'h';
            specification[spec_length++] = 'h';
        } else if (length_modifier == 'h' && strchr("diuoxX", conversion)) {
            specification[spec_length++] = 'h';
        } else if (length_modifier == 'l') {
            if (strchr("diuoxX", conversion) != NULL) {
                if (length_modifier == 'l') {
                    conversion = conversion;
                } else {
                    specification[spec_length++] = length_modifier;
                }
            } else if (strchr("sScC", conversion) != NULL && length_modifier == 'l') {
                length_modifier = 'l';
            }
        } else if (length_modifier != '\0' && strchr("zjt", length_modifier) != NULL) {
            specification[spec_length++] = 'l';
            specification[spec_length++] = 'l';
        } else if (length_modifier == 'L') {
            length_modifier = '\0';
        } else if (length_modifier == 'w') {
            length_modifier = 'l';
        }

        if (conversion == 'S') {
            conversion = 's';
            if (length_modifier != 'h') length_modifier = 'l';
        } else if (conversion == 'C') {
            conversion = 'c';
            length_modifier = 'l';
        }

        specification[spec_length++] = conversion;
        specification[spec_length] = '\0';

        union format_argument argument = {.bits = arguments[argument_index++]};

        if (strchr("fFeEgGaA", conversion) != NULL) {
            uint64_t bits = argument.bits;
            memcpy(&argument.floating_value, &bits, sizeof(argument.floating_value));
        }

        if (strchr("di", conversion) != NULL) {
            if (length_modifier == '\0' || length_modifier == 'H' || length_modifier == 'h' || length_modifier == 'l')
                argument.signed_value = (int32_t)argument.bits;
        }

        if (length_modifier == 'l' && strchr("diuoxX", conversion) != NULL) {
            specification[spec_length - 1] = conversion;
            specification[spec_length] = '\0';
        }

        int result = format_conversion(&output, specification,
                                    conversion, length_modifier, argument);

        if (result < 0) {
            log_err(
                "vsprintf: conversion failed: "
                "caller=%p original=\"%.*s\" translated=\"%s\"",
                __builtin_return_address(0),
                (int)(cursor - token_start),
                token_start,
                specification
            );

            goto invalid_format;
        }
    }

    buffer[output.length < buffer_count ? output.length : buffer_count - 1] = '\0';

    if (output.length >= buffer_count)
        PATCH_RETURN_ERROR(-1);

    return output.length > INT32_MAX ? -1 : (int32_t)output.length;
invalid_format:
    buffer[0] = 0;
    PATCH_RETURN_ERROR(-1);
}

static int host_vsscanf(
    const char *input,
    const char *format,
    const uint64_t *arguments)
{
    struct {
        unsigned int gp_offset;
        unsigned int fp_offset;
        void *overflow_arg_area;
        void *reg_save_area;
    } state = {
        .gp_offset = 48,
        .fp_offset = 176,
        .overflow_arg_area = (void *)arguments,
        .reg_save_area = NULL,
    };

    va_list ap;

    _Static_assert(sizeof(ap) == sizeof(state),
                   "Unexpected SysV va_list layout");

    memcpy(&ap, &state, sizeof(ap));

    int result = vsscanf(input, format, ap);

    va_end(ap);

    return result;
}

static int translate_scan_format(
    char *output,
    const char *format)
{
    const char *p = format;
    char *out = output;

    while (*p) {
        if (*p != '%') {
            *out++ = *p++;
            continue;
        }

        *out++ = *p++;

        if (*p == '%') {
            *out++ = *p++;
            continue;
        }

        if (*p == '*')
            *out++ = *p++;

        while (isdigit((unsigned char)*p))
            *out++ = *p++;

        char length = 0;

        if (strncmp(p, "I64", 3) == 0) {
            length = 'q';
            p += 3;
        } else if (strncmp(p, "I32", 3) == 0) {
            p += 3;
        } else if (strncmp(p, "ll", 2) == 0) {
            length = 'q';
            p += 2;
        } else if (strncmp(p, "hh", 2) == 0) {
            length = 'H';
            p += 2;
        } else if (*p && strchr("hlLjztI", *p)) {
            length = *p++;
        }

        char conversion = *p;

        if (!conversion)
            return -1;

        ++p;

        if (strchr("diuoxXn", conversion)) {
            switch (length) {
            case 'q':
            case 'I':
                *out++ = 'l';
                *out++ = 'l';
                break;
            case 'H':
                *out++ = 'h';
                *out++ = 'h';
                break;
            case 'h':
            case 'j':
            case 'z':
            case 't':
                *out++ = length;
                break;
            case 'l':
            case 0:
                break;
            default:
                return -1;
            }
        } else if (strchr("fFeEgGaA", conversion)) {
            if (length == 'l' || length == 'L')
                *out++ = 'l';
            else if (length)
                return -1;
        } else if (strchr("sc[", conversion)) {
            if (length && length != 'h')
                return -1;
        } else if (conversion == 'p') {
            if (length)
                return -1;
        } else {
            return -1;
        }

        *out++ = conversion;

        if (conversion == '[') {
            if (*p == '^')
                *out++ = *p++;

            if (*p == ']')
                *out++ = *p++;

            while (*p && *p != ']')
                *out++ = *p++;

            if (!*p)
                return -1;

            *out++ = *p++;
        }
    }

    *out = '\0';
    return 0;
}

static int32_t PE_MS_ABI runtime_stdio_common_vsscanf(
    uint64_t options,
    const char *input,
    size_t input_count,
    const char *format,
    void *locale,
    const uint64_t *arguments)
{
    if (!input || !format)
        PATCH_RETURN_ERROR(-1);

    log_dbg(
        "vsscanf: caller=%p options=0x%lx "
        "format=\"%s\" input_count=%zu",
        __builtin_return_address(0),
        (unsigned long)options,
        format,
        input_count
    );

    /* Secure scanf variants have additional arguments. */
    if ((options & 1) || locale != NULL) {
        log_err("vsscanf: unsupported options or locale");
        return -1;
    }

    char native_format[512];

    if (strlen(format) >= sizeof(native_format) / 2)
        PATCH_RETURN_ERROR(-1);

    if (translate_scan_format(native_format, format) < 0) {
        log_err("vsscanf: unsupported format \"%s\"", format);
        return -1;
    }

    char *temporary = NULL;

    if (input_count != SIZE_MAX) {
        size_t length = strnlen(input, input_count);

        temporary = malloc(length + 1);
        if (!temporary)
            PATCH_RETURN_ERROR(-1);

        memcpy(temporary, input, length);
        temporary[length] = '\0';

        input = temporary;
    }

    log_dbg("vsscanf: input=\"%.256s\" native_format=\"%s\"",
            input, native_format);

    int result = host_vsscanf(
        input,
        native_format,
        arguments
    );

    log_dbg("vsscanf: result=%d", result);

    free(temporary);

    return result;
}

static int wide_parse_decimal(const uint16_t **cursor)
{
    int value = 0;
    while (**cursor >= '0' && **cursor <= '9') {
        int digit = **cursor - '0';
        if (value > (INT32_MAX - digit) / 10)
            return -1;
        value = value * 10 + digit;
        ++*cursor;
    }
    return value;
}

static int32_t PE_MS_ABI runtime_stdio_common_vswprintf_s(
    uint64_t options, uint16_t *buffer, size_t buffer_count,
    const uint16_t *format, void *locale, const uint64_t *arguments)
{
    const uint16_t *p = format;
    size_t used = 0, index = 0;
    const char *reason = "invalid arguments";

    if (!buffer || !buffer_count || !format)
        goto fail;
    if (locale) {
        reason = "custom locale unsupported";
        goto fail;
    }

    size_t limit = buffer_count - 1;
    if (limit > INT32_MAX)
        limit = INT32_MAX;

    while (*p) {
        reason = "output buffer too small";
        if (*p != '%') {
            if (used == limit)
                goto fail;
            buffer[used++] = *p++;
            continue;
        }
        ++p;
        if (*p == '%') {
            if (used == limit)
                goto fail;
            buffer[used++] = *p++;
            continue;
        }

        char spec[16] = "%";
        size_t n = 1;
        int left = 0, width = 0, precision = -1;
        char length = 0;
        reason = "invalid format or missing arguments";

        while (*p && *p < 128 && strchr("-+ #0", (int)*p)) {
            if (*p == '-')
                left = 1;
            if (!strchr(spec, (int)*p)) {
                spec[n++] = (char)*p;
                spec[n] = 0;
            }
            ++p;
        }
        if (*p == '*') {
            if (!arguments)
                goto fail;
            width = (int32_t)arguments[index++];
            ++p;
            if (width == INT32_MIN)
                goto fail;
            if (width < 0) {
                left = 1;
                width = -width;
            }
        } else if ((width = wide_parse_decimal(&p)) < 0) {
            goto fail;
        }

        if (*p == '.') {
            ++p;
            if (*p == '*') {
                if (!arguments)
                    goto fail;
                precision = (int32_t)arguments[index++];
                ++p;
                if (precision < 0)
                    precision = -1;
            } else if ((precision = wide_parse_decimal(&p)) < 0) {
                goto fail;
            }
        }

        if (*p == 'h' && p[1] == 'h') {
            length = 'H'; p += 2;
        } else if (*p == 'l' && p[1] == 'l') {
            length = 'q'; p += 2;
        } else if (*p == 'I') {
            ++p;
            if (*p == '6' && p[1] == '4') {
                length = 'q'; p += 2;
            } else if (*p == '3' && p[1] == '2') {
                p += 2;
            } else {
                length = 'q';
            }
        } else if (*p && *p < 128 && strchr("hlwzjtL", (int)*p)) {
            length = (char)*p++;
        }

        if (!*p || *p > 127 || !arguments)
            goto fail;
        char conversion = (char)*p++;
        uint64_t bits = arguments[index++];
        size_t start = used;
        size_t remaining = limit - used;
        reason = "output buffer too small";
        if ((size_t)width > remaining)
            goto fail;

        if (strchr("sScC", conversion)) {
            reason = "unsupported string length modifier or NULL string";
            if (length && length != 'h' && length != 'l' && length != 'w')
                goto fail;
            int wide = length == 'l' || length == 'w' ||
                (length == 0 && ((options & 4) != 0) ==
                 (conversion == 's' || conversion == 'c'));
            int string = conversion == 's' || conversion == 'S';
            size_t max = precision < 0 ? SIZE_MAX : (size_t)precision;
            if (!string) {
                uint16_t ch = wide ? (uint16_t)bits : (uint8_t)bits;
                if (!wide && ch > 127) {
                    reason = "non-ASCII narrow character unsupported";
                    goto fail;
                }
                reason = "output buffer too small";
                if (!remaining)
                    goto fail;
                buffer[used++] = ch;
            } else if (!bits) {
                goto fail;
            } else if (wide) {
                const uint16_t *s = (const uint16_t *)(uintptr_t)bits;
                reason = "output buffer too small";
                while (used - start < max && *s) {
                    if (used == limit)
                        goto fail;
                    buffer[used++] = *s++;
                }
            } else {
                const char *s = (const char *)(uintptr_t)bits;
                mbstate_t state = {0};
                while (used - start < max && *s) {
                    wchar_t wc;
                    size_t bytes = mbrtowc(&wc, s, MB_CUR_MAX, &state);
                    if (bytes == (size_t)-1 || bytes == (size_t)-2 || !bytes ||
                        (uint32_t)wc > 0x10ffff ||
                        ((uint32_t)wc >= 0xd800 && (uint32_t)wc <= 0xdfff)) {
                        reason = "invalid narrow string encoding";
                        goto fail;
                    }
                    uint32_t cp = (uint32_t)wc;
                    size_t units = cp > 0xffff ? 2 : 1;
                    if (units > max - (used - start))
                        break;
                    reason = "output buffer too small";
                    if (units > limit - used)
                        goto fail;
                    if (units == 2) {
                        cp -= 0x10000;
                        buffer[used++] = (uint16_t)(0xd800 + (cp >> 10));
                        buffer[used++] = (uint16_t)(0xdc00 + (cp & 0x3ff));
                    } else {
                        buffer[used++] = (uint16_t)cp;
                    }
                    s += bytes;
                }
            }

            size_t count = used - start;
            size_t padding = (size_t)width > count ? (size_t)width - count : 0;
            reason = "output buffer too small";
            if (padding > limit - used)
                goto fail;
            if (!left)
                memmove(buffer + start + padding, buffer + start,
                        count * sizeof(*buffer));
            size_t pos = left ? used : start;
            for (size_t i = 0; i < padding; ++i)
                buffer[pos + i] = ' ';
            used += padding;
            continue;
        }

        /* Numeric arguments are passed to libc using host-compatible types. */
        if (left && !strchr(spec, '-'))
            spec[n++] = '-';
        spec[n++] = '*';
        spec[n++] = '.';
        spec[n++] = '*';
        char *text = NULL;
        int result;
        reason = "unsupported numeric format";
        if (strchr("diuoxX", conversion) || conversion == 'p') {
            if (length == 'L' || length == 'w')
                goto fail;
            int is64 = length && strchr("qzjt", length) != NULL;
            spec[n++] = 'l'; spec[n++] = 'l';
            if (conversion == 'p') {
                if (length)
                    goto fail;
                conversion = 'X';
                precision = 16;
                is64 = 1;
            }
            spec[n++] = conversion;
            spec[n] = 0;
            if (precision >= 0 && (size_t)precision > remaining) {
                reason = "output buffer too small";
                goto fail;
            }
            if (conversion == 'd' || conversion == 'i') {
                int64_t value = is64 ? (int64_t)bits :
                    length == 'H' ? (int8_t)bits :
                    length == 'h' ? (int16_t)bits : (int32_t)bits;
                result = asprintf(&text, spec, width, precision, (long long)value);
            } else {
                uint64_t value = is64 ? bits : length == 'H' ? (uint8_t)bits :
                    length == 'h' ? (uint16_t)bits : (uint32_t)bits;
                result = asprintf(&text, spec, width, precision, (unsigned long long)value);
            }
        } else if (strchr("fFeEgGaA", conversion)) {
            if (length && length != 'l' && length != 'L')
                goto fail;
            if (precision >= 0 && (size_t)precision > remaining) {
                reason = "numeric precision exceeds output capacity";
                goto fail;
            }
            double value;
            memcpy(&value, &bits, sizeof(value));
            spec[n++] = conversion;
            spec[n] = 0;
            result = asprintf(&text, spec, width, precision, value);
        } else {
            goto fail; /* Includes %n, forbidden in secure printf. */
        }
        reason = "numeric formatting failed";
        if (result < 0)
            goto fail;
        if ((size_t)result > remaining) {
            free(text);
            reason = "output buffer too small";
            goto fail;
        }
        for (int i = 0; i < result; ++i) {
            if ((unsigned char)text[i] > 127) {
                free(text);
                reason = "non-ASCII numeric output unsupported";
                goto fail;
            }
            buffer[used++] = (uint8_t)text[i];
        }
        free(text);
    }

    buffer[used] = 0;
    return (int32_t)used;

fail:
    if (buffer && buffer_count)
        buffer[0] = 0;
    log_err("vswprintf_s: caller=%p options=%#llx count=%zu offset=%zu: %s",
            __builtin_return_address(0), (unsigned long long)options,
            buffer_count, format && p ? (size_t)(p - format) : 0, reason);
    return -1;
}

static int32_t PE_MS_ABI runtime_stdio_common_vsprintf_s(uint64_t options, char *buffer, size_t count,
    const char *format, void *locale, const uint64_t *arguments)
{
    int32_t rc = runtime_stdio_common_vsprintf(options, buffer, count, format, locale, arguments);
    if (rc < 0 && buffer && count) buffer[0] = 0;
    return rc;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsprintf", runtime_stdio_common_vsprintf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswprintf", runtime_stdio_common_vswprintf_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswprintf_s", runtime_stdio_common_vswprintf_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsscanf", runtime_stdio_common_vsscanf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsprintf_s", runtime_stdio_common_vsprintf_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
