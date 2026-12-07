#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include <iat_patch.h>
#include <log.h>
#include "patch_diagnostics.h"

static void *PE_MS_ABI runtime_memset(void *destination, int value, size_t size)
{
    if ((uintptr_t)destination < 0x1000000 && size != 0) {
        log_err(
            "INVALID MEMSET: caller=%p dest=%p value=0x%x size=0x%zx",
            __builtin_return_address(0),
            destination,
            value,
            size);
    }

    return memset(destination, value, size);
}

static void *PE_MS_ABI runtime_memcpy(void *destination, const void *source, size_t size)
{
    return memcpy(destination, source, size);
}

static void *PE_MS_ABI runtime_memmove(void *destination, const void *source, size_t size)
{
    return memmove(destination, source, size);
}

static void *PE_MS_ABI runtime_memchr(const void *memory, int value, size_t size)
{
    return memchr(memory, value, size);
}

static int32_t PE_MS_ABI runtime_memcmp(const void *left, const void *right, size_t size)
{
    return memcmp(left, right, size);
}

static char *PE_MS_ABI runtime_strchr(const char *text, int value)
{
    return (char *)strchr(text, value);
}

static char *PE_MS_ABI runtime_strrchr(const char *text, int value)
{
    return (char *)strrchr(text, value);
}

static char *PE_MS_ABI runtime_strstr(const char *text, const char *needle)
{
    return (char *)strstr(text, needle);
}

static uint16_t *PE_MS_ABI runtime_wcsrchr(const uint16_t *text, int value)
{
    if (text == NULL || value < 0 || value > UINT16_MAX)
        return NULL;

    uint16_t character = (uint16_t)value;
    const uint16_t *match = NULL;

    do {
        if (*text == character)
            match = text;
    } while (*text++ != 0);

    return (uint16_t *)match;
}
/* Microsoft AMD64 _JUMP_BUFFER, not the host libc jmp_buf. */
struct __attribute__((aligned(16))) guest_jump_buffer {
    uint64_t frame, rbx, rsp, rbp, rsi, rdi;
    uint64_t r12, r13, r14, r15, rip;
    uint32_t mxcsr;
    uint16_t fpcsr, spare;
    uint8_t xmm[10][16];
};

_Static_assert(sizeof(struct guest_jump_buffer) == 0x100, "jmp_buf ABI");
_Static_assert(offsetof(struct guest_jump_buffer, rsp) == 0x10, "RSP ABI");
_Static_assert(offsetof(struct guest_jump_buffer, rip) == 0x50, "RIP ABI");
_Static_assert(offsetof(struct guest_jump_buffer, mxcsr) == 0x58, "MXCSR ABI");
_Static_assert(offsetof(struct guest_jump_buffer, fpcsr) == 0x5c, "FPCSR ABI");
_Static_assert(offsetof(struct guest_jump_buffer, xmm) == 0x60, "XMM ABI");

/* No compiler prologue, wrapper, or logging call may change the saved state.
 * The observed guest caller explicitly passes its frame in RDX.
 * This saves context only; Windows SEH-aware longjmp is a separate operation.
 */
extern int32_t PE_MS_ABI runtime_intrinsic_setjmp(
    struct guest_jump_buffer *buffer, void *frame) __attribute__((returns_twice));

__asm__(
    ".pushsection .text\n"
    ".p2align 4\n"
    ".globl runtime_intrinsic_setjmp\n"
    ".hidden runtime_intrinsic_setjmp\n"
    ".type runtime_intrinsic_setjmp, @function\n"
    "runtime_intrinsic_setjmp:\n"
    "movq %rdx, 0x00(%rcx)\n"
    "movq %rbx, 0x08(%rcx)\n"
    "leaq 8(%rsp), %rax\n"
    "movq %rax, 0x10(%rcx)\n"
    "movq %rbp, 0x18(%rcx)\n"
    "movq %rsi, 0x20(%rcx)\n"
    "movq %rdi, 0x28(%rcx)\n"
    "movq %r12, 0x30(%rcx)\n"
    "movq %r13, 0x38(%rcx)\n"
    "movq %r14, 0x40(%rcx)\n"
    "movq %r15, 0x48(%rcx)\n"
    "movq (%rsp), %rax\n"
    "movq %rax, 0x50(%rcx)\n"
    "stmxcsr 0x58(%rcx)\n"
    "fnstcw 0x5c(%rcx)\n"
    "movw $0, 0x5e(%rcx)\n"
    "movdqu %xmm6, 0x60(%rcx)\n"
    "movdqu %xmm7, 0x70(%rcx)\n"
    "movdqu %xmm8, 0x80(%rcx)\n"
    "movdqu %xmm9, 0x90(%rcx)\n"
    "movdqu %xmm10, 0xa0(%rcx)\n"
    "movdqu %xmm11, 0xb0(%rcx)\n"
    "movdqu %xmm12, 0xc0(%rcx)\n"
    "movdqu %xmm13, 0xd0(%rcx)\n"
    "movdqu %xmm14, 0xe0(%rcx)\n"
    "movdqu %xmm15, 0xf0(%rcx)\n"
    "xorl %eax, %eax\n"
    "ret\n"
    ".size runtime_intrinsic_setjmp, .-runtime_intrinsic_setjmp\n"
    ".popsection\n");

typedef void(PE_MS_ABI *purecall_handler)(void);
static _Atomic(purecall_handler) current_purecall_handler;
static purecall_handler PE_MS_ABI set_purecall_handler(purecall_handler handler)
{
    return atomic_exchange(&current_purecall_handler, handler);
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "memset", runtime_memset, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "memcpy", runtime_memcpy, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "memmove", runtime_memmove, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "memchr", runtime_memchr, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "memcmp", runtime_memcmp, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "strchr", runtime_strchr, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "strrchr", runtime_strrchr, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "strstr", runtime_strstr, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "wcsrchr", runtime_wcsrchr, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "__intrinsic_setjmp", runtime_intrinsic_setjmp, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("VCRUNTIME140.dll", "_set_purecall_handler", set_purecall_handler, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
