#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <math.h>
#include <unistd.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>

#include <iat_patch.h>
#include <host.h>
#include <log.h>
#include "gameinput_host.h"

typedef intptr_t(PE_MS_ABI *win_wndproc_fn)(
    void *hwnd,
    uint32_t message,
    uintptr_t wparam,
    intptr_t lparam);

struct win_wndclassexa {
    uint32_t size;
    uint32_t style;
    win_wndproc_fn wndproc;
    int32_t class_extra;
    int32_t window_extra;
    void *instance;
    void *icon;
    void *cursor;
    void *background;
    const char *menu_name;
    const char *class_name;
    void *small_icon;
};

_Static_assert(sizeof(struct win_wndclassexa) == 80,
               "Invalid WNDCLASSEXA size");

_Static_assert(offsetof(struct win_wndclassexa, class_name) == 64,
               "Invalid WNDCLASSEXA class name offset");

struct window_class {
    uint16_t atom;
    struct win_wndclassexa descriptor;
    struct window_class *next;
};

struct register_class_request {
    const struct win_wndclassexa *descriptor;
    uint16_t result;
};

/* All of this state is owned by the host main thread. */
static struct window_class *window_classes;
static uint32_t next_class_atom = 0xc000;
static bool sdl_initialized;
static SDL_WindowID game_window_id;

/* SDL owner thread only. Keep keyboard events separate from guest COM calls. */
static bool pad_keys[SDL_SCANCODE_COUNT];
static SDL_WindowID pad_focus;
static struct gi_pad_state last_keyboard_pad;
static bool have_keyboard_pad;

/* F6 is not assigned to a guest pad button or axis. This atomic value is
 * queried by the Vulkan module's recording and presentation workers. */
static atomic_uint geometry_debug_mode_value;
static atomic_uint geometry_axis_config_value;
static atomic_bool debug_hud_enabled = true;
static pthread_once_t geometry_debug_once = PTHREAD_ONCE_INIT;
static void geometry_debug_initialize(void)
{
    const char *hud = getenv("LOADER_D3D12_HUD");
    if (hud && strcmp(hud, "0") == 0)
        atomic_store(&debug_hud_enabled, false);
    const char *value = getenv("LOADER_D3D12_GEOMETRY_DEBUG");
    if (value && value[0] >= '1' && value[0] <= '5' && !value[1])
        atomic_store(&geometry_debug_mode_value, (unsigned)(value[0] - '0'));
}
unsigned guest_window_geometry_debug_mode(void)
{
    pthread_once(&geometry_debug_once, geometry_debug_initialize);
    return atomic_load_explicit(&geometry_debug_mode_value, memory_order_relaxed);
}
unsigned guest_window_geometry_axis_config(void)
{
    return atomic_load_explicit(&geometry_axis_config_value, memory_order_relaxed);
}
bool guest_window_debug_hud_enabled(void)
{
    pthread_once(&geometry_debug_once, geometry_debug_initialize);
    return atomic_load_explicit(&debug_hud_enabled, memory_order_relaxed);
}
static void geometry_debug_cycle(void)
{
    static const char *const names[] = {"guest present", "solid geometry", "wireframe",
                                        "log depth", "geometric normals", "position axis colors"};
    unsigned mode = (guest_window_geometry_debug_mode() + 1) % 6;
    atomic_store_explicit(&geometry_debug_mode_value, mode, memory_order_relaxed);
    log_dbg("[geometry] F6: %s (%u)", names[mode], mode);
}

static void publish_keyboard_pad(void)
{
    const bool *k = pad_keys;
    struct gi_pad_state p = {
        .buttons = (k[SDL_SCANCODE_RETURN] || k[SDL_SCANCODE_SPACE] ? GI_A : 0) | (k[SDL_SCANCODE_ESCAPE] || k[SDL_SCANCODE_B] ? GI_B : 0) | (k[SDL_SCANCODE_X] ? GI_X : 0) | (k[SDL_SCANCODE_Y] ? GI_Y : 0) | (k[SDL_SCANCODE_UP] ? GI_UP : 0) | (k[SDL_SCANCODE_DOWN] ? GI_DOWN : 0) | (k[SDL_SCANCODE_LEFT] ? GI_LEFT : 0) | (k[SDL_SCANCODE_RIGHT] ? GI_RIGHT : 0) | (k[SDL_SCANCODE_Q] ? GI_LB : 0) | (k[SDL_SCANCODE_E] ? GI_RB : 0) | (k[SDL_SCANCODE_TAB] ? GI_VIEW : 0) | (k[SDL_SCANCODE_F1] ? GI_MENU : 0) | (k[SDL_SCANCODE_F2] ? GI_LS : 0) | (k[SDL_SCANCODE_F3] ? GI_RS : 0),
        .lt = k[SDL_SCANCODE_Z] ? 1.0f : 0.0f,
        .rt = k[SDL_SCANCODE_C] ? 1.0f : 0.0f,
        .lx = (float)k[SDL_SCANCODE_D] - (float)k[SDL_SCANCODE_A],
        .ly = (float)k[SDL_SCANCODE_W] - (float)k[SDL_SCANCODE_S],
        .rx = (float)k[SDL_SCANCODE_L] - (float)k[SDL_SCANCODE_J],
        .ry = (float)k[SDL_SCANCODE_I] - (float)k[SDL_SCANCODE_K],
    };
    /* Normalize diagonal digital sticks to the unit circle. */
    if (p.lx && p.ly) {
        p.lx *= 0.70710678f;
        p.ly *= 0.70710678f;
    }
    if (p.rx && p.ry) {
        p.rx *= 0.70710678f;
        p.ry *= 0.70710678f;
    }

    /* A neutral sample every SDL pump would erase autoplay or host-device
     * input before the guest polls it. Publish this source only on changes. */
    if (have_keyboard_pad &&
        memcmp(&last_keyboard_pad, &p, sizeof(p)) == 0)
        return;

    last_keyboard_pad = p;
    have_keyboard_pad = true;
    gameinput_host_publish(&p);
}

static void window_pump(void *userdata)
{
    (void)userdata;
    SDL_PumpEvents();

    /* PeekMessageA is still a stub: closing a native SDL window must
     * terminate the loader rather than leave the guest running headless.
     * Do not run exit handlers while guest/decoder workers may be blocked
     * on the host main thread. The OS reclaims process resources. */
    if (SDL_HasEvent(SDL_EVENT_QUIT) ||
        SDL_HasEvent(SDL_EVENT_WINDOW_CLOSE_REQUESTED))
        _Exit(EXIT_SUCCESS);

    SDL_Window *focus = SDL_GetKeyboardFocus();
    SDL_WindowID focused_id = focus ? SDL_GetWindowID(focus) : 0;
    if (focused_id != pad_focus) {
        memset(pad_keys, 0, sizeof(pad_keys));
        pad_focus = focused_id;
        publish_keyboard_pad();
    }
    /* Consume only keyboard events, preserving existing non-key event behavior.
     * Target the guest window ID instead of SDL's focus query so compositor-
     * injected inputs still work when the guest window is not focused. */
    SDL_Event events[32];
    int n;
    do {
        n = SDL_PeepEvents(events, 32, SDL_GETEVENT, SDL_EVENT_KEY_DOWN, SDL_EVENT_KEY_UP);
        for (int i = 0; i < n; ++i) {
            const SDL_KeyboardEvent *e = &events[i].key;
            if (game_window_id == 0 || e->windowID != game_window_id || e->repeat ||
                (unsigned)e->scancode >= SDL_SCANCODE_COUNT)
                continue;
            if (e->scancode == SDL_SCANCODE_F6) {
                if (events[i].type == SDL_EVENT_KEY_DOWN)
                    geometry_debug_cycle();
                continue; /* never publish debug key as guest input */
            }
            if (e->scancode == SDL_SCANCODE_F7) {
                if (events[i].type == SDL_EVENT_KEY_DOWN)
                    atomic_store_explicit(&debug_hud_enabled, !guest_window_debug_hud_enabled(),
                                          memory_order_relaxed);
                continue;
            }
            if (e->scancode >= SDL_SCANCODE_F8 && e->scancode <= SDL_SCANCODE_F11) {
                if (events[i].type == SDL_EVENT_KEY_DOWN) {
                    if (e->scancode == SDL_SCANCODE_F11) {
                        unsigned config = guest_window_geometry_axis_config();
                        atomic_store_explicit(&geometry_axis_config_value, (config + 1u) & 7u,
                                              memory_order_relaxed);
                    } else {
                        unsigned axis = (unsigned)(e->scancode - SDL_SCANCODE_F8);
                        atomic_fetch_xor_explicit(&geometry_axis_config_value, 1u << axis,
                                                  memory_order_relaxed);
                    }
                }
                continue;
            }
            pad_keys[e->scancode] = events[i].type == SDL_EVENT_KEY_DOWN;
            publish_keyboard_pad();
        }
    } while (n == 32);
    /* Reconcile missed releases (e.g. focus changes inside one pump). */
    if (focused_id == game_window_id && game_window_id != 0) {
        int count = 0;
        const bool *keys = SDL_GetKeyboardState(&count);
        if (keys && count > 0) {
            size_t limit = (size_t)count < SDL_SCANCODE_COUNT ? (size_t)count : SDL_SCANCODE_COUNT;
            for (size_t i = 0; i < limit; ++i)
                pad_keys[i] = (i >= SDL_SCANCODE_F6 && i <= SDL_SCANCODE_F11) ? false : keys[i];
            publish_keyboard_pad();
        }
    }
}

static bool window_initialize(void)
{
    if (sdl_initialized)
        return true;

    if (!host_main_thread_is_current()) {
        log_err("window: initialization outside host main thread");
        return false;
    }

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        log_err("window: SDL_Init failed: %s", SDL_GetError());
        return false;
    }

    if (!host_main_thread_register(window_pump, NULL)) {
        log_err("window: cannot register SDL event pump");
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return false;
    }

    sdl_initialized = true;

    log_info("window: SDL3 initialized, video driver=%s",
             SDL_GetCurrentVideoDriver());

    return true;
}

static void host_register_class(void *userdata)
{
    struct register_class_request *request = userdata;
    const struct win_wndclassexa *descriptor = request->descriptor;

    if (!window_initialize())
        return;

    for (struct window_class *entry = window_classes;
         entry != NULL;
         entry = entry->next) {
        if (entry->descriptor.instance == descriptor->instance &&
            strcmp(entry->descriptor.class_name,
                   descriptor->class_name) == 0) {
            log_warn("RegisterClassExA: duplicate class %s",
                     descriptor->class_name);
            return;
        }
    }

    if (next_class_atom > UINT16_MAX) {
        log_err("RegisterClassExA: class atom space exhausted");
        return;
    }

    struct window_class *entry = calloc(1, sizeof(*entry));

    if (entry == NULL)
        return;

    entry->descriptor = *descriptor;
    entry->descriptor.class_name = strdup(descriptor->class_name);

    if (entry->descriptor.class_name == NULL) {
        free(entry);
        return;
    }

    /* Menu names may be strings or integer resource identifiers. */
    if ((uintptr_t)descriptor->menu_name > UINT16_MAX) {
        entry->descriptor.menu_name = strdup(descriptor->menu_name);

        if (entry->descriptor.menu_name == NULL) {
            free((void *)entry->descriptor.class_name);
            free(entry);
            return;
        }
    }

    entry->atom = (uint16_t)next_class_atom++;
    entry->next = window_classes;
    window_classes = entry;

    request->result = entry->atom;

    log_info("RegisterClassExA: class=\"%s\" atom=0x%04x "
             "wndproc=0x%jx style=0x%08x instance=%p",
             entry->descriptor.class_name,
             (unsigned int)entry->atom,
             (uintmax_t)(uintptr_t)entry->descriptor.wndproc,
             entry->descriptor.style,
             entry->descriptor.instance);
}

static uint16_t PE_MS_ABI RegisterClassExA(
    const struct win_wndclassexa *descriptor)
{
    if (descriptor == NULL ||
        descriptor->size != sizeof(*descriptor) ||
        descriptor->wndproc == NULL ||
        (uintptr_t)descriptor->class_name <= UINT16_MAX) {
        log_err("RegisterClassExA: invalid class descriptor");
        return 0;
    }

    struct register_class_request request = {
        .descriptor = descriptor,
        .result = 0,
    };

    if (!host_main_thread_invoke(host_register_class, &request, true)) {
        log_err("RegisterClassExA: host invocation failed");
        return 0;
    }

    return request.result;
}

#define WIN_WS_VISIBLE 0x10000000u
#define WIN_WS_CHILD 0x40000000u
#define WIN_WS_THICKFRAME 0x00040000u
#define WIN_WS_CAPTION 0x00c00000u
#define WIN_CW_USEDEFAULT INT32_MIN

struct guest_window {
    SDL_Window *native;
    SDL_WindowID id;

    struct window_class *window_class;
    pthread_t owner;

    uint32_t style;
    uint32_t ex_style;

    void *instance;
    void *user_data;

    struct guest_window *next;
};

struct create_window_request {
    uint32_t ex_style;
    const char *class_name;
    const char *title;
    uint32_t style;

    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;

    void *parent;
    void *menu;
    void *instance;
    void *parameter;

    pthread_t owner;
    struct guest_window *result;
};

static struct guest_window *windows;

static struct window_class *find_window_class(
    const char *name, void *instance)
{
    uintptr_t identifier = (uintptr_t)name;

    for (struct window_class *entry = window_classes;
         entry != NULL;
         entry = entry->next) {

        if (identifier <= UINT16_MAX) {
            if (entry->atom == identifier)
                return entry;
        } else if (
            entry->descriptor.instance == instance &&
            strcmp(entry->descriptor.class_name, name) == 0) {
            return entry;
        }
    }

    return NULL;
}

static void host_create_window(void *userdata)
{
    struct create_window_request *request = userdata;

    if (!window_initialize())
        return;

    struct window_class *window_class =
        find_window_class(request->class_name, request->instance);

    if (window_class == NULL) {
        log_err("CreateWindowExA: window class not found");
        return;
    }

    if (request->parent != NULL ||
        (request->style & WIN_WS_CHILD)) {
        log_err("CreateWindowExA: child windows not supported");
        return;
    }

    int width = request->width == WIN_CW_USEDEFAULT
                    ? 1280
                    : request->width;

    int height = request->height == WIN_CW_USEDEFAULT
                     ? 720
                     : request->height;

    if (width <= 0)
        width = 1;

    if (height <= 0)
        height = 1;

    SDL_WindowFlags flags = SDL_WINDOW_VULKAN;

    if (request->style & WIN_WS_THICKFRAME)
        flags |= SDL_WINDOW_RESIZABLE;

    if (!(request->style & WIN_WS_CAPTION))
        flags |= SDL_WINDOW_BORDERLESS;

    if (!(request->style & WIN_WS_VISIBLE) &&
        getenv("PE_SHOW_WINDOW") == NULL)
        flags |= SDL_WINDOW_HIDDEN;

    struct guest_window *window = calloc(1, sizeof(*window));

    if (window == NULL)
        return;

    window->native = SDL_CreateWindow(
        request->title != NULL ? request->title : "",
        width,
        height,
        flags);

    if (window->native == NULL) {
        log_err("CreateWindowExA: SDL_CreateWindow failed: %s",
                SDL_GetError());

        free(window);
        return;
    }

    window->id = SDL_GetWindowID(window->native);
    if (game_window_id == 0)
        game_window_id = window->id;
    window->window_class = window_class;
    window->owner = request->owner;
    window->style = request->style;
    window->ex_style = request->ex_style;
    window->instance = request->instance;

    window->next = windows;
    windows = window;

    request->result = window;

    log_info(
        "CreateWindowExA: class=\"%s\" title=\"%s\" "
        "size=%dx%d style=0x%08x ex_style=0x%08x "
        "hwnd=%p native=%p id=%u",
        window_class->descriptor.class_name,
        request->title != NULL ? request->title : "",
        width,
        height,
        request->style,
        request->ex_style,
        (void *)window,
        (void *)window->native,
        (unsigned int)window->id);
}

static void *PE_MS_ABI CreateWindowExA(
    uint32_t ex_style,
    const char *class_name,
    const char *title,
    uint32_t style,
    int32_t x,
    int32_t y,
    int32_t width,
    int32_t height,
    void *parent,
    void *menu,
    void *instance,
    void *parameter)
{
    log_dbg(
        "CreateWindowExA: caller=%p "
        "position=(%d,%d) size=%dx%d "
        "style=0x%08x ex_style=0x%08x "
        "parent=%p menu=%p instance=%p param=%p",
        __builtin_return_address(0),
        x, y, width, height,
        style, ex_style,
        parent, menu, instance, parameter);

    struct create_window_request request = {
        .ex_style = ex_style,
        .class_name = class_name,
        .title = title,
        .style = style,
        .x = x,
        .y = y,
        .width = width,
        .height = height,
        .parent = parent,
        .menu = menu,
        .instance = instance,
        .parameter = parameter,
        .owner = pthread_self(),
        .result = NULL,
    };

    if (!host_main_thread_invoke(host_create_window, &request, true)) {
        log_err("CreateWindowExA: host invocation failed");
        return NULL;
    }

    return request.result;
}

struct show_window_request {
    void *hwnd;
    int32_t command;
    int32_t previous_visibility;
};

static void host_show_window(void *userdata)
{
    struct show_window_request *request = userdata;
    struct guest_window *window = windows;

    while (window != NULL && window != request->hwnd)
        window = window->next;

    if (window == NULL) {
        log_err("ShowWindow: invalid hwnd=%p", request->hwnd);
        return;
    }

    request->previous_visibility =
        (window->style & WIN_WS_VISIBLE) != 0;

    bool success = false;

    switch (request->command) {
    case 0: /* SW_HIDE */
        success = SDL_HideWindow(window->native);
        break;

    case 1: /* SW_SHOWNORMAL */
    case 9: /* SW_RESTORE */
        success = SDL_ShowWindow(window->native) &&
                  SDL_RestoreWindow(window->native);
        break;

    case 2:  /* SW_SHOWMINIMIZED */
    case 6:  /* SW_MINIMIZE */
    case 7:  /* SW_SHOWMINNOACTIVE */
    case 11: /* SW_FORCEMINIMIZE */
        success = SDL_ShowWindow(window->native) &&
                  SDL_MinimizeWindow(window->native);
        break;

    case 3: /* SW_SHOWMAXIMIZED */
        success = SDL_ShowWindow(window->native) &&
                  SDL_MaximizeWindow(window->native);
        break;

    case 4:  /* SW_SHOWNOACTIVATE */
    case 5:  /* SW_SHOW */
    case 8:  /* SW_SHOWNA */
    case 10: /* SW_SHOWDEFAULT */
        success = SDL_ShowWindow(window->native);
        break;

    default:
        log_err("ShowWindow: unsupported command=%d",
                request->command);
        return;
    }

    if (!success) {
        log_err("ShowWindow: SDL operation failed: %s",
                SDL_GetError());
        return;
    }

    if (request->command == 0)
        window->style &= ~WIN_WS_VISIBLE;
    else
        window->style |= WIN_WS_VISIBLE;

    if (request->command != 0)
        SDL_SyncWindow(window->native);
    /* Do not acquire a window surface: presentation owns an SDL_Renderer. */

    log_info("ShowWindow: hwnd=%p command=%d visible=%d",
             request->hwnd, request->command,
             (window->style & WIN_WS_VISIBLE) != 0);
}

static struct guest_window *find_present_window(void)
{
    struct guest_window *window = windows;

    while (window != NULL) {
        if (window->native != NULL && (window->style & WIN_WS_VISIBLE))
            return window;
        window = window->next;
    }

    return NULL;
}

/* SDL operations stay on the host main thread; WSI uses the native Vulkan device. */
struct vulkan_extensions_request {
    const char *const *names;
    uint32_t count;
};
static void host_vulkan_extensions(void *arg)
{
    struct vulkan_extensions_request *r = arg;
    static bool loaded;
    if (!window_initialize())
        return;
    if (!loaded) {
        if (!SDL_Vulkan_LoadLibrary(NULL)) {
            log_err("[native] SDL_Vulkan_LoadLibrary: %s", SDL_GetError());
            return;
        }
        loaded = true;
    }
    r->names = SDL_Vulkan_GetInstanceExtensions(&r->count);
}
bool guest_window_vulkan_extensions(const char *const **names, uint32_t *count)
{
    struct vulkan_extensions_request r = {0};
    if (host_main_thread_is_current())
        host_vulkan_extensions(&r);
    else if (!host_main_thread_invoke(host_vulkan_extensions, &r, true))
        return false;
    *names = r.names;
    *count = r.count;
    return r.names != NULL;
}
struct vulkan_surface_request {
    VkInstance instance;
    VkSurfaceKHR surface;
    uint32_t width, height;
    bool ok;
};
static void host_vulkan_surface(void *arg)
{
    struct vulkan_surface_request *r = arg;
    struct guest_window *w = find_present_window();
    if (!w)
        return;
    int width = 0, height = 0;
    if (!SDL_GetWindowSizeInPixels(w->native, &width, &height) || width <= 0 || height <= 0)
        return;
    if (!r->surface && !SDL_Vulkan_CreateSurface(w->native, r->instance, NULL, &r->surface)) {
        log_err("[native] SDL_Vulkan_CreateSurface: %s", SDL_GetError());
        return;
    }
    r->width = (uint32_t)width;
    r->height = (uint32_t)height;
    r->ok = true;
}
bool guest_window_vulkan_surface(VkInstance instance, VkSurfaceKHR *surface, uint32_t *width, uint32_t *height)
{
    struct vulkan_surface_request r = {.instance = instance, .surface = *surface};
    if (host_main_thread_is_current())
        host_vulkan_surface(&r);
    else if (!host_main_thread_invoke(host_vulkan_surface, &r, true))
        return false;
    if (!r.ok)
        return false;
    *surface = r.surface;
    *width = r.width;
    *height = r.height;
    return true;
}

static int32_t PE_MS_ABI ShowWindow(void *hwnd, int32_t command)
{
    struct show_window_request request = {
        .hwnd = hwnd,
        .command = command,
    };

    if (!host_main_thread_invoke(host_show_window, &request, true))
        return 0;

    return request.previous_visibility;
}

static int32_t PE_MS_ABI PeekMessageA(
    void *message,
    void *hwnd,
    uint32_t filter_min,
    uint32_t filter_max,
    uint32_t remove_flags)
{
    log_dbg(
        "PeekMessageA: caller=%p msg=%p hwnd=%p "
        "min=0x%x max=0x%x flags=0x%x",
        __builtin_return_address(0),
        message,
        hwnd,
        filter_min,
        filter_max,
        remove_flags);

    return 0;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("ext-ms-win-rtcore-ntuser-window-ansi-l1-1-0.dll", "RegisterClassExA", RegisterClassExA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("ext-ms-win-rtcore-ntuser-window-ansi-l1-1-0.dll", "CreateWindowExA", CreateWindowExA, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("ext-ms-win-rtcore-ntuser-window-l1-1-0.dll", "ShowWindow", ShowWindow, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("ext-ms-win-rtcore-ntuser-message-ansi-l1-1-0.dll", "PeekMessageA", PeekMessageA, IAT_PATCH_STUB),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
