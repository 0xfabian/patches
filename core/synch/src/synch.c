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
#include "synch_registry.h"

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
static pthread_mutex_t critical_sections_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t srw_locks_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t condition_variables_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t semaphores_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t events_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t mutexes_lock = PTHREAD_MUTEX_INITIALIZER;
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

int32_t mutex_close(void *handle)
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

int32_t event_close(void *handle)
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

int32_t PE_MS_ABI SleepConditionVariableCS(const void *guest_condition, struct windows_critical_section *guest_lock, uint32_t milliseconds)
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

void PE_MS_ABI WakeAllConditionVariable(const void *guest_condition)
{
    struct condition_variable_record *condition = condition_variable_get(guest_condition);

    if (condition != NULL)
        (void)pthread_cond_broadcast(&condition->condition);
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

int32_t semaphore_close(void *handle)
{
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

    return 0;
}

static const struct iat_patch_export exports[] = {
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
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "InitializeCriticalSectionAndSpinCount", InitializeCriticalSectionAndSpinCount, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "InitializeCriticalSection", InitializeCriticalSection, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "EnterCriticalSection", EnterCriticalSection, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "LeaveCriticalSection", LeaveCriticalSection, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-core-synch-l1-1-0.dll", "DeleteCriticalSection", DeleteCriticalSection, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
