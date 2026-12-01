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
#include <terminal.h>
#include "patch_diagnostics.h"
#include "game_file.h"
#include "win32_error.h"
#include "guest_thread.h"
#include "xgame.h"
#include "xuser.h"
#include "xgamesave.h"

struct windows_critical_section {
    void *debug_info;
    int32_t lock_count;
    int32_t recursion_count;
    void *owning_thread;
    void *lock_semaphore;
    uintptr_t spin_count;
};

struct critical_section_record {
    struct windows_critical_section *guest;
    pthread_mutex_t mutex;
    bool active;
};

struct srw_lock_record {
    const void *guest;
    pthread_rwlock_t lock;
    bool active;
};

struct condition_variable_record {
    const void *guest;
    pthread_cond_t condition;
    bool active;
};

/*
 * These records back unnamed Win32 semaphores used by the guest. Named objects,
 * APC delivery, and handles from other Windows object types are unsupported.
 */
#define WINDOWS_SEMAPHORE_RECORD_COUNT 2048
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

struct windows_group_affinity {
    uint64_t mask;
    uint16_t group;
    uint16_t reserved[3];
};

struct windows_thread_handle {
    struct windows_thread_record *thread;
    bool active;
};

struct windows_semaphore_record {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    uint32_t count;
    uint32_t maximum_count;
    size_t users;
    bool active;
    bool closing;
    bool initialized;
};

struct windows_event_record {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    size_t users;
    bool manual_reset;
    bool signaled;
    bool active;
    bool closing;
    bool initialized;
};

struct windows_mutex_record {
    pthread_mutex_t mutex;
    size_t users;
    bool active;
    bool closing;
    bool initialized;
};

static struct critical_section_record critical_sections[256];
static struct srw_lock_record srw_locks[2048];
static struct condition_variable_record condition_variables[256];
static struct windows_semaphore_record semaphores[WINDOWS_SEMAPHORE_RECORD_COUNT];
static struct windows_event_record events[WINDOWS_SEMAPHORE_RECORD_COUNT];
static struct windows_mutex_record mutexes[WINDOWS_SEMAPHORE_RECORD_COUNT];
static struct windows_thread_record threads[WINDOWS_THREAD_RECORD_COUNT];
static struct windows_thread_handle thread_handles[WINDOWS_THREAD_RECORD_COUNT];
static pthread_mutex_t critical_sections_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t srw_locks_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t condition_variables_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t semaphores_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t events_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t mutexes_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static size_t threads_created;
static int synch_module_token;
static int xgame_runtime_module_token;

/*
 * This PE's Breakpad worker writes local dumps and can POST them when signaled.
 * The loader supervises faults itself, so it skips this one optional worker.
 */
#define PE_BREAKPAD_WORKER_VA UINT64_C(0x1455e8b00)

_Static_assert(sizeof(struct windows_critical_section) == 40, "Windows x64 CRITICAL_SECTION layout must be 40 bytes");

static struct critical_section_record *critical_section_find_locked(struct windows_critical_section *guest)
{
    for (size_t index = 0; index < sizeof(critical_sections) / sizeof(critical_sections[0]); ++index) {
        if (critical_sections[index].active && critical_sections[index].guest == guest)
            return &critical_sections[index];
    }

    return NULL;
}

static int critical_section_initialize(struct windows_critical_section *guest, uintptr_t spin_count)
{
    if (guest == NULL || ((uintptr_t)guest & 7u) != 0)
        return 0;

    pthread_mutex_lock(&critical_sections_lock);

    if (critical_section_find_locked(guest) != NULL) {
        pthread_mutex_unlock(&critical_sections_lock);
        return 0;
    }

    struct critical_section_record *record = NULL;

    for (size_t index = 0; index < sizeof(critical_sections) / sizeof(critical_sections[0]); ++index) {
        if (!critical_sections[index].active) {
            record = &critical_sections[index];
            break;
        }
    }

    if (record == NULL) {
        pthread_mutex_unlock(&critical_sections_lock);
        return 0;
    }

    pthread_mutexattr_t attributes;
    int status = pthread_mutexattr_init(&attributes);
    bool attributes_initialized = status == 0;

    if (status == 0)
        status = pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);

    if (status == 0)
        status = pthread_mutex_init(&record->mutex, &attributes);

    if (attributes_initialized)
        (void)pthread_mutexattr_destroy(&attributes);

    if (status != 0) {
        pthread_mutex_unlock(&critical_sections_lock);
        return 0;
    }

    memset(guest, 0, sizeof(*guest));
    guest->lock_count = -1;
    guest->lock_semaphore = record;
    guest->spin_count = spin_count;
    record->guest = guest;
    record->active = true;
    pthread_mutex_unlock(&critical_sections_lock);

    return 1;
}

static struct critical_section_record *critical_section_find(struct windows_critical_section *guest)
{
    pthread_mutex_lock(&critical_sections_lock);
    struct critical_section_record *record = critical_section_find_locked(guest);
    pthread_mutex_unlock(&critical_sections_lock);

    return record;
}

static struct srw_lock_record *srw_lock_get(const void *guest, int create)
{
    if (guest == NULL)
        return NULL;

    pthread_mutex_lock(&srw_locks_lock);
    struct srw_lock_record *available = NULL;

    for (size_t index = 0; index < sizeof(srw_locks) / sizeof(srw_locks[0]); ++index) {
        if (srw_locks[index].active && srw_locks[index].guest == guest) {
            available = &srw_locks[index];
            break;
        }

        if (!srw_locks[index].active && available == NULL)
            available = &srw_locks[index];
    }

    if (available != NULL && !available->active && create != 0) {
        if (pthread_rwlock_init(&available->lock, NULL) == 0) {
            available->guest = guest;
            available->active = true;
        } else {
            available = NULL;
        }
    } else if (available != NULL && !available->active) {
        available = NULL;
    }

    pthread_mutex_unlock(&srw_locks_lock);

    return available;
}

static struct condition_variable_record *condition_variable_find_locked(const void *guest)
{
    for (size_t index = 0; index < sizeof(condition_variables) / sizeof(condition_variables[0]); ++index) {
        if (condition_variables[index].active && condition_variables[index].guest == guest)
            return &condition_variables[index];
    }

    return NULL;
}

static struct condition_variable_record *condition_variable_get(const void *guest)
{
    if (guest == NULL)
        return NULL;

    pthread_mutex_lock(&condition_variables_lock);
    struct condition_variable_record *record = condition_variable_find_locked(guest);

    if (record == NULL) {
        for (size_t index = 0; index < sizeof(condition_variables) / sizeof(condition_variables[0]); ++index) {
            if (condition_variables[index].active)
                continue;

            record = &condition_variables[index];

            if (pthread_cond_init(&record->condition, NULL) != 0) {
                record = NULL;
                break;
            }

            record->guest = guest;
            record->active = true;
            break;
        }
    }

    pthread_mutex_unlock(&condition_variables_lock);

    return record;
}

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

static struct windows_semaphore_record *semaphore_acquire(void *handle)
{
    pthread_mutex_lock(&semaphores_lock);

    struct windows_semaphore_record *record = NULL;

    for (size_t index = 0; index < WINDOWS_SEMAPHORE_RECORD_COUNT; ++index) {
        if (handle == &semaphores[index] && semaphores[index].active) {
            record = &semaphores[index];
            ++record->users;
            break;
        }
    }

    pthread_mutex_unlock(&semaphores_lock);

    return record;
}

static void semaphore_release(struct windows_semaphore_record *record)
{
    pthread_mutex_lock(&semaphores_lock);

    --record->users;

    if (record->closing && record->users == 0) {
        (void)pthread_cond_destroy(&record->condition);
        (void)pthread_mutex_destroy(&record->mutex);
        record->initialized = false;
        record->closing = false;
    }

    pthread_mutex_unlock(&semaphores_lock);
}

static struct windows_semaphore_record *semaphore_create(int32_t initial_count, int32_t maximum_count)
{
    pthread_mutex_lock(&semaphores_lock);

    struct windows_semaphore_record *record = NULL;

    for (size_t index = 0; index < WINDOWS_SEMAPHORE_RECORD_COUNT; ++index) {
        if (!semaphores[index].active && !semaphores[index].initialized) {
            record = &semaphores[index];
            break;
        }
    }

    if (record == NULL) {
        pthread_mutex_unlock(&semaphores_lock);
        PATCH_RETURN_ERROR(NULL);
    }

    int status = pthread_mutex_init(&record->mutex, NULL);

    if (status == 0) {
        status = pthread_cond_init(&record->condition, NULL);

        if (status != 0)
            (void)pthread_mutex_destroy(&record->mutex);
    }

    if (status != 0) {
        pthread_mutex_unlock(&semaphores_lock);
        PATCH_RETURN_ERROR(NULL);
    }

    record->count = (uint32_t)initial_count;
    record->maximum_count = (uint32_t)maximum_count;
    record->users = 0;
    record->active = true;
    record->closing = false;
    record->initialized = true;

    pthread_mutex_unlock(&semaphores_lock);

    return record;
}

static struct windows_event_record *event_acquire(void *handle)
{
    pthread_mutex_lock(&events_lock);

    struct windows_event_record *record = NULL;

    for (size_t index = 0; index < WINDOWS_SEMAPHORE_RECORD_COUNT; ++index) {
        if (handle == &events[index] && events[index].active) {
            record = &events[index];
            ++record->users;
            break;
        }
    }

    pthread_mutex_unlock(&events_lock);

    return record;
}

static void event_release(struct windows_event_record *record)
{
    pthread_mutex_lock(&events_lock);

    --record->users;

    if (record->closing && record->users == 0) {
        (void)pthread_cond_destroy(&record->condition);
        (void)pthread_mutex_destroy(&record->mutex);
        record->initialized = false;
        record->closing = false;
    }

    pthread_mutex_unlock(&events_lock);
}

static struct windows_mutex_record *mutex_acquire(void *handle)
{
    pthread_mutex_lock(&mutexes_lock);

    struct windows_mutex_record *record = NULL;

    for (size_t index = 0; index < WINDOWS_SEMAPHORE_RECORD_COUNT; ++index) {
        if (handle == &mutexes[index] && mutexes[index].active) {
            record = &mutexes[index];
            ++record->users;
            break;
        }
    }

    pthread_mutex_unlock(&mutexes_lock);

    return record;
}

static void mutex_release(struct windows_mutex_record *record)
{
    pthread_mutex_lock(&mutexes_lock);

    --record->users;

    if (record->closing && record->users == 0) {
        (void)pthread_mutex_destroy(&record->mutex);
        record->initialized = false;
        record->closing = false;
    }

    pthread_mutex_unlock(&mutexes_lock);
}

static struct windows_mutex_record *mutex_create(int32_t initial_owner)
{
    pthread_mutex_lock(&mutexes_lock);

    struct windows_mutex_record *record = NULL;

    for (size_t index = 0; index < WINDOWS_SEMAPHORE_RECORD_COUNT; ++index) {
        if (!mutexes[index].active && !mutexes[index].initialized) {
            record = &mutexes[index];
            break;
        }
    }

    if (record == NULL) {
        pthread_mutex_unlock(&mutexes_lock);
        PATCH_RETURN_ERROR(NULL);
    }

    pthread_mutexattr_t attributes;
    int status = pthread_mutexattr_init(&attributes);
    bool attributes_initialized = status == 0;

    if (status == 0)
        status = pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);

    if (status == 0)
        status = pthread_mutex_init(&record->mutex, &attributes);

    bool mutex_initialized = status == 0;

    if (attributes_initialized)
        (void)pthread_mutexattr_destroy(&attributes);

    if (status == 0 && initial_owner != 0)
        status = pthread_mutex_lock(&record->mutex);

    if (status != 0) {
        if (mutex_initialized)
            (void)pthread_mutex_destroy(&record->mutex);

        pthread_mutex_unlock(&mutexes_lock);
        PATCH_RETURN_ERROR(NULL);
    }

    record->users = 0;
    record->active = true;
    record->closing = false;
    record->initialized = true;

    pthread_mutex_unlock(&mutexes_lock);

    return record;
}

static int32_t mutex_close(void *handle)
{
    pthread_mutex_lock(&mutexes_lock);

    struct windows_mutex_record *record = NULL;

    for (size_t index = 0; index < WINDOWS_SEMAPHORE_RECORD_COUNT; ++index) {
        if (handle == &mutexes[index] && mutexes[index].active) {
            record = &mutexes[index];
            record->active = false;
            record->closing = true;
            break;
        }
    }

    if (record != NULL && record->users == 0) {
        (void)pthread_mutex_destroy(&record->mutex);
        record->initialized = false;
        record->closing = false;
    }

    pthread_mutex_unlock(&mutexes_lock);

    return record != NULL;
}

static struct windows_event_record *event_create(int32_t manual_reset, int32_t initial_state)
{
    pthread_mutex_lock(&events_lock);

    struct windows_event_record *record = NULL;

    for (size_t index = 0; index < WINDOWS_SEMAPHORE_RECORD_COUNT; ++index) {
        if (!events[index].active && !events[index].initialized) {
            record = &events[index];
            break;
        }
    }

    if (record == NULL) {
        pthread_mutex_unlock(&events_lock);
        PATCH_RETURN_ERROR(NULL);
    }

    int status = pthread_mutex_init(&record->mutex, NULL);

    if (status == 0) {
        status = pthread_cond_init(&record->condition, NULL);

        if (status != 0)
            (void)pthread_mutex_destroy(&record->mutex);
    }

    if (status != 0) {
        pthread_mutex_unlock(&events_lock);
        PATCH_RETURN_ERROR(NULL);
    }

    record->users = 0;
    record->manual_reset = manual_reset != 0;
    record->signaled = initial_state != 0;
    record->active = true;
    record->closing = false;
    record->initialized = true;

    pthread_mutex_unlock(&events_lock);

    return record;
}

static int32_t event_close(void *handle)
{
    pthread_mutex_lock(&events_lock);

    struct windows_event_record *record = NULL;

    for (size_t index = 0; index < WINDOWS_SEMAPHORE_RECORD_COUNT; ++index) {
        if (handle == &events[index] && events[index].active) {
            record = &events[index];
            record->active = false;
            record->closing = true;
            break;
        }
    }

    if (record != NULL && record->users == 0) {
        (void)pthread_cond_destroy(&record->condition);
        (void)pthread_mutex_destroy(&record->mutex);
        record->initialized = false;
        record->closing = false;
    }

    pthread_mutex_unlock(&events_lock);

    return record != NULL;
}

static uint32_t event_wait(struct windows_event_record *record, uint32_t milliseconds)
{
    int status = pthread_mutex_lock(&record->mutex);

    if (status != 0) {
        event_release(record);
        PATCH_RETURN_ERROR(UINT32_MAX);
    }

    if (milliseconds == UINT32_MAX) {
        while (!record->signaled && status == 0)
            status = pthread_cond_wait(&record->condition, &record->mutex);
    } else if (milliseconds == 0) {
        status = record->signaled ? 0 : EAGAIN;
    } else {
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

            while (!record->signaled && status == 0)
                status = pthread_cond_timedwait(&record->condition, &record->mutex, &deadline);
        }
    }

    uint32_t result;

    if (status == 0) {
        if (!record->manual_reset)
            record->signaled = false;

        result = 0;
    } else if (status == ETIMEDOUT || status == EAGAIN) {
        result = 0x102;
    } else {
        result = UINT32_MAX;
    }

    (void)pthread_mutex_unlock(&record->mutex);
    event_release(record);

    return result;
}

static uint32_t mutex_wait(struct windows_mutex_record *record, uint32_t milliseconds)
{
    int status;

    if (milliseconds == UINT32_MAX) {
        status = pthread_mutex_lock(&record->mutex);
    } else if (milliseconds == 0) {
        status = pthread_mutex_trylock(&record->mutex);
    } else {
        struct timespec deadline;

        if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
            mutex_release(record);
            PATCH_RETURN_ERROR(UINT32_MAX);
        }

        deadline.tv_sec += milliseconds / 1000;
        deadline.tv_nsec += (long)(milliseconds % 1000) * 1000000L;

        if (deadline.tv_nsec >= 1000000000L) {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000L;
        }

        status = pthread_mutex_timedlock(&record->mutex, &deadline);
    }

    uint32_t result = status == 0 ? 0 : (status == EBUSY || status == ETIMEDOUT ? 0x102 : UINT32_MAX);
    mutex_release(record);

    return result;
}

static struct windows_thread_record *thread_find(void *handle)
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
        bool color = terminal_color_enabled(stderr);

        log_info("guest thread started: tid=%s%u%s start=%s0x%016" PRIxPTR "%s parameter=%s0x%016" PRIxPTR "%s",
                 terminal_thread_id_color(color), record->thread_id, terminal_color_reset(color),
                 terminal_address_color(color), (uintptr_t)record->start, terminal_color_reset(color),
                 terminal_parameter_color(color), (uintptr_t)record->parameter, terminal_color_reset(color));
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
        bool color = terminal_color_enabled(stderr);

        log_dbg("skipping guest diagnostics worker at %s0x%016" PRIxPTR "%s caller=%p",
                terminal_address_color(color), (uintptr_t)start, terminal_color_reset(color), __builtin_return_address(0));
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

    bool color = terminal_color_enabled(stderr);

    log_info("guest thread created: tid=%s%u%s start=%s0x%016" PRIxPTR "%s parameter=%s0x%016" PRIxPTR "%s suspended=%s",
             terminal_thread_id_color(color), record->thread_id, terminal_color_reset(color),
             terminal_address_color(color), (uintptr_t)record->start, terminal_color_reset(color),
             terminal_parameter_color(color), (uintptr_t)record->parameter, terminal_color_reset(color),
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

static int32_t PE_MS_ABI GetThreadGroupAffinity(void *handle, struct windows_group_affinity *affinity)
{
    if (thread_find(handle) == NULL || affinity == NULL)
        PATCH_RETURN_ERROR(0);

    /* The harness currently models a single processor group without pinning host threads. */
    affinity->mask = UINT64_MAX;
    affinity->group = 0;
    memset(affinity->reserved, 0, sizeof(affinity->reserved));

    return 1;
}

static int32_t PE_MS_ABI SetThreadGroupAffinity(void *handle, const struct windows_group_affinity *affinity, struct windows_group_affinity *previous_affinity)
{
    if (thread_find(handle) == NULL || affinity == NULL || affinity->group != 0)
        PATCH_RETURN_ERROR(0);

    if (affinity->mask == 0) {
        log_dbg("SetThreadGroupAffinity: empty affinity mask");
        return 0;
    }

    if (previous_affinity != NULL && GetThreadGroupAffinity(handle, previous_affinity) == 0)
        PATCH_RETURN_ERROR(0);

    /* Preserve guest startup flow; host CPU topology is deliberately left unchanged. */
    return 1;
}

static int32_t thread_close(void *handle)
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

static uint32_t thread_wait(void *handle, uint32_t milliseconds, int *recognized)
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

static uint32_t semaphore_wait(struct windows_semaphore_record *record, uint32_t milliseconds)
{
    if (record == NULL)
        PATCH_RETURN_ERROR(UINT32_MAX);

    int status = pthread_mutex_lock(&record->mutex);

    if (status != 0) {
        semaphore_release(record);
        PATCH_RETURN_ERROR(UINT32_MAX);
    }

    if (milliseconds == UINT32_MAX) {
        while (record->count == 0 && status == 0)
            status = pthread_cond_wait(&record->condition, &record->mutex);
    } else if (milliseconds == 0) {
        status = record->count == 0 ? EAGAIN : 0;
    } else {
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

            while (record->count == 0 && status == 0)
                status = pthread_cond_timedwait(&record->condition, &record->mutex, &deadline);
        }
    }

    uint32_t result;

    if (status == 0) {
        --record->count;
        result = 0;
    } else if (status == ETIMEDOUT || status == EAGAIN) {
        result = 0x102;
    } else {
        result = UINT32_MAX;
    }

    (void)pthread_mutex_unlock(&record->mutex);
    semaphore_release(record);

    return result;
}

static uint32_t windows_object_wait(void *handle, uint32_t milliseconds)
{
    struct windows_mutex_record *mutex = mutex_acquire(handle);

    if (mutex != NULL)
        return mutex_wait(mutex, milliseconds);

    struct windows_semaphore_record *semaphore = semaphore_acquire(handle);

    if (semaphore != NULL)
        return semaphore_wait(semaphore, milliseconds);

    struct windows_event_record *event = event_acquire(handle);

    if (event != NULL)
        return event_wait(event, milliseconds);

    int thread_recognized = 0;
    uint32_t thread_result = thread_wait(handle, milliseconds, &thread_recognized);

    if (thread_recognized)
        return thread_result;

    PATCH_RETURN_ERROR(UINT32_MAX);
}

static void *PE_MS_ABI CreateMutexA(void *security_attributes, int32_t initial_owner, const char *name)
{
    (void)security_attributes;

    if (name != NULL)
        PATCH_RETURN_ERROR(NULL);

    return mutex_create(initial_owner);
}

static int32_t PE_MS_ABI ReleaseMutex(void *handle)
{
    struct windows_mutex_record *record = mutex_acquire(handle);

    if (record == NULL)
        PATCH_RETURN_ERROR(0);

    int status = pthread_mutex_unlock(&record->mutex);
    mutex_release(record);

    return status == 0;
}

static void *PE_MS_ABI CreateEventA(void *security_attributes, int32_t manual_reset, int32_t initial_state, const char *name)
{
    (void)security_attributes;

    if (name != NULL)
        PATCH_RETURN_ERROR(NULL);

    return event_create(manual_reset, initial_state);
}

static void *PE_MS_ABI CreateEventW(void *security_attributes, int32_t manual_reset, int32_t initial_state, const uint16_t *name)
{
    (void)security_attributes;

    if (name != NULL)
        PATCH_RETURN_ERROR(NULL);

    return event_create(manual_reset, initial_state);
}

int32_t PE_MS_ABI SetEvent(void *handle)
{
    struct windows_event_record *event = event_acquire(handle);

    if (event == NULL)
        PATCH_RETURN_ERROR(0);

    pthread_mutex_lock(&event->mutex);
    event->signaled = true;

    if (event->manual_reset)
        pthread_cond_broadcast(&event->condition);
    else
        pthread_cond_signal(&event->condition);

    pthread_mutex_unlock(&event->mutex);
    event_release(event);

    return 1;
}

int32_t PE_MS_ABI ResetEvent(void *handle)
{
    struct windows_event_record *event = event_acquire(handle);

    if (event == NULL)
        PATCH_RETURN_ERROR(0);

    pthread_mutex_lock(&event->mutex);
    event->signaled = false;
    pthread_mutex_unlock(&event->mutex);
    event_release(event);

    return 1;
}

static void *PE_MS_ABI CreateSemaphoreExW(void *security_attributes, int32_t initial_count, int32_t maximum_count, const uint16_t *name, uint32_t flags, uint32_t desired_access)
{
    (void)security_attributes;
    (void)desired_access;

    if (initial_count < 0 || maximum_count <= 0 || initial_count > maximum_count || name != NULL || flags != 0)
        PATCH_RETURN_ERROR(NULL);

    return semaphore_create(initial_count, maximum_count);
}

static void *PE_MS_ABI CreateSemaphoreW(void *security_attributes, int32_t initial_count, int32_t maximum_count, const uint16_t *name)
{
    (void)security_attributes;

    if (initial_count < 0 || maximum_count <= 0 || initial_count > maximum_count || name != NULL)
        PATCH_RETURN_ERROR(NULL);

    return semaphore_create(initial_count, maximum_count);
}

static int32_t PE_MS_ABI ReleaseSemaphore(void *handle, int32_t release_count, int32_t *previous_count)
{
    struct windows_semaphore_record *record = semaphore_acquire(handle);

    if (record == NULL || release_count <= 0) {
        if (record != NULL)
            semaphore_release(record);

        PATCH_RETURN_ERROR(0);
    }

    pthread_mutex_lock(&record->mutex);

    if ((uint32_t)release_count > record->maximum_count - record->count) {
        pthread_mutex_unlock(&record->mutex);
        semaphore_release(record);
        PATCH_RETURN_ERROR(0);
    }

    if (previous_count != NULL)
        *previous_count = (int32_t)record->count;

    record->count += (uint32_t)release_count;
    pthread_cond_broadcast(&record->condition);
    pthread_mutex_unlock(&record->mutex);
    semaphore_release(record);

    return 1;
}

static uint32_t PE_MS_ABI WaitForSingleObject(void *handle, uint32_t milliseconds)
{
    return windows_object_wait(handle, milliseconds);
}

static uint32_t PE_MS_ABI WaitForSingleObjectEx(void *handle, uint32_t milliseconds, int32_t alertable)
{
    (void)alertable;

    return windows_object_wait(handle, milliseconds);
}


static int32_t PE_MS_ABI CloseHandle(void *handle)
{
    if (close_guest_file(handle))
        return 1;

    int32_t thread_result = thread_close(handle);

    if (thread_result != 0)
        return thread_result;

    int32_t mutex_result = mutex_close(handle);

    if (mutex_result != 0)
        return mutex_result;

    pthread_mutex_lock(&semaphores_lock);

    struct windows_semaphore_record *record = NULL;

    for (size_t index = 0; index < WINDOWS_SEMAPHORE_RECORD_COUNT; ++index) {
        if (handle == &semaphores[index] && semaphores[index].active) {
            record = &semaphores[index];
            record->active = false;
            record->closing = true;
            break;
        }
    }

    if (record != NULL && record->users == 0) {
        (void)pthread_cond_destroy(&record->condition);
        (void)pthread_mutex_destroy(&record->mutex);
        record->initialized = false;
        record->closing = false;
    }

    pthread_mutex_unlock(&semaphores_lock);

    if (record != NULL)
        return 1;

    int result = event_close(handle);
    if (!result) SetLastError(6);
    if (!result)
        PATCH_LOG(err, "CloseHandle: caller=%p unknown handle=%p", __builtin_return_address(0), handle);
    return result;
}


static int32_t PE_MS_ABI InitializeCriticalSectionAndSpinCount(struct windows_critical_section *guest, uint32_t spin_count)
{
    return critical_section_initialize(guest, spin_count);
}

static void PE_MS_ABI InitializeCriticalSection(struct windows_critical_section *guest)
{
    (void)critical_section_initialize(guest, 0);
}

static void PE_MS_ABI EnterCriticalSection(struct windows_critical_section *guest)
{
    struct critical_section_record *record = critical_section_find(guest);

    if (record == NULL) {
        PATCH_LOG(err, "EnterCriticalSection: caller=%p unknown lock=%p",
                  __builtin_return_address(0), (void *)guest);
        return;
    }

    int status = pthread_mutex_lock(&record->mutex);
    if (status != 0) {
        PATCH_LOG(err, "EnterCriticalSection: lock=%p pthread status=%d", (void *)guest, status);
        return;
    }

    ++guest->lock_count;
    ++guest->recursion_count;
    guest->owning_thread = (void *)(uintptr_t)syscall(SYS_gettid);
}

static void PE_MS_ABI LeaveCriticalSection(struct windows_critical_section *guest)
{
    struct critical_section_record *record = critical_section_find(guest);

    if (record == NULL || guest->recursion_count <= 0) {
        PATCH_LOG(err, "LeaveCriticalSection: caller=%p invalid lock=%p or recursion",
                  __builtin_return_address(0), (void *)guest);
        return;
    }

    --guest->lock_count;
    --guest->recursion_count;

    if (guest->recursion_count == 0)
        guest->owning_thread = NULL;

    (void)pthread_mutex_unlock(&record->mutex);
}

static void PE_MS_ABI DeleteCriticalSection(struct windows_critical_section *guest)
{
    pthread_mutex_lock(&critical_sections_lock);
    struct critical_section_record *record = critical_section_find_locked(guest);

    if (record != NULL && pthread_mutex_destroy(&record->mutex) == 0) {
        memset(guest, 0, sizeof(*guest));
        record->guest = NULL;
        record->active = false;
    }

    pthread_mutex_unlock(&critical_sections_lock);
}

static void PE_MS_ABI AcquireSRWLockExclusive(void *guest_lock)
{
    struct srw_lock_record *record = srw_lock_get(guest_lock, 1);

    if (record != NULL)
        (void)pthread_rwlock_wrlock(&record->lock);
}

static void PE_MS_ABI ReleaseSRWLockExclusive(void *guest_lock)
{
    struct srw_lock_record *record = srw_lock_get(guest_lock, 0);

    if (record != NULL)
        (void)pthread_rwlock_unlock(&record->lock);
}

static int32_t PE_MS_ABI SleepConditionVariableCS(const void *guest_condition, struct windows_critical_section *guest_lock, uint32_t milliseconds)
{
    struct condition_variable_record *condition = condition_variable_get(guest_condition);
    struct critical_section_record *lock = critical_section_find(guest_lock);

    if (condition == NULL || lock == NULL || guest_lock->recursion_count != 1 || milliseconds == 0) {
        if (condition == NULL || lock == NULL || guest_lock->recursion_count != 1)
            PATCH_LOG(err, "SleepConditionVariableCS: caller=%p condition=%p lock=%p invalid condition/lock/recursion",
                      __builtin_return_address(0), guest_condition, (void *)guest_lock);
        return 0;
    }

    guest_lock->lock_count = -1;
    guest_lock->recursion_count = 0;
    guest_lock->owning_thread = NULL;

    int status;

    if (milliseconds == UINT32_MAX) {
        status = pthread_cond_wait(&condition->condition, &lock->mutex);
    } else {
        struct timespec deadline;

        if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
            guest_lock->lock_count = 0;
            guest_lock->recursion_count = 1;
            guest_lock->owning_thread = (void *)(uintptr_t)syscall(SYS_gettid);
            PATCH_RETURN_ERROR(0);
        }

        deadline.tv_sec += milliseconds / 1000;
        deadline.tv_nsec += (long)(milliseconds % 1000) * 1000000L;

        if (deadline.tv_nsec >= 1000000000L) {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000L;
        }

        status = pthread_cond_timedwait(&condition->condition, &lock->mutex, &deadline);
    }

    guest_lock->lock_count = 0;
    guest_lock->recursion_count = 1;
    guest_lock->owning_thread = (void *)(uintptr_t)syscall(SYS_gettid);

    if (status != 0 && status != ETIMEDOUT)
        PATCH_LOG(err, "SleepConditionVariableCS: caller=%p condition=%p pthread status=%d",
                  __builtin_return_address(0), guest_condition, status);
    return status == 0;
}

static void PE_MS_ABI WakeAllConditionVariable(const void *guest_condition)
{
    struct condition_variable_record *condition = condition_variable_get(guest_condition);

    if (condition != NULL)
        (void)pthread_cond_broadcast(&condition->condition);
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
        SetLastError(file ? 87 : 126); PATCH_RETURN_WARN(NULL);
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
    0xcc, 0x6b, 0x40, 0x9f
};

static const uint8_t xsystem_interface_id[16] = {
    0x2e, 0xcf, 0x61, 0x18,
    0x8b, 0xe1, 0x34, 0x48,
    0xa9, 0xf5, 0xb4, 0xa4,
    0xe6, 0xef, 0xb4, 0xcf
};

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
    [0] = 0,                                  // QueryInterface
    [1] = (uintptr_t)xsystem_addref,           // AddRef
    [2] = (uintptr_t)xsystem_release,          // Release
    [3] = (uintptr_t)xsystem_get_console_id,   // GetConsoleId
    [4] = (uintptr_t)xsystem_get_sandbox_id,   // GetXboxLiveSandboxId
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
    0xa3, 0x8e, 0xcc, 0xbb, 0x55, 0xce, 0x32, 0xe0
};
/* XUserGetGamertag uses a distinct interface of the same XUser API. */
static const uint8_t xuser_gamertag_interface_id[16] = {
    0xc0, 0xfa, 0xf4, 0xce, 0x76, 0x76, 0x94, 0x4a,
    0xa1, 0x19, 0x4c, 0x43, 0xf9, 0xeb, 0x5b, 0x74
};
static const uint8_t xuser_iunknown_id[16] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46
};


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
    while (count > 1 && !atomic_compare_exchange_weak(&xuser_interface_refs, &count, count - 1)) {}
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
    struct timespec delay = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    while (nanosleep(&delay, &delay) == -1 && errno == EINTR) {}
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
    X(5) X(6) X(10) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) \
    X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) \
    X(30) X(31) X(32) X(33) X(34) X(35) X(36) X(37) X(38) X(39) \
    X(40) X(41) X(42) X(43) X(44) X(45) X(46) X(47) X(48) X(49) \
    X(50) X(51) X(52) X(53) X(54) X(55) X(56) X(57) X(58) X(59) \
    X(60) X(61) X(62) X(63)
#define XUSER_DECLARE_UNKNOWN(n) \
    static uint32_t PE_MS_ABI xuser_unknown_##n(void *self, uintptr_t a, uintptr_t b, uintptr_t c) \
    { \
        PATCH_LOG(warn, "XUser unimplemented slot=%d caller=%p self=%p args=%#" PRIxPTR \
                  ",%#" PRIxPTR ",%#" PRIxPTR, n, __builtin_return_address(0), self, a, b, c); \
        return XGAME_E_NOTIMPL; \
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
    XUSER_UNKNOWN_SLOTS(XUSER_VTABLE_UNKNOWN)
};
#undef XUSER_VTABLE_UNKNOWN
#undef XUSER_UNKNOWN_SLOTS
static struct xuser_interface xuser_object = { .vtable = xuser_vtable };

static const uintptr_t xuser_gamertag_vtable[] = {
    [0] = (uintptr_t)xuser_query_interface,
    [1] = (uintptr_t)xuser_addref,
    [2] = (uintptr_t)xuser_release,
    [3] = (uintptr_t)xuser_get_gamertag,
};
static struct xuser_interface xuser_gamertag_object = { .vtable = xuser_gamertag_vtable };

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

    PATCH_RETURN_WARN(UINT32_C(0x80004002));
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

static void PE_MS_ABI Sleep(uint32_t milliseconds)
{
    if (milliseconds == 0) {
        sched_yield();
        return;
    }

    if (milliseconds == UINT32_MAX) {
        for (;;)
            pause();
    }

    struct timespec remaining = {
        .tv_sec = milliseconds / 1000,
        .tv_nsec = (long)(milliseconds % 1000) * 1000000L,
    };

    /* A host signal must not end the guest thread's non-alertable sleep. */
    while (nanosleep(&remaining, &remaining) == -1 && errno == EINTR)
        continue;
}


/* Same token-backed module set as LoadLibraryExW; no arbitrary host dlopen. */
static void *PE_MS_ABI LoadLibraryExA(const char *name, void *file, uint32_t flags)
{
    (void)flags;
    if (file || !name || !ascii_case_equal(name, "xgameruntime.dll")) {
        SetLastError(file ? 87 : 126); PATCH_RETURN_WARN(NULL);
    }
    return &xgame_runtime_module_token;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileSizeEx", GetFileSizeEx, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileTime", GetFileTime, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "CreateDirectoryW", CreateDirectoryW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "DeleteFileW", DeleteFileW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "RemoveDirectoryW", RemoveDirectoryW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "CreateFileW", CreateFileW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "ReadFile", ReadFile, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "WriteFile", WriteFile, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-2-0.dll", "Sleep", Sleep, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "CreateMutexA", CreateMutexA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "ReleaseMutex", ReleaseMutex, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "AcquireSRWLockExclusive", AcquireSRWLockExclusive, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "ReleaseSRWLockExclusive", ReleaseSRWLockExclusive, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "CreateEventA", CreateEventA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "CreateEventW", CreateEventW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "SetEvent", SetEvent, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "ResetEvent", ResetEvent, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "CreateSemaphoreExW", CreateSemaphoreExW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-2-1.dll", "CreateSemaphoreW", CreateSemaphoreW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "ReleaseSemaphore", ReleaseSemaphore, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "WaitForSingleObject", WaitForSingleObject, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "WaitForSingleObjectEx", WaitForSingleObjectEx, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-handle-l1-1-0.dll", "CloseHandle", CloseHandle, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "GetModuleHandleA", GetModuleHandleA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "LoadLibraryExW", LoadLibraryExW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "FreeLibrary", FreeLibrary, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-1.dll", "LoadLibraryW", LoadLibraryW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "CreateThread", CreateThread, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "ResumeThread", ResumeThread, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "OpenThread", OpenThread, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processthreads-l1-1-0.dll", "SetThreadPriority", SetThreadPriority, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("api-ms-win-core-processtopology-l1-1-0.dll", "GetThreadGroupAffinity", GetThreadGroupAffinity, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-processtopology-l1-1-0.dll", "SetThreadGroupAffinity", SetThreadGroupAffinity, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "InitializeCriticalSectionAndSpinCount", InitializeCriticalSectionAndSpinCount, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "InitializeCriticalSection", InitializeCriticalSection, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "EnterCriticalSection", EnterCriticalSection, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "LeaveCriticalSection", LeaveCriticalSection, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "DeleteCriticalSection", DeleteCriticalSection, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "GetModuleHandleW", GetModuleHandleW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "GetProcAddress", GetProcAddress, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "GetModuleFileNameA", GetModuleFileNameA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "GetModuleFileNameW", GetModuleFileNameW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileAttributesExW", GetFileAttributesExW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "SetFilePointerEx", SetFilePointerEx, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-filesystem-l1-1-0.dll", "_wstat64", crt_wstat64, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "FindFirstFileW", FindFirstFileW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "FindNextFileW", FindNextFileW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "FindClose", FindClose, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "FlushFileBuffers", FlushFileBuffers, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "SetEndOfFile", SetEndOfFile, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetDiskFreeSpaceExW", GetDiskFreeSpaceExW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-libraryloader-l1-2-0.dll", "LoadLibraryExA", LoadLibraryExA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "SetFileTime", SetFileTime, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileAttributesW", GetFileAttributesW, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-file-l1-1-0.dll", "GetFileAttributesA", GetFileAttributesA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
