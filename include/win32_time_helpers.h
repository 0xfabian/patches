#ifndef PATCH_WIN32_TIME_HELPERS_H
#define PATCH_WIN32_TIME_HELPERS_H
#include <time.h>
#include "win32_time.h"
static inline void fill_systemtime(struct win_systemtime *out, const struct tm *t, unsigned ms)
{
    *out = (struct win_systemtime){t->tm_year + 1900, t->tm_mon + 1, t->tm_wday, t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec, ms};
}
#endif
