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
#include "thread_registry.h"

#define WINDOWS_THREAD_RECORD_COUNT 512
#define GUEST_TEB_TLS_VECTOR_OFFSET 0x58u
#define GUEST_TEB_PEB_OFFSET 0x60u
#define GUEST_TEB_EXPANSION_SLOTS_OFFSET 0x1780u
#define GUEST_TEB_COPY_SIZE 0x1800u
#define GUEST_TEB_MAPPING_SIZE 0x2000u
#define GUEST_TLS_EXPANSION_SLOT_COUNT 1024u

typedef uint32_t(PE_MS_ABI *windows_thread_start_fn)(void *parameter);

struct windows_thread_record {
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    windows_thread_start_fn start;
    void *parameter;
    uint32_t thread_id;
    uint32_t exit_code;
    uint32_t suspend_count;
    bool active;
    bool closed;
    bool finished;
    bool initialized;
    struct guest_thread_environment guest_environment;
};
struct windows_thread_handle {
    struct windows_thread_record *thread;
    bool active;
};
static struct windows_thread_record threads[WINDOWS_THREAD_RECORD_COUNT];
static struct windows_thread_handle thread_handles[WINDOWS_THREAD_RECORD_COUNT];
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t threads_created;
/*
 * This PE's Breakpad worker writes local dumps and can POST them when signaled.
 * The loader supervises faults itself, so it skips this one optional worker.
 */
#define PE_BREAKPAD_WORKER_VA UINT64_C(0x1455e8b00)
struct windows_thread_record *thread_find(void *handle)
{
    pthread_mutex_lock(&threads_lock);

    struct windows_thread_record *record = NULL;

    for (size_t index = 0; index < threads_created; ++index) {
        if (handle == &threads[index] && threads[index].active && !threads[index].closed) {
            record = &threads[index];
            break;
        }
    }

    if (record == NULL) {
        for (size_t index = 0; index < sizeof(thread_handles) / sizeof(thread_handles[0]); ++index) {
            if (handle == &thread_handles[index] && thread_handles[index].active && thread_handles[index].thread != NULL && thread_handles[index].thread->active) {
                record = thread_handles[index].thread;
                break;
            }
        }
    }

    pthread_mutex_unlock(&threads_lock);

    return record;
}

struct guest_pe_tls_directory {
    uint64_t start_raw_data_va;
    uint64_t end_raw_data_va;
    uint64_t address_of_index_va;
    uint64_t address_of_callbacks_va;
    uint32_t size_of_zero_fill;
    uint32_t characteristics;
};

struct guest_pe_tls_layout {
    uintptr_t image_base;
    uint64_t start_raw_data_va;
    uint64_t callbacks_va;
    uint32_t index;
    size_t vector_count;
    size_t data_size;
    size_t raw_data_size;
    size_t alignment;
};

/*
 * Windows gives each thread a distinct TEB and initializes its static TLS from
 * the PE template. Sharing the parent GS base lets unrelated game threads
 * overwrite the same TLS slots, so the host pthread wrapper builds a private
 * copy before entering PE code.
 */
static bool guest_pe_tls_layout_read(void *source_teb, struct guest_pe_tls_layout *layout)
{
    if (source_teb == NULL)
        return false;

    uintptr_t peb = (uintptr_t)*(void **)((uint8_t *)source_teb + GUEST_TEB_PEB_OFFSET);

    if (peb == 0)
        return false;

    uintptr_t image = (uintptr_t)*(void **)(peb + 0x10);

    if (image == 0 || *(uint16_t *)image != UINT16_C(0x5a4d))
        return false;

    uint32_t nt_offset = *(uint32_t *)(image + 0x3c);

    if (nt_offset < 0x40 || nt_offset > 0x10000 || *(uint32_t *)(image + nt_offset) != UINT32_C(0x00004550))
        return false;

    uint8_t *file_header = (uint8_t *)(image + nt_offset + 4);
    uint16_t optional_header_size = *(uint16_t *)(file_header + 16);
    uint8_t *optional_header = file_header + 20;

    if (optional_header_size < 112 + 10 * 8 || *(uint16_t *)optional_header != UINT16_C(0x20b))
        return false;

    uint32_t image_size = *(uint32_t *)(optional_header + 56);
    uint32_t directory_count = *(uint32_t *)(optional_header + 108);

    if (image_size == 0 || directory_count <= 9)
        return false;

    uint32_t tls_rva = *(uint32_t *)(optional_header + 112 + 9 * 8);
    uint32_t tls_directory_size = *(uint32_t *)(optional_header + 112 + 9 * 8 + 4);

    *layout = (struct guest_pe_tls_layout){
        .image_base = image,
        .alignment = sizeof(void *),
    };

    if (tls_rva == 0 && tls_directory_size == 0)
        return true;

    if (tls_rva == 0 || tls_directory_size < sizeof(struct guest_pe_tls_directory) || tls_rva > image_size || sizeof(struct guest_pe_tls_directory) > image_size - tls_rva)
        return false;

    struct guest_pe_tls_directory *directory = (struct guest_pe_tls_directory *)(image + tls_rva);
    uint64_t index_va = directory->address_of_index_va;

    if (index_va < image || index_va - image > image_size || sizeof(uint32_t) > image_size - (size_t)(index_va - image))
        return false;

    uint32_t index = *(uint32_t *)(uintptr_t)index_va;
    uint64_t raw_size = 0;

    if (directory->start_raw_data_va != 0 || directory->end_raw_data_va != 0) {
        if (directory->start_raw_data_va < image || directory->end_raw_data_va < directory->start_raw_data_va || directory->end_raw_data_va - image > image_size)
            return false;

        raw_size = directory->end_raw_data_va - directory->start_raw_data_va;
    }

    if (raw_size > SIZE_MAX || raw_size > SIZE_MAX - directory->size_of_zero_fill || index > 65535)
        return false;

    uint32_t alignment_code = (directory->characteristics >> 20) & 0x0f;

    if (alignment_code > 14)
        return false;

    size_t alignment = alignment_code == 0 ? 16 : (size_t)1 << (alignment_code - 1);

    if (alignment < sizeof(void *))
        alignment = sizeof(void *);

    layout->start_raw_data_va = directory->start_raw_data_va;
    layout->callbacks_va = directory->address_of_callbacks_va;
    layout->index = index;
    layout->vector_count = (size_t)index + 1;
    layout->raw_data_size = (size_t)raw_size;
    layout->data_size = (size_t)raw_size + directory->size_of_zero_fill;
    layout->alignment = alignment;

    return true;
}

void guest_thread_environment_destroy(struct guest_thread_environment *environment)
{
    if (environment == NULL)
        return;

    free(environment->tls_vector);
    free(environment->tls_data);
    free(environment->tls_expansion_slots);

    if (environment->teb != NULL)
        (void)munmap(environment->teb, GUEST_TEB_MAPPING_SIZE);

    *environment = (struct guest_thread_environment){0};
}

int guest_thread_environment_initialize(struct guest_thread_environment *environment)
{
    unsigned long source_teb_address = 0;

    if (syscall(SYS_arch_prctl, ARCH_GET_GS, &source_teb_address) != 0 || source_teb_address == 0)
        return -1;

    struct guest_pe_tls_layout tls_layout;

    if (!guest_pe_tls_layout_read((void *)source_teb_address, &tls_layout))
        return -1;

    void **source_tls_vector = *(void ***)((uint8_t *)source_teb_address + GUEST_TEB_TLS_VECTOR_OFFSET);
    environment->teb = mmap(NULL, GUEST_TEB_MAPPING_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (environment->teb == MAP_FAILED) {
        environment->teb = NULL;
        return -1;
    }

    memcpy(environment->teb, (void *)source_teb_address, GUEST_TEB_COPY_SIZE);

    if (tls_layout.vector_count != 0) {
        if (source_tls_vector == NULL || tls_layout.vector_count > SIZE_MAX / sizeof(*environment->tls_vector))
            goto fail;

        environment->tls_vector = calloc(tls_layout.vector_count, sizeof(*environment->tls_vector));

        if (environment->tls_vector == NULL)
            goto fail;

        memcpy(environment->tls_vector, source_tls_vector, tls_layout.vector_count * sizeof(*environment->tls_vector));

        size_t allocation_size = tls_layout.data_size == 0 ? tls_layout.alignment : tls_layout.data_size;

        if (posix_memalign(&environment->tls_data, tls_layout.alignment, allocation_size) != 0) {
            environment->tls_data = NULL;
            goto fail;
        }

        memset(environment->tls_data, 0, allocation_size);

        if (tls_layout.raw_data_size != 0)
            memcpy(environment->tls_data, (void *)(uintptr_t)tls_layout.start_raw_data_va, tls_layout.raw_data_size);

        environment->tls_vector[tls_layout.index] = environment->tls_data;
    }

    void **source_expansion_slots = *(void ***)((uint8_t *)source_teb_address + GUEST_TEB_EXPANSION_SLOTS_OFFSET);
    environment->tls_expansion_slots = calloc(GUEST_TLS_EXPANSION_SLOT_COUNT, sizeof(*environment->tls_expansion_slots));

    if (environment->tls_expansion_slots == NULL)
        goto fail;

    if (source_expansion_slots != NULL)
        memcpy(environment->tls_expansion_slots, source_expansion_slots, GUEST_TLS_EXPANSION_SLOT_COUNT * sizeof(*environment->tls_expansion_slots));

    *(void **)((uint8_t *)environment->teb + 0x30) = environment->teb;
    *(void ***)((uint8_t *)environment->teb + GUEST_TEB_TLS_VECTOR_OFFSET) = environment->tls_vector;
    *(void ***)((uint8_t *)environment->teb + GUEST_TEB_EXPANSION_SLOTS_OFFSET) = environment->tls_expansion_slots;

    (void)tls_layout.callbacks_va;

    return 0;

fail:
    guest_thread_environment_destroy(environment);

    return -1;
}

int guest_thread_environment_enter(struct guest_thread_environment *environment, unsigned long *previous_gs)
{
    pthread_attr_t attributes;
    int status = pthread_getattr_np(pthread_self(), &attributes);

    if (status != 0)
        return -1;

    void *stack_address = NULL;
    size_t stack_size = 0;
    status = pthread_attr_getstack(&attributes, &stack_address, &stack_size);
    (void)pthread_attr_destroy(&attributes);

    if (status != 0 || stack_address == NULL || stack_size == 0 || (uintptr_t)stack_address > UINTPTR_MAX - stack_size)
        return -1;

    if (syscall(SYS_arch_prctl, ARCH_GET_GS, previous_gs) != 0)
        return -1;

    *(void **)((uint8_t *)environment->teb + 0x08) = (void *)((uintptr_t)stack_address + stack_size);
    *(void **)((uint8_t *)environment->teb + 0x10) = stack_address;
    *(void **)((uint8_t *)environment->teb + 0x40) = (void *)(uintptr_t)getpid();
    *(void **)((uint8_t *)environment->teb + 0x48) = (void *)(uintptr_t)syscall(SYS_gettid);

    if (syscall(SYS_arch_prctl, ARCH_SET_GS, environment->teb) != 0)
        return -1;

    return 0;
}

void guest_thread_environment_leave(unsigned long previous_gs)
{
    (void)syscall(SYS_arch_prctl, ARCH_SET_GS, previous_gs);
}

static void *windows_thread_entry(void *argument)
{
    struct windows_thread_record *record = argument;

    pthread_mutex_lock(&record->mutex);
    record->thread_id = (uint32_t)syscall(SYS_gettid);
    pthread_cond_broadcast(&record->condition);

    while (record->suspend_count != 0)
        pthread_cond_wait(&record->condition, &record->mutex);

    pthread_mutex_unlock(&record->mutex);

    unsigned long previous_gs = 0;
    uint32_t exit_code = UINT32_C(0xc0000005);

    if (guest_thread_environment_enter(&record->guest_environment, &previous_gs) == 0) {
        log_info("guest thread started: tid=%u start=0x%016" PRIxPTR " parameter=0x%016" PRIxPTR,
                 record->thread_id, (uintptr_t)record->start, (uintptr_t)record->parameter);
        exit_code = record->start(record->parameter);
        (void)syscall(SYS_arch_prctl, ARCH_SET_GS, previous_gs);
        log_info("guest thread finished: tid=%u exit_code=0x%08" PRIx32, record->thread_id, exit_code);
    } else {
        log_err("guest thread TEB/TLS setup failed: tid=%u", record->thread_id);
    }

    guest_thread_environment_destroy(&record->guest_environment);

    pthread_mutex_lock(&record->mutex);
    record->exit_code = exit_code;
    record->finished = true;
    pthread_cond_broadcast(&record->condition);
    pthread_mutex_unlock(&record->mutex);

    return NULL;
}

static void *PE_MS_ABI CreateThread(void *security_attributes, uint64_t stack_size, windows_thread_start_fn start, void *parameter, uint32_t creation_flags, uint32_t *thread_id)
{
    if (security_attributes != NULL || start == NULL || (creation_flags & ~UINT32_C(4)) != 0)
        PATCH_RETURN_ERROR(NULL);

    /* The supervisor reports faults itself; do not start the game's dump/upload worker. */
    if ((uintptr_t)start == PE_BREAKPAD_WORKER_VA) {
        log_dbg("skipping guest diagnostics worker at 0x%016" PRIxPTR " caller=%p",
                (uintptr_t)start, __builtin_return_address(0));
        return NULL;
    }

    pthread_mutex_lock(&threads_lock);

    if (threads_created == WINDOWS_THREAD_RECORD_COUNT) {
        pthread_mutex_unlock(&threads_lock);
        PATCH_RETURN_ERROR(NULL);
    }

    struct windows_thread_record *record = &threads[threads_created++];
    pthread_mutex_unlock(&threads_lock);

    if (pthread_mutex_init(&record->mutex, NULL) != 0)
        PATCH_RETURN_ERROR(NULL);

    if (pthread_cond_init(&record->condition, NULL) != 0) {
        (void)pthread_mutex_destroy(&record->mutex);
        PATCH_RETURN_ERROR(NULL);
    }

    record->start = start;
    record->parameter = parameter;
    record->thread_id = 0;
    record->exit_code = 0;
    record->suspend_count = (creation_flags & 4u) != 0 ? 1u : 0u;
    record->closed = false;
    record->finished = false;
    record->initialized = true;
    record->active = true;

    if (guest_thread_environment_initialize(&record->guest_environment) != 0) {
        pthread_mutex_lock(&threads_lock);
        record->active = false;
        record->closed = true;
        pthread_mutex_unlock(&threads_lock);

        (void)pthread_cond_destroy(&record->condition);
        (void)pthread_mutex_destroy(&record->mutex);
        PATCH_RETURN_ERROR(NULL);
    }

    pthread_attr_t attributes;
    int status = pthread_attr_init(&attributes);
    bool attributes_initialized = status == 0;
    size_t host_stack_size = stack_size < 1024u * 1024u ? 1024u * 1024u : (size_t)stack_size;

    if (status == 0)
        status = pthread_attr_setstacksize(&attributes, host_stack_size);

    if (status == 0)
        status = pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);

    if (status == 0)
        status = pthread_create(&record->thread, &attributes, windows_thread_entry, record);

    if (attributes_initialized)
        (void)pthread_attr_destroy(&attributes);

    if (status != 0) {
        pthread_mutex_lock(&threads_lock);
        record->active = false;
        record->closed = true;
        pthread_mutex_unlock(&threads_lock);

        guest_thread_environment_destroy(&record->guest_environment);
        (void)pthread_cond_destroy(&record->condition);
        (void)pthread_mutex_destroy(&record->mutex);
        PATCH_RETURN_ERROR(NULL);
    }

    pthread_mutex_lock(&record->mutex);

    while (record->thread_id == 0)
        pthread_cond_wait(&record->condition, &record->mutex);

    if (thread_id != NULL)
        *thread_id = record->thread_id;

    log_info("guest thread created: tid=%u start=0x%016" PRIxPTR " parameter=0x%016" PRIxPTR " suspended=%s",
             record->thread_id, (uintptr_t)record->start, (uintptr_t)record->parameter,
             record->suspend_count != 0 ? "yes" : "no");

    pthread_mutex_unlock(&record->mutex);

    return record;
}

static uint32_t PE_MS_ABI ResumeThread(void *handle)
{
    struct windows_thread_record *record = thread_find(handle);

    if (record == NULL)
        PATCH_RETURN_ERROR(UINT32_MAX);

    pthread_mutex_lock(&record->mutex);
    uint32_t previous_count = record->suspend_count;

    if (record->suspend_count != 0) {
        --record->suspend_count;
        pthread_cond_broadcast(&record->condition);
    }

    pthread_mutex_unlock(&record->mutex);

    return previous_count;
}

static int32_t PE_MS_ABI SetThreadPriority(void *handle, int32_t priority)
{
    (void)priority;

    return thread_find(handle) != NULL;
}

static void *PE_MS_ABI OpenThread(uint32_t desired_access, int32_t inherit_handle, uint32_t thread_id)
{
    (void)desired_access;
    (void)inherit_handle;

    /* Runtime bookkeeping opens handles for its current thread after each callback returns. */
    pthread_mutex_lock(&threads_lock);

    struct windows_thread_record *thread = NULL;

    for (size_t index = 0; index < threads_created; ++index) {
        if (threads[index].active && threads[index].thread_id == thread_id) {
            thread = &threads[index];
            break;
        }
    }

    if (thread == NULL && thread_id == (uint32_t)syscall(SYS_gettid) && threads_created < WINDOWS_THREAD_RECORD_COUNT) {
        thread = &threads[threads_created++];
        memset(thread, 0, sizeof(*thread));

        int status = pthread_mutex_init(&thread->mutex, NULL);

        if (status == 0) {
            status = pthread_cond_init(&thread->condition, NULL);
            if (status != 0)
                (void)pthread_mutex_destroy(&thread->mutex);
        }

        if (status == 0) {
            thread->thread = pthread_self();
            thread->thread_id = thread_id;
            thread->active = true;
            thread->initialized = true;
        } else {
            thread->active = false;
            thread = NULL;
        }
    }

    if (thread == NULL) {
        pthread_mutex_unlock(&threads_lock);
        PATCH_RETURN_WARN(NULL);
    }

    struct windows_thread_handle *handle = NULL;

    for (size_t index = 0; index < sizeof(thread_handles) / sizeof(thread_handles[0]); ++index) {
        if (!thread_handles[index].active) {
            handle = &thread_handles[index];
            break;
        }
    }

    if (handle != NULL) {
        handle->thread = thread;
        handle->active = true;
    }

    pthread_mutex_unlock(&threads_lock);

    return handle;
}

int32_t thread_close(void *handle)
{
    pthread_mutex_lock(&threads_lock);

    for (size_t index = 0; index < sizeof(thread_handles) / sizeof(thread_handles[0]); ++index) {
        if (handle == &thread_handles[index] && thread_handles[index].active) {
            thread_handles[index].active = false;
            thread_handles[index].thread = NULL;
            pthread_mutex_unlock(&threads_lock);
            return 1;
        }
    }

    struct windows_thread_record *record = NULL;

    for (size_t index = 0; index < threads_created; ++index) {
        if (handle == &threads[index] && threads[index].active && !threads[index].closed) {
            record = &threads[index];
            record->closed = true;
            break;
        }
    }

    pthread_mutex_unlock(&threads_lock);

    return record != NULL;
}

uint32_t thread_wait(void *handle, uint32_t milliseconds, int *recognized)
{
    struct windows_thread_record *record = thread_find(handle);

    *recognized = record != NULL;

    if (record == NULL)
        return UINT32_MAX;

    pthread_mutex_lock(&record->mutex);
    int status = 0;

    if (milliseconds == 0 && !record->finished)
        status = ETIMEDOUT;
    else if (milliseconds == UINT32_MAX) {
        while (!record->finished && status == 0)
            status = pthread_cond_wait(&record->condition, &record->mutex);
    } else if (!record->finished) {
        struct timespec deadline;

        if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
            status = errno;
        } else {
            deadline.tv_sec += milliseconds / 1000;
            deadline.tv_nsec += (long)(milliseconds % 1000) * 1000000L;

            if (deadline.tv_nsec >= 1000000000L) {
                ++deadline.tv_sec;
                deadline.tv_nsec -= 1000000000L;
            }

            while (!record->finished && status == 0)
                status = pthread_cond_timedwait(&record->condition, &record->mutex, &deadline);
        }
    }

    int finished = record->finished;
    pthread_mutex_unlock(&record->mutex);

    if (finished)
        return 0;

    if (status == ETIMEDOUT)
        return UINT32_C(0x102);

    return UINT32_MAX;
}

#include <stddef.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "win32_error.h"
#include <stdint.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"

struct win_startup_info_w {
    uint32_t size;
    uint8_t reserved[100];
};

_Static_assert(sizeof(struct win_startup_info_w) == 104, "Windows x64 STARTUPINFOW layout must be 104 bytes");

static uint32_t PE_MS_ABI GetCurrentThreadId(void)
{
    return (uint32_t)syscall(SYS_gettid);
}

static uint32_t PE_MS_ABI GetCurrentProcessId(void)
{
    return (uint32_t)getpid();
}

static void *PE_MS_ABI GetCurrentProcess(void)
{
    return (void *)(intptr_t)-1;
}

static int32_t PE_MS_ABI SetProcessPriorityBoost(void *process, int32_t disable_priority_boost)
{
    (void)disable_priority_boost;

    return process == (void *)(intptr_t)-1;
}

static void PE_MS_ABI GetStartupInfoW(struct win_startup_info_w *startup_info)
{
    if (startup_info == NULL)
        return;

    *startup_info = (struct win_startup_info_w){
        .size = sizeof(*startup_info),
    };
}
static int32_t PE_MS_ABI GetThreadPriority(void *thread)
{
    log_dbg(
        "GetThreadPriority: caller=%p thread=%p priority=0",
        __builtin_return_address(0),
        thread);

    return 0;
}

static uint32_t PE_MS_ABI GetProcessId(void *process)
{
    if (process == (void *)(intptr_t)-1)
        return (uint32_t)getpid();
    SetLastError(6);
    return 0;
}
static void PE_MS_ABI GetCurrentThreadStackLimits(uintptr_t *low, uintptr_t *high)
{
    pthread_attr_t attr;
    void *base = NULL;
    size_t size = 0;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        (void)pthread_attr_getstack(&attr, &base, &size);
        pthread_attr_destroy(&attr);
    }
    if (low)
        *low = (uintptr_t)base;
    if (high)
        *high = (uintptr_t)base + size;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetCurrentThreadId", GetCurrentThreadId, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetCurrentProcessId", GetCurrentProcessId, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetCurrentProcess", GetCurrentProcess, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-2.dll", "SetProcessPriorityBoost", SetProcessPriorityBoost, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetStartupInfoW", GetStartupInfoW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetThreadPriority", GetThreadPriority, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "GetProcessId", GetProcessId, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-1.dll", "GetCurrentThreadStackLimits", GetCurrentThreadStackLimits, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "CreateThread", CreateThread, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "ResumeThread", ResumeThread, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "OpenThread", OpenThread, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "SetThreadPriority", SetThreadPriority, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
