#ifndef XGAME_H
#define XGAME_H

#include <stdint.h>
#include <stddef.h>
#include <iat_patch.h>

#define XGAME_E_NOINTERFACE UINT32_C(0x80004002)
#define XGAME_E_INVALIDARG  UINT32_C(0x80070057)
#define XGAME_E_HANDLE      UINT32_C(0x80070006)
#define XGAME_E_OUTOFMEMORY UINT32_C(0x8007000e)
#define XGAME_E_NOTIMPL     UINT32_C(0x80004001)
#define XGAME_E_PENDING     UINT32_C(0x8000000a)
#define XGAME_E_FAIL        UINT32_C(0x80004005)

struct xgame_async_block;
typedef void (PE_MS_ABI *xgame_completion_fn)(struct xgame_async_block *);
struct xgame_async_block {
    void *queue;
    void *context;
    xgame_completion_fn callback;
    uint8_t internal[32];
};
_Static_assert(sizeof(struct xgame_async_block) == 0x38, "XAsyncBlock size");
_Static_assert(offsetof(struct xgame_async_block, callback) == 0x10, "XAsyncBlock callback offset");

#endif
