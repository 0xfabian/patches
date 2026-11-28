#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>

#include <iat_patch.h>
#include <host.h>
#include <log.h>

/* Discovery-only Bink initialization. Keep guest callback addresses opaque
 * until their individual signatures and invocation semantics are verified.
 * No decoder, audio backend or worker threads are created by this module. */
static struct {
    _Atomic uintptr_t file_callbacks[4];
    _Atomic uintptr_t alloc_callback;
    _Atomic uintptr_t free_callback;
    _Atomic uintptr_t sound_callback;
    _Atomic uintptr_t sound_param;
} bink_state;

static void PE_MS_ABI bink_set_os_file_callbacks(
    uintptr_t callback0,
    uintptr_t callback1,
    uintptr_t callback2,
    uintptr_t callback3)
{
    atomic_store(&bink_state.file_callbacks[0], callback0);
    atomic_store(&bink_state.file_callbacks[1], callback1);
    atomic_store(&bink_state.file_callbacks[2], callback2);
    atomic_store(&bink_state.file_callbacks[3], callback3);

    log_info(
        "BinkSetOSFileCallbacks: caller=%p callbacks=[%p, %p, %p, %p]",
        __builtin_return_address(0),
        (void *)callback0,
        (void *)callback1,
        (void *)callback2,
        (void *)callback3
    );
}

static void PE_MS_ABI bink_set_memory(
    uintptr_t alloc_callback,
    uintptr_t free_callback)
{
    atomic_store(&bink_state.alloc_callback, alloc_callback);
    atomic_store(&bink_state.free_callback, free_callback);

    log_info(
        "BinkSetMemory: caller=%p alloc=%p free=%p",
        __builtin_return_address(0),
        (void *)alloc_callback,
        (void *)free_callback
    );
}

/* No decoder backend is available. Report failure rather than advertise
 * a worker which cannot service asynchronous decoding requests. */
static int32_t PE_MS_ABI bink_start_async_thread(
    int32_t thread_num,
    const void *param)
{
    log_info(
        "BinkStartAsyncThread: caller=%p thread=%d param=%p (unavailable)",
        __builtin_return_address(0),
        (int)thread_num,
        param
    );
    return 0;
}

/* No HBINK is ever issued by this module. Keep the handle opaque and never
 * dereference it. Desktop Bink signatures are used provisionally; verify
 * against the Scarlett DLL if an individual call becomes important. */
static void *PE_MS_ABI bink_open_with_options(
    const void *source, const void *options, uint32_t flags)
{
    log_info("BinkOpenWithOptions: caller=%p source=%p options=%p flags=%#x (no decoder)",
             __builtin_return_address(0), source, options, (unsigned)flags);
    return NULL;
}

static int32_t PE_MS_ABI bink_set_sound_system(uintptr_t callback, uintptr_t param)
{
    atomic_store(&bink_state.sound_callback, callback);
    atomic_store(&bink_state.sound_param, param);
    log_info("BinkSetSoundSystem: caller=%p callback=%p param=%#llx (audio unavailable)",
             __builtin_return_address(0), (void *)callback, (unsigned long long)param);
    return 0;
}

static int32_t PE_MS_ABI bink_get_platform_info(int32_t query, void *out)
{
    /* Unknown Scarlett output layout: do not write guessed data. */
    log_info("BinkGetPlatformInfo: caller=%p query=%d out=%p (unsupported)",
             __builtin_return_address(0), (int)query, out);
    return 0;
}

static void PE_MS_ABI bink_close(void *handle)
{
    log_info("BinkClose: handle=%p (no video allocated)", handle);
}

static void PE_MS_ABI bink_free_globals(void)
{
    /* No allocated decoder state or worker threads. Preserve registered
     * callbacks: the real DLL's callback reset semantics are unverified. */
    log_info("BinkFreeGlobals: no decoder resources to release");
}

/* Both desktop multi-stop exports accept two arguments. Keep them opaque
 * until their order and Scarlett types are confirmed. No workers exist. */
static int32_t PE_MS_ABI bink_request_stop_async_threads_multi(
    uintptr_t arg0, uintptr_t arg1)
{
    log_info("BinkRequestStopAsyncThreadsMulti: args=%#llx,%#llx (no workers)",
             (unsigned long long)arg0, (unsigned long long)arg1);
    return 1;
}

static int32_t PE_MS_ABI bink_wait_stop_async_threads_multi(
    uintptr_t arg0, uintptr_t arg1)
{
    log_info("BinkWaitStopAsyncThreadsMulti: args=%#llx,%#llx (no workers)",
             (unsigned long long)arg0, (unsigned long long)arg1);
    return 1;
}

static int32_t PE_MS_ABI bink_do_frame_async_wait(void *handle, int32_t timeout_us)
{
    /* No decode job exists. A non-null handle is unexpected and must not
     * be reported as having a decoded frame. */
    log_info("BinkDoFrameAsyncWait: handle=%p timeout_us=%d (no jobs)",
             handle, (int)timeout_us);
    return handle == NULL ? 1 : 0;
}

static int32_t PE_MS_ABI bink_wait(void *handle)
{
    /* Do not introduce a playback delay when no playback exists. */
    log_info("BinkWait: handle=%p (no playback)", handle);
    return 0;
}

static int32_t PE_MS_ABI bink_should_skip(void *handle)
{
    log_info("BinkShouldSkip: handle=%p (no playback)", handle);
    return 0;
}

static int32_t PE_MS_ABI bink_pause(void *handle, int32_t pause)
{
    log_info("BinkPause: handle=%p pause=%d (no playback)", handle, (int)pause);
    return 0;
}

static void PE_MS_ABI bink_set_volume(void *handle, uint32_t track, int32_t volume)
{
    log_info("BinkSetVolume: handle=%p track=%u volume=%d (ignored)",
             handle, (unsigned)track, (int)volume);
}

static void PE_MS_ABI bink_set_will_loop(void *handle, int32_t loop)
{
    log_info("BinkSetWillLoop: handle=%p loop=%d (ignored)", handle, (int)loop);
}

static void PE_MS_ABI bink_next_frame(void *handle)
{
    log_info("BinkNextFrame: handle=%p (no playback)", handle);
}

static void PE_MS_ABI bink_goto(void *handle, uint32_t frame, int32_t flags)
{
    log_info("BinkGoto: handle=%p frame=%u flags=%#x (no playback)",
             handle, (unsigned)frame, (unsigned)flags);
}

static uint32_t PE_MS_ABI bink_get_key_frame(void *handle, uint32_t frame, int32_t flags)
{
    log_info("BinkGetKeyFrame: handle=%p frame=%u flags=%#x (no frame index)",
             handle, (unsigned)frame, (unsigned)flags);
    return 0;
}

static void PE_MS_ABI bink_register_frame_buffers(void *handle, void *buffers)
{
    log_info("BinkRegisterFrameBuffers: handle=%p buffers=%p (ignored)", handle, buffers);
}

/* Keep decoder and framebuffer-output APIs unresolved. In particular,
 * a void framebuffer-info stub would leave guest output uninitialized. */
static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkClose", bink_close, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkDoFrameAsyncWait", bink_do_frame_async_wait, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkFreeGlobals", bink_free_globals, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkGetKeyFrame", bink_get_key_frame, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkGetPlatformInfo", bink_get_platform_info, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkGoto", bink_goto, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkNextFrame", bink_next_frame, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkOpenWithOptions", bink_open_with_options, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkPause", bink_pause, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkRegisterFrameBuffers", bink_register_frame_buffers, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkRequestStopAsyncThreadsMulti", bink_request_stop_async_threads_multi, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetMemory", bink_set_memory, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetOSFileCallbacks", bink_set_os_file_callbacks, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetSoundSystem", bink_set_sound_system, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetVolume", bink_set_volume, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkSetWillLoop", bink_set_will_loop, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkShouldSkip", bink_should_skip, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkStartAsyncThread", bink_start_async_thread, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkWait", bink_wait, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("Bink2Scarlett.dll", "BinkWaitStopAsyncThreadsMulti", bink_wait_stop_async_threads_multi, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
