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

char *
_Py_dg_dtoa(double d, int mode, int ndigits, int *decpt, int *sign,
            char **rve)
{
    *sign = signbit(d) ? 1 : 0;
    if (isinf(d)) {
        *decpt = 9999;
        return dup_digits("Infinity", 8, rve);
    }
    if (isnan(d)) {
        *decpt = 9999;
        return dup_digits("NaN", 3, rve);
    }
    if (d == 0.0) {
        *decpt = 1;
        return dup_digits("0", 1, rve);
    }

    char buf[zmij_big_decimal_buffer_size];
    const char *digits;
    int n;
    if (mode == 0) {
        /* d is finite and nonzero, so sig is 1 to 17 digits. */
        zmij_decimal dec = zmij_to_decimal(d);
        char *end = buf + 20;
        char *p = end;
        for (uint64_t sig = dec.sig; sig != 0; sig /= 10) {
            *--p = (char)('0' + sig % 10);
        }
        digits = p;
        n = (int)(end - p);
        *decpt = n + dec.exp;
    }
    else {
        /* Mode 3 may have negative ndigits (float.__round__). */
        zmij_big_decimal dec = mode == 2
            ? zmij_to_decimal_big(buf, d, (ndigits < 1 ? 1 : ndigits) - 1,
                                  zmij_format_scientific)
            : zmij_to_decimal_big(buf, d, ndigits, zmij_format_fixed);
        if (dec.digits[0] == '0') {     /* mode 3 rounded to zero */
            *decpt = -ndigits;
            return dup_digits("", 0, rve);
        }
        digits = dec.digits;
        n = dec.num_digits;
        *decpt = dec.lead_exp + 1;
    }
    while (digits[n - 1] == '0') {
        n--;
    }
    return dup_digits(digits, (size_t)n, rve);
}

void
_Py_dg_freedtoa(char *s)
{
    PyMem_Free(s);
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
