#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

#include <SDL3/SDL.h>

#include <iat_patch.h>
#include <host.h>
#include <log.h>
#include "ui_debug_frame.h"
#include "gameinput_host.h"

typedef intptr_t (PE_MS_ABI *win_wndproc_fn)(
    void *hwnd,
    uint32_t message,
    uintptr_t wparam,
    intptr_t lparam
);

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

/* SDL owner thread only. Keep keyboard events separate from guest COM calls. */
static bool pad_keys[SDL_SCANCODE_COUNT];
static SDL_WindowID pad_focus;

static void publish_keyboard_pad(void)
{
    const bool *k = pad_keys;
    struct gi_pad_state p = {
        .buttons = (k[SDL_SCANCODE_RETURN] || k[SDL_SCANCODE_SPACE] ? GI_A : 0)
                 | (k[SDL_SCANCODE_ESCAPE] || k[SDL_SCANCODE_B] ? GI_B : 0)
                 | (k[SDL_SCANCODE_X] ? GI_X : 0)
                 | (k[SDL_SCANCODE_Y] ? GI_Y : 0)
                 | (k[SDL_SCANCODE_UP] ? GI_UP : 0)
                 | (k[SDL_SCANCODE_DOWN] ? GI_DOWN : 0)
                 | (k[SDL_SCANCODE_LEFT] ? GI_LEFT : 0)
                 | (k[SDL_SCANCODE_RIGHT] ? GI_RIGHT : 0)
                 | (k[SDL_SCANCODE_Q] ? GI_LB : 0)
                 | (k[SDL_SCANCODE_E] ? GI_RB : 0)
                 | (k[SDL_SCANCODE_TAB] ? GI_VIEW : 0)
                 | (k[SDL_SCANCODE_F1] ? GI_MENU : 0)
                 | (k[SDL_SCANCODE_F2] ? GI_LS : 0)
                 | (k[SDL_SCANCODE_F3] ? GI_RS : 0),
        .lt = k[SDL_SCANCODE_Z] ? 1.0f : 0.0f,
        .rt = k[SDL_SCANCODE_C] ? 1.0f : 0.0f,
        .lx = (float)k[SDL_SCANCODE_D] - (float)k[SDL_SCANCODE_A],
        .ly = (float)k[SDL_SCANCODE_W] - (float)k[SDL_SCANCODE_S],
        .rx = (float)k[SDL_SCANCODE_L] - (float)k[SDL_SCANCODE_J],
        .ry = (float)k[SDL_SCANCODE_I] - (float)k[SDL_SCANCODE_K],
    };
    /* Normalize diagonal digital sticks to the unit circle. */
    if (p.lx && p.ly) { p.lx *= 0.70710678f; p.ly *= 0.70710678f; }
    if (p.rx && p.ry) { p.rx *= 0.70710678f; p.ry *= 0.70710678f; }
    gameinput_host_publish(&p);
}

static void window_pump(void *userdata)
{
    (void)userdata;
    SDL_PumpEvents();
    SDL_Window *focus = SDL_GetKeyboardFocus();
    SDL_WindowID id = focus ? SDL_GetWindowID(focus) : 0;
    if (id != pad_focus) {
        memset(pad_keys, 0, sizeof(pad_keys));
        pad_focus = id;
        publish_keyboard_pad();
    }
    /* Consume only keyboard events, preserving existing non-key event behavior.
     * Process each edge rather than sampling once so short taps enter history. */
    SDL_Event events[32];
    int n;
    do {
        n = SDL_PeepEvents(events, 32, SDL_GETEVENT, SDL_EVENT_KEY_DOWN, SDL_EVENT_KEY_UP);
        for (int i = 0; i < n; ++i) {
            const SDL_KeyboardEvent *e = &events[i].key;
            if (!id || e->windowID != id || e->repeat ||
                (unsigned)e->scancode >= SDL_SCANCODE_COUNT) continue;
            pad_keys[e->scancode] = events[i].type == SDL_EVENT_KEY_DOWN;
            publish_keyboard_pad();
        }
    } while (n == 32);
    /* Reconcile missed releases (e.g. focus changes inside one pump). */
    if (id) {
        int count = 0;
        const bool *keys = SDL_GetKeyboardState(&count);
        if (keys && count > 0) {
            size_t limit = (size_t)count < SDL_SCANCODE_COUNT ? (size_t)count : SDL_SCANCODE_COUNT;
            for (size_t i = 0; i < limit; ++i) pad_keys[i] = keys[i];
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

#define WIN_WS_VISIBLE    0x10000000u
#define WIN_WS_CHILD      0x40000000u
#define WIN_WS_THICKFRAME 0x00040000u
#define WIN_WS_CAPTION    0x00c00000u
#define WIN_CW_USEDEFAULT INT32_MIN

struct guest_window {
    SDL_Window *native;
    SDL_WindowID id;
    SDL_Renderer *renderer;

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
            strcmp(entry->descriptor.class_name, name) == 0
        ) {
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
        ? 1280 : request->width;

    int height = request->height == WIN_CW_USEDEFAULT
        ? 720 : request->height;

    if (width <= 0)
        width = 1;

    if (height <= 0)
        height = 1;

    SDL_WindowFlags flags = 0;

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
        flags
    );

    if (window->native == NULL) {
        log_err("CreateWindowExA: SDL_CreateWindow failed: %s",
                SDL_GetError());

        free(window);
        return;
    }

    window->id = SDL_GetWindowID(window->native);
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
        (unsigned int)window->id
    );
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
        parent, menu, instance, parameter
    );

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

    case 2: /* SW_SHOWMINIMIZED */
    case 6: /* SW_MINIMIZE */
    case 7: /* SW_SHOWMINNOACTIVE */
    case 11: /* SW_FORCEMINIMIZE */
        success = SDL_ShowWindow(window->native) &&
                  SDL_MinimizeWindow(window->native);
        break;

    case 3: /* SW_SHOWMAXIMIZED */
        success = SDL_ShowWindow(window->native) &&
                  SDL_MaximizeWindow(window->native);
        break;

    case 4: /* SW_SHOWNOACTIVATE */
    case 5: /* SW_SHOW */
    case 8: /* SW_SHOWNA */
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

static bool ensure_window_renderer(struct guest_window *window)
{
    if (window->renderer != NULL)
        return true;

    window->renderer = SDL_CreateRenderer(window->native, NULL);
    if (window->renderer == NULL) {
        log_err("Present: SDL_CreateRenderer failed: %s", SDL_GetError());
        return false;
    }

    if (!SDL_SetRenderDrawBlendMode(window->renderer, SDL_BLENDMODE_BLEND))
        log_err("Present: SDL_SetRenderDrawBlendMode failed: %s", SDL_GetError());

    log_info("Present: created SDL renderer=%p for hwnd=%p native=%p",
             (void *)window->renderer,
             (void *)window,
             (void *)window->native);

    return true;
}

static void host_present_debug(void *userdata)
{
    (void)userdata;

    struct guest_window *window = find_present_window();
    if (window == NULL)
        return;

    struct ui_debug_vertex *vertices = NULL;
    size_t count = 0;
    bool ready = guest_window_take_ui_frame(&vertices, &count);

    static unsigned frames;
    unsigned hit = ++frames;
    bool report = hit <= 8 || !(hit & (hit - 1));
    if (report)
        log_info("UI preview SDL: ready=%d vertices=%zu", ready, count);
    if (!ready) {
        free(vertices);
        return;
    }

    if (!ensure_window_renderer(window)) {
        free(vertices);
        return;
    }

    if (!SDL_SetRenderDrawColor(window->renderer, 0, 0, 0, 255) ||
        !SDL_RenderClear(window->renderer)) {
        log_err("Present: SDL clear failed: %s", SDL_GetError());
        free(vertices);
        return;
    }

    if (count != 0) {
        int width = 0;
        int height = 0;

        if (!SDL_GetWindowSizeInPixels(window->native, &width, &height)) {
            log_err("Present: SDL_GetWindowSizeInPixels failed: %s",
                    SDL_GetError());
            free(vertices);
            return;
        }

        if (width <= 0 || height <= 0) {
            free(vertices);
            return;
        }
        /* Fit the original 16:9 viewport into the host window. */
        float w = (float)width, h = (float)height;
        if (w * 9.0f > h * 16.0f) w = h * 16.0f / 9.0f;
        else h = w * 9.0f / 16.0f;
        float ox = ((float)width - w) * 0.5f;
        float oy = ((float)height - h) * 0.5f;
        SDL_Vertex *render_vertices =
            malloc(count * sizeof(*render_vertices));

        if (render_vertices == NULL) {
            log_err("Present: out of memory for %zu UI vertices", count);
            free(vertices);
            return;
        }

        for (size_t i = 0; i < count; ++i) {
            render_vertices[i].position.x = ox + vertices[i].x * w;
            render_vertices[i].position.y = oy + vertices[i].y * h;
            render_vertices[i].color.r = vertices[i].r;
            render_vertices[i].color.g = vertices[i].g;
            render_vertices[i].color.b = vertices[i].b;
            render_vertices[i].color.a = vertices[i].a;
            render_vertices[i].tex_coord.x = 0.0f;
            render_vertices[i].tex_coord.y = 0.0f;
        }

        if (!SDL_RenderGeometry(window->renderer,
                                NULL,
                                render_vertices,
                                (int)count,
                                NULL,
                                0)) {
            log_err("Present: SDL_RenderGeometry failed: %s",
                    SDL_GetError());
        }

        free(render_vertices);
    }

    if (!SDL_RenderPresent(window->renderer))
        log_err("Present: SDL_RenderPresent failed: %s", SDL_GetError());
    else if (report)
        log_info("UI preview SDL: presented %zu vertices", count);
    free(vertices);
}

void guest_window_present_debug(void)
{
    host_main_thread_invoke(host_present_debug, NULL, true);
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
        remove_flags
    );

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
