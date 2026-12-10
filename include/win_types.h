#ifndef __PATCH_WIN_TYPES_H__
#define __PATCH_WIN_TYPES_H__

#include <stdint.h>
#include <stddef.h>

typedef int32_t BOOL;
typedef int32_t INT;
typedef int32_t LONG;

typedef uint8_t BYTE;
typedef uint16_t WORD;
typedef uint16_t WCHAR;
typedef uint32_t UINT;
typedef uint32_t ULONG;
typedef uint32_t DWORD;

typedef int64_t INT64;
typedef uint64_t UINT64;

typedef uintptr_t UINT_PTR;
typedef uintptr_t ULONG_PTR;
typedef size_t SIZE_T;

typedef float FLOAT;
typedef double DOUBLE;

typedef void *HANDLE;
typedef void *LPVOID;
typedef const void *LPCVOID;
typedef const WCHAR *LPCWSTR;

#define FALSE 0
#define TRUE 1

#endif /* __PATCH_WIN_TYPES_H__ */
