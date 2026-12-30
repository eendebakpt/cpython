/* Float <-> decimal string conversion for pystrtod.c and floatobject.c.
 *
 * Replaces the David Gay dtoa.c that CPython carried since 3.1 with two
 * vendored, unmodified C libraries:
 *
 *   Python/zmij/  - Żmij (https://github.com/vitaut/zmij, MIT or BSL-1.0):
 *                   shortest round-trip digits and correctly rounded
 *                   fixed / scientific output at any precision.
 *   Python/ffc/   - ffc.h (https://github.com/kolemannix/ffc.h, Apache-2.0
 *                   or MIT or BSL-1.0): the C99 port of fast_float; Clinger
 *                   fast path, Eisel-Lemire, bigint digit comparison.
 *
 * The three entry points keep their historical names and contracts so no
 * caller changes:
 *
 *   char  *_Py_dg_dtoa(double d, int mode, int ndigits,
 *                      int *decpt, int *sign, char **rve);
 *   void   _Py_dg_freedtoa(char *s);
 *   double _Py_dg_strtod(const char *nptr, char **endptr);
 *
 * _Py_dg_dtoa, mode 0: shortest round-trip digits (repr / str).
 *              mode 2: max(1, ndigits) significant digits (%e / %g).
 *              mode 3: ndigits digits past the decimal point (%f); ndigits
 *                      may be negative (float.__round__), in which case the
 *                      value is rounded to a multiple of 10**-ndigits, ties
 *                      to even against the exact binary value.
 * Output: PyMem_Malloc'd digits only (no sign / point / exponent, no leading
 * or trailing zeros), value ~= 0.<digits> * 10**(*decpt); a mode-3 result
 * that rounds to zero is "" with *decpt == -ndigits; +-inf / nan return
 * "Infinity" / "NaN" with *decpt == 9999; NULL means allocation failure.
 *
 * _Py_dg_strtod: no whitespace skipping, optional sign, decimal mantissa
 * and exponent; "inf" / "nan" are left to _Py_parse_inf_or_nan; *endptr
 * points past the consumed text (or at nptr with return 0.0 when nothing
 * parsed); overflow / underflow set errno = ERANGE like strtod.
 *
 * Neither library performs floating-point arithmetic, so unlike dtoa.c the
 * results do not depend on the x87 precision mode.
 */

#include "Python.h"
#include "pycore_dtoa.h"          // _Py_dg_dtoa(), _Py_dg_strtod()

#include <errno.h>
#include <math.h>
#include <string.h>

#include "zmij/zmij.c"            // vendored; one TU, no exported symbols
#define FFC_IMPL
#include "ffc/ffc.h"              // vendored


/* ---------------------------------------------------------------------- */
/* Double -> string, backed by Żmij                                        */
/* ---------------------------------------------------------------------- */

/* Worst-case widths of the Żmij text we re-read:
 *   fixed      : 309 integer digits + '.' + precision          (no sign)
 *   scientific : 1 + '.' + precision + "e+308"                 (no sign)
 * The public zmij_write_* wrappers truncate to the buffer size we pass,
 * so these bounds are also what makes the re-read safe. */
#define ZMIJ_DTOA_FIXED_EXTRA 311
#define ZMIJ_DTOA_SCI_EXTRA 8

static char *
dup_digits(const char *src, size_t n, char **rve)
{
    char *out = (char *)PyMem_Malloc(n + 1);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, src, n);
    out[n] = '\0';
    if (rve) {
        *rve = out + n;
    }
    return out;
}

/* Re-read Żmij's "[d...][.d...][e[+-]dd]" text (no sign) into Gay's
 * digits/decpt shape: strips the decimal point, leading zeros and trailing
 * zeros, and folds the exponent into *decpt. Handles the fixed shape
 * ("123.45", "0.00123", "1500"), the scientific shape ("1.5e+20",
 * "5e-324") and the all-zero shape ("0.000" -> "" with decpt
 * -len(fraction)). Returns a PyMem_Malloc'd digit string or NULL. */
static char *
from_text(const char *s, size_t len, int *decpt, char **rve)
{
    const char *e = (const char *)memchr(s, 'e', len);
    size_t mant_len = e ? (size_t)(e - s) : len;

    int exp10 = 0;
    if (e != NULL) {
        const char *p = e + 1;
        const char *end = s + len;
        int neg = 0;
        if (p < end && (*p == '+' || *p == '-')) {
            neg = (*p == '-');
            p++;
        }
        while (p < end) {
            exp10 = exp10 * 10 + (*p - '0');
            p++;
        }
        if (neg) {
            exp10 = -exp10;
        }
    }

    const char *dot = (const char *)memchr(s, '.', mant_len);
    int int_len = dot ? (int)(dot - s) : (int)mant_len;

    char *out = (char *)PyMem_Malloc(mant_len + 1);
    if (out == NULL) {
        return NULL;
    }
    size_t n = 0;
    for (size_t i = 0; i < mant_len; i++) {
        if (s[i] != '.') {
            out[n++] = s[i];
        }
    }
    size_t lead = 0;
    while (lead < n && out[lead] == '0') {
        lead++;
    }
    n -= lead;
    memmove(out, out + lead, n);
    while (n > 0 && out[n - 1] == '0') {
        n--;
    }
    out[n] = '\0';

    /* int_len counts the digits before the point including stripped
     * leading zeros, so int_len - lead is where the point sits relative
     * to the first significant digit. For the all-zero case (n == 0)
     * this yields -(fraction length) == -ndigits, Gay's convention. */
    *decpt = int_len - (int)lead + exp10;
    if (rve) {
        *rve = out + n;
    }
    return out;
}

/* Mode 3 with ndigits = -k (k >= 1): round |d| to a multiple of 10**k,
 * ties to even against the exact value. Every finite double of magnitude
 * >= 2**52 is an integer, so floor() is exact and the exact decimal digits
 * of the integer part come from a precision-0 fixed conversion; the only
 * other information needed is whether a fractional part exists at all. */
static char *
mode3_negative(double abs_d, int k, int *decpt, char **rve)
{
    double ix = floor(abs_d);
    int frac_nonzero = (abs_d != ix);

    char intbuf[zmij_double_fixed_buffer_size];
    char *end = zmij_write_fixed(intbuf, sizeof intbuf, ix, 0);
    int intlen = (int)(end - intbuf);

    /* Fewer than k integer digits: |d| < 10**(k-1) < 10**k / 2 -> 0. */
    if (intlen < k) {
        *decpt = k;
        return dup_digits("", 0, rve);
    }

    int q_len = intlen - k;             /* digits of the quotient Q    */
    const char *r = intbuf + q_len;     /* the low k digits, remainder */

    int cmp;                            /* R <=> 10**k / 2             */
    if (r[0] < '5') {
        cmp = -1;
    }
    else if (r[0] > '5') {
        cmp = 1;
    }
    else {
        cmp = 0;
        for (int i = 1; i < k; i++) {
            if (r[i] != '0') {
                cmp = 1;
                break;
            }
        }
    }

    int round_up;
    if (cmp != 0) {
        round_up = cmp > 0;
    }
    else if (frac_nonzero) {
        round_up = 1;
    }
    else {
        char q_last = q_len > 0 ? intbuf[q_len - 1] : '0';
        round_up = ((q_last - '0') & 1) != 0;
    }

    /* Q (+1), with room for a carry-out digit. */
    char *q = (char *)PyMem_Malloc((size_t)q_len + 2);
    if (q == NULL) {
        return NULL;
    }
    memcpy(q, intbuf, (size_t)q_len);
    int qlen = q_len;
    if (round_up) {
        int i = qlen - 1;
        while (i >= 0 && q[i] == '9') {
            q[i--] = '0';
        }
        if (i >= 0) {
            q[i]++;
        }
        else {
            memmove(q + 1, q, (size_t)qlen);
            q[0] = '1';
            qlen++;
        }
    }
    if (qlen == 0) {                    /* Q == 0 and no round-up      */
        PyMem_Free(q);
        *decpt = k;
        return dup_digits("", 0, rve);
    }

    *decpt = k + qlen;                  /* value == Q * 10**k          */
    while (qlen > 0 && q[qlen - 1] == '0') {
        qlen--;
    }
    q[qlen] = '\0';
    if (rve) {
        *rve = q + qlen;
    }
    return q;
}

char *
_Py_dg_dtoa(double d, int mode, int ndigits, int *decpt, int *sign,
              char **rve)
{
    *sign = signbit(d) ? 1 : 0;
    double abs_d = fabs(d);

    if (isinf(abs_d)) {
        *decpt = 9999;
        return dup_digits("Infinity", 8, rve);
    }
    if (isnan(abs_d)) {
        *decpt = 9999;
        return dup_digits("NaN", 3, rve);
    }
    if (abs_d == 0.0) {
        *decpt = 1;
        return dup_digits("0", 1, rve);
    }

    switch (mode) {
    case 0: {
        /* abs_d is finite and nonzero, so sig is 1 to 17 digits. */
        zmij_decimal dec = zmij_to_decimal(abs_d);
        char buf[20];
        char *end = buf + sizeof buf;
        char *p = end;
        for (uint64_t sig = dec.sig; sig != 0; sig /= 10) {
            *--p = (char)('0' + sig % 10);
        }
        *decpt = (int)(end - p) + dec.exp;
        while (end[-1] == '0') {
            end--;
        }
        return dup_digits(p, (size_t)(end - p), rve);
    }
    case 2: {
        int precision = (ndigits < 1 ? 1 : ndigits) - 1;  /* digits after '.' */
        char stack[zmij_double_scientific_buffer_size];
        char *buf = stack;
        size_t n = sizeof stack;
        if (precision >= 18) {
            n = (size_t)precision + ZMIJ_DTOA_SCI_EXTRA;
            buf = (char *)PyMem_Malloc(n);
            if (buf == NULL) {
                return NULL;
            }
        }
        char *end = zmij_write_scientific(buf, n, abs_d, precision);
        char *out = from_text(buf, (size_t)(end - buf), decpt, rve);
        if (buf != stack) {
            PyMem_Free(buf);
        }
        return out;
    }
    default: {                          /* mode 3, like Gay's fallthrough */
        if (ndigits < 0) {
            return mode3_negative(abs_d, -ndigits, decpt, rve);
        }
        char stack[zmij_double_fixed_buffer_size];
        char *buf = stack;
        size_t n = sizeof stack;
        if (ndigits > 18) {
            n = (size_t)ndigits + ZMIJ_DTOA_FIXED_EXTRA;
            buf = (char *)PyMem_Malloc(n);
            if (buf == NULL) {
                return NULL;
            }
        }
        char *end = zmij_write_fixed(buf, n, abs_d, ndigits);
        char *out = from_text(buf, (size_t)(end - buf), decpt, rve);
        if (buf != stack) {
            PyMem_Free(buf);
        }
        return out;
    }
    }
}

void
_Py_dg_freedtoa(char *s)
{
    PyMem_Free(s);
}


/* ---------------------------------------------------------------------- */
/* Round to a multiple of a power of ten, on Żmij's arithmetic             */
/* ---------------------------------------------------------------------- */

/* _Py_round_double(x, ndigits) is x rounded to the closest multiple of
 * 10**-ndigits, ties to even against the exact binary value, and that
 * decimal rounded to the closest double: the value that
 * _Py_dg_strtod(_Py_dg_dtoa(x, 3, ndigits)) would give, without the digit
 * string in between. An overflowing result is an infinity.
 *
 * The algorithm is Victor Zverovich's (https://github.com/vitaut/zmij/pull/200).
 * If the spacing of the doubles around x is above 10**-ndigits, rounding to
 * decimal and back recovers x. Otherwise the decimal significand
 * x * 10**ndigits is at most 2**53, so each direction is one 64x128-bit
 * multiplication by a power of ten from Żmij's table. */

/* 128-bit significands of 10**-323 ... 10**-308, continuing Żmij's
 * pow10_significands, which starts at 10**-307, downwards. */
static const uint128 round_pow10_low[16] = {
    {0x818995ce7aa0e1b2, 0x7343efebd1940993},  // -323
    {0xa1ebfb4219491a1f, 0x1014ebe6c5f90bf8},  // -322
    {0xca66fa129f9b60a6, 0xd41a26e077774ef6},  // -321
    {0xfd00b897478238d0, 0x8920b098955522b4},  // -320
    {0x9e20735e8cb16382, 0x55b46e5f5d5535b0},  // -319
    {0xc5a890362fddbc62, 0xeb2189f734aa831d},  // -318
    {0xf712b443bbd52b7b, 0xa5e9ec7501d523e4},  // -317
    {0x9a6bb0aa55653b2d, 0x47b233c92125366e},  // -316
    {0xc1069cd4eabe89f8, 0x999ec0bb696e840a},  // -315
    {0xf148440a256e2c76, 0xc00670ea43ca250d},  // -314
    {0x96cd2a865764dbca, 0x380406926a5e5728},  // -313
    {0xbc807527ed3e12bc, 0xc605083704f5ecf2},  // -312
    {0xeba09271e88d976b, 0xf7864a44c633682e},  // -311
    {0x93445b8731587ea3, 0x7ab3ee6afbe0211d},  // -310
    {0xb8157268fdae9e4c, 0x5960ea05bad82964},  // -309
    {0xe61acf033d1a45df, 0x6fb92487298e33bd},  // -308
};

/* floor(log2(10**p)) for -323 <= p <= 323. */
static inline int
round_log2_pow10(int p)
{
    return (p * 217706) >> 16;
}

/* A significand of at most 53 bits times the normalized significand of
 * 10**p rounded upward. */
static inline uint128
round_product(uint64_t sig, int p)
{
    assert(p >= -323 && p <= 323);
    uint128 a = p < -307 ? round_pow10_low[p + 323]
                         : get_pow10_significand(p, &static_data);
    return umul192_hi128(a.hi, a.lo + 1, sig << 11);
}

static inline uint64_t
round_product_even(uint128 product, int shift)
{
    assert(shift > 0 && shift <= 64);
    scaled_value v = {shift == 64 ? 0 : product.hi >> shift,
                      product.hi << (64 - shift), product.lo};
    return round_even(v);
}

/* The bits of the double closest to sig * 10**p, for 0 < sig <= 2**53. */
static uint64_t
round_decimal_bits(uint64_t sig, int p)
{
    int top = 63 - clz(sig);
    /* 2**53 is the only possible 54-bit significand. */
    uint64_t normalized = top == 53 ? sig >> 1 : sig << (52 - top);
    uint128 product = round_product(normalized, p);
    int upper = (int)(product.hi >> 63);
    int exp = top + round_log2_pow10(p) + upper + double_exp_bias;
    if (exp >= double_exp_mask) {
        return (uint64_t)double_exp_mask << 52;
    }
    int shift = 10 + upper;
    if (exp <= 0) {
        /* Round subnormals directly at their final spacing. */
        shift += 1 - exp;
        exp = 1;
    }
    return ((uint64_t)(exp - 1) << 52) + round_product_even(product, shift);
}

double
_Py_round_double(double x, int ndigits)
{
    uint64_t bits = double_to_bits(x);
    int exp = (int)double_get_exp(bits);
    if (exp == double_exp_mask || ndigits > 323) {
        return x;
    }
    uint64_t sig = double_get_sig(bits);
    if (exp != 0) {
        sig |= double_implicit_bit;
    }
    if (sig == 0) {
        return x;
    }

    uint64_t result = bits & ((uint64_t)1 << 63);
    if (ndigits >= -308) {
        int e = (exp == 0 ? 1 : exp) - double_exp_offset;
        int shift = 10 - e - round_log2_pow10(ndigits);
        /* Below the smaller adjacent spacing, rounding back recovers x.
         * At a power of two the predecessor can be twice as close. */
        if (shift < 10 || (shift == 10 && sig != double_implicit_bit)) {
            return x;
        }
        if (shift <= 64) {
            uint64_t rounded = round_product_even(
                round_product(sig, ndigits), shift);
            if (rounded != 0) {
                result |= round_decimal_bits(rounded, -ndigits);
            }
        }
    }
    memcpy(&x, &result, sizeof(x));
    return x;
}


/* ---------------------------------------------------------------------- */
/* String -> double, backed by ffc.h                                       */
/* ---------------------------------------------------------------------- */

double
_Py_dg_strtod(const char *nptr, char **endptr)
{
    const char *last = nptr + strlen(nptr);
    double value = 0.0;

    ffc_parse_options options = ffc_parse_options_default();
    options.format = FFC_PRESET_GENERAL
                     | FFC_FORMAT_FLAG_ALLOW_LEADING_PLUS
                     | FFC_FORMAT_FLAG_NO_INFNAN;
    ffc_result result = ffc_from_chars_double_options(nptr, last, &value, options);

    if (result.outcome == FFC_OUTCOME_INVALID_INPUT) {
        if (endptr) {
            *endptr = (char *)nptr;
        }
        return 0.0;
    }
    if (endptr) {
        *endptr = (char *)result.ptr;
    }
    if (result.outcome == FFC_OUTCOME_OUT_OF_RANGE) {
        errno = ERANGE;
    }
    return value;
}
