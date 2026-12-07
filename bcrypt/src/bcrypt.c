#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/random.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"

#define STATUS_SUCCESS           ((int32_t)0)
#define STATUS_UNSUCCESSFUL      ((int32_t)UINT32_C(0xc0000001))
#define STATUS_INVALID_HANDLE    ((int32_t)UINT32_C(0xc0000008))
#define STATUS_INVALID_PARAMETER ((int32_t)UINT32_C(0xc000000d))
#define STATUS_NO_MEMORY         ((int32_t)UINT32_C(0xc0000017))
#define STATUS_ACCESS_VIOLATION  ((int32_t)UINT32_C(0xc0000005))
#define STATUS_NOT_SUPPORTED     ((int32_t)UINT32_C(0xc00000bb))
#define STATUS_NOT_FOUND         ((int32_t)UINT32_C(0xc0000225))

#define RNG_USE_ENTROPY_IN_BUFFER UINT32_C(1)
#define USE_SYSTEM_PREFERRED_RNG  UINT32_C(2)
#define RNG_PSEUDO_HANDLE         ((uintptr_t)0x81)

/* Only the RNG provider is implemented. Windows handles are opaque tokens;
 * validate against our registry instead of dereferencing guest handles. */
struct rng_provider {
    uintptr_t handle;
    struct rng_provider *next;
};

static pthread_mutex_t rng_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rng_provider *providers;
static uintptr_t next_handle = 0x10000;

static bool utf16_equals_ascii(const uint16_t *wide, const char *ascii)
{
    if (!wide)
        return false;
    while (*ascii) {
        if (*wide++ != (unsigned char)*ascii++)
            return false;
    }
    return *wide == 0;
}

static bool rng_handle_valid(uintptr_t handle)
{
    if (handle == RNG_PSEUDO_HANDLE)
        return true;
    bool found = false;
    pthread_mutex_lock(&rng_lock);
    for (struct rng_provider *p = providers; p; p = p->next) {
        if (p->handle == handle) {
            found = true;
            break;
        }
    }
    pthread_mutex_unlock(&rng_lock);
    return found;
}

static int32_t PE_MS_ABI BCryptOpenAlgorithmProvider(
    void **out, const uint16_t *algorithm,
    const uint16_t *implementation, uint32_t flags)
{
    if (!out || !algorithm)
        PATCH_RETURN_ERROR(STATUS_INVALID_PARAMETER);
    *out = NULL;
    if (flags != 0) {
        log_err("BCryptOpenAlgorithmProvider: unsupported flags=%#x", flags);
        return STATUS_NOT_SUPPORTED;
    }
    if (!utf16_equals_ascii(algorithm, "RNG")) {
        log_err("BCryptOpenAlgorithmProvider: unsupported algorithm, caller=%p", __builtin_return_address(0));
        return STATUS_NOT_SUPPORTED;
    }
    if (implementation && !utf16_equals_ascii(implementation, "Microsoft Primitive Provider")) {
        log_err("BCryptOpenAlgorithmProvider: unsupported provider, caller=%p", __builtin_return_address(0));
        return STATUS_NOT_FOUND;
    }
    struct rng_provider *p = malloc(sizeof(*p));
    if (!p)
        PATCH_RETURN_ERROR(STATUS_NO_MEMORY);
    pthread_mutex_lock(&rng_lock);
    if (next_handle > UINTPTR_MAX - 4) {
        pthread_mutex_unlock(&rng_lock);
        free(p);
        PATCH_RETURN_ERROR(STATUS_NO_MEMORY);
    }
    uintptr_t handle = next_handle;
    next_handle += 4;
    p->handle = handle;
    p->next = providers;
    providers = p;
    pthread_mutex_unlock(&rng_lock);
    *out = (void *)handle;
    log_info("BCryptOpenAlgorithmProvider: algorithm=RNG handle=%p", *out);
    return STATUS_SUCCESS;
}

static int32_t PE_MS_ABI BCryptGenRandom(
    void *algorithm, uint8_t *buffer, uint32_t size, uint32_t flags)
{
    if ((flags & ~(RNG_USE_ENTROPY_IN_BUFFER | USE_SYSTEM_PREFERRED_RNG)) != 0)
        PATCH_RETURN_ERROR(STATUS_INVALID_PARAMETER);
    if (flags & USE_SYSTEM_PREFERRED_RNG) {
        if (algorithm)
            PATCH_RETURN_ERROR(STATUS_INVALID_PARAMETER);
    } else if (!rng_handle_valid((uintptr_t)algorithm)) {
        PATCH_RETURN_ERROR(STATUS_INVALID_HANDLE);
    }
    if (!buffer)
        PATCH_RETURN_ERROR(STATUS_INVALID_PARAMETER);

    /* Modern Windows ignores RNG_USE_ENTROPY_IN_BUFFER. Linux getrandom()
     * supplies fresh kernel CSPRNG output, without GRND_NONBLOCK. */
    size_t remaining = size;
    uint8_t *cursor = buffer;
    while (remaining) {
        size_t chunk = remaining > 256 * 1024 ? 256 * 1024 : remaining;
        ssize_t n = getrandom(cursor, chunk, 0);
        if (n < 0) {
            int error = errno;
            if (error == EINTR)
                continue;
            log_err("BCryptGenRandom: getrandom failed errno=%d", error);
            return error == EFAULT ? STATUS_ACCESS_VIOLATION : STATUS_UNSUCCESSFUL;
        }
        if (n == 0)
            PATCH_RETURN_ERROR(STATUS_UNSUCCESSFUL);
        cursor += (size_t)n;
        remaining -= (size_t)n;
    }
    log_dbg("BCryptGenRandom: handle=%p size=%u flags=%#x", algorithm, size, flags);
    return STATUS_SUCCESS;
}

static int32_t PE_MS_ABI BCryptCloseAlgorithmProvider(void *algorithm, uint32_t flags)
{
    if (flags != 0)
        PATCH_RETURN_ERROR(STATUS_INVALID_PARAMETER);
    uintptr_t handle = (uintptr_t)algorithm;
    pthread_mutex_lock(&rng_lock);
    struct rng_provider **link = &providers;
    while (*link && (*link)->handle != handle)
        link = &(*link)->next;
    struct rng_provider *p = *link;
    if (p)
        *link = p->next;
    pthread_mutex_unlock(&rng_lock);
    if (!p)
        PATCH_RETURN_ERROR(STATUS_INVALID_HANDLE);
    free(p);
    log_info("BCryptCloseAlgorithmProvider: handle=%p", algorithm);
    return STATUS_SUCCESS;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("bcrypt.dll", "BCryptOpenAlgorithmProvider", BCryptOpenAlgorithmProvider, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("bcrypt.dll", "BCryptGenRandom", BCryptGenRandom, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("bcrypt.dll", "BCryptCloseAlgorithmProvider", BCryptCloseAlgorithmProvider, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
