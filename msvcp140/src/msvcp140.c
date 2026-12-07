#define _GNU_SOURCE
/* Experimental native MSVCP140 subset, x86-64 only. Independent implementation.
 * ABI references: Wine dlls/msvcp90/{ios.c,msvcp90.h,locale.c,misc.c} (_MSVCP_VER=140).
 * Not a general STL implementation. See README.md for data import integration.
 * No host FILE* is exposed, no guest allocations are freed by a host destructor,
 * and exceptions unsupported by the loader stop the calling guest thread.
 */
#include <iat_patch.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/random.h>
#include <time.h>
#include <ctype.h>

#include <log.h>

#define MS PE_MS_ABI
#define P IAT_PATCH_PARTIAL
#define S IAT_PATCH_STUB
#define E IAT_PATCH_ERROR_STUB
#define F IAT_PATCH_FULL
#define DLL "MSVCP140.dll"
#define EX(n, f, l) IAT_PATCH_EXPORT(DLL, n, f, l)
#define V(f) ((iat_patch_target)(f))

static __attribute__((noreturn)) void stop(const char *what)
{
    log_err("MSVCP140 unsupported: %s\n", what);
    /* UD2 instead of abort(): the guest thread supervisor can capture SIGILL. */
    __builtin_trap();
}
#define STOP_FN(n)         \
    static void MS n(void) \
    {                      \
        stop(#n);          \
    }
STOP_FN(bad_alloc)
STOP_FN(bad_function_call)
STOP_FN(unsupported_virtual)
#define STOP_MSG(n)                   \
    static void MS n(const char *msg) \
    {                                 \
        (void)msg;                    \
        stop(#n);                     \
    }
    STOP_MSG(invalid_argument) STOP_MSG(length_error) STOP_MSG(out_of_range) STOP_MSG(runtime_error) static void MS throw_c_error(int err)
{
    (void)err;
    stop("_Throw_C_error");
}

typedef struct {
    void *impl;
} Locale;
typedef struct {
    char *p;
    char empty;
} Yarn;
typedef struct {
    const iat_patch_target *vt;
    uint32_t refs;
} Facet;
typedef struct {
    Facet facet;
    Facet **facets;
    uint64_t count;
    int32_t cat;
    bool transparent;
    Yarn name;
} Locimp;
typedef struct {
    int32_t kind;
    Yarn strings[6];
} Locinfo;
typedef struct {
    const iat_patch_target *vt;
    uint64_t stdstr;
    int32_t state, except, flags;
    int64_t precision, width;
    void *arr, *callbacks;
    Locale *loc;
} IOS;
typedef struct SB SB;
typedef struct {
    IOS base;
    SB *buf;
    void *tie;
    uint16_t fill;
} BasicIOS;
struct SB {
    const iat_patch_target *vt;
    void *rbase, *wbase, **prbase, **pwbase;
    void *rpos, *wpos, **prpos, **pwpos;
    int32_t rn, wn, *prn, *pwn;
    Locale *loc;
};
typedef struct {
    const int32_t *vb;
    int64_t count;
} IStream;
typedef struct {
    int64_t off, pos;
    uint64_t state;
} Fpos;
_Static_assert(sizeof(void *) == 8 && sizeof(IOS) == 72 && sizeof(BasicIOS) == 96, "MSVCP140 ios ABI");
_Static_assert(offsetof(SB, prpos) == 56 && offsetof(SB, prn) == 80 && sizeof(SB) == 104, "MSVCP140 streambuf ABI (no legacy mutex field)");
_Static_assert(sizeof(Fpos) == 24 && sizeof(Locimp) == 56 && sizeof(Locinfo) == 104, "MSVCP140 aggregate ABI");

/* Locale/facets: immortal C locale; unknown virtual methods stop rather than
 * pretend to implement arbitrary locale facets. All objects have stable addresses. */
static void *MS immortal_delete(void *p, unsigned flags)
{
    (void)flags;
    return p;
}
static void MS facet_inc(Facet *p)
{
    if (p)
        __atomic_add_fetch(&p->refs, 1, __ATOMIC_RELAXED);
}
static Facet *MS facet_dec(Facet *p)
{
    if (p && __atomic_load_n(&p->refs, __ATOMIC_RELAXED) > 1)
        __atomic_sub_fetch(&p->refs, 1, __ATOMIC_RELAXED);
    return NULL;
}
static bool MS cvt_always(const void *p)
{
    (void)p;
    return true;
}
static int MS cvt_copy(const void *p, void *state, const char *a, const char *b, const char **an, char *d, char *e, char **dn)
{
    (void)p;
    (void)state;
    (void)b;
    (void)e;
    if (an)
        *an = a;
    if (dn)
        *dn = d;
    return 3; /* noconv */
}
static int MS cvt_unshift(const void *p, void *state, char *a, char *b, char **n)
{
    (void)p;
    (void)state;
    (void)b;
    if (n)
        *n = a;
    return 3;
}
static int MS cvt_encoding(const void *p)
{
    (void)p;
    return 1;
}
static int MS cvt_length(const void *p, void *st, const char *a, const char *b, size_t n)
{
    (void)p;
    (void)st;
    size_t k = (size_t)(b - a);
    if (k > n)
        k = n;
    return k > INT_MAX ? INT_MAX : (int)k;
}
static uint16_t MS ctype_widen(const void *p, char c)
{
    (void)p;
    return (unsigned char)c;
}
/* MSVCP >= 110 facet prefix: deleting dtor, incref, decref. */
static const iat_patch_target facet_vt[] = {V(immortal_delete), V(facet_inc), V(facet_dec)};
/* Only the directly imported codecvt operations are promised. Unknown virtual
 * slots deliberately trap; no RTTI/complete-object locator is synthesized. */
static const iat_patch_target cvt_vt[] = {V(immortal_delete), V(facet_inc), V(facet_dec), V(cvt_always), V(cvt_encoding), V(cvt_encoding), V(cvt_copy), V(cvt_copy), V(cvt_unshift), V(cvt_length)};
static const iat_patch_target ctype_vt[] = {V(immortal_delete), V(facet_inc), V(facet_dec), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual), V(unsupported_virtual)};
static Facet cvt_facet = {cvt_vt, 0x10000}, ctype_facet = {ctype_vt, 0x10000};
static int32_t locale_id_count = 2;
static uint64_t codecvt_id = 1, ctype_id = 2;
static Facet *classic_facets[3] = {NULL, &cvt_facet, &ctype_facet};
static char classic_name[] = "C";
static Locimp classic_impl = {{facet_vt, 0x10000}, classic_facets, 3, 0x3f, false, {classic_name, 0}};
static Locale classic_locale = {&classic_impl};
static Locale *new_locale(void)
{
    Locale *p = malloc(sizeof(*p));
    if (!p)
        stop("locale allocation");
    *p = classic_locale;
    return p;
}
static Locimp *MS global_locale(void)
{
    return &classic_impl;
}
static Locimp *MS init_locale(bool x)
{
    (void)x;
    return &classic_impl;
}
static Locimp *MS new_locimp(bool x)
{
    (void)x;
    return &classic_impl;
}
static Locimp *MS make_locimp(const Locinfo *i, int32_t cat, Locimp *p, const Locale *l)
{
    (void)i;
    (void)cat;
    (void)p;
    (void)l;
    return &classic_impl;
}
static const Locale *MS get_classic(void)
{
    return &classic_locale;
}
static uint64_t MS locale_id(uint64_t *p)
{
    if (!p)
        return 0;
    uint64_t k = __atomic_load_n(p, __ATOMIC_RELAXED);
    if (k)
        return k;
    uint64_t v = (uint32_t)__atomic_add_fetch(&locale_id_count, 1, __ATOMIC_RELAXED);
    __atomic_compare_exchange_n(p, &k, v, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    return k ? k : v;
}
static uint64_t MS getcat_cvt(const Facet **p, const Locale *loc)
{
    (void)loc;
    if (p && !*p)
        *p = &cvt_facet;
    return 2;
}
static uint64_t MS getcat_ctype(const Facet **p, const Locale *loc)
{
    (void)loc;
    if (p && !*p)
        *p = &ctype_facet;
    return 2;
}
/* Yarn allocations are intentionally retained: an inline guest dtor may use
 * a different allocator. This subset does not support arbitrary guest heaps. */
static Yarn *MS yarn_assign(Yarn *p, const char *s)
{
    if (p) {
        p->p = s ? strdup(s) : NULL;
        p->empty = 0;
    }
    return p;
}
static Locinfo *MS locinfo_ctor(Locinfo *p, int cat, const char *name)
{
    (void)cat;
    (void)name;
    memset(p, 0, sizeof(*p));
    p->strings[4].p = strdup("C");
    p->strings[5].p = strdup("C");
    return p;
}
static void MS locinfo_dtor(Locinfo *p)
{
    (void)p;
}

/* Locking: conservative shared recursive lock for _Lockit, and independent
 * side-table mutexes for _Mtx objects, avoiding host pthread layout in guest. */
static pthread_once_t lock_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t global_lock;
static void setup_lock(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&global_lock, &a);
    pthread_mutexattr_destroy(&a);
}
static int32_t *MS lockit_ctor(int32_t *p, int32_t kind)
{
    pthread_once(&lock_once, setup_lock);
    pthread_mutex_lock(&global_lock);
    if (p)
        *p = kind;
    return p;
}
static void MS lockit_dtor(int32_t *p)
{
    (void)p;
    pthread_mutex_unlock(&global_lock);
}
struct Mtx {
    void *key;
    pthread_mutex_t lock;
    struct Mtx *next;
};
static struct Mtx *mtx_list;
static pthread_mutex_t mtx_guard = PTHREAD_MUTEX_INITIALIZER;
static struct Mtx *mtx_find(void *p, bool create)
{
    if (!p)
        return NULL;
    pthread_mutex_lock(&mtx_guard);
    struct Mtx *m = mtx_list;
    while (m && m->key != p)
        m = m->next;
    if (!m && create) {
        m = calloc(1, sizeof(*m));
        if (m) {
            pthread_mutexattr_t a;
            pthread_mutexattr_init(&a);
            pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
            if (pthread_mutex_init(&m->lock, &a)) {
                free(m);
                m = NULL;
            } else {
                m->key = p;
                m->next = mtx_list;
                mtx_list = m;
            }
            pthread_mutexattr_destroy(&a);
        }
    }
    pthread_mutex_unlock(&mtx_guard);
    return m;
}
static void MS mtx_init(void *p, int flags)
{
    if (!mtx_find(p, true))
        stop("_Mtx_init_in_situ");
    memcpy(p, &flags, 4);
}
static void MS mtx_destroy(void *p)
{
    pthread_mutex_lock(&mtx_guard);
    struct Mtx **m = &mtx_list;
    while (*m && (*m)->key != p)
        m = &(*m)->next;
    if (*m && !pthread_mutex_destroy(&(*m)->lock)) {
        struct Mtx *q = *m;
        *m = q->next;
        free(q);
    }
    pthread_mutex_unlock(&mtx_guard);
}
static int MS mtx_lock(void *p)
{
    struct Mtx *m = mtx_find(p, true);
    return m && !pthread_mutex_lock(&m->lock) ? 0 : 4;
}
static int MS mtx_unlock(void *p)
{
    struct Mtx *m = mtx_find(p, false);
    return m && !pthread_mutex_unlock(&m->lock) ? 0 : 4;
}

/* Stream buffer virtual slots (MSVCP140): dtor, lock/unlock, overflow,
 * pbackfail, showmanyc, underflow, uflow, xsgetn, xsputn, seekoff/seekpos,
 * setbuf, sync, imbue. Derived guest vtables are called with MS ABI. */
static const iat_patch_target sb_char_vt[15], sb_wide_vt[15];
static void MS sb_lock(SB *p)
{
    (void)p;
} /* base streambuf lock is a no-op in this ABI */
static void MS sb_unlock(SB *p)
{
    (void)p;
}
static void MS sb_init(SB *p)
{
    p->rbase = p->wbase = p->rpos = p->wpos = NULL;
    p->rn = p->wn = 0;
    p->prbase = &p->rbase;
    p->pwbase = &p->wbase;
    p->prpos = &p->rpos;
    p->pwpos = &p->wpos;
    p->prn = &p->rn;
    p->pwn = &p->wn;
}
static SB *sb_ctor(SB *p, bool wide)
{
    p->vt = wide ? sb_wide_vt : sb_char_vt;
    sb_init(p);
    p->loc = new_locale();
    return p;
}
static SB *MS sb_ctor_c(SB *p)
{
    return sb_ctor(p, false);
}
static SB *MS sb_ctor_w(SB *p)
{
    return sb_ctor(p, true);
}
static void MS sb_dtor(SB *p)
{ /* Do not free unknown guest-owned locales. */
    (void)p;
}
static void *MS sb_delete(SB *p, unsigned flags)
{
    sb_dtor(p);
    if (flags & 3)
        stop("streambuf deleting destructor");
    return p;
}
static void *sb_inc(SB *p, bool wr, unsigned unit)
{
    void **pos = wr ? p->pwpos : p->prpos;
    int32_t *left = wr ? p->pwn : p->prn;
    if (!pos || !left || !*pos || *left <= 0)
        return NULL;
    void *old = *pos;
    *pos = (unsigned char *)old + unit;
    --*left;
    return old;
}
static char *MS gninc(SB *p)
{
    return sb_inc(p, false, 1);
}
static char *MS pninc(SB *p)
{
    return sb_inc(p, true, 1);
}
static uint16_t *MS pninc_w(SB *p)
{
    return sb_inc(p, true, 2);
}
static int MS sb_eof_c(SB *p, int v)
{
    (void)p;
    (void)v;
    return -1;
}
static uint16_t MS sb_eof_w(SB *p, uint16_t v)
{
    (void)p;
    (void)v;
    return UINT16_MAX;
}
static int MS sb_under_c(SB *p)
{
    (void)p;
    return -1;
}
static uint16_t MS sb_under_w(SB *p)
{
    (void)p;
    return UINT16_MAX;
}
typedef int(MS *FnC0)(SB *);
typedef int(MS *FnC1)(SB *, int);
typedef uint16_t(MS *FnW0)(SB *);
typedef uint16_t(MS *FnW1)(SB *, uint16_t);
typedef int64_t(MS *FnIO)(SB *, void *, int64_t);
static int MS sb_uflow_c(SB *p)
{
    int v = ((FnC0)p->vt[6])(p);
    if (v != -1)
        sb_inc(p, false, 1);
    return v;
}
static uint16_t MS sb_uflow_w(SB *p)
{
    uint16_t v = ((FnW0)p->vt[6])(p);
    if (v != UINT16_MAX)
        sb_inc(p, false, 2);
    return v;
}
static int MS sb_bump_c(SB *p)
{
    unsigned char *a = sb_inc(p, false, 1);
    return a ? *a : ((FnC0)p->vt[7])(p);
}
static uint16_t sb_bump_w(SB *p)
{
    uint16_t *a = sb_inc(p, false, 2);
    return a ? *a : ((FnW0)p->vt[7])(p);
}
static int sb_peek_c(SB *p)
{
    return p->prpos && p->prn && *p->prpos && *p->prn > 0 ? *(unsigned char *)*p->prpos : ((FnC0)p->vt[6])(p);
}
static int MS sb_put_c(SB *p, char v)
{
    char *a = sb_inc(p, true, 1);
    if (a) {
        *a = v;
        return (unsigned char)v;
    }
    return ((FnC1)p->vt[3])(p, (unsigned char)v);
}
static uint16_t MS sb_put_w(SB *p, uint16_t v)
{
    uint16_t *a = sb_inc(p, true, 2);
    if (a) {
        *a = v;
        return v;
    }
    return ((FnW1)p->vt[3])(p, v);
}
static int64_t MS sb_getn_c(SB *p, char *a, int64_t n)
{
    int64_t i = 0;
    while (i < n) {
        int v = sb_bump_c(p);
        if (v < 0)
            break;
        a[i++] = (char)v;
    }
    return i;
}
static int64_t MS sb_getn_w(SB *p, uint16_t *a, int64_t n)
{
    int64_t i = 0;
    while (i < n) {
        uint16_t v = sb_bump_w(p);
        if (v == UINT16_MAX)
            break;
        a[i++] = v;
    }
    return i;
}
static int64_t MS sb_putn_c(SB *p, const char *a, int64_t n)
{
    int64_t i = 0;
    while (i < n && sb_put_c(p, a[i]) != -1)
        ++i;
    return i;
}
static int64_t MS sb_putn_w(SB *p, const uint16_t *a, int64_t n)
{
    int64_t i = 0;
    while (i < n && sb_put_w(p, a[i]) != UINT16_MAX)
        ++i;
    return i;
}
static int64_t MS sb_show(SB *p)
{
    (void)p;
    return 0;
}
static int MS sb_sync(SB *p)
{
    (void)p;
    return 0;
}
static SB *MS sb_setbuf(SB *p, void *a, int64_t n)
{
    (void)a;
    (void)n;
    return p;
}
static void MS sb_imbue(SB *p, const Locale *l)
{
    (void)p;
    (void)l;
}
static Fpos *bad_pos(Fpos *p)
{
    if (p)
        *p = (Fpos){.off = -1};
    return p;
}
static Fpos *MS sb_seekoff(SB *p, Fpos *r, int64_t off, int way, int mode)
{
    (void)p;
    (void)off;
    (void)way;
    (void)mode;
    return bad_pos(r);
}
static Fpos *MS sb_seekpos(SB *p, Fpos *r, const Fpos *pos, int mode)
{
    (void)p;
    (void)pos;
    (void)mode;
    return bad_pos(r);
}
#define SB_VT(eof, under, uflow, getn, putn) {V(sb_delete), V(sb_lock), V(sb_unlock), V(eof), V(eof), V(sb_show), V(under), V(uflow), V(getn), V(putn), V(sb_seekoff), V(sb_seekpos), V(sb_setbuf), V(sb_sync), V(sb_imbue)}
static const iat_patch_target sb_char_vt[15] = SB_VT(sb_eof_c, sb_under_c, sb_uflow_c, sb_getn_c, sb_putn_c);
static const iat_patch_target sb_wide_vt[15] = SB_VT(sb_eof_w, sb_under_w, sb_uflow_w, sb_getn_w, sb_putn_w);
static Locale *copy_locale(Locale *out, const Locale *src)
{
    if (out)
        *out = src ? *src : classic_locale;
    return out;
}
static Locale *MS sb_getloc(const SB *p, Locale *out)
{
    return copy_locale(out, p->loc);
}

/* ios base / virtual inheritance. Standalone offsets include a 4-byte
 * vtordisp field plus alignment padding. For derived objects use their vbtable. */
static const iat_patch_target ios_vt[1], ios_char_vt[1], ios_wide_vt[1], istream_vt[1], ostream_vt[1], iostream_c_vt[1], iostream_w_vt[1];
static IOS *MS ios_ctor(IOS *p)
{
    p->vt = ios_vt;
    return p;
}
static BasicIOS *MS basic_ios_ctor(BasicIOS *p)
{
    log_info("MSVCP140 basic_ios<char> ctor: this=%p caller=%p\n", (void *)p, __builtin_return_address(0));
    p->base.vt = ios_char_vt;
    return p;
}
static void MS ios_dtor(IOS *p)
{
    (void)p; /* guest callbacks/locale teardown not supported */
}
static void MS stream_dtor(void *p)
{
    (void)p; /* non-virtual-base destructor */
}
static void *MS ios_delete(void *p, unsigned flags)
{
    if (flags & 3)
        stop("ios deleting destructor");
    return p;
}
#define IOS_VT(n) static const iat_patch_target n[1] = {V(ios_delete)}
IOS_VT(ios_vt);
IOS_VT(ios_char_vt);
IOS_VT(ios_wide_vt);
IOS_VT(istream_vt);
IOS_VT(ostream_vt);
IOS_VT(iostream_c_vt);
IOS_VT(iostream_w_vt);
static void MS basic_ios_init(BasicIOS *p, SB *b, bool isstd)
{
    (void)isstd;
    p->base.stdstr = 0;
    p->base.state = b ? 0 : 4;
    p->base.except = 0;
    p->base.flags = 0x201;
    p->base.precision = 6;
    p->base.width = 0;
    p->base.arr = p->base.callbacks = NULL;
    p->base.loc = new_locale();
    p->buf = b;
    p->tie = NULL;
    p->fill = ' ';
}
static const int32_t vb_out[] = {0, 16}, vb_in[] = {0, 24}, vb_io1[] = {0, 32}, vb_io2[] = {0, 16};
static BasicIOS *base_ios(void *p)
{
    const int32_t *vb = *(const int32_t **)p;
    if (!vb)
        stop("null virtual base table");
    int32_t off = vb[1];
    if (off < 0 || off > 0x10000)
        stop("invalid virtual base displacement");
    return (BasicIOS *)((char *)p + off);
}
static void setup_vbase(void *p, const int32_t *vb)
{
    *(const int32_t **)p = vb;
    BasicIOS *b = base_ios(p);
    int32_t z = 0;
    memcpy((char *)b - 4, &z, 4);
}
static void *MS ostream_ctor(void *p, SB *b, bool isstd, bool virt)
{
    if (virt)
        setup_vbase(p, vb_out);
    BasicIOS *i = base_ios(p);
    i->base.vt = ostream_vt;
    basic_ios_init(i, b, isstd);
    return p;
}
static void *MS istream_ctor(IStream *p, SB *b, bool isstd, bool virt)
{
    if (virt)
        setup_vbase(p, vb_in);
    p->count = 0;
    BasicIOS *i = base_ios(p);
    i->base.vt = istream_vt;
    basic_ios_init(i, b, isstd);
    return p;
}
static void *iostream_ctor(void *p, SB *b, bool virt, bool wide)
{
    if (virt) {
        setup_vbase(p, vb_io1);
        *(const int32_t **)((char *)p + 16) = vb_io2;
    }
    ((IStream *)p)->count = 0;
    BasicIOS *i = base_ios(p);
    i->base.vt = wide ? iostream_w_vt : iostream_c_vt;
    basic_ios_init(i, b, false);
    return p;
}
static void *MS iostream_ctor_c(void *p, SB *b, bool virt)
{
    return iostream_ctor(p, b, virt, false);
}
static void *MS iostream_ctor_w(void *p, SB *b, bool virt)
{
    return iostream_ctor(p, b, virt, true);
}
static bool MS ios_good(const IOS *p)
{
    return p->state == 0;
}
static void MS ios_clear(BasicIOS *p, int state, bool reraise)
{
    (void)reraise;
    p->base.state = (state & 0x17) | (p->buf ? 0 : 4);
    if (p->base.state & p->base.except)
        stop("ios exception mask");
}
static void MS ios_setstate(BasicIOS *p, int state, bool reraise)
{
    ios_clear(p, p->base.state | state, reraise);
}
static Locale *MS ios_getloc(const IOS *p, Locale *out)
{
    return copy_locale(out, p->loc);
}
static Locale *MS ios_imbue(BasicIOS *p, Locale *out, const Locale *l)
{
    copy_locale(out, p->base.loc);
    p->base.loc = new_locale();
    copy_locale(p->base.loc, l);
    if (p->buf) {
        typedef void(MS * Fn)(SB *, const Locale *);
        ((Fn)p->buf->vt[14])(p->buf, l);
        p->buf->loc = new_locale();
        copy_locale(p->buf->loc, l);
    }
    return out;
}
static bool MS istream_prefix(IStream *p, bool noskip)
{
    BasicIOS *i = base_ios(p);
    if (!i->buf || i->base.state) {
        ios_setstate(i, 2, false);
        return false;
    }
    if (!noskip && (i->base.flags & 1)) {
        int c;
        while ((c = sb_peek_c(i->buf)) >= 0 && isspace((unsigned char)c))
            sb_bump_c(i->buf);
        if (c < 0) {
            ios_setstate(i, 3, false);
            return false;
        }
    }
    return true;
}
static void *MS ostream_flush(void *p)
{
    BasicIOS *i = base_ios(p);
    if (i->buf && ((FnC0)i->buf->vt[13])(i->buf) == -1)
        ios_setstate(i, 4, false);
    return p;
}
static void MS ostream_suffix(void *p)
{
    if (base_ios(p)->base.flags & 2)
        ostream_flush(p);
}
static void *MS ostream_write(void *p, const char *s, int64_t n)
{
    BasicIOS *i = base_ios(p);
    if (!i->buf || n < 0 || i->base.state || ((FnIO)i->buf->vt[9])(i->buf, (void *)s, n) != n)
        ios_setstate(i, 4, false);
    return p;
}
static IStream *MS istream_read(IStream *p, char *a, int64_t n)
{
    BasicIOS *i = base_ios(p);
    p->count = 0;
    if (n < 0 || !istream_prefix(p, true)) {
        ios_setstate(i, 2, false);
        return p;
    }
    p->count = ((FnIO)i->buf->vt[8])(i->buf, a, n);
    if (p->count != n)
        ios_setstate(i, 3, false);
    return p;
}
static void *print_num(void *p, uint64_t u, int64_t s, double d, const void *ptr, int kind)
{
    BasicIOS *i = base_ios(p);
    char buf[128];
    int n = 0;
    unsigned base = i->base.flags & 0xe00;
    if (kind == 3)
        n = snprintf(buf, sizeof(buf), "%p", ptr);
    else if (kind == 2)
        n = snprintf(buf, sizeof(buf), "%.*g", (int)(i->base.precision >= 0 && i->base.precision <= 24 ? i->base.precision : 6), d);
    else if (base == 0x800)
        n = snprintf(buf, sizeof(buf), (i->base.flags & 4) ? "%" PRIX64 : "%" PRIx64, u);
    else if (base == 0x400)
        n = snprintf(buf, sizeof(buf), "%" PRIo64, u);
    else if (kind == 0)
        n = snprintf(buf, sizeof(buf), "%" PRId64, s);
    else
        n = snprintf(buf, sizeof(buf), "%" PRIu64, u);
    i->base.width = 0;
    if (n >= 0 && (size_t)n < sizeof(buf))
        ostream_write(p, buf, n);
    return p;
}
static void *MS ostream_i32(void *p, int32_t x)
{
    return print_num(p, (uint32_t)x, x, 0, NULL, 0);
}
static void *MS ostream_u32(void *p, uint32_t x)
{
    return print_num(p, x, 0, 0, NULL, 1);
}
static void *MS ostream_u64(void *p, uint64_t x)
{
    return print_num(p, x, 0, 0, NULL, 1);
}
static void *MS ostream_float(void *p, float x)
{
    return print_num(p, 0, 0, x, NULL, 2);
}
static void *MS ostream_ptr(void *p, const void *x)
{
    return print_num(p, 0, 0, 0, x, 3);
}
static IStream *MS istream_i32(IStream *p, int32_t *out)
{
    BasicIOS *i = base_ios(p);
    if (!out || !istream_prefix(p, false))
        return p;
    char a[80];
    size_t n = 0;
    int c = sb_peek_c(i->buf);
    if (c == '+' || c == '-') {
        a[n++] = (char)sb_bump_c(i->buf);
    }
    while (n < sizeof(a) - 1 && (c = sb_peek_c(i->buf)) >= 0 && isdigit((unsigned char)c))
        a[n++] = (char)sb_bump_c(i->buf);
    a[n] = 0;
    char *end;
    errno = 0;
    long long v = strtoll(a, &end, 10);
    if (end == a || *end || errno || v < INT32_MIN || v > INT32_MAX) {
        *out = 0;
        ios_setstate(i, 2, false);
    } else
        *out = (int32_t)v;
    if (c < 0)
        ios_setstate(i, 1, false);
    return p;
}
typedef Fpos *(MS *SeekOff)(SB *, Fpos *, int64_t, int, int);
typedef Fpos *(MS *SeekPos)(SB *, Fpos *, const Fpos *, int);
static bool pos_failed(const Fpos *p)
{
    return p->off == -1 && p->pos == 0;
}
static IStream *MS istream_seekoff(IStream *p, int64_t off, int way)
{
    BasicIOS *i = base_ios(p);
    i->base.state &= ~1;
    Fpos r;
    if (!i->buf || i->base.state || !((SeekOff)i->buf->vt[10])(i->buf, &r, off, way, 1) || pos_failed(&r))
        ios_setstate(i, 2, false);
    return p;
}
static IStream *MS istream_seekpos(IStream *p, const Fpos *pos)
{
    BasicIOS *i = base_ios(p);
    i->base.state &= ~1;
    Fpos r;
    if (!i->buf || i->base.state || !((SeekPos)i->buf->vt[11])(i->buf, &r, pos, 1) || pos_failed(&r))
        ios_setstate(i, 2, false);
    return p;
}
static Fpos *tell(void *p, Fpos *r, int mode)
{
    BasicIOS *i = base_ios(p);
    if (!i->buf || (i->base.state & 6))
        return bad_pos(r);
    return ((SeekOff)i->buf->vt[10])(i->buf, r, 0, 1, mode);
}
static Fpos *MS istream_tell(void *p, Fpos *r)
{
    return tell(p, r, 1);
}
static Fpos *MS ostream_tell(void *p, Fpos *r)
{
    return tell(p, r, 2);
}

/* Do not return Linux FILE* to a PE CRT. Wire these to the existing guest CRT
 * fopen/path overlay in a later revision. */
static void *MS fiopen_c(const char *p, int mode, int prot)
{
    (void)mode;
    (void)prot;
    log_err("MSVCP140 _Fiopen unavailable: %s\n", p ? p : "(null)");
    return NULL;
}
static void *MS fiopen_w(const uint16_t *p, int mode, int prot)
{
    (void)p;
    (void)mode;
    (void)prot;
    log_err("MSVCP140 wide _Fiopen unavailable\n");
    return NULL;
}
static bool MS uncaught(void)
{
    return false;
}
static uint32_t MS random_device(void)
{
    uint32_t r;
    size_t n = 0;
    while (n < sizeof(r)) {
        ssize_t k = getrandom((char *)&r + n, sizeof(r) - n, 0);
        if (k < 0 && errno == EINTR)
            continue;
        if (k <= 0)
            stop("random_device");
        n += (size_t)k;
    }
    return r;
}
static int64_t ticks(clockid_t c, int64_t scale)
{
    struct timespec t;
    if (clock_gettime(c, &t))
        stop("clock_gettime");
    return (int64_t)t.tv_sec * scale + t.tv_nsec / (1000000000 / scale);
}
static int64_t MS perf_counter(void)
{
    return ticks(CLOCK_MONOTONIC, 1000000000);
}
static int64_t MS perf_frequency(void)
{
    return 1000000000;
}
static int64_t MS xtime_ticks(void)
{
    return ticks(CLOCK_REALTIME, 10000000);
}
static const char *MS syserror(int n)
{
    switch (n) {
    case 2:
        return "no such file or directory";
    case 5:
        return "input/output error";
    case 12:
        return "not enough memory";
    case 13:
        return "permission denied";
    case 17:
        return "file exists";
    case 22:
        return "invalid argument";
    case 28:
        return "no space left on device";
    default:
        return "unknown error";
    }
}
static int MS winerror(int n)
{
    switch (n) {
    case 2:
    case 3:
        return 2;
    case 5:
        return 13;
    case 6:
        return 9;
    case 8:
    case 14:
        return 12;
    case 32:
    case 33:
        return 13;
    case 80:
    case 183:
        return 17;
    case 87:
        return 22;
    case 112:
        return 28;
    default:
        return 0;
    }
}

/* DATA entries: these addresses MUST bypass the counted IAT trampoline.
 * See README. The existing ABI has no data flag, so the loader must recognize
 * these six exact data symbols or add a general export-kind field. */
static const struct iat_patch_export exports[] = {
    EX("??0?$basic_ios@DU?$char_traits@D@std@@@std@@IEAA@XZ", basic_ios_ctor, P),                                                           /* 1 */
    EX("??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z", iostream_ctor_c, P),     /* 2 */
    EX("??0?$basic_iostream@_WU?$char_traits@_W@std@@@std@@QEAA@PEAV?$basic_streambuf@_WU?$char_traits@_W@std@@@1@@Z", iostream_ctor_w, P), /* 3 */
    EX("??0?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", istream_ctor, P),       /* 4 */
    EX("??0?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@_N@Z", ostream_ctor, P),       /* 5 */
    EX("??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ", sb_ctor_c, P),                                                          /* 6 */
    EX("??0?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAA@XZ", sb_ctor_w, P),                                                        /* 7 */
    EX("??0_Locinfo@std@@QEAA@HPEBD@Z", locinfo_ctor, P),                                                                                   /* 8 */
    EX("??0_Lockit@std@@QEAA@H@Z", lockit_ctor, P),                                                                                         /* 9 */
    EX("??0ios_base@std@@IEAA@XZ", ios_ctor, P),                                                                                            /* 10 */
    EX("??1?$basic_ios@DU?$char_traits@D@std@@@std@@UEAA@XZ", ios_dtor, S),                                                                 /* 11 */
    EX("??1?$basic_ios@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", ios_dtor, S),                                                               /* 12 */
    EX("??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UEAA@XZ", stream_dtor, S),                                                         /* 13 */
    EX("??1?$basic_iostream@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", stream_dtor, S),                                                       /* 14 */
    EX("??1?$basic_istream@DU?$char_traits@D@std@@@std@@UEAA@XZ", stream_dtor, S),                                                          /* 15 */
    EX("??1?$basic_ostream@DU?$char_traits@D@std@@@std@@UEAA@XZ", stream_dtor, S),                                                          /* 16 */
    EX("??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAA@XZ", sb_dtor, S),                                                            /* 17 */
    EX("??1?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAA@XZ", sb_dtor, S),                                                          /* 18 */
    EX("??1_Locinfo@std@@QEAA@XZ", locinfo_dtor, S),                                                                                        /* 19 */
    EX("??1_Lockit@std@@QEAA@XZ", lockit_dtor, P),                                                                                          /* 20 */
    EX("??1ios_base@std@@UEAA@XZ", ios_dtor, S),                                                                                            /* 21 */
    EX("??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z", yarn_assign, P),                                                                              /* 22 */
    EX("??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAH@Z", istream_i32, P),                                                /* 23 */
    EX("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@H@Z", ostream_i32, P),                                                   /* 24 */
    EX("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@I@Z", ostream_u32, P),                                                   /* 25 */
    EX("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@J@Z", ostream_i32, P),                                                   /* 26 */
    EX("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@M@Z", ostream_float, P),                                                 /* 27 */
    EX("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@PEBX@Z", ostream_ptr, P),                                                /* 28 */
    EX("??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@_K@Z", ostream_u64, P),                                                  /* 29 */
    EX("??Bid@locale@std@@QEAA_KXZ", locale_id, P),                                                                                         /* 30 */
    EX("??_7?$basic_ios@DU?$char_traits@D@std@@@std@@6B@", (uintptr_t)(ios_char_vt), P),                                                    /* 31 */
    EX("??_7?$basic_ios@_WU?$char_traits@_W@std@@@std@@6B@", (uintptr_t)(ios_wide_vt), P),                                                  /* 32 */
    EX("??_7ios_base@std@@6B@", (uintptr_t)(ios_vt), P),                                                                                    /* 33 */
    EX("?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z", fiopen_c, E),                                                                                /* 34 */
    EX("?_Fiopen@std@@YAPEAU_iobuf@@PEB_WHH@Z", fiopen_w, E),                                                                               /* 35 */
    EX("?_Getcat@?$codecvt@DDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", getcat_cvt, P),                                        /* 36 */
    EX("?_Getcat@?$ctype@_W@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z", getcat_ctype, P),                                                    /* 37 */
    EX("?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ", global_locale, P),                                                              /* 38 */
    EX("?_Gninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ", gninc, P),                                                      /* 39 */
    EX("?_Id_cnt@id@locale@std@@0HA", (uintptr_t)(&locale_id_count), P),                                                                    /* 40 */
    EX("?_Init@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXXZ", sb_init, P),                                                        /* 41 */
    EX("?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z", init_locale, P),                                                                         /* 42 */
    EX("?_Ios_base_dtor@ios_base@std@@CAXPEAV12@@Z", ios_dtor, S),                                                                          /* 43 */
    EX("?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z", istream_prefix, P),                                                /* 44 */
    EX("?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ", sb_lock, S),                                                        /* 45 */
    EX("?_Lock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAAXXZ", sb_lock, S),                                                      /* 46 */
    EX("?_Makeloc@_Locimp@locale@std@@CAPEAV123@AEBV_Locinfo@3@HPEAV123@PEBV23@@Z", make_locimp, P),                                        /* 47 */
    EX("?_New_Locimp@_Locimp@locale@std@@CAPEAV123@_N@Z", new_locimp, P),                                                                   /* 48 */
    EX("?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAXXZ", ostream_suffix, P),                                                   /* 49 */
    EX("?_Osfx@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAXXZ", ostream_suffix, P),                                                 /* 50 */
    EX("?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ", pninc, P),                                                      /* 51 */
    EX("?_Pninc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@IEAAPEA_WXZ", pninc_w, P),                                                 /* 52 */
    EX("?_Random_device@std@@YAIXZ", random_device, P),                                                                                     /* 53 */
    EX("?_Syserror_map@std@@YAPEBDH@Z", syserror, P),                                                                                       /* 54 */
    EX("?_Throw_C_error@std@@YAXH@Z", throw_c_error, E),                                                                                    /* 55 */
    EX("?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ", sb_unlock, S),                                                    /* 56 */
    EX("?_Unlock@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@UEAAXXZ", sb_unlock, S),                                                  /* 57 */
    EX("?_Winerror_map@std@@YAHH@Z", winerror, P),                                                                                          /* 58 */
    EX("?_Xbad_alloc@std@@YAXXZ", bad_alloc, E),                                                                                            /* 59 */
    EX("?_Xbad_function_call@std@@YAXXZ", bad_function_call, E),                                                                            /* 60 */
    EX("?_Xinvalid_argument@std@@YAXPEBD@Z", invalid_argument, E),                                                                          /* 61 */
    EX("?_Xlength_error@std@@YAXPEBD@Z", length_error, E),                                                                                  /* 62 */
    EX("?_Xout_of_range@std@@YAXPEBD@Z", out_of_range, E),                                                                                  /* 63 */
    EX("?_Xruntime_error@std@@YAXPEBD@Z", runtime_error, E),                                                                                /* 64 */
    EX("?always_noconv@codecvt_base@std@@QEBA_NXZ", cvt_always, P),                                                                         /* 65 */
    EX("?classic@locale@std@@SAAEBV12@XZ", get_classic, P),                                                                                 /* 66 */
    EX("?clear@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z", ios_clear, P),                                                         /* 67 */
    EX("?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ", ostream_flush, P),                                              /* 68 */
    EX("?flush@?$basic_ostream@_WU?$char_traits@_W@std@@@std@@QEAAAEAV12@XZ", ostream_flush, P),                                            /* 69 */
    EX("?getloc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEBA?AVlocale@2@XZ", sb_getloc, P),                                          /* 70 */
    EX("?getloc@ios_base@std@@QEBA?AVlocale@2@XZ", ios_getloc, P),                                                                          /* 71 */
    EX("?good@ios_base@std@@QEBA_NXZ", ios_good, F),                                                                                        /* 72 */
    EX("?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A", (uintptr_t)(&codecvt_id), P),                                                     /* 73 */
    EX("?id@?$ctype@_W@std@@2V0locale@2@A", (uintptr_t)(&ctype_id), P),                                                                     /* 74 */
    EX("?imbue@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAA?AVlocale@2@AEBV32@@Z", ios_imbue, P),                                          /* 75 */
    EX("?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAXAEBVlocale@2@@Z", sb_imbue, S),                                          /* 76 */
    EX("?imbue@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAXAEBVlocale@2@@Z", sb_imbue, S),                                        /* 77 */
    EX("?in@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", cvt_copy, P),                                    /* 78 */
    EX("?init@?$basic_ios@DU?$char_traits@D@std@@@std@@IEAAXPEAV?$basic_streambuf@DU?$char_traits@D@std@@@2@_N@Z", basic_ios_init, P),      /* 79 */
    EX("?out@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z", cvt_copy, P),                                   /* 80 */
    EX("?read@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@PEAD_J@Z", istream_read, P),                                          /* 81 */
    EX("?sbumpc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ", sb_bump_c, P),                                                     /* 82 */
    EX("?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@V?$fpos@U_Mbstatet@@@2@@Z", istream_seekpos, P),                     /* 83 */
    EX("?seekg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@_JH@Z", istream_seekoff, P),                                         /* 84 */
    EX("?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAPEAV12@PEAD_J@Z", sb_setbuf, P),                                         /* 85 */
    EX("?setbuf@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAPEAV12@PEA_W_J@Z", sb_setbuf, P),                                      /* 86 */
    EX("?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z", ios_setstate, P),                                                   /* 87 */
    EX("?setstate@?$basic_ios@_WU?$char_traits@_W@std@@@std@@QEAAXH_N@Z", ios_setstate, P),                                                 /* 88 */
    EX("?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JXZ", sb_show, F),                                                   /* 89 */
    EX("?showmanyc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JXZ", sb_show, F),                                                 /* 90 */
    EX("?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z", sb_put_c, P),                                                      /* 91 */
    EX("?sputc@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@QEAAG_W@Z", sb_put_w, P),                                                   /* 92 */
    EX("?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", sb_sync, F),                                                         /* 93 */
    EX("?sync@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAHXZ", sb_sync, F),                                                       /* 94 */
    EX("?tellg@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", istream_tell, P),                             /* 95 */
    EX("?tellp@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAA?AV?$fpos@U_Mbstatet@@@2@XZ", ostream_tell, P),                             /* 96 */
    EX("?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ", sb_uflow_c, P),                                                     /* 97 */
    EX("?uflow@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAAGXZ", sb_uflow_w, P),                                                   /* 98 */
    EX("?uncaught_exception@std@@YA_NXZ", uncaught, S),                                                                                     /* 99 */
    EX("?unshift@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z", cvt_unshift, P),                                        /* 100 */
    EX("?widen@?$ctype@_W@std@@QEBA_WD@Z", ctype_widen, P),                                                                                 /* 101 */
    EX("?write@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@PEBD_J@Z", ostream_write, P),                                        /* 102 */
    EX("?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z", sb_getn_c, P),                                              /* 103 */
    EX("?xsgetn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEA_W_J@Z", sb_getn_w, P),                                           /* 104 */
    EX("?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEBD_J@Z", sb_putn_c, P),                                              /* 105 */
    EX("?xsputn@?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@MEAA_JPEB_W_J@Z", sb_putn_w, P),                                           /* 106 */
    EX("_Mtx_destroy_in_situ", mtx_destroy, P),                                                                                             /* 107 */
    EX("_Mtx_init_in_situ", mtx_init, P),                                                                                                   /* 108 */
    EX("_Mtx_lock", mtx_lock, P),                                                                                                           /* 109 */
    EX("_Mtx_unlock", mtx_unlock, P),                                                                                                       /* 110 */
    EX("_Query_perf_counter", perf_counter, P),                                                                                             /* 111 */
    EX("_Query_perf_frequency", perf_frequency, P),                                                                                         /* 112 */
    EX("_Xtime_get_ticks", xtime_ticks, P),                                                                                                 /* 113 */
    IAT_PATCH_EXPORT_END,
};
IAT_PATCH_MODULE(exports);
