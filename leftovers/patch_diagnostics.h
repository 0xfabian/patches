#ifndef LOADER_PATCH_DIAGNOSTICS_H
#define LOADER_PATCH_DIAGNOSTICS_H

#include <errno.h>
#include <stdlib.h>
#include <log.h>

/* Keep the original return value and errno. caller may be a native helper
 * rather than a guest address. Source location identifies the failing branch. */
#define PATCH_LOG(level, ...) do {                                    \
    int patch_log_errno = errno;                                      \
    log_##level(__VA_ARGS__);                                         \
    errno = patch_log_errno;                                          \
} while (0)

#define PATCH_RETURN_LOG(level, value, description) do {                            \
    __auto_type patch_diag_value = (value);                             \
    int patch_diag_errno = errno;                                      \
    log_##level("%s:%d %s: returning %s caller=%p",                     \
                __FILE__, __LINE__, __func__, description,                   \
                __builtin_return_address(0));                          \
    errno = patch_diag_errno;                                          \
    return patch_diag_value;                                           \
} while (0)

#define PATCH_RETURN_ERROR(value) PATCH_RETURN_LOG(err, value, #value)
#define PATCH_RETURN_WARN(value) PATCH_RETURN_LOG(warn, value, #value)

#define PATCH_ABORT() do {                                             \
    log_err("%s:%d %s: aborting caller=%p",                             \
            __FILE__, __LINE__, __func__, __builtin_return_address(0));  \
    abort();                                                          \
} while (0)

#endif
