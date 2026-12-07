#ifndef PATCH_WIN32_TIME_H
#define PATCH_WIN32_TIME_H
#include <stdint.h>
struct win_filetime {
    uint32_t low;
    uint32_t high;
};
struct win_systemtime {
    uint16_t year, month, weekday, day, hour, minute, second, millisecond;
};
_Static_assert(sizeof(struct win_systemtime) == 16, "SYSTEMTIME ABI");
#endif
