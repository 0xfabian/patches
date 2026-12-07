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

static _Thread_local int32_t crt_thread_locale_mode = 2;
static __attribute__((sysv_abi, noipa)) int32_t host_configthreadlocale(int32_t mode)
{
    int32_t previous_mode = crt_thread_locale_mode;

    if (mode == 0)
        return previous_mode;

    if (mode != 1 && mode != 2)
        return -1;

    crt_thread_locale_mode = mode;

    return previous_mode;
}

static int32_t PE_MS_ABI _configthreadlocale(int32_t mode)
{
    return host_configthreadlocale(mode);
}

/* Windows UCRT lconv, including its UTF-16 extensions. The host libc
 * structure has a different layout and must not be returned to the guest.
 */
struct guest_lconv {
    char *decimal_point;
    char *thousands_sep;
    char *grouping;
    char *int_curr_symbol;
    char *currency_symbol;
    char *mon_decimal_point;
    char *mon_thousands_sep;
    char *mon_grouping;
    char *positive_sign;
    char *negative_sign;
    char int_frac_digits;
    char frac_digits;
    char p_cs_precedes;
    char p_sep_by_space;
    char n_cs_precedes;
    char n_sep_by_space;
    char p_sign_posn;
    char n_sign_posn;
    uint16_t *wide_decimal_point;
    uint16_t *wide_thousands_sep;
    uint16_t *wide_int_curr_symbol;
    uint16_t *wide_currency_symbol;
    uint16_t *wide_mon_decimal_point;
    uint16_t *wide_mon_thousands_sep;
    uint16_t *wide_positive_sign;
    uint16_t *wide_negative_sign;
};

_Static_assert(sizeof(struct guest_lconv) == 0x98, "lconv ABI");
_Static_assert(offsetof(struct guest_lconv, int_frac_digits) == 0x50, "lconv monetary ABI");
_Static_assert(offsetof(struct guest_lconv, wide_decimal_point) == 0x58, "lconv wide ABI");
_Static_assert(offsetof(struct guest_lconv, wide_negative_sign) == 0x90, "lconv wide sign ABI");

static char crt_locale_decimal_point[] = ".";
static char crt_locale_empty[] = "";
static uint16_t crt_locale_wide_decimal_point[] = {'.', 0};
static uint16_t crt_locale_wide_empty[] = {0};

/* The guest CRT currently models the default C locale. Monetary fields
 * which are not applicable use the Windows signed-char maximum (127).
 */
static struct guest_lconv crt_locale_conventions = {
    .decimal_point = crt_locale_decimal_point,
    .thousands_sep = crt_locale_empty,
    .grouping = crt_locale_empty,
    .int_curr_symbol = crt_locale_empty,
    .currency_symbol = crt_locale_empty,
    .mon_decimal_point = crt_locale_empty,
    .mon_thousands_sep = crt_locale_empty,
    .mon_grouping = crt_locale_empty,
    .positive_sign = crt_locale_empty,
    .negative_sign = crt_locale_empty,
    .int_frac_digits = 127,
    .frac_digits = 127,
    .p_cs_precedes = 127,
    .p_sep_by_space = 127,
    .n_cs_precedes = 127,
    .n_sep_by_space = 127,
    .p_sign_posn = 127,
    .n_sign_posn = 127,
    .wide_decimal_point = crt_locale_wide_decimal_point,
    .wide_thousands_sep = crt_locale_wide_empty,
    .wide_int_curr_symbol = crt_locale_wide_empty,
    .wide_currency_symbol = crt_locale_wide_empty,
    .wide_mon_decimal_point = crt_locale_wide_empty,
    .wide_mon_thousands_sep = crt_locale_wide_empty,
    .wide_positive_sign = crt_locale_wide_empty,
    .wide_negative_sign = crt_locale_wide_empty,
};

static struct guest_lconv *PE_MS_ABI runtime_localeconv(void)
{
    return &crt_locale_conventions;
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-locale-l1-1-0.dll", "_configthreadlocale", _configthreadlocale, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-locale-l1-1-0.dll", "localeconv", runtime_localeconv, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
