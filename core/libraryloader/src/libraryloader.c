#define _GNU_SOURCE

#include <sys/syscall.h>
#include <asm/prctl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <sched.h>
#include <inttypes.h>
#include <time.h>
#include <unistd.h>
#include <stdatomic.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"
#include "win32_error.h"
#include "guest_thread.h"
#include "xgame.h"
#include "xuser.h"
#include "xgamesave.h"
#include "synch_registry.h"

static int synch_module_token;
static int xgame_runtime_module_token;
static int wide_ascii_equal(const uint16_t *wide, const char *ascii)
{
    if (wide == NULL || ascii == NULL)
        return 0;

    for (; *ascii != '\0'; ++ascii, ++wide) {
        uint16_t value = *wide;

        if (value >= 'A' && value <= 'Z')
            value = (uint16_t)(value + ('a' - 'A'));

        char expected = *ascii;

        if (expected >= 'A' && expected <= 'Z')
            expected = (char)(expected + ('a' - 'A'));

        if (value != (uint8_t)expected)
            return 0;
    }

    return *wide == 0;
}

static int ascii_case_equal(const char *left, const char *right)
{
    if (left == NULL || right == NULL)
        return 0;

    for (; *left != '\0' && *right != '\0'; ++left, ++right) {
        char left_value = *left;
        char right_value = *right;

        if (left_value >= 'A' && left_value <= 'Z')
            left_value = (char)(left_value + ('a' - 'A'));

        if (right_value >= 'A' && right_value <= 'Z')
            right_value = (char)(right_value + ('a' - 'A'));

        if (left_value != right_value)
            return 0;
    }

    return *left == *right;
}

static void *guest_process_image_base(void);

static char *guest_executable_path(void)
{
    const char *input_path = getenv("PE_LOADER_ARGV0");

    if (input_path == NULL || *input_path == '\0')
        return NULL;

    /* The physical PE path is host configuration, not a guest filename. */
    const char *base = strrchr(input_path, '/');
    base = base ? base + 1 : input_path;
    if (!*base || !strcmp(base, ".") || !strcmp(base, "..") ||
        strchr(base, '\\') || strchr(base, ':'))
        return NULL;

    size_t length = strlen(base);
    if (length > SIZE_MAX - 4)
        return NULL;
    char *path = malloc(length + 4);
    if (!path)
        return NULL;
    memcpy(path, "G:\\", 3);
    memcpy(path + 3, base, length + 1);
    return path;
}

static uint32_t PE_MS_ABI GetModuleFileNameA(void *module, char *filename, uint32_t capacity)
{
    void *image_base = guest_process_image_base();

    if ((module != NULL && module != image_base) || filename == NULL || capacity == 0)
        PATCH_RETURN_ERROR(0);

    char *path = guest_executable_path();

    if (path == NULL)
        PATCH_RETURN_ERROR(0);

    size_t path_length = strlen(path);
    size_t copied = path_length < capacity - 1 ? path_length : capacity - 1;
    memcpy(filename, path, copied);
    filename[copied] = '\0';
    free(path);

    if (path_length >= capacity) {
        SetLastError(122); /* ERROR_INSUFFICIENT_BUFFER */
        return capacity;
    }
    return (uint32_t)path_length;
}

static uint32_t PE_MS_ABI GetModuleFileNameW(void *module, uint16_t *filename, uint32_t capacity)
{
    void *image_base = guest_process_image_base();

    if ((module != NULL && module != image_base) || filename == NULL || capacity == 0)
        PATCH_RETURN_ERROR(0);

    char *path = guest_executable_path();

    if (path == NULL)
        PATCH_RETURN_ERROR(0);

    const uint8_t *cursor = (const uint8_t *)path;
    size_t written = 0;
    int truncated = 0;

    while (*cursor != 0) {
        uint32_t codepoint;
        size_t sequence_length;

        if (*cursor < 0x80) {
            codepoint = *cursor;
            sequence_length = 1;
        } else if ((*cursor & 0xe0) == 0xc0 && (cursor[1] & 0xc0) == 0x80) {
            codepoint = ((uint32_t)(cursor[0] & 0x1f) << 6) | (cursor[1] & 0x3f);
            sequence_length = 2;
        } else if ((*cursor & 0xf0) == 0xe0 && (cursor[1] & 0xc0) == 0x80 && (cursor[2] & 0xc0) == 0x80) {
            codepoint = ((uint32_t)(cursor[0] & 0x0f) << 12) | ((uint32_t)(cursor[1] & 0x3f) << 6) | (cursor[2] & 0x3f);
            sequence_length = 3;
        } else if ((*cursor & 0xf8) == 0xf0 && (cursor[1] & 0xc0) == 0x80 && (cursor[2] & 0xc0) == 0x80 && (cursor[3] & 0xc0) == 0x80) {
            codepoint = ((uint32_t)(cursor[0] & 0x07) << 18) | ((uint32_t)(cursor[1] & 0x3f) << 12) | ((uint32_t)(cursor[2] & 0x3f) << 6) | (cursor[3] & 0x3f);
            sequence_length = 4;
        } else {
            codepoint = 0xfffd;
            sequence_length = 1;
        }

        size_t required_units = codepoint > 0xffff ? 2 : 1;

        if (written + required_units >= capacity) {
            truncated = 1;
            break;
        }

        if (required_units == 1) {
            filename[written++] = (uint16_t)codepoint;
        } else {
            codepoint -= 0x10000;
            filename[written++] = (uint16_t)(0xd800 + (codepoint >> 10));
            filename[written++] = (uint16_t)(0xdc00 + (codepoint & 0x3ff));
        }

        cursor += sequence_length;
    }

    filename[written] = 0;
    free(path);

    if (truncated) {
        SetLastError(122); /* ERROR_INSUFFICIENT_BUFFER */
        return capacity;
    }

    return (uint32_t)written;
}

static void *guest_process_image_base(void)
{
#if defined(__x86_64__)
    void *peb;
    __asm__ volatile("movq %%gs:0x60, %0" : "=r"(peb));

    if (peb != NULL)
        return *(void **)((uint8_t *)peb + 0x10);
#endif

    return NULL;
}
static void *PE_MS_ABI GetModuleHandleW(const uint16_t *module_name)
{
    if (module_name == NULL)
        return guest_process_image_base();

    if (wide_ascii_equal(module_name, "api-ms-win-core-synch-l1-2-0.dll"))
        return &synch_module_token;

    PATCH_RETURN_WARN(NULL);
}

static void *PE_MS_ABI GetModuleHandleA(const char *module_name)
{
    if (module_name == NULL)
        return guest_process_image_base();

    if (ascii_case_equal(module_name, "api-ms-win-core-synch-l1-2-0.dll"))
        return &synch_module_token;

    PATCH_RETURN_WARN(NULL);
}

static void *PE_MS_ABI LoadLibraryExW(const uint16_t *module_name, void *file, uint32_t flags)
{
    (void)flags;

    if (file != NULL || !module_name || !wide_ascii_equal(module_name, "xgameruntime.dll")) {
        SetLastError(file ? 87 : 126);
        PATCH_RETURN_WARN(NULL);
    }

    return &xgame_runtime_module_token;
}

static void *PE_MS_ABI LoadLibraryW(const uint16_t *module_name)
{
    return LoadLibraryExW(module_name, NULL, 0);
}

static int32_t PE_MS_ABI FreeLibrary(void *module)
{
    return module == &xgame_runtime_module_token || module == &synch_module_token;
}

static const uint8_t xsystem_api_id[16] = {
    0x1a, 0xbd, 0x49, 0xe3,
    0x20, 0xfc, 0x40, 0x4e,
    0xb9, 0x9c, 0x41, 0x78,
    0xcc, 0x6b, 0x40, 0x9f};

static const uint8_t xsystem_interface_id[16] = {
    0x2e, 0xcf, 0x61, 0x18,
    0x8b, 0xe1, 0x34, 0x48,
    0xa9, 0xf5, 0xb4, 0xa4,
    0xe6, 0xef, 0xb4, 0xcf};

static uint32_t PE_MS_ABI xsystem_addref(void *self)
{
    (void)self;
    return 2;
}

static uint32_t PE_MS_ABI xsystem_release(void *self)
{
    (void)self;
    return 1;
}

static int32_t PE_MS_ABI xsystem_get_console_id(
    void *self,
    size_t capacity,
    char *buffer,
    size_t *used)
{
    (void)self;

    static const char id[] = "00000000.00000000.00000000.00000000.00";

    if (used)
        *used = 0;

    if (!buffer)
        PATCH_RETURN_ERROR((int32_t)0x80004003u);

    if (capacity < sizeof(id))
        PATCH_RETURN_WARN((int32_t)0x8007007au);

    memcpy(buffer, id, sizeof(id));

    if (used)
        *used = sizeof(id);

    return 0;
}

static int32_t PE_MS_ABI xsystem_get_sandbox_id(
    void *self,
    size_t capacity,
    char *buffer,
    size_t *used)
{
    (void)self;

    if (used)
        *used = 0;

    if (!buffer)
        PATCH_RETURN_ERROR((int32_t)0x80070057u);

    if (capacity < 16)
        PATCH_RETURN_WARN((int32_t)0x8007007au);

    memcpy(buffer, "RETAIL", sizeof("RETAIL"));

    if (used)
        *used = sizeof("RETAIL");

    log_info("XSystemGetXboxLiveSandboxId: RETAIL");

    return 0;
}

static const uintptr_t xsystem_vtable[] = {
    [0] = 0,                                 // QueryInterface
    [1] = (uintptr_t)xsystem_addref,         // AddRef
    [2] = (uintptr_t)xsystem_release,        // Release
    [3] = (uintptr_t)xsystem_get_console_id, // GetConsoleId
    [4] = (uintptr_t)xsystem_get_sandbox_id, // GetXboxLiveSandboxId
};

static struct {
    const uintptr_t *vtable;
} xsystem_object = {
    .vtable = xsystem_vtable,
};

/*
 * Discovery implementation of the local XUser-like interface requested by
 * the guest at 0x145f41110. No online sign-in or real Xbox identity is provided.
 * Slot signatures are taken from the observed guest call sites.
 */
static const uint8_t xuser_api_id[16] = {
    0x77, 0xd1, 0xac, 0x01, 0xf9, 0x91, 0x63, 0x47,
    0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0};
/* XUserGetGamertag uses a distinct interface of the same XUser API. */
static const uint8_t xuser_gamertag_interface_id[16] = {
    0xc0, 0xfa, 0xf4, 0xce, 0x76, 0x76, 0x94, 0x4a,
    0xa1, 0x19, 0x4c, 0x43, 0xf9, 0xeb, 0x5b, 0x74};
static const uint8_t xuser_iunknown_id[16] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};

struct xuser_interface {
    const uintptr_t *vtable;
};
static struct xuser_interface xuser_object;
static struct xuser_interface xuser_gamertag_object;

/* A single synthetic local identity. Handle duplication retains the same token. */
static int xuser_local_token;
static size_t xuser_handle_refs;
static _Atomic uint32_t xuser_interface_refs = 1; /* permanent singleton reference */
static pthread_mutex_t xuser_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t xuser_condition = PTHREAD_COND_INITIALIZER;

struct xuser_request {
    struct xuser_request *next;
    struct xgame_async_block *async;
    xgame_completion_fn callback;
    struct guest_thread_environment environment;
    const uint8_t *guest_pending;
    bool worker_started;
    bool worker_ok;
    bool published;
    bool ready;
    bool consumed;
};
static struct xuser_request *xuser_requests;

static struct xuser_request *xuser_find_request_locked(const struct xgame_async_block *async)
{
    for (struct xuser_request *r = xuser_requests; r; r = r->next)
        if (r->async == async && !r->consumed)
            return r;
    return NULL;
}

static void xuser_remove_request_locked(struct xuser_request *request)
{
    struct xuser_request **p = &xuser_requests;
    while (*p && *p != request)
        p = &(*p)->next;
    if (*p)
        *p = request->next;
}

static uint32_t PE_MS_ABI xuser_addref(void *self)
{
    (void)self;
    return atomic_fetch_add(&xuser_interface_refs, 1) + 1;
}

static uint32_t PE_MS_ABI xuser_release(void *self)
{
    (void)self;
    uint32_t count = atomic_load(&xuser_interface_refs);
    while (count > 1 && !atomic_compare_exchange_weak(&xuser_interface_refs, &count, count - 1)) {
    }
    return count > 1 ? count - 1 : 1;
}

static uint32_t PE_MS_ABI xuser_query_interface(void *self, const void *iid, void **out)
{
    (void)self;
    if (!out)
        return XGAME_E_INVALIDARG;
    *out = NULL;
    if (!iid)
        return XGAME_E_NOINTERFACE;

    if (!memcmp(iid, xuser_api_id, 16) || !memcmp(iid, xuser_iunknown_id, 16))
        *out = &xuser_object;
    else if (!memcmp(iid, xuser_gamertag_interface_id, 16))
        *out = &xuser_gamertag_object;
    else
        return XGAME_E_NOINTERFACE;

    xuser_addref(*out);
    return 0;
}

static uint32_t PE_MS_ABI xuser_duplicate_handle(void *self, void *handle, void **out)
{
    (void)self;
    if (!out)
        return XGAME_E_INVALIDARG;
    *out = NULL;
    pthread_mutex_lock(&xuser_lock);
    uint32_t hr = XGAME_E_HANDLE;
    if (handle == &xuser_local_token && xuser_handle_refs != 0) {
        if (xuser_handle_refs == SIZE_MAX) {
            hr = XGAME_E_OUTOFMEMORY;
        } else {
            ++xuser_handle_refs;
            *out = handle;
            hr = 0;
        }
    }
    pthread_mutex_unlock(&xuser_lock);
    log_info("XUser slot 3 DuplicateHandle: handle=%p hr=%#x", handle, hr);
    return hr;
}

static void PE_MS_ABI xuser_close_handle(void *self, void *handle)
{
    (void)self;
    pthread_mutex_lock(&xuser_lock);
    bool valid = handle == &xuser_local_token && xuser_handle_refs != 0;
    if (valid)
        --xuser_handle_refs;
    pthread_mutex_unlock(&xuser_lock);
    if (!valid && handle)
        PATCH_LOG(warn, "XUser slot 4 CloseHandle: invalid handle=%p", handle);
}

static void xuser_sleep_ms(unsigned ms)
{
    struct timespec delay = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
    while (nanosleep(&delay, &delay) == -1 && errno == EINTR) {
    }
}

static void *xuser_completion_worker(void *argument)
{
    struct xuser_request *r = argument;
    unsigned long previous_gs = 0;
    bool entered = guest_thread_environment_enter(&r->environment, &previous_gs) == 0;

    pthread_mutex_lock(&xuser_lock);
    r->worker_ok = entered;
    r->worker_started = true;
    pthread_cond_broadcast(&xuser_condition);
    if (!entered) {
        pthread_mutex_unlock(&xuser_lock);
        /* Submitter joins us and destroys the request on this path. */
        return NULL;
    }
    while (!r->published)
        pthread_cond_wait(&xuser_condition, &xuser_lock);
    pthread_mutex_unlock(&xuser_lock);

    /*
     * The observed caller sets its pending byte AFTER AddAsync returns.
     * For this exact PE callback, wait for that publication (read only).
     * Otherwise asynchronous dispatch is best-effort and not tied to PE globals.
     */
    if (r->guest_pending) {
        unsigned waits = 0;
        while (!__atomic_load_n(r->guest_pending, __ATOMIC_ACQUIRE)) {
            if (++waits == 5000)
                PATCH_LOG(warn, "XUser completion waiting for guest pending publication: async=%p", (void *)r->async);
            xuser_sleep_ms(1);
        }
    } else {
        xuser_sleep_ms(10);
    }

    pthread_mutex_lock(&xuser_lock);
    r->ready = true;
    pthread_mutex_unlock(&xuser_lock);
    log_info("XUser completion: async=%p callback=%p tid=%ld", (void *)r->async,
             (void *)(uintptr_t)r->callback, (long)syscall(SYS_gettid));
    r->callback(r->async);
    /* Guest completion owns and may have freed the XAsyncBlock. Do not read it again. */
    (void)syscall(SYS_arch_prctl, ARCH_SET_GS, previous_gs);
    guest_thread_environment_destroy(&r->environment);
    pthread_mutex_lock(&xuser_lock);
    xuser_remove_request_locked(r);
    pthread_mutex_unlock(&xuser_lock);
    free(r);
    return NULL;
}

static uint32_t PE_MS_ABI xuser_add_async(void *self, uint32_t options, struct xgame_async_block *async)
{
    (void)self;
    if (!async || !async->callback)
        return XGAME_E_INVALIDARG;
    /* Only the observed default-queue, zero-option request is modeled. */
    if (async->queue || options != 0) {
        PATCH_LOG(warn, "XUser slot 7 unsupported options=%#x queue=%p", options, async->queue);
        return XGAME_E_NOTIMPL;
    }
    struct xuser_request *r = calloc(1, sizeof(*r));
    if (!r)
        return XGAME_E_OUTOFMEMORY;
    r->async = async;
    r->callback = async->callback;

    /* Exact observed build, original mapping only. No guest writes or patches. */
    uintptr_t image = (uintptr_t)guest_process_image_base();
    if (image == UINT64_C(0x140000000) &&
        (uintptr_t)r->callback == image + UINT64_C(0x2219490))
        r->guest_pending = (const uint8_t *)(image + UINT64_C(0x71b9550));

    if (guest_thread_environment_initialize(&r->environment) != 0) {
        free(r);
        return XGAME_E_FAIL;
    }
    pthread_mutex_lock(&xuser_lock);
    if (xuser_find_request_locked(async)) {
        pthread_mutex_unlock(&xuser_lock);
        guest_thread_environment_destroy(&r->environment);
        free(r);
        return XGAME_E_INVALIDARG;
    }
    r->next = xuser_requests;
    xuser_requests = r;
    pthread_t worker;
    int status = pthread_create(&worker, NULL, xuser_completion_worker, r);
    if (status != 0) {
        xuser_remove_request_locked(r);
        pthread_mutex_unlock(&xuser_lock);
        guest_thread_environment_destroy(&r->environment);
        free(r);
        return XGAME_E_FAIL;
    }
    while (!r->worker_started)
        pthread_cond_wait(&xuser_condition, &xuser_lock);
    if (!r->worker_ok) {
        xuser_remove_request_locked(r);
        pthread_mutex_unlock(&xuser_lock);
        pthread_join(worker, NULL);
        guest_thread_environment_destroy(&r->environment);
        free(r);
        return XGAME_E_FAIL;
    }
    (void)pthread_detach(worker);
    log_info("XUser slot 7 AddAsync: options=%#x async=%p callback=%p pending_gate=%p",
             options, (void *)async, (void *)(uintptr_t)r->callback, (const void *)r->guest_pending);
    r->published = true;
    pthread_cond_broadcast(&xuser_condition);
    pthread_mutex_unlock(&xuser_lock);
    return 0;
}

static uint32_t PE_MS_ABI xuser_add_result(void *self, struct xgame_async_block *async, void **out)
{
    (void)self;
    if (!out || !async)
        return XGAME_E_INVALIDARG;
    *out = NULL;
    pthread_mutex_lock(&xuser_lock);
    struct xuser_request *r = xuser_find_request_locked(async);
    uint32_t hr = XGAME_E_INVALIDARG;
    if (r) {
        if (!r->ready) {
            hr = XGAME_E_PENDING;
        } else if (xuser_handle_refs == SIZE_MAX) {
            hr = XGAME_E_OUTOFMEMORY;
        } else {
            ++xuser_handle_refs;
            r->consumed = true;
            *out = &xuser_local_token;
            hr = 0;
        }
    }
    pthread_mutex_unlock(&xuser_lock);
    log_info("XUser slot 8 AddResult: async=%p handle=%p hr=%#x", (void *)async, *out, hr);
    return hr;
}

static uint32_t xuser_get_identifier(void *handle, uint64_t *out, uint64_t id)
{
    if (!out)
        return XGAME_E_INVALIDARG;
    *out = 0;
    pthread_mutex_lock(&xuser_lock);
    bool valid = handle == &xuser_local_token && xuser_handle_refs != 0;
    if (valid)
        *out = id;
    pthread_mutex_unlock(&xuser_lock);
    return valid ? 0 : XGAME_E_HANDLE;
}

uint32_t xuser_get_local_id(void *handle, uint64_t *out)
{
    return xuser_get_identifier(handle, out, UINT64_C(1));
}

/* Provisional mapping: slot 9 = service-style ID; slot 11 = local ID. */
static uint32_t PE_MS_ABI xuser_get_id9(void *self, void *handle, uint64_t *out)
{
    (void)self;
    uint32_t hr = xuser_get_identifier(handle, out, UINT64_C(0x1000000000000001));
    log_info("XUser slot 9 GetIdentifier: handle=%p hr=%#x id=%#" PRIx64, handle, hr, out ? *out : 0);
    return hr;
}
static uint32_t PE_MS_ABI xuser_get_id11(void *self, void *handle, uint64_t *out)
{
    (void)self;
    uint32_t hr = xuser_get_local_id(handle, out);
    log_info("XUser slot 11 GetIdentifier: handle=%p hr=%#x id=%#" PRIx64, handle, hr, out ? *out : 0);
    return hr;
}

/* Alternate XUser interface, slot 3 (guest wrapper 0x1455de420).
 * The public XUserGetGamertag arguments follow the implicit COM self pointer.
 * This is a local profile only; no Xbox network identity is claimed. */
static uint32_t PE_MS_ABI xuser_get_gamertag(void *self, void *handle,
                                             uint32_t component, size_t capacity,
                                             char *buffer, size_t *used)
{
    (void)self;
    if (used)
        *used = 0;

    if (component > 3 || !buffer)
        return XGAME_E_INVALIDARG;

    uint64_t local_id;
    uint32_t hr = xuser_get_local_id(handle, &local_id);
    if (hr != 0)
        return hr;

    /* Classic, Modern and UniqueModern share the same local name.
     * ModernSuffix is empty because the local profile has no suffix. */
    const char *name = component == 2 ? "" : "LoaderPlayer";
    size_t required = strlen(name) + 1;
    if (capacity < required)
        return UINT32_C(0x8007007a); /* HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) */

    memcpy(buffer, name, required);
    if (used)
        *used = required;

    log_info("XUser GetGamertag: handle=%p component=%u name=%s used=%zu",
             handle, component, name, required);
    return 0;
}

/* Unknown methods are discovery stubs, not successful implementations.
 * Their signatures/return types have NOT been established. */
#define XUSER_UNKNOWN_SLOTS(X) \
    X(5)                       \
    X(6)                       \
    X(10)                      \
    X(12)                      \
    X(13)                      \
    X(14)                      \
    X(15)                      \
    X(16)                      \
    X(17)                      \
    X(18)                      \
    X(19)                      \
    X(20)                      \
    X(21)                      \
    X(22)                      \
    X(23)                      \
    X(24)                      \
    X(25)                      \
    X(26)                      \
    X(27)                      \
    X(28)                      \
    X(29)                      \
    X(30)                      \
    X(31)                      \
    X(32)                      \
    X(33)                      \
    X(34)                      \
    X(35)                      \
    X(36)                      \
    X(37)                      \
    X(38)                      \
    X(39)                      \
    X(40)                      \
    X(41)                      \
    X(42)                      \
    X(43)                      \
    X(44)                      \
    X(45)                      \
    X(46)                      \
    X(47)                      \
    X(48)                      \
    X(49)                      \
    X(50)                      \
    X(51)                      \
    X(52)                      \
    X(53)                      \
    X(54)                      \
    X(55)                      \
    X(56)                      \
    X(57)                      \
    X(58)                      \
    X(59)                      \
    X(60)                      \
    X(61)                      \
    X(62)                      \
    X(63)
#define XUSER_DECLARE_UNKNOWN(n)                                                                                                                                     \
    static uint32_t PE_MS_ABI xuser_unknown_##n(void *self, uintptr_t a, uintptr_t b, uintptr_t c)                                                                   \
    {                                                                                                                                                                \
        PATCH_LOG(warn, "XUser unimplemented slot=%d caller=%p self=%p args=%#" PRIxPTR ",%#" PRIxPTR ",%#" PRIxPTR, n, __builtin_return_address(0), self, a, b, c); \
        return XGAME_E_NOTIMPL;                                                                                                                                      \
    }
XUSER_UNKNOWN_SLOTS(XUSER_DECLARE_UNKNOWN)
#undef XUSER_DECLARE_UNKNOWN
#define XUSER_VTABLE_UNKNOWN(n) [n] = (uintptr_t)xuser_unknown_##n,
static const uintptr_t xuser_vtable[64] = {
    [0] = (uintptr_t)xuser_query_interface,
    [1] = (uintptr_t)xuser_addref,
    [2] = (uintptr_t)xuser_release,
    [3] = (uintptr_t)xuser_duplicate_handle,
    [4] = (uintptr_t)xuser_close_handle,
    [7] = (uintptr_t)xuser_add_async,
    [8] = (uintptr_t)xuser_add_result,
    [9] = (uintptr_t)xuser_get_id9,
    [11] = (uintptr_t)xuser_get_id11,
    XUSER_UNKNOWN_SLOTS(XUSER_VTABLE_UNKNOWN)};
#undef XUSER_VTABLE_UNKNOWN
#undef XUSER_UNKNOWN_SLOTS
static struct xuser_interface xuser_object = {.vtable = xuser_vtable};

static const uintptr_t xuser_gamertag_vtable[] = {
    [0] = (uintptr_t)xuser_query_interface,
    [1] = (uintptr_t)xuser_addref,
    [2] = (uintptr_t)xuser_release,
    [3] = (uintptr_t)xuser_get_gamertag,
};
static struct xuser_interface xuser_gamertag_object = {.vtable = xuser_gamertag_vtable};

static uint32_t PE_MS_ABI xgame_query_api_impl(
    const void *api_id,
    const void *version,
    void **api)
{
    if (!api)
        PATCH_RETURN_ERROR(UINT32_C(0x80070057));

    *api = NULL;

    if (api_id && version &&
        memcmp(api_id, xsystem_api_id, 16) == 0 &&
        memcmp(version, xsystem_interface_id, 16) == 0) {

        *api = &xsystem_object;

        log_info("QueryApiImpl: XSystem interface acquired");

        return 0;
    }

    if (api_id && version &&
        memcmp(api_id, xuser_api_id, 16) == 0 &&
        memcmp(version, xuser_api_id, 16) == 0) {
        *api = &xuser_object;
        xuser_addref(*api);
        log_info("QueryApiImpl: local XUser discovery interface acquired");
        return 0;
    }

    if (api_id && version &&
        memcmp(api_id, xuser_api_id, 16) == 0 &&
        memcmp(version, xuser_gamertag_interface_id, 16) == 0) {
        *api = &xuser_gamertag_object;
        xuser_addref(*api);
        log_info("QueryApiImpl: local XUser gamertag interface acquired");
        return 0;
    }

    if (xgamesave_query_api(api_id, version, api)) {
        log_info("QueryApiImpl: local XGameSave interface acquired");
        return 0;
    }

    // TODO: look at this, for now suppress warning
    // PATCH_RETURN_WARN(UINT32_C(0x80004002));
    return UINT32_C(0x80004002);
}

static uint32_t PE_MS_ABI xgame_initialize_api_impl(uint64_t first, uint64_t second)
{
    (void)first;
    (void)second;

    return 0;
}

static uint32_t PE_MS_ABI xgame_initialize_api_impl_ex(uint64_t first, uint64_t second, uint32_t options)
{
    (void)first;
    (void)second;
    (void)options;

    return 0;
}

static uint32_t PE_MS_ABI xgame_initialize_api_impl_ex2(uint64_t first, uint64_t second, uint32_t options, void *context)
{
    (void)first;
    (void)second;
    (void)options;
    (void)context;

    return 0;
}

static void PE_MS_ABI xgame_error_report(uint32_t error, const char *message)
{
    PATCH_LOG(err, "XErrorReport: caller=%p code=%#x message_ptr=%p",
              __builtin_return_address(0), error, (const void *)message);
}

static void PE_MS_ABI xgame_uninitialize_api_impl(void)
{
}

static void *PE_MS_ABI GetProcAddress(void *module, const char *procedure_name)
{
    if (procedure_name == NULL)
        PATCH_RETURN_WARN(NULL);

    if (module == &xgame_runtime_module_token) {
        if (strcmp(procedure_name, "QueryApiImpl") == 0) {
            union {
                void *address;
                uint32_t(PE_MS_ABI *function)(const void *, const void *, void **);
            } target = {.function = xgame_query_api_impl};

            return target.address;
        }

        if (strcmp(procedure_name, "InitializeApiImpl") == 0) {
            union {
                void *address;
                uint32_t(PE_MS_ABI *function)(uint64_t, uint64_t);
            } target = {.function = xgame_initialize_api_impl};

            return target.address;
        }

        if (strcmp(procedure_name, "InitializeApiImplEx") == 0) {
            union {
                void *address;
                uint32_t(PE_MS_ABI *function)(uint64_t, uint64_t, uint32_t);
            } target = {.function = xgame_initialize_api_impl_ex};

            return target.address;
        }

        if (strcmp(procedure_name, "InitializeApiImplEx2") == 0) {
            union {
                void *address;
                uint32_t(PE_MS_ABI *function)(uint64_t, uint64_t, uint32_t, void *);
            } target = {.function = xgame_initialize_api_impl_ex2};

            return target.address;
        }

        if (strcmp(procedure_name, "XErrorReport") == 0) {
            union {
                void *address;
                void(PE_MS_ABI *function)(uint32_t, const char *);
            } target = {.function = xgame_error_report};

            return target.address;
        }

        if (strcmp(procedure_name, "UninitializeApiImpl") == 0) {
            union {
                void *address;
                void(PE_MS_ABI *function)(void);
            } target = {.function = xgame_uninitialize_api_impl};

            return target.address;
        }

        PATCH_LOG(warn, "GetProcAddress: caller=%p missing XGameRuntime symbol=%s",
                  __builtin_return_address(0), procedure_name);
        return NULL;
    }

    if (module != &synch_module_token) {
        PATCH_LOG(warn, "GetProcAddress: caller=%p unknown module=%p procedure=%p",
                  __builtin_return_address(0), module, (const void *)procedure_name);
        return NULL;
    }

    if (strcmp(procedure_name, "SleepConditionVariableCS") == 0) {
        union {
            void *address;
            int32_t(PE_MS_ABI *function)(const void *, struct windows_critical_section *, uint32_t);
        } target = {.function = SleepConditionVariableCS};

        return target.address;
    }

    if (strcmp(procedure_name, "WakeAllConditionVariable") == 0) {
        union {
            void *address;
            void(PE_MS_ABI *function)(const void *);
        } target = {.function = WakeAllConditionVariable};

        return target.address;
    }

    PATCH_LOG(warn, "GetProcAddress: caller=%p missing synchronization symbol=%s",
              __builtin_return_address(0), procedure_name);
    return NULL;
}
/* Same token-backed module set as LoadLibraryExW; no arbitrary host dlopen. */
static void *PE_MS_ABI LoadLibraryExA(const char *name, void *file, uint32_t flags)
{
    (void)flags;
    if (file || !name || !ascii_case_equal(name, "xgameruntime.dll")) {
        SetLastError(file ? 87 : 126);
        PATCH_RETURN_WARN(NULL);
    }
    return &xgame_runtime_module_token;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "GetModuleHandleA", GetModuleHandleA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "LoadLibraryExW", LoadLibraryExW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "FreeLibrary", FreeLibrary, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-1.dll", "LoadLibraryW", LoadLibraryW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "GetModuleHandleW", GetModuleHandleW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "GetProcAddress", GetProcAddress, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "GetModuleFileNameA", GetModuleFileNameA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "GetModuleFileNameW", GetModuleFileNameW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "LoadLibraryExA", LoadLibraryExA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
