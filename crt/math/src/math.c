#include <math.h>
#include <fenv.h>
#include <stdint.h>
#include <string.h>

#include <iat_patch.h>

static double PE_MS_ABI runtime_acos(double value)
{
    return acos(value);
}

static float PE_MS_ABI runtime_acosf(float value)
{
    return acosf(value);
}

static double PE_MS_ABI runtime_asin(double value)
{
    return asin(value);
}

static float PE_MS_ABI runtime_asinf(float value)
{
    return asinf(value);
}

static double PE_MS_ABI runtime_atan(double value)
{
    return atan(value);
}

static double PE_MS_ABI runtime_atan2(double y, double x)
{
    return atan2(y, x);
}

static float PE_MS_ABI runtime_atan2f(float y, float x)
{
    return atan2f(y, x);
}

static float PE_MS_ABI runtime_atanf(float value)
{
    return atanf(value);
}

static float PE_MS_ABI runtime_cbrtf(float value)
{
    return cbrtf(value);
}

static float PE_MS_ABI runtime_ceilf(float value)
{
    return ceilf(value);
}

static double PE_MS_ABI runtime_cos(double value)
{
    return cos(value);
}

static float PE_MS_ABI runtime_cosf(float value)
{
    return cosf(value);
}

static float PE_MS_ABI runtime_erff(float value)
{
    return erff(value);
}

static double PE_MS_ABI runtime_exp(double value)
{
    return exp(value);
}

static double PE_MS_ABI runtime_exp2(double value)
{
    return exp2(value);
}

static float PE_MS_ABI runtime_exp2f(float value)
{
    return exp2f(value);
}

static float PE_MS_ABI runtime_expf(float value)
{
    return expf(value);
}

static double PE_MS_ABI runtime_fmod(double x, double y)
{
    return fmod(x, y);
}

static float PE_MS_ABI runtime_fmodf(float x, float y)
{
    return fmodf(x, y);
}

static double PE_MS_ABI runtime_log(double value)
{
    return log(value);
}

static float PE_MS_ABI runtime_log10f(float value)
{
    return log10f(value);
}

static double PE_MS_ABI runtime_log2(double value)
{
    return log2(value);
}

static float PE_MS_ABI runtime_log2f(float value)
{
    return log2f(value);
}

static float PE_MS_ABI runtime_logf(float value)
{
    return logf(value);
}

static int32_t PE_MS_ABI runtime_lroundf(float value)
{
    if (!isfinite(value) || (double)value >= 2147483647.5 || (double)value < -2147483648.5) {
        feraiseexcept(FE_INVALID);
        return INT32_MIN;
    }
    return (int32_t)lroundf(value);
}

static double PE_MS_ABI runtime_modf(double value, double *integer_part)
{
    return modf(value, integer_part);
}

static float PE_MS_ABI runtime_modff(float value, float *integer_part)
{
    return modff(value, integer_part);
}

static float PE_MS_ABI runtime_nextafterf(float from, float to)
{
    return nextafterf(from, to);
}

/* MSVC x64 represents long double as double; SysV passes it differently. */
static float PE_MS_ABI runtime_nexttowardf(float from, double toward)
{
    if (isnan(from) || isnan(toward))
        return nextafterf(from, (float)toward);

    if ((double)from == toward)
        return (float)toward;

    return nextafterf(from, toward > (double)from ? INFINITY : -INFINITY);
}

static double PE_MS_ABI runtime_pow(double x, double y)
{
    return pow(x, y);
}

static float PE_MS_ABI runtime_powf(float x, float y)
{
    return powf(x, y);
}

static float PE_MS_ABI runtime_remainderf(float x, float y)
{
    return remainderf(x, y);
}

static double PE_MS_ABI runtime_sin(double value)
{
    return sin(value);
}

static float PE_MS_ABI runtime_sinf(float value)
{
    return sinf(value);
}

static float PE_MS_ABI runtime_sinhf(float value)
{
    return sinhf(value);
}

static double PE_MS_ABI runtime_tan(double value)
{
    return tan(value);
}

static float PE_MS_ABI runtime_tanf(float value)
{
    return tanf(value);
}

static int16_t PE_MS_ABI crt_fdtest(const float *value)
{
    uint32_t bits;
    memcpy(&bits, value, sizeof(bits));

    uint32_t exponent = bits & 0x7f800000u;
    uint32_t mantissa = bits & 0x007fffffu;

    if (exponent == 0x7f800000u)
        return mantissa ? 2 : 1;

    if (exponent == 0)
        return mantissa ? -2 : 0;

    return -1;
}

static int16_t PE_MS_ABI crt_dtest(const double *value)
{
    uint64_t bits;
    memcpy(&bits, value, sizeof(bits));
    uint64_t exponent = bits & UINT64_C(0x7ff0000000000000);
    uint64_t fraction = bits & UINT64_C(0x000fffffffffffff);
    if (exponent == UINT64_C(0x7ff0000000000000))
        return fraction ? 2 : 1;
    if (!exponent)
        return fraction ? -2 : 0;
    return -1;
}
static int32_t PE_MS_ABI crt_fdsign(float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return (int32_t)((bits >> 16) & 0x8000u);
}

static const struct iat_patch_export exports[] = {
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "acos", runtime_acos, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "acosf", runtime_acosf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "asin", runtime_asin, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "asinf", runtime_asinf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "atan", runtime_atan, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "atan2", runtime_atan2, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "atan2f", runtime_atan2f, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "atanf", runtime_atanf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "cbrtf", runtime_cbrtf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "ceilf", runtime_ceilf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "cos", runtime_cos, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "cosf", runtime_cosf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "erff", runtime_erff, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "exp", runtime_exp, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "exp2", runtime_exp2, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "exp2f", runtime_exp2f, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "expf", runtime_expf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "fmod", runtime_fmod, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "fmodf", runtime_fmodf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "log", runtime_log, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "log10f", runtime_log10f, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "log2", runtime_log2, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "log2f", runtime_log2f, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "logf", runtime_logf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "lroundf", runtime_lroundf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "modf", runtime_modf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "modff", runtime_modff, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "nextafterf", runtime_nextafterf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "nexttowardf", runtime_nexttowardf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "pow", runtime_pow, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "powf", runtime_powf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "remainderf", runtime_remainderf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "sin", runtime_sin, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "sinf", runtime_sinf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "sinhf", runtime_sinhf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "tan", runtime_tan, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "tanf", runtime_tanf, IAT_PATCH_PARTIAL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "_fdtest", crt_fdtest, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "_dtest", crt_dtest, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT("api-ms-win-crt-math-l1-1-0.dll", "_fdsign", crt_fdsign, IAT_PATCH_FULL),
    IAT_PATCH_EXPORT_END,
};

IAT_PATCH_MODULE(exports);
