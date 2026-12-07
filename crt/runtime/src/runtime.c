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

typedef int32_t(PE_MS_ABI *pe_initializer_fn)(void);
typedef void(PE_MS_ABI *pe_void_initializer_fn)(void);
typedef void(PE_MS_ABI *pe_thread_exit_callback_fn)(void);

static _Atomic int32_t crt_app_type;
static _Atomic int32_t crt_narrow_argv_mode;
static char **crt_argv_pointer;
static int32_t crt_argc;
static char *crt_environment[] = {NULL};
static int crt_arguments_initialized;
static _Thread_local pe_thread_exit_callback_fn crt_thread_exit_callbacks[256];
static _Thread_local size_t crt_thread_exit_callback_count;

static int32_t PE_MS_ABI _initterm_e(pe_initializer_fn *first, pe_initializer_fn *last)
{
    pe_initializer_fn *volatile cursor = first;
    pe_initializer_fn *volatile end = last;
    size_t invoked = 0;

    log_info("CRT fallible initializer table started");

    while (cursor != end) {
        pe_initializer_fn initializer = *cursor;
        cursor += 1;

        if (initializer == NULL)
            continue;

        int32_t result = initializer();
        ++invoked;

        if (result != 0) {
            log_warn("CRT fallible initializer #%zu returned 0x%08" PRIx32, invoked, (uint32_t)result);
            return result;
        }
    }

    log_info("CRT fallible initializer table completed: %zu callbacks", invoked);

    return 0;
}

static void PE_MS_ABI _initterm(pe_void_initializer_fn *first, pe_void_initializer_fn *last)
{
    pe_void_initializer_fn *volatile cursor = first;
    pe_void_initializer_fn *volatile end = last;
    size_t invoked = 0;

    log_info("CRT initializer table started");

    while (cursor != end) {
        pe_void_initializer_fn initializer = *cursor;
        cursor += 1;

        if (initializer != NULL) {
            initializer();
            ++invoked;
        }
    }

    log_info("CRT initializer table completed: %zu callbacks", invoked);
}
static void PE_MS_ABI _set_app_type(int32_t app_type)
{
    atomic_store_explicit(&crt_app_type, app_type, memory_order_relaxed);
}
typedef void(PE_MS_ABI *crt_exit_callback)(void);

static pthread_mutex_t crt_exit_lock = PTHREAD_MUTEX_INITIALIZER;

static crt_exit_callback *crt_exit_callbacks;
static size_t crt_exit_callback_count;
static size_t crt_exit_callback_capacity;

static int32_t PE_MS_ABI _crt_atexit(crt_exit_callback callback)
{
    if (callback == NULL) {
        log_err("_crt_atexit: NULL callback");
        return -1;
    }

    pthread_mutex_lock(&crt_exit_lock);

    if (crt_exit_callback_count == crt_exit_callback_capacity) {
        size_t capacity = crt_exit_callback_capacity
                              ? crt_exit_callback_capacity * 2
                              : 256;

        if (capacity < crt_exit_callback_capacity ||
            capacity > SIZE_MAX / sizeof(*crt_exit_callbacks)) {
            pthread_mutex_unlock(&crt_exit_lock);
            log_err("_crt_atexit: capacity overflow");
            return -1;
        }

        crt_exit_callback *callbacks = realloc(
            crt_exit_callbacks,
            capacity * sizeof(*callbacks));

        if (callbacks == NULL) {
            pthread_mutex_unlock(&crt_exit_lock);
            log_err("_crt_atexit: allocation failed");
            return -1;
        }

        crt_exit_callbacks = callbacks;
        crt_exit_callback_capacity = capacity;

        log_dbg("_crt_atexit: expanded capacity to %zu", capacity);
    }

    crt_exit_callbacks[crt_exit_callback_count++] = callback;

    pthread_mutex_unlock(&crt_exit_lock);

    return 0;
}

static __attribute__((sysv_abi, noipa)) int32_t host_register_thread_exit_callback(pe_thread_exit_callback_fn callback)
{
    if (callback == NULL || crt_thread_exit_callback_count == sizeof(crt_thread_exit_callbacks) / sizeof(crt_thread_exit_callbacks[0]))
        return -1;

    crt_thread_exit_callbacks[crt_thread_exit_callback_count++] = callback;

    return 0;
}

static int32_t PE_MS_ABI _register_thread_local_exe_atexit_callback(pe_thread_exit_callback_fn callback)
{
    return host_register_thread_exit_callback(callback);
}

static int32_t PE_MS_ABI _configure_narrow_argv(int32_t mode)
{
    atomic_store_explicit(&crt_narrow_argv_mode, mode, memory_order_relaxed);

    return 0;
}
static bool is_command_line_space(char value)
{
    return value == ' ' || value == '\t';
}
static char *PE_MS_ABI _get_narrow_winmain_command_line(void)
{
    char *cursor = GetCommandLineA();
    int in_quotes = 0;

    while (*cursor != '\0') {
        if (*cursor == ' ' || *cursor == '\t') {
            if (!in_quotes)
                break;

            ++cursor;
            continue;
        }

        if (*cursor == '\\') {
            size_t backslashes = 0;

            while (cursor[backslashes] == '\\')
                ++backslashes;

            cursor += backslashes;

            if (*cursor == '"') {
                if ((backslashes & 1u) == 0)
                    in_quotes = !in_quotes;

                ++cursor;
            }

            continue;
        }

        if (*cursor == '"')
            in_quotes = !in_quotes;

        ++cursor;
    }

    while (*cursor == ' ' || *cursor == '\t')
        ++cursor;

    return cursor;
}

static size_t parse_windows_arguments(char *text, char **arguments, size_t capacity)
{
    char *read = text;
    char *write = text;
    size_t count = 0;

    while (*read != '\0') {
        while (is_command_line_space(*read))
            ++read;

        if (*read == '\0')
            break;

        if (count >= capacity)
            return SIZE_MAX;

        arguments[count++] = write;
        bool quoted = false;

        while (*read != '\0') {
            size_t backslash_count = 0;

            while (read[backslash_count] == '\\')
                ++backslash_count;

            read += backslash_count;

            if (*read == '"') {
                for (size_t index = 0; index < backslash_count / 2; ++index)
                    *write++ = '\\';

                if ((backslash_count & 1u) != 0) {
                    *write++ = '"';
                    ++read;
                } else {
                    ++read;

                    if (quoted && *read == '"') {
                        *write++ = '"';
                        ++read;
                    } else {
                        quoted = !quoted;
                    }
                }

                continue;
            }

            for (size_t index = 0; index < backslash_count; ++index)
                *write++ = '\\';

            if (*read == '\0')
                break;

            if (!quoted && is_command_line_space(*read)) {
                while (is_command_line_space(*read))
                    ++read;

                break;
            }

            *write++ = *read++;
        }

        *write++ = '\0';
    }

    arguments[count] = NULL;

    return count;
}

static int initialize_crt_arguments(void)
{
    if (crt_arguments_initialized)
        return 0;

    const char *argv0 = getenv("PE_LOADER_ARGV0");
    const char *raw_arguments = getenv("PE_LOADER_ARGS");

    if (argv0 == NULL)
        argv0 = "";

    if (raw_arguments == NULL)
        raw_arguments = "";

    size_t arguments_size = strlen(raw_arguments);

    if (arguments_size > 32767)
        return -1;

    char *arguments_copy = malloc(arguments_size + 1);
    size_t argument_capacity = arguments_size + 1;
    char **argument_vector = calloc(argument_capacity + 2, sizeof(*argument_vector));
    char *program_name = strdup(argv0);

    if (arguments_copy == NULL || argument_vector == NULL || program_name == NULL) {
        free(arguments_copy);
        free(argument_vector);
        free(program_name);
        return -1;
    }

    memcpy(arguments_copy, raw_arguments, arguments_size + 1);
    argument_vector[0] = program_name;
    size_t parsed_count = parse_windows_arguments(arguments_copy, &argument_vector[1], argument_capacity);

    if (parsed_count == SIZE_MAX || parsed_count >= INT32_MAX) {
        free(arguments_copy);
        free(argument_vector);
        free(program_name);
        return -1;
    }

    crt_argv_pointer = argument_vector;
    crt_argc = (int32_t)parsed_count + 1;
    crt_arguments_initialized = 1;

    return 0;
}

static int32_t PE_MS_ABI _initialize_narrow_environment(void)
{
    (void)crt_environment;

    return initialize_crt_arguments() == 0 ? 0 : 12;
}

static char ***PE_MS_ABI __p___argv(void)
{
    (void)initialize_crt_arguments();

    return &crt_argv_pointer;
}

static int32_t *PE_MS_ABI __p___argc(void)
{
    (void)initialize_crt_arguments();

    return &crt_argc;
}

static int PE_MS_ABI crt_set_errno(int value)
{
    errno = value;
    return 0;
}

static int PE_MS_ABI crt_get_errno(int *value)
{
    if (!value)
        return EINVAL;

    *value = errno;
    return 0;
}

static int *PE_MS_ABI crt_errno(void)
{
    return &errno;
}

typedef void(PE_MS_ABI *invalid_parameter_handler)(const uint16_t *expression, const uint16_t *function, const uint16_t *file, uint32_t line, uintptr_t reserved);
static _Atomic(invalid_parameter_handler) current_invalid_parameter_handler;
static invalid_parameter_handler PE_MS_ABI set_invalid_parameter_handler(invalid_parameter_handler handler)
{
    return atomic_exchange(&current_invalid_parameter_handler, handler);
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_initterm_e", _initterm_e, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_initterm", _initterm, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_get_narrow_winmain_command_line", _get_narrow_winmain_command_line, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_set_app_type", _set_app_type, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_crt_atexit", _crt_atexit, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_register_thread_local_exe_atexit_callback", _register_thread_local_exe_atexit_callback, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_configure_narrow_argv", _configure_narrow_argv, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_initialize_narrow_environment", _initialize_narrow_environment, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "__p___argv", __p___argv, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "__p___argc", __p___argc, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_set_errno", crt_set_errno, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_get_errno", crt_get_errno, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_errno", crt_errno, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_set_invalid_parameter_handler", set_invalid_parameter_handler, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
