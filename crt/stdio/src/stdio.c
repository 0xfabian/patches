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
#include <wctype.h>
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
        if (capacity)
            output[0] = 0;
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

        if ((size_t)result >= sizeof(temporary))
            return -1;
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

    if ((size_t)result >= sizeof(temporary))
        return -1;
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
            if (spec_length >= sizeof(specification) - 32)
                goto invalid_format;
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
                if (spec_length >= sizeof(specification) - 32)
                    goto invalid_format;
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
                    if (spec_length >= sizeof(specification) - 32)
                        goto invalid_format;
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
                if (number > 4096)
                    goto invalid_format;
            } else
                number = 0;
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
        if (!strchr("diuoxXfFeEgGaAcCsSpn", conversion))
            goto invalid_format;
        if (conversion == 'n')
            goto invalid_format; /* UCRT disables printf %n by default. */
        if (strchr("sScC", conversion) && length_modifier && !strchr("hlw", length_modifier))
            goto invalid_format;
        if (strchr("cC", conversion) && (conversion == 'C' || length_modifier == 'l' || length_modifier == 'w'))
            goto invalid_format;
        if (strchr("fFeEgGaA", conversion) && length_modifier && length_modifier != 'l' && length_modifier != 'L')
            goto invalid_format;
        if (conversion == 'p' && length_modifier)
            goto invalid_format;
        if (strchr("diuoxX", conversion) && (length_modifier == 'L' || length_modifier == 'w'))
            goto invalid_format;
        if (spec_length > sizeof(specification) - 4)
            goto invalid_format;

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
            if (length_modifier != 'h')
                length_modifier = 'l';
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
                specification);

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
        input_count);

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
        arguments);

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

/* scanf counts UTF-16 code units, not Linux wchar_t characters.  Widen one
 * code unit at a time for libc's numeric scanner; handle text outputs here. */
static int wide_scan_set_contains(const uint16_t *first, const uint16_t *last,
                                  uint16_t ch)
{
    int found = 0;
    for (const uint16_t *p = first; p < last;) {
        uint16_t lo = *p++;
        if (p + 1 < last && *p == '-') {
            uint16_t hi = p[1];
            p += 2;
            if (lo > hi) {
                uint16_t tmp = lo;
                lo = hi;
                hi = tmp;
            }
            if (ch >= lo && ch <= hi)
                found = 1;
        } else if (ch == lo) {
            found = 1;
        }
    }
    return found;
}

static int wide_scan_text_output(void *destination, const uint16_t *input,
                                 size_t count, int wide, int terminate)
{
    if (wide) {
        memcpy(destination, input, count * sizeof(*input));
        if (terminate)
            ((uint16_t *)destination)[count] = 0;
        return 0;
    }

    /* Use the host's current multibyte locale, as in the wide printf shim.
     * Build in a temporary buffer so invalid encodings do not partially write. */
    if (count > (SIZE_MAX - 1) / MB_CUR_MAX)
        return -1;
    char *text = malloc(count * MB_CUR_MAX + 1);
    if (!text)
        return -1;
    mbstate_t state = {0};
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t cp = input[i];
        if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < count &&
            input[i + 1] >= 0xdc00 && input[i + 1] <= 0xdfff) {
            cp = 0x10000 + ((cp - 0xd800) << 10) + (input[++i] - 0xdc00);
        } else if (cp >= 0xd800 && cp <= 0xdfff) {
            free(text);
            return -1;
        }
        size_t n = wcrtomb(text + used, (wchar_t)cp, &state);
        if (n == (size_t)-1) {
            free(text);
            return -1;
        }
        used += n;
    }
    if (terminate)
        text[used++] = 0;
    memcpy(destination, text, used);
    free(text);
    return 0;
}

static int32_t PE_MS_ABI runtime_stdio_common_vswscanf(
    uint64_t options, const uint16_t *input, size_t input_count,
    const uint16_t *format, void *locale, const uint64_t *arguments)
{
    /* 0x1 = secure scanf (extra size arguments), 0x2 = legacy wide specifiers. */
    if (!input || !format || (options & ~UINT64_C(2)) || locale) {
        log_err("vswscanf: invalid arguments or unsupported options/locale");
        return -1;
    }

    char debug_format[512];
    utf16_to_utf8(debug_format, sizeof(debug_format), format);
    log_dbg("vswscanf: caller=%p options=0x%lx format=\"%s\" input_count=%zu",
            __builtin_return_address(0), (unsigned long)options,
            debug_format, input_count);

    size_t size = 0;
    while (size < input_count && input[size])
        ++size;
    if (size > INT32_MAX || size > SIZE_MAX / sizeof(wchar_t) - 1)
        PATCH_RETURN_ERROR(-1);
    wchar_t *native = malloc((size + 1) * sizeof(*native));
    if (!native)
        PATCH_RETURN_ERROR(-1);
    for (size_t i = 0; i < size; ++i)
        native[i] = input[i];
    native[size] = 0;

    const uint16_t *p = format;
    size_t pos = 0, index = 0;
    int result = 0, assigned = 0, completed = 0;

    while (*p) {
        if (iswspace((wint_t)*p)) {
            do {
                ++p;
            } while (iswspace((wint_t)*p));
            while (pos < size && iswspace((wint_t)input[pos]))
                ++pos;
            continue;
        }
        if (*p != '%' || p[1] == '%') {
            uint16_t literal = *p++;
            if (literal == '%')
                ++p;
            if (pos == size)
                goto input_failure;
            if (input[pos] != literal)
                goto matching_failure;
            ++pos;
            continue;
        }
        ++p;
        int suppress = *p == '*';
        if (suppress)
            ++p;
        int has_width = *p >= '0' && *p <= '9';
        int width = wide_parse_decimal(&p);
        if (width < 0 || (has_width && !width))
            goto invalid_format;

        char length = 0;
        if (*p == 'h' && p[1] == 'h') {
            length = 'H';
            p += 2;
        } else if (*p == 'l' && p[1] == 'l') {
            length = 'q';
            p += 2;
        } else if (*p == 'I') {
            ++p;
            if (*p == '6' && p[1] == '4') {
                length = 'q';
                p += 2;
            } else if (*p == '3' && p[1] == '2')
                p += 2;
            else
                length = 'q';
        } else if (*p && *p < 128 && strchr("hlLjztwT", (int)*p)) {
            length = (char)*p++;
        }
        if (!*p || *p > 127)
            goto invalid_format;
        char conversion = (char)*p++;
        void *destination = NULL;
        if (!suppress) {
            if (!arguments || !arguments[index])
                goto invalid_format;
            destination = (void *)(uintptr_t)arguments[index++];
        }

        if (strchr("sScC[", conversion)) {
            int wide = (options & 2) && (conversion != 'S' && conversion != 'C');
            if (length == 'h')
                wide = 0;
            else if (length == 'l' || length == 'w' || length == 'T')
                wide = 1;
            else if (length)
                goto invalid_format;
            int character = conversion == 'c' || conversion == 'C';
            const uint16_t *first = NULL, *last = NULL;
            int invert = 0;
            if (conversion == '[') {
                if (*p == '^') {
                    invert = 1;
                    ++p;
                }
                first = p;
                if (*p == ']')
                    ++p;
                while (*p && *p != ']')
                    ++p;
                if (!*p)
                    goto invalid_format;
                last = p++;
            } else if (!character) {
                while (pos < size && iswspace((wint_t)input[pos]))
                    ++pos;
            }
            if (pos == size)
                goto input_failure;
            size_t limit = has_width ? (size_t)width : character ? 1
                                                                 : size - pos;
            size_t count = 0;
            while (count < limit && count < size - pos) {
                uint16_t ch = input[pos + count];
                if (conversion == '[' && wide_scan_set_contains(first, last, ch) == invert)
                    break;
                if (!character && conversion != '[' && iswspace((wint_t)ch))
                    break;
                ++count;
            }
            if (!count)
                goto matching_failure;
            if (character && count != limit)
                goto input_failure;
            if (!suppress && wide_scan_text_output(destination, input + pos,
                                                   count, wide, !character) < 0)
                goto matching_failure;
            pos += count;
            if (!suppress)
                ++assigned;
            ++completed;
            continue;
        }

        int integer = strchr("diuoxXn", conversion) != NULL;
        int floating = strchr("fFeEgGaA", conversion) != NULL;
        int pointer = conversion == 'p';
        if (!integer && !floating && !pointer)
            goto invalid_format;
        int is64 = length && strchr("qjzt", length) != NULL;
        if (integer && length && !strchr("Hhlqjzt", length))
            goto invalid_format;
        if (floating && length && length != 'l' && length != 'L')
            goto invalid_format;
        if (pointer && length)
            goto invalid_format;

        if (conversion == 'n') {
            if (has_width || suppress)
                goto invalid_format;
            if (is64) {
                int64_t v = (int64_t)pos;
                memcpy(destination, &v, sizeof(v));
            } else if (length == 'H') {
                int8_t v = (int8_t)pos;
                memcpy(destination, &v, sizeof(v));
            } else if (length == 'h') {
                int16_t v = (int16_t)pos;
                memcpy(destination, &v, sizeof(v));
            } else {
                int32_t v = (int32_t)pos;
                memcpy(destination, &v, sizeof(v));
            }
            ++completed;
            continue;
        }

        /* Use a single native numeric conversion, then %n to get the number
         * of consumed UTF-16 units. Never pass a Windows long* to Linux %ld. */
        wchar_t spec[32];
        size_t n = 0;
        spec[n++] = L'%';
        if (has_width) {
            int w = swprintf(spec + n, sizeof(spec) / sizeof(*spec) - n, L"%d", width);
            if (w < 0)
                goto invalid_format;
            n += (size_t)w;
        }
        if (integer) {
            spec[n++] = L'l';
            spec[n++] = L'l';
        }
        if (floating && length)
            spec[n++] = L'l'; /* Windows long double is double. */
        spec[n++] = (wchar_t)conversion;
        spec[n++] = L'%';
        spec[n++] = L'n';
        spec[n] = 0;
        int consumed = -1, rc;
        union {
            long long s;
            unsigned long long u;
            float f;
            double d;
            void *ptr;
        } value;
        if (pointer)
            rc = swscanf(native + pos, spec, &value.ptr, &consumed);
        else if (floating && length)
            rc = swscanf(native + pos, spec, &value.d, &consumed);
        else if (floating)
            rc = swscanf(native + pos, spec, &value.f, &consumed);
        else if (conversion == 'd' || conversion == 'i')
            rc = swscanf(native + pos, spec, &value.s, &consumed);
        else
            rc = swscanf(native + pos, spec, &value.u, &consumed);
        if (rc == EOF)
            goto input_failure;
        if (rc != 1 || consumed <= 0 || (size_t)consumed > size - pos)
            goto matching_failure;
        if (!suppress) {
            if (pointer)
                memcpy(destination, &value.ptr, sizeof(value.ptr));
            else if (floating) {
                if (length)
                    memcpy(destination, &value.d, sizeof(value.d));
                else
                    memcpy(destination, &value.f, sizeof(value.f));
            } else {
                uint64_t bits = conversion == 'd' || conversion == 'i' ? (uint64_t)value.s : (uint64_t)value.u;
                if (is64)
                    memcpy(destination, &bits, sizeof(bits));
                else if (length == 'H') {
                    uint8_t v = (uint8_t)bits;
                    memcpy(destination, &v, sizeof(v));
                } else if (length == 'h') {
                    uint16_t v = (uint16_t)bits;
                    memcpy(destination, &v, sizeof(v));
                } else {
                    uint32_t v = (uint32_t)bits;
                    memcpy(destination, &v, sizeof(v));
                }
            }
            ++assigned;
        }
        pos += (size_t)consumed;
        ++completed;
    }
matching_failure:
    result = assigned;
    goto done;
input_failure:
    result = completed ? assigned : EOF;
    goto done;
invalid_format:
    log_err("vswscanf: unsupported format or arguments at offset=%zu", (size_t)(p - format));
    result = -1;
done:
    free(native);
    log_dbg("vswscanf: result=%d", result);
    return result;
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
            length = 'H';
            p += 2;
        } else if (*p == 'l' && p[1] == 'l') {
            length = 'q';
            p += 2;
        } else if (*p == 'I') {
            ++p;
            if (*p == '6' && p[1] == '4') {
                length = 'q';
                p += 2;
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
            spec[n++] = 'l';
            spec[n++] = 'l';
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
                int64_t value = is64 ? (int64_t)bits : length == 'H' ? (int8_t)bits
                                                   : length == 'h'   ? (int16_t)bits
                                                                     : (int32_t)bits;
                result = asprintf(&text, spec, width, precision, (long long)value);
            } else {
                uint64_t value = is64 ? bits : length == 'H' ? (uint8_t)bits
                                           : length == 'h'   ? (uint16_t)bits
                                                             : (uint32_t)bits;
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
    if (rc < 0 && buffer && count)
        buffer[0] = 0;
    return rc;
}

#include <stdatomic.h>
static _Atomic int32_t crt_file_mode = 0x4000;
static int32_t crt_commit_mode;
static int32_t PE_MS_ABI _set_fmode(int32_t mode)
{
    if (mode != 0x4000 && mode != 0x8000 && mode != 0x10000)
        return 22;

    atomic_store_explicit(&crt_file_mode, mode, memory_order_relaxed);

    return 0;
}
static int32_t *PE_MS_ABI __p__commode(void)
{
    return &crt_commit_mode;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsprintf", runtime_stdio_common_vsprintf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswprintf", runtime_stdio_common_vswprintf_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswprintf_s", runtime_stdio_common_vswprintf_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsscanf", runtime_stdio_common_vsscanf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vswscanf", runtime_stdio_common_vswscanf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__stdio_common_vsprintf_s", runtime_stdio_common_vsprintf_s, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "_set_fmode", _set_fmode, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__p__commode", __p__commode, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
