#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"
#include "processenvironment.h"

static char crt_command_line_a[32768];
static pthread_once_t crt_command_line_once = PTHREAD_ONCE_INIT;
static bool command_line_append_char(size_t *length, char value)
{
    if (*length + 1 >= sizeof(crt_command_line_a))
        return false;

    crt_command_line_a[(*length)++] = value;

    return true;
}

static bool command_line_append_repeated(size_t *length, char value, size_t count)
{
    for (size_t index = 0; index < count; ++index) {
        if (!command_line_append_char(length, value))
            return false;
    }

    return true;
}

static bool command_line_append_quoted_program_name(size_t *length, const char *program_name)
{
    if (!command_line_append_char(length, '"'))
        return false;

    const char *cursor = program_name;

    while (*cursor != '\0') {
        size_t backslash_count = 0;

        while (cursor[backslash_count] == '\\')
            ++backslash_count;

        cursor += backslash_count;

        if (*cursor == '\0') {
            if (!command_line_append_repeated(length, '\\', backslash_count * 2))
                return false;

            break;
        }

        if (*cursor == '"') {
            if (!command_line_append_repeated(length, '\\', backslash_count * 2 + 1) || !command_line_append_char(length, '"'))
                return false;

            ++cursor;
            continue;
        }

        if (!command_line_append_repeated(length, '\\', backslash_count))
            return false;

        if (!command_line_append_char(length, *cursor++))
            return false;
    }

    if (!command_line_append_char(length, '"'))
        return false;

    return true;
}

static void initialize_command_line_a(void)
{
    const char *program_name = getenv("PE_LOADER_ARGV0");
    const char *arguments = getenv("PE_LOADER_ARGS");

    if (program_name == NULL)
        program_name = "";

    if (arguments == NULL)
        arguments = "";

    size_t length = 0;

    if (!command_line_append_quoted_program_name(&length, program_name)) {
        crt_command_line_a[0] = '\0';
        return;
    }

    if (*arguments != '\0' && !command_line_append_char(&length, ' ')) {
        crt_command_line_a[0] = '\0';
        return;
    }

    size_t argument_length = strlen(arguments);

    if (argument_length >= sizeof(crt_command_line_a) - length) {
        crt_command_line_a[0] = '\0';
        return;
    }

    memcpy(&crt_command_line_a[length], arguments, argument_length + 1);
}

char *PE_MS_ABI GetCommandLineA(void)
{
    (void)pthread_once(&crt_command_line_once, initialize_command_line_a);

    return crt_command_line_a;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-processenvironment-l1-1-0.dll", "GetCommandLineA", GetCommandLineA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
