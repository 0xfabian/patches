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

typedef int32_t(PE_MS_ABI *pe_initializer_fn)(void);
typedef void(PE_MS_ABI *pe_void_initializer_fn)(void);
typedef void(PE_MS_ABI *pe_thread_exit_callback_fn)(void);

static _Atomic int32_t crt_app_type;
static _Atomic int32_t crt_file_mode = 0x4000;
static _Atomic int32_t crt_new_mode;
static int32_t crt_commit_mode;
static _Atomic int32_t crt_narrow_argv_mode;
static _Thread_local int32_t crt_thread_locale_mode = 2;
static char **crt_argv_pointer;
static int32_t crt_argc;
static char *crt_environment[] = {NULL};
static int crt_arguments_initialized;
static char crt_command_line_a[32768];
static pthread_once_t crt_command_line_once = PTHREAD_ONCE_INIT;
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

static void *PE_MS_ABI runtime_memset(void *destination, int value, size_t size)
{
    if ((uintptr_t)destination < 0x1000000 && size != 0) {
        log_err(
            "INVALID MEMSET: caller=%p dest=%p value=0x%x size=0x%zx",
            __builtin_return_address(0),
            destination,
            value,
            size
        );
    }

    return memset(destination, value, size);
}

static void *PE_MS_ABI runtime_memcpy(void *destination, const void *source, size_t size)
{
    return memcpy(destination, source, size);
}

static void *PE_MS_ABI runtime_memmove(void *destination, const void *source, size_t size)
{
    return memmove(destination, source, size);
}

static void *PE_MS_ABI runtime_memchr(const void *memory, int value, size_t size)
{
    return memchr(memory, value, size);
}

static int32_t PE_MS_ABI runtime_memcmp(const void *left, const void *right, size_t size)
{
    return memcmp(left, right, size);
}

static char *PE_MS_ABI runtime_strchr(const char *text, int value)
{
    return (char *)strchr(text, value);
}

static char *PE_MS_ABI runtime_strrchr(const char *text, int value)
{
    return (char *)strrchr(text, value);
}

static char *PE_MS_ABI runtime_strstr(const char *text, const char *needle)
{
    return (char *)strstr(text, needle);
}

static uint16_t *PE_MS_ABI runtime_wcsrchr(const uint16_t *text, int value)
{
    if (text == NULL || value < 0 || value > UINT16_MAX)
        return NULL;

    uint16_t character = (uint16_t)value;
    const uint16_t *match = NULL;

    do {
        if (*text == character)
            match = text;
    } while (*text++ != 0);

    return (uint16_t *)match;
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

static void PE_MS_ABI _set_app_type(int32_t app_type)
{
    atomic_store_explicit(&crt_app_type, app_type, memory_order_relaxed);
}

static int32_t PE_MS_ABI _set_fmode(int32_t mode)
{
    if (mode != 0x4000 && mode != 0x8000 && mode != 0x10000)
        return 22;

    atomic_store_explicit(&crt_file_mode, mode, memory_order_relaxed);

    return 0;
}

static int32_t PE_MS_ABI _set_new_mode(int32_t mode)
{
    if (mode != 0 && mode != 1)
        PATCH_RETURN_ERROR(-1);

    return atomic_exchange_explicit(&crt_new_mode, mode, memory_order_relaxed);
}

static int32_t *PE_MS_ABI __p__commode(void)
{
    return &crt_commit_mode;
}

typedef void (PE_MS_ABI *crt_exit_callback)(void);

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
            capacity * sizeof(*callbacks)
        );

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

static __attribute__((sysv_abi, noipa)) int32_t host_configthreadlocale(int32_t mode)
{
    int32_t previous_mode = crt_thread_locale_mode;

    if (mode == 0)
        return previous_mode;

    if (mode != 1 && mode != 2)
        return -1;

    crt_thread_locale_mode = mode;

    return previous_mode;
}

static int32_t PE_MS_ABI _configthreadlocale(int32_t mode)
{
    return host_configthreadlocale(mode);
}

/* Windows UCRT lconv, including its UTF-16 extensions. The host libc
 * structure has a different layout and must not be returned to the guest.
 */
struct guest_lconv {
    char *decimal_point;
    char *thousands_sep;
    char *grouping;
    char *int_curr_symbol;
    char *currency_symbol;
    char *mon_decimal_point;
    char *mon_thousands_sep;
    char *mon_grouping;
    char *positive_sign;
    char *negative_sign;
    char int_frac_digits;
    char frac_digits;
    char p_cs_precedes;
    char p_sep_by_space;
    char n_cs_precedes;
    char n_sep_by_space;
    char p_sign_posn;
    char n_sign_posn;
    uint16_t *wide_decimal_point;
    uint16_t *wide_thousands_sep;
    uint16_t *wide_int_curr_symbol;
    uint16_t *wide_currency_symbol;
    uint16_t *wide_mon_decimal_point;
    uint16_t *wide_mon_thousands_sep;
    uint16_t *wide_positive_sign;
    uint16_t *wide_negative_sign;
};

_Static_assert(sizeof(struct guest_lconv) == 0x98, "lconv ABI");
_Static_assert(offsetof(struct guest_lconv, int_frac_digits) == 0x50, "lconv monetary ABI");
_Static_assert(offsetof(struct guest_lconv, wide_decimal_point) == 0x58, "lconv wide ABI");
_Static_assert(offsetof(struct guest_lconv, wide_negative_sign) == 0x90, "lconv wide sign ABI");

static char crt_locale_decimal_point[] = ".";
static char crt_locale_empty[] = "";
static uint16_t crt_locale_wide_decimal_point[] = {'.', 0};
static uint16_t crt_locale_wide_empty[] = {0};

/* The guest CRT currently models the default C locale. Monetary fields
 * which are not applicable use the Windows signed-char maximum (127).
 */
static struct guest_lconv crt_locale_conventions = {
    .decimal_point = crt_locale_decimal_point,
    .thousands_sep = crt_locale_empty,
    .grouping = crt_locale_empty,
    .int_curr_symbol = crt_locale_empty,
    .currency_symbol = crt_locale_empty,
    .mon_decimal_point = crt_locale_empty,
    .mon_thousands_sep = crt_locale_empty,
    .mon_grouping = crt_locale_empty,
    .positive_sign = crt_locale_empty,
    .negative_sign = crt_locale_empty,
    .int_frac_digits = 127,
    .frac_digits = 127,
    .p_cs_precedes = 127,
    .p_sep_by_space = 127,
    .n_cs_precedes = 127,
    .n_sep_by_space = 127,
    .p_sign_posn = 127,
    .n_sign_posn = 127,
    .wide_decimal_point = crt_locale_wide_decimal_point,
    .wide_thousands_sep = crt_locale_wide_empty,
    .wide_int_curr_symbol = crt_locale_wide_empty,
    .wide_currency_symbol = crt_locale_wide_empty,
    .wide_mon_decimal_point = crt_locale_wide_empty,
    .wide_mon_thousands_sep = crt_locale_wide_empty,
    .wide_positive_sign = crt_locale_wide_empty,
    .wide_negative_sign = crt_locale_wide_empty,
};

static struct guest_lconv *PE_MS_ABI runtime_localeconv(void)
{
    return &crt_locale_conventions;
}

static bool is_command_line_space(char value)
{
    return value == ' ' || value == '\t';
}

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

static char *PE_MS_ABI GetCommandLineA(void)
{
    (void)pthread_once(&crt_command_line_once, initialize_command_line_a);

    return crt_command_line_a;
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

/* Microsoft AMD64 _JUMP_BUFFER, not the host libc jmp_buf. */
struct __attribute__((aligned(16))) guest_jump_buffer {
    uint64_t frame, rbx, rsp, rbp, rsi, rdi;
    uint64_t r12, r13, r14, r15, rip;
    uint32_t mxcsr;
    uint16_t fpcsr, spare;
    uint8_t xmm[10][16];
};

_Static_assert(sizeof(struct guest_jump_buffer) == 0x100, "jmp_buf ABI");
_Static_assert(offsetof(struct guest_jump_buffer, rsp) == 0x10, "RSP ABI");
_Static_assert(offsetof(struct guest_jump_buffer, rip) == 0x50, "RIP ABI");
_Static_assert(offsetof(struct guest_jump_buffer, mxcsr) == 0x58, "MXCSR ABI");
_Static_assert(offsetof(struct guest_jump_buffer, fpcsr) == 0x5c, "FPCSR ABI");
_Static_assert(offsetof(struct guest_jump_buffer, xmm) == 0x60, "XMM ABI");

/* No compiler prologue, wrapper, or logging call may change the saved state.
 * The observed guest caller explicitly passes its frame in RDX.
 * This saves context only; Windows SEH-aware longjmp is a separate operation.
 */
extern int32_t PE_MS_ABI runtime_intrinsic_setjmp(
    struct guest_jump_buffer *buffer, void *frame) __attribute__((returns_twice));

__asm__(
    ".pushsection .text\n"
    ".p2align 4\n"
    ".globl runtime_intrinsic_setjmp\n"
    ".hidden runtime_intrinsic_setjmp\n"
    ".type runtime_intrinsic_setjmp, @function\n"
    "runtime_intrinsic_setjmp:\n"
    "movq %rdx, 0x00(%rcx)\n"
    "movq %rbx, 0x08(%rcx)\n"
    "leaq 8(%rsp), %rax\n"
    "movq %rax, 0x10(%rcx)\n"
    "movq %rbp, 0x18(%rcx)\n"
    "movq %rsi, 0x20(%rcx)\n"
    "movq %rdi, 0x28(%rcx)\n"
    "movq %r12, 0x30(%rcx)\n"
    "movq %r13, 0x38(%rcx)\n"
    "movq %r14, 0x40(%rcx)\n"
    "movq %r15, 0x48(%rcx)\n"
    "movq (%rsp), %rax\n"
    "movq %rax, 0x50(%rcx)\n"
    "stmxcsr 0x58(%rcx)\n"
    "fnstcw 0x5c(%rcx)\n"
    "movw $0, 0x5e(%rcx)\n"
    "movdqu %xmm6, 0x60(%rcx)\n"
    "movdqu %xmm7, 0x70(%rcx)\n"
    "movdqu %xmm8, 0x80(%rcx)\n"
    "movdqu %xmm9, 0x90(%rcx)\n"
    "movdqu %xmm10, 0xa0(%rcx)\n"
    "movdqu %xmm11, 0xb0(%rcx)\n"
    "movdqu %xmm12, 0xc0(%rcx)\n"
    "movdqu %xmm13, 0xd0(%rcx)\n"
    "movdqu %xmm14, 0xe0(%rcx)\n"
    "movdqu %xmm15, 0xf0(%rcx)\n"
    "xorl %eax, %eax\n"
    "ret\n"
    ".size runtime_intrinsic_setjmp, .-runtime_intrinsic_setjmp\n"
    ".popsection\n"
);

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_initterm_e", _initterm_e, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_initterm", _initterm, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "memset", runtime_memset, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "memcpy", runtime_memcpy, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "memmove", runtime_memmove, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "memchr", runtime_memchr, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "memcmp", runtime_memcmp, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "strchr", runtime_strchr, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "strrchr", runtime_strrchr, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "strstr", runtime_strstr, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "wcsrchr", runtime_wcsrchr, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strlen", runtime_strlen, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "wcslen", runtime_wcslen, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "_strnicmp", runtime_strnicmp, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-string-l1-1-0.dll", "strcmp", runtime_strcmp, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-processenvironment-l1-1-0.dll", "GetCommandLineA", GetCommandLineA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_get_narrow_winmain_command_line", _get_narrow_winmain_command_line, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_set_app_type", _set_app_type, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "_set_fmode", _set_fmode, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-heap-l1-1-0.dll", "_set_new_mode", _set_new_mode, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-stdio-l1-1-0.dll", "__p__commode", __p__commode, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_crt_atexit", _crt_atexit, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_register_thread_local_exe_atexit_callback", _register_thread_local_exe_atexit_callback, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_configure_narrow_argv", _configure_narrow_argv, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-locale-l1-1-0.dll", "_configthreadlocale", _configthreadlocale, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-locale-l1-1-0.dll", "localeconv", runtime_localeconv, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_initialize_narrow_environment", _initialize_narrow_environment, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "__p___argv", __p___argv, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "__p___argc", __p___argc, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_set_errno", crt_set_errno, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_get_errno", crt_get_errno, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-runtime-l1-1-0.dll", "_errno", crt_errno, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "__intrinsic_setjmp", runtime_intrinsic_setjmp, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
