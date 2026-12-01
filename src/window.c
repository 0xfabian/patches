#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdio.h>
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
#include "ui_sw_raster.h"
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

static SDL_BlendMode debug_blend_mode(unsigned blend)
{
    if(blend==2)return SDL_BLENDMODE_NONE;
    if(blend==1)return SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE,SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,SDL_BLENDOPERATION_ADD,SDL_BLENDFACTOR_ONE,SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,SDL_BLENDOPERATION_ADD);
    if(blend==3)return SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_SRC_ALPHA,SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,SDL_BLENDOPERATION_ADD,SDL_BLENDFACTOR_SRC_ALPHA,SDL_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,SDL_BLENDOPERATION_ADD);
    return SDL_BLENDMODE_BLEND;
}
static void debug_set_blend(SDL_Renderer *r,SDL_Texture *t,unsigned blend)
{
    SDL_BlendMode mode=debug_blend_mode(blend);
    if(t){if(!SDL_SetTextureBlendMode(t,mode))SDL_SetTextureBlendMode(t,SDL_BLENDMODE_BLEND);}
    else if(!SDL_SetRenderDrawBlendMode(r,mode))SDL_SetRenderDrawBlendMode(r,SDL_BLENDMODE_BLEND);
}

/* Keep ordinary UI geometry and video presentation on SDL. */
static bool render_debug_geometry(SDL_Renderer *renderer,const struct ui_debug_vertex *vertices,
    size_t count,const SDL_FRect *viewport,SDL_Texture *texture)
{
    if(!count)return true;
    /* SDL copies geometry into its command queue; reuse CPU staging memory. */
    static SDL_Vertex *scratch;static size_t capacity;
    if(count>capacity){size_t cap=capacity?capacity:1024;while(cap<count)cap*=2;void *q=realloc(scratch,cap*sizeof(*scratch));if(!q)return false;scratch=q;capacity=cap;}
    SDL_Vertex *v=scratch;
    for(size_t i=0;i<count;++i) {
        v[i].position=(SDL_FPoint){viewport->x+vertices[i].x*viewport->w,viewport->y+vertices[i].y*viewport->h};
        v[i].color=(SDL_FColor){vertices[i].r,vertices[i].g,vertices[i].b,vertices[i].a};
        v[i].tex_coord=(SDL_FPoint){vertices[i].u,vertices[i].v};
    }
    debug_set_blend(renderer,texture,vertices[0].blend);
    bool ok=SDL_RenderGeometry(renderer,texture,v,(int)count,NULL,0);
    if(!ok) log_err("Present: SDL_RenderGeometry failed: %s",SDL_GetError());
    return ok;
}

/* Shader math not expressible by SDL texture modulation goes through a
 * transparent premultiplied CPU layer. Preserve video and draw ordering. */
static void render_debug_shader_layer(SDL_Renderer *renderer,const struct ui_debug_vertex *v,size_t n,const SDL_FRect *viewport)
{
    int width=(int)ceilf(viewport->w),height=(int)ceilf(viewport->h);
    if(width<=0||height<=0||width>8192||height>8192)return;
    struct ui_sw_rect bounds=ui_sw_bounds(v,n,width,height);
    int full_w=width,full_h=height;
    if(v->has_clip){int x0=(int)floorf(fmaxf(0,fminf(1,v->clip[0]))*width),y0=(int)floorf(fmaxf(0,fminf(1,v->clip[1]))*height);
        int x1=(int)ceilf(fmaxf(0,fminf(1,v->clip[2]))*width),y1=(int)ceilf(fmaxf(0,fminf(1,v->clip[3]))*height);
        if(bounds.x0<x0)bounds.x0=x0;if(bounds.y0<y0)bounds.y0=y0;if(bounds.x1>x1)bounds.x1=x1;if(bounds.y1>y1)bounds.y1=y1;}
    width=bounds.x1-bounds.x0;height=bounds.y1-bounds.y0;
    if(width<=0||height<=0)return;
    static uint32_t *pixels;static size_t capacity;
    size_t len=(size_t)width*height;
    if(len>capacity){void *q=realloc(pixels,len*4);if(!q)return;pixels=q;capacity=len;}
    memset(pixels,0,len*4);struct ui_sw_surface surface={pixels,width,height};
    for(size_t i=0;i<n;i+=3)ui_sw_shader_triangle_region(&surface,v+i,full_w,full_h,bounds.x0,bounds.y0);
    static SDL_Texture *tex;static SDL_Renderer *owner;static int tw,th;
    if(!tex||owner!=renderer||tw!=width||th!=height){if(tex)SDL_DestroyTexture(tex);tex=SDL_CreateTexture(renderer,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_STREAMING,width,height);owner=renderer;tw=width;th=height;}
    if(!tex)return;
    /* CPU layer is already premultiplied. Avoid an entire extra image pass. */
    if(!SDL_SetTextureBlendMode(tex,debug_blend_mode(1))){
        if(!SDL_SetTextureBlendMode(tex,SDL_BLENDMODE_BLEND))return;
        for(size_t i=0;i<len;++i){uint32_t z=pixels[i];unsigned a=z>>24;if(a&&a!=255){unsigned r=((z>>16)&255)*255/a,g=((z>>8)&255)*255/a,b=(z&255)*255/a;pixels[i]=(a<<24)|((r>255?255:r)<<16)|((g>255?255:g)<<8)|(b>255?255:b);}}
    }
    SDL_FRect rect={viewport->x+bounds.x0*viewport->w/full_w,viewport->y+bounds.y0*viewport->h/full_h,width*viewport->w/full_w,height*viewport->h/full_h};
    if(SDL_UpdateTexture(tex,NULL,pixels,width*4))SDL_RenderTexture(renderer,tex,NULL,&rect);
}

/* A draw's shader may be expressed entirely as native GPU modulation. */
static bool debug_native_vertices(const struct ui_debug_vertex *v,size_t n,struct ui_debug_vertex **out,bool *baked)
{
    *out=NULL;*baked=false;
    if(!n)return false;
    enum ui_debug_mode mode=v->mode;
    if(mode!=UI_DEBUG_SHADER_ALPHA&&mode!=UI_DEBUG_SHADER_MODULATE&&mode!=UI_DEBUG_SHADER_RGBA&&mode!=UI_DEBUG_SHADER_DITHER)return false;
    if(mode==UI_DEBUG_SHADER_RGBA||mode==UI_DEBUG_SHADER_DITHER){
        bool mod=true,affine=true;
        for(size_t i=0;i<n;++i)for(unsigned c=0;c<4;++c){
            if(v[i].add[c]!=0||v[i].mul[c]<0||v[i].mul[c]>1)mod=false;
            float lo=v[i].add[c],hi=lo+v[i].mul[c];
            if(!isfinite(lo)||!isfinite(hi)||lo<0||lo>1||hi<0||hi>1||v[i].add[c]!=v[0].add[c]||v[i].mul[c]!=v[0].mul[c])affine=false;
        }
        if(!mod&&!affine)return false;
        *baked=!mod;
    }
    struct ui_debug_vertex *tmp=malloc(n*sizeof(*tmp));if(!tmp)return false;
    memcpy(tmp,v,n*sizeof(*tmp));
    for(size_t i=0;i<n;++i){
        struct ui_debug_vertex *q=tmp+i;
        if(mode==UI_DEBUG_SHADER_RGBA||mode==UI_DEBUG_SHADER_DITHER){
            q->r=*baked?1:q->mul[0];q->g=*baked?1:q->mul[1];q->b=*baked?1:q->mul[2];q->a=(*baked?1:q->mul[3])*q->coverage;
        }
        if(!isfinite(q->r)||!isfinite(q->g)||!isfinite(q->b)||!isfinite(q->a)||q->r<0||q->r>1||q->g<0||q->g>1||q->b<0||q->b>1||q->a<0||q->a>1||q->u<0||q->u>1||q->v<0||q->v>1){free(tmp);return false;}
    }
    *out=tmp;return true;
}
/* The capture shares immutable snapshots across draws. Upload each at most
 * once per frame and reuse the GPU texture for all matching batches. */
#define DEBUG_IMAGE_CACHE_MAX 32
#define DEBUG_IMAGE_CACHE_BYTES (128u*1024u*1024u)
static struct {struct ui_debug_image *image;bool alpha,baked;float add[4],mul[4];SDL_Texture *tex;SDL_Renderer *owner;uint64_t stamp;size_t bytes;} debug_image_cache[DEBUG_IMAGE_CACHE_MAX];
static size_t debug_image_cache_bytes;static uint64_t debug_image_cache_clock;
static void debug_image_cache_evict(unsigned i)
{
    if(!debug_image_cache[i].tex)return;
    SDL_DestroyTexture(debug_image_cache[i].tex);ui_debug_image_release(debug_image_cache[i].image);
    debug_image_cache_bytes-=debug_image_cache[i].bytes;memset(&debug_image_cache[i],0,sizeof(debug_image_cache[i]));
}
static void debug_image_cache_put(SDL_Renderer *r,struct ui_debug_image *im,bool alpha,bool baked,const struct ui_debug_vertex *v,SDL_Texture *tex)
{
    size_t bytes=(size_t)im->width*im->height*4;unsigned slot;
    if(bytes>DEBUG_IMAGE_CACHE_BYTES){SDL_DestroyTexture(tex);return;}
    for(;;){unsigned empty=DEBUG_IMAGE_CACHE_MAX,oldest=0;uint64_t stamp=UINT64_MAX;
        for(unsigned i=0;i<DEBUG_IMAGE_CACHE_MAX;++i){if(!debug_image_cache[i].tex){empty=i;continue;}if(debug_image_cache[i].stamp<stamp){stamp=debug_image_cache[i].stamp;oldest=i;}}
        if(empty<DEBUG_IMAGE_CACHE_MAX&&bytes<=DEBUG_IMAGE_CACHE_BYTES-debug_image_cache_bytes){slot=empty;break;}debug_image_cache_evict(oldest);
    }
    atomic_fetch_add_explicit(&im->refs,1,memory_order_relaxed);
    debug_image_cache[slot].image=im;debug_image_cache[slot].alpha=alpha;debug_image_cache[slot].baked=baked;memcpy(debug_image_cache[slot].add,v->add,16);memcpy(debug_image_cache[slot].mul,v->mul,16);debug_image_cache[slot].tex=tex;debug_image_cache[slot].owner=r;debug_image_cache[slot].stamp=++debug_image_cache_clock;debug_image_cache[slot].bytes=bytes;debug_image_cache_bytes+=bytes;
}
static bool render_debug_native_texture(SDL_Renderer *renderer,const struct ui_debug_vertex *v,size_t n,const SDL_FRect *viewport,SDL_Texture *existing)
{
    struct ui_debug_image *im=v->image;
    struct ui_debug_vertex *tmp=NULL;bool baked=false;if(!debug_native_vertices(v,n,&tmp,&baked))return false;
    if(existing){
        /* Alpha-only PS ignores texture RGB. A GPU target cannot be converted
         * into an alpha-only texture by SDL_RenderGeometry alone. */
        bool ok=!baked&&v->mode!=UI_DEBUG_SHADER_ALPHA&&render_debug_geometry(renderer,tmp,n,viewport,existing);free(tmp);return ok;
    }
    if(!im||!im->width||!im->height){free(tmp);return false;}
    bool alpha=v->mode==UI_DEBUG_SHADER_ALPHA;
    for(unsigned i=0;i<DEBUG_IMAGE_CACHE_MAX;++i)if(debug_image_cache[i].image==im&&debug_image_cache[i].alpha==alpha&&debug_image_cache[i].baked==baked&&(!baked||(!memcmp(debug_image_cache[i].add,v->add,16)&&!memcmp(debug_image_cache[i].mul,v->mul,16)))&&debug_image_cache[i].owner==renderer){debug_image_cache[i].stamp=++debug_image_cache_clock;bool ok=render_debug_geometry(renderer,tmp,n,viewport,debug_image_cache[i].tex);free(tmp);return ok;}
    size_t pixels=(size_t)im->width*im->height;uint8_t *rgba=NULL;
    if(alpha||baked){
        rgba=malloc(pixels*4);if(!rgba){free(tmp);return false;}
        if(alpha)for(size_t i=0;i<pixels;++i){rgba[i*4]=rgba[i*4+1]=rgba[i*4+2]=255;rgba[i*4+3]=im->pixels[i*4+3];}
        else {uint8_t lut[4][256];for(unsigned c=0;c<4;++c)for(unsigned z=0;z<256;++z)lut[c][z]=(uint8_t)ui_sw_byte(fmaf(z/255.f,v->mul[c],v->add[c]));
            for(size_t i=0;i<pixels*4;++i)rgba[i]=lut[i&3][im->pixels[i]];}
    }
    SDL_Texture *tex=SDL_CreateTexture(renderer,SDL_PIXELFORMAT_RGBA32,SDL_TEXTUREACCESS_STATIC,(int)im->width,(int)im->height);
    bool ok=tex&&SDL_SetTextureScaleMode(tex,SDL_SCALEMODE_LINEAR)&&SDL_UpdateTexture(tex,NULL,rgba?rgba:im->pixels,(int)im->width*4);
    if(ok){
        ok=render_debug_geometry(renderer,tmp,n,viewport,tex);
        debug_image_cache_put(renderer,im,alpha,baked,v,tex);tex=NULL;
    }
    if(tex)SDL_DestroyTexture(tex);free(rgba);free(tmp);return ok;
}

static bool debug_draw_clip(SDL_Renderer *r,const struct ui_debug_vertex *v,const SDL_FRect *vp)
{
    float x0=0,y0=0,x1=1,y1=1;
    if(v->has_clip){x0=fminf(1,fmaxf(0,v->clip[0]));y0=fminf(1,fmaxf(0,v->clip[1]));x1=fminf(1,fmaxf(0,v->clip[2]));y1=fminf(1,fmaxf(0,v->clip[3]));}
    int l=(int)ceilf(vp->x+x0*vp->w),t=(int)ceilf(vp->y+y0*vp->h),rr=(int)floorf(vp->x+x1*vp->w),bb=(int)floorf(vp->y+y1*vp->h);
    if(rr<=l||bb<=t)return false;
    SDL_Rect clip={l,t,rr-l,bb-t},previous;
    if(SDL_RenderClipEnabled(r)&&SDL_GetRenderClipRect(r,&previous)&&previous.x==clip.x&&previous.y==clip.y&&previous.w==clip.w&&previous.h==clip.h)return true;
    return SDL_SetRenderClipRect(r,&clip);
}
static bool debug_draw_batch(SDL_Renderer *r,const struct ui_debug_vertex *v,size_t n,const SDL_FRect *vp,SDL_Texture *source)
{
    if(!debug_draw_clip(r,v,vp))return false;
    if(v->mode==UI_DEBUG_CLEAR || v->mode<UI_DEBUG_SHADER_VECTOR)return render_debug_geometry(r,v,n,vp,NULL);
    if(v->mode!=UI_DEBUG_SHADER_VECTOR && render_debug_native_texture(r,v,n,vp,source))return true;
    if(source&&v->mode==UI_DEBUG_SHADER_SRGB){
        /* SDL_RenderGeometry cannot execute the nonlinear sRGB shader on
         * an existing target. Preview copy rather than synchronous readback. */
        return render_debug_geometry(r,v,n,vp,source);
    }
    if(source){static bool reported;if(!reported&&getenv("LOADER_UI_SHADER_DEBUG")){reported=true;fprintf(stderr,"UI shader target sampling requires custom shader mode=%u\n",(unsigned)v->mode);}return false;} /* no implicit GPU readback */
    if(v->mode!=UI_DEBUG_SHADER_VECTOR&&(!v->image||!v->image->width))return false;
    if(v->mode==UI_DEBUG_CALIBRATION&&(!v->image2||!v->image2->width))return false;
    render_debug_shader_layer(r,v,n,vp);return true;
}
static size_t debug_batch_end(const struct ui_debug_vertex *v,size_t n,size_t i)
{
    size_t j=i+3;
    while(j+2<n){const struct ui_debug_vertex *a=v+i,*b=v+j;
        if(b->mode!=a->mode||b->image!=a->image||b->image2!=a->image2||b->blend!=a->blend||b->target!=a->target||b->has_clip!=a->has_clip||(a->has_clip&&memcmp(a->clip,b->clip,sizeof(a->clip))))break;
        /* Only solid triangles may merge across draws. No reordering. */
        if(b->draw_start&&(a->mode!=UI_DEBUG_SOLID||a->image||a->image2))break;
        j+=3;
    }
    return j;
}
static void render_debug_ui(SDL_Renderer *renderer,const struct ui_debug_vertex *v,size_t n,const SDL_FRect *viewport)
{
    SDL_Rect previous;bool clipped=SDL_RenderClipEnabled(renderer);
    if(clipped&&!SDL_GetRenderClipRect(renderer,&previous))return;
    for(size_t i=0;i+2<n;){size_t j=debug_batch_end(v,n,i);if(v[i].mode!=UI_DEBUG_CLEAR)debug_draw_batch(renderer,v+i,j-i,viewport,NULL);i=j;}
    SDL_SetRenderClipRect(renderer,clipped?&previous:NULL);
}

/* Replay known render passes on native SDL target textures. Each target is
 * keyed by guest resource VA; sampling a previous pass uses its SDL texture.
 * Downscale large surfaces to the host viewport for the debug preview. */
#define DEBUG_TARGET_MAX 16
struct debug_target {uint64_t address;SDL_Texture *tex;int w,h;size_t geometry;bool meaningful;};
static struct debug_target *debug_find_target(struct debug_target *targets,size_t count,uint64_t address)
{
    if(!address)return NULL;for(size_t i=0;i<count;++i)if(targets[i].address==address)return targets+i;return NULL;
}
static struct {SDL_Renderer *owner;SDL_Texture *tex;uint64_t address,stamp;int w,h;} debug_target_pool[DEBUG_TARGET_MAX];
static uint64_t debug_target_epoch;
static SDL_Texture *debug_target_acquire(SDL_Renderer *r,uint64_t address,int w,int h,uint64_t epoch)
{
    unsigned slot=DEBUG_TARGET_MAX;uint64_t oldest=UINT64_MAX;
    for(unsigned i=0;i<DEBUG_TARGET_MAX;++i){
        if(debug_target_pool[i].stamp==epoch)continue;
        if(debug_target_pool[i].tex&&debug_target_pool[i].owner==r&&debug_target_pool[i].address==address&&debug_target_pool[i].w==w&&debug_target_pool[i].h==h){slot=i;break;}
        if(!debug_target_pool[i].tex){slot=i;oldest=0;}else if(debug_target_pool[i].stamp<oldest){slot=i;oldest=debug_target_pool[i].stamp;}
    }
    if(slot==DEBUG_TARGET_MAX)return NULL;
    if(!debug_target_pool[slot].tex||debug_target_pool[slot].owner!=r||debug_target_pool[slot].w!=w||debug_target_pool[slot].h!=h){
        if(debug_target_pool[slot].tex)SDL_DestroyTexture(debug_target_pool[slot].tex);
        debug_target_pool[slot].tex=SDL_CreateTexture(r,SDL_PIXELFORMAT_RGBA32,SDL_TEXTUREACCESS_TARGET,w,h);
        if(!debug_target_pool[slot].tex)return NULL;
        SDL_SetTextureScaleMode(debug_target_pool[slot].tex,SDL_SCALEMODE_LINEAR);
    }
    debug_target_pool[slot].owner=r;debug_target_pool[slot].address=address;debug_target_pool[slot].w=w;debug_target_pool[slot].h=h;debug_target_pool[slot].stamp=epoch;
    return debug_target_pool[slot].tex;
}
static bool render_debug_targets(SDL_Renderer *r,const struct ui_debug_frame *f,const SDL_FRect *vp)
{
    const char *opt=getenv("LOADER_UI_TARGET_REPLAY");if(opt&&!strcmp(opt,"0"))return false;
    if(!f->count||f->video_count)return false;
    struct debug_target targets[DEBUG_TARGET_MAX]={0};size_t used=0;bool ok=false;uint64_t epoch=++debug_target_epoch;
    for(size_t i=0;i+2<f->count;){
        const struct ui_debug_vertex *v=f->vertices+i;size_t j=debug_batch_end(f->vertices,f->count,i);
        if(!v->target){i=j;continue;}
        struct debug_target *target=debug_find_target(targets,used,v->target);
        if(!target){
            if(used==DEBUG_TARGET_MAX){i=j;continue;}
            unsigned tw=v->target_width,th=v->target_height;if(!tw||!th){i=j;continue;}
            float scale=fminf(1.f,fminf(vp->w/tw,vp->h/th));int width=(int)fmaxf(1,ceilf(tw*scale)),height=(int)fmaxf(1,ceilf(th*scale));
            SDL_Texture *tex=debug_target_acquire(r,v->target,width,height,epoch);
            if(!tex){i=j;continue;}
            target=targets+used++;*target=(struct debug_target){v->target,tex,width,height,0,false};
            SDL_SetTextureScaleMode(tex,SDL_SCALEMODE_LINEAR);
            if(!SDL_SetRenderTarget(r,tex)){--used;i=j;continue;}
            SDL_SetRenderClipRect(r,NULL);SDL_SetRenderDrawColor(r,0,0,0,0);SDL_RenderClear(r);
        }
        struct debug_target *source=debug_find_target(targets,used,v->source);
        if(source==target){i=j;continue;} /* undefined feedback */
        if(v->source&&source&&!source->meaningful){i=j;continue;}
        if(SDL_GetRenderTarget(r)!=target->tex&&!SDL_SetRenderTarget(r,target->tex)){i=j;continue;}
        SDL_FRect pass={0,0,(float)target->w,(float)target->h};
        bool drawn=debug_draw_batch(r,v,j-i,&pass,source?source->tex:NULL);
        if(drawn&&v->mode!=UI_DEBUG_CLEAR){target->meaningful=true;target->geometry+=source?source->geometry:j-i;}
        i=j;
    }
    SDL_SetRenderTarget(r,NULL);SDL_SetRenderClipRect(r,NULL);
    struct debug_target *best=debug_find_target(targets,used,f->present_address);
    struct debug_target *largest=NULL;
    for(size_t i=0;i<used;++i)if(targets[i].meaningful&&(!largest||targets[i].geometry>largest->geometry))largest=targets+i;
    if(!best||!best->meaningful||(largest&&best->geometry<largest->geometry/2))best=largest;
    if(best&&best->meaningful){SDL_SetTextureBlendMode(best->tex,SDL_BLENDMODE_NONE);ok=SDL_RenderTexture(r,best->tex,NULL,vp);}
    return ok;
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
    if(render_debug_targets(window->renderer,&frame,&viewport))cursor=frame.count;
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
