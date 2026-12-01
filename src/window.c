#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <math.h>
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

    /* PeekMessageA is still a stub: closing a native SDL window must
     * terminate the loader rather than leave the guest running headless.
     * Do not run exit handlers while guest/decoder workers may be blocked
     * on the host main thread. The OS reclaims process resources. */
    if (SDL_HasEvent(SDL_EVENT_QUIT) ||
        SDL_HasEvent(SDL_EVENT_WINDOW_CLOSE_REQUESTED))
        _Exit(EXIT_SUCCESS);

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

struct debug_video_texture {
    SDL_Texture *texture;
    SDL_PixelFormat format;
    SDL_Colorspace colorspace;
    int width, height;
};

struct guest_window {
    SDL_Window *native;
    SDL_WindowID id;
    SDL_Renderer *renderer;
    struct debug_video_texture video_textures[UI_DEBUG_MAX_VIDEO_DRAWS];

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

/* Keep ordinary UI geometry and video presentation on SDL. */
static void render_debug_ui(SDL_Renderer *renderer,const struct ui_debug_vertex *vertices,
    size_t count, const SDL_FRect *viewport)
{
    if (!count) return;
    SDL_Vertex *v=malloc(count*sizeof(*v));
    if (!v) return;
    for (size_t i=0;i<count;++i) {
        v[i].position.x=viewport->x+vertices[i].x*viewport->w;
        v[i].position.y=viewport->y+vertices[i].y*viewport->h;
        v[i].color=(SDL_FColor){vertices[i].r,vertices[i].g,vertices[i].b,vertices[i].a};
        v[i].tex_coord=(SDL_FPoint){0,0};
    }
    if (!SDL_RenderGeometry(renderer,NULL,v,(int)count,NULL,0))
        log_err("Present: SDL_RenderGeometry failed: %s",SDL_GetError());
    free(v);
}

/* SDL's native planar texture shader supports standard YCbCr matrices,
 * not arbitrary guest shader arithmetic. Match the captured matrix instead
 * of selecting the default (JPEG/full-range) texture colorspace blindly. */
static SDL_Colorspace debug_video_colorspace(const struct ui_debug_yuv_draw *draw,
                                             double *error)
{
    static const struct {
        double kr, kb;
        SDL_Colorspace limited, full;
    } candidates[] = {
        {0.2126, 0.0722, SDL_COLORSPACE_BT709_LIMITED, SDL_COLORSPACE_BT709_FULL},
        {0.2990, 0.1140, SDL_COLORSPACE_BT601_LIMITED, SDL_COLORSPACE_BT601_FULL},
        {0.2627, 0.0593, SDL_COLORSPACE_BT2020_LIMITED, SDL_COLORSPACE_BT2020_FULL},
    };
    SDL_Colorspace best = SDL_COLORSPACE_BT709_LIMITED;
    double best_error = 1e100;
    for (size_t n = 0; n < sizeof(candidates)/sizeof(candidates[0]); ++n) {
        double kr = candidates[n].kr, kb = candidates[n].kb, kg = 1.0-kr-kb;
        for (unsigned full = 0; full < 2; ++full) {
            double ys = full ? 1.0 : 255.0/219.0;
            double cs = full ? 1.0 : 255.0/224.0;
            double y0 = full ? 0.0 : 16.0/255.0;
            double cr[3] = {2*(1-kr)*cs, -2*kr*(1-kr)/kg*cs, 0};
            double cb[3] = {0, -2*kb*(1-kb)/kg*cs, 2*(1-kb)*cs};
            double e = 0;
            for (unsigned i = 0; i < 3; ++i) {
                double offset = -y0*ys - (128.0/255.0)*(cr[i]+cb[i]);
                e += fabs(draw->coeff[0][i]-cr[i]);
                e += fabs(draw->coeff[1][i]-cb[i]);
                e += fabs(draw->coeff[2][i]-offset);
                e += fabs(draw->coeff[3][i]-ys);
            }
            if (e < best_error) {
                best_error = e;
                best = full ? candidates[n].full : candidates[n].limited;
            }
        }
    }
    *error = best_error;
    return best;
}

/* Do not let SDL silently emulate unsupported YUV formats with CPU RGB
 * conversion. The native OpenGL renderer supports planar IYUV/YV12. */
static SDL_PixelFormat debug_video_native_format(SDL_Renderer *renderer)
{
    const char *name = SDL_GetRendererName(renderer);
    if (!name || !strcmp(name, "software")) return SDL_PIXELFORMAT_UNKNOWN;
    const SDL_PixelFormat *formats = SDL_GetPointerProperty(
        SDL_GetRendererProperties(renderer), SDL_PROP_RENDERER_TEXTURE_FORMATS_POINTER, NULL);
    if (!formats) return SDL_PIXELFORMAT_UNKNOWN;
    SDL_PixelFormat fallback = SDL_PIXELFORMAT_UNKNOWN;
    for (; *formats != SDL_PIXELFORMAT_UNKNOWN; ++formats) {
        if (*formats == SDL_PIXELFORMAT_IYUV) return *formats;
        if (*formats == SDL_PIXELFORMAT_YV12) fallback = *formats;
    }
    return fallback;
}

static bool render_debug_yuv(struct guest_window *window, size_t slot,
    const struct ui_debug_yuv_draw *draw, const SDL_FRect *viewport)
{
    SDL_Renderer *renderer = window->renderer;
    struct debug_video_texture *cache = &window->video_textures[slot];
    const struct ui_debug_atlas *y = &draw->planes[0], *u = &draw->planes[1], *v = &draw->planes[2];
    if (!y->pixels || !u->pixels || !v->pixels || y->width <= 0 || y->height <= 0 ||
        y->pitch < y->width || u->pitch < u->width || v->pitch < v->width ||
        u->width*2 != y->width || u->height*2 != y->height ||
        u->width != v->width || u->height != v->height) return false;
    double error;
    SDL_Colorspace colorspace = debug_video_colorspace(draw, &error);
    static bool warned_approx;
    if (!warned_approx && (error > 0.02 || draw->lut_omitted || fabsf(draw->min_y)>1e-5f ||
        fabsf(draw->uv_scale[0]-draw->uv_scale[2])>1e-5f ||
        fabsf(draw->uv_scale[1]-draw->uv_scale[3])>1e-5f)) {
        warned_approx = true;
        log_info("SDL standard YUV approximation: custom matrix/LUT/clamp/UV not fully reproduced (matrix error %.4f)", error);
    }
    SDL_PixelFormat format = debug_video_native_format(renderer);
    if (format == SDL_PIXELFORMAT_UNKNOWN) {
        static bool warned;
        if (!warned) { warned = true; log_info("SDL renderer %s lacks native planar YUV; try SDL_RENDER_DRIVER=opengl", SDL_GetRendererName(renderer) ? SDL_GetRendererName(renderer) : "unknown"); }
        return false;
    }
    if (!cache->texture || cache->width != y->width || cache->height != y->height ||
        cache->colorspace != colorspace || cache->format != format) {
        SDL_PropertiesID props = SDL_CreateProperties();
        if (!props) return false;
        bool ok = SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, format) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, y->width) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, y->height) &&
            SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, colorspace);
        SDL_Texture *texture = ok ? SDL_CreateTextureWithProperties(renderer, props) : NULL;
        SDL_DestroyProperties(props);
        if (!texture) return false;
        if (!SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND) ||
            !SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR)) {
            SDL_DestroyTexture(texture);
            return false;
        }
        if (cache->texture) SDL_DestroyTexture(cache->texture);
        *cache = (struct debug_video_texture){texture, format, colorspace, y->width, y->height};
        log_info("native SDL YUV: renderer=%s texture=%dx%d colorspace=%#x",
            SDL_GetRendererName(renderer), y->width, y->height, (unsigned)colorspace);
    }
    /* API takes semantic Y,U,V order for both IYUV and YV12. SDL handles
     * pitches and native plane storage. There is no host RGB framebuffer. */
    if (!SDL_UpdateYUVTexture(cache->texture, NULL, y->pixels, y->pitch,
                              u->pixels, u->pitch, v->pixels, v->pitch)) return false;
    SDL_Vertex vertices[4];
    static const int indices[6] = {0,1,2,2,1,3};
    for (unsigned i = 0; i < 4; ++i) {
        const struct ui_debug_yuv_vertex *p = &draw->vertices[i];
        vertices[i].position = (SDL_FPoint){viewport->x+p->x*viewport->w, viewport->y+p->y*viewport->h};
        vertices[i].color = (SDL_FColor){p->color[0],p->color[1],p->color[2],p->color[3]};
        vertices[i].tex_coord = (SDL_FPoint){p->u*draw->uv_scale[0],p->v*draw->uv_scale[1]};
    }
    /* The captured movie quad has constant clip W, so SDL's affine UV
     * interpolation is sufficient. Arbitrary perspective is not emulated. */
    SDL_Rect clip = {(int)ceilf(viewport->x),(int)ceilf(viewport->y),
                     (int)floorf(viewport->x+viewport->w)-(int)ceilf(viewport->x),
                     (int)floorf(viewport->y+viewport->h)-(int)ceilf(viewport->y)};
    SDL_Rect previous;
    bool clipped = SDL_RenderClipEnabled(renderer);
    if (clipped && !SDL_GetRenderClipRect(renderer, &previous)) return false;
    if (!SDL_SetRenderClipRect(renderer, &clip)) return false;
    bool ok = SDL_RenderGeometry(renderer, cache->texture, vertices, 4, indices, 6);
    if (!SDL_SetRenderClipRect(renderer, clipped ? &previous : NULL)) return false;
    return ok;
}

static void host_present_debug(void *userdata)
{
    (void)userdata;
    struct guest_window *window=find_present_window();
    if (!window) return;
    struct ui_debug_frame frame;
    if (!guest_window_take_debug_frame(&frame)) return;
    static unsigned frames;
    unsigned hit=++frames;
    bool report=hit<=8||!(hit&(hit-1));
    if (!ensure_window_renderer(window)) goto out;
    if (!SDL_SetRenderDrawColor(window->renderer,0,0,0,255)||!SDL_RenderClear(window->renderer)) {
        log_err("Present: SDL clear failed: %s",SDL_GetError()); goto out;
    }
    int width=0,height=0;
    if (!SDL_GetWindowSizeInPixels(window->native,&width,&height)||width<=0||height<=0) goto out;
    float w=(float)width,h=(float)height;
    if (w*9>h*16) w=h*16/9; else h=w*9/16;
    SDL_FRect viewport={((float)width-w)*0.5f,((float)height-h)*0.5f,w,h};
    size_t cursor=0;
    size_t rendered_video=0;
    for (size_t i=0;i<frame.video_count;++i) {
        const struct ui_debug_yuv_draw *draw=&frame.video[i];
        size_t before=draw->ui_before;
        if (before<cursor||before>frame.count||before%3) continue;
        if (before>cursor) render_debug_ui(window->renderer,frame.vertices+cursor,before-cursor,&viewport);
        if (!render_debug_yuv(window,i,draw,&viewport)) {
            static bool reported;
            if (!reported) { reported = true; log_info("SDL YUV presentation failed: %s",SDL_GetError()); }
        } else {
            ++rendered_video;
        }
        cursor=before;
    }
    if (frame.count>cursor) render_debug_ui(window->renderer,frame.vertices+cursor,frame.count-cursor,&viewport);
    if (!SDL_RenderPresent(window->renderer)) log_err("Present: SDL_RenderPresent failed: %s",SDL_GetError());
    else {
        /* Only log transitions, not every video frame. Empty captures are
         * not proof that the guest deliberately rendered black. */
        static int previous_kind = -1;
        static Uint64 previous_ticks;
        const int kind = rendered_video ? 2 : frame.video_count ? 3 : frame.count ? 1 : 0;
        const Uint64 now = SDL_GetTicks();
        if (kind != previous_kind) {
            static const char *const names[] = {"empty", "UI", "video", "video not rendered"};
            log_info("SDL present transition: %s -> %s after %llu ms, tick=%llu ms, vertices=%zu captured_video=%zu rendered_video=%zu",
                     previous_kind < 0 ? "initial" : names[previous_kind], names[kind],
                     (unsigned long long)(previous_kind < 0 ? 0 : now - previous_ticks),
                     (unsigned long long)now, frame.count, frame.video_count, rendered_video);
            previous_kind = kind;
            previous_ticks = now;
        }
        if (report) log_info("UI preview SDL: presented %zu vertices and %zu YUV draws",frame.count,frame.video_count);
    }
out:
    ui_debug_frame_free(&frame);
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
