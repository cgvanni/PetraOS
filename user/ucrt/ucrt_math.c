/* ucrt_math.c -- IEEE-754 libm & FP control for PetraOS ucrtbase.dll.
 * Compiled with /nodefaultlib /W3 /we4013 /we4034 /O1 /Oi /GS- /Gs1048576 /Zl.
 * Independently written implementation using only ucrt_int.h & <emmintrin.h>.
 */
#include "ucrt_int.h"
#include "ucrt_math_tables.h"
#include <emmintrin.h>

/* ================================================================ Globals & Init */

double g_ucrt_huge = 0.0;

static __forceinline uint64_t d2u(double x)
{
    union {
        double d;
        uint64_t u;
    } v;
    v.d = x;
    return v.u;
}

static __forceinline double u2d(uint64_t u)
{
    union {
        double d;
        uint64_t u;
    } v;
    v.u = u;
    return v.d;
}

static __forceinline uint32_t f2u(float x)
{
    union {
        float f;
        uint32_t u;
    } v;
    v.f = x;
    return v.u;
}

static __forceinline float u2f(uint32_t u)
{
    union {
        float f;
        uint32_t u;
    } v;
    v.u = u;
    return v.f;
}

static __forceinline double fast_fabs_sse2(double x)
{
    __m128d mask = _mm_castsi128_pd(_mm_set_epi32(0, 0, 0x7FFFFFFF, (int)0xFFFFFFFFu));
    return _mm_cvtsd_f64(_mm_and_pd(_mm_set_sd(x), mask));
}

static __forceinline double mk_pos_inf(void) { return u2d(0x7FF0000000000000ULL); }
static __forceinline double mk_neg_inf(void) { return u2d(0xFFF0000000000000ULL); }
static __forceinline double mk_qnan(void) { return u2d(0x7FF8000000000000ULL); }
static __forceinline double mk_neg_zero(void) { return u2d(0x8000000000000000ULL); }

static __forceinline float mk_pos_inff(void) { return u2f(0x7F800000u); }
static __forceinline float mk_qnanf(void) { return u2f(0x7FC00000u); }

static __forceinline int is_nan_u64(uint64_t u)
{
    return (u & 0x7FFFFFFFFFFFFFFFULL) > 0x7FF0000000000000ULL;
}

static __forceinline int is_inf_u64(uint64_t u)
{
    return (u & 0x7FFFFFFFFFFFFFFFULL) == 0x7FF0000000000000ULL;
}

static __forceinline int is_finite_u64(uint64_t u)
{
    return (u & 0x7FF0000000000000ULL) != 0x7FF0000000000000ULL;
}

static __forceinline int is_nan_u32(uint32_t u) { return (u & 0x7FFFFFFFu) > 0x7F800000u; }

static __forceinline int is_inf_u32(uint32_t u) { return (u & 0x7FFFFFFFu) == 0x7F800000u; }

static __forceinline void set_math_errno(int err)
{
    int *p = ucrt_errno_ptr();
    if (p) {
        *p = err;
    }
}

void __cdecl ucrt_math_init(void) { g_ucrt_huge = u2d(0x7FF0000000000000ULL); }

/* ================================================================ Constants */

#define C_PI_HI       3.141592653589793115998e+00 /* 0x400921FB54442D18 */
#define C_PI_LO       1.224646799147353207173e-16 /* 0x3CA1A62633145C07 */
#define C_PIO2_HI     1.570796326794896557999e+00 /* 0x3FF921FB54442D18 */
#define C_PIO2_LO     6.123233995736766035869e-17 /* 0x3C91A62633145C07 */
#define C_PIO4_HI     7.853981633974482789995e-01 /* 0x3FE921FB54442D18 */
#define C_PIO4_LO     3.061616997868383017934e-17 /* 0x3C81A62633145C07 */
#define C_TWO_OVER_PI 6.366197723675813824329e-01

/* 3-part Cody-Waite split of pi/2 (33 + 33 + 53 = 119 bits) */
#define C_PIO2_1 1.570796326734125614166e+00 /* 0x3FF921FB54400000 */
#define C_PIO2_2 6.077100506303965976597e-11 /* 0x3DD0B4611A600000 */
#define C_PIO2_3 2.022266248795950631542e-21 /* 0x3BA3198A2E037073 */

/* LN2 splits */
#define C_LN2_HI33  6.931471803691238164900e-01 /* 0x3FE62E42FEE00000 */
#define C_LN2_LO33  1.908214929270587700020e-10 /* 0x3DEA39EF35793C76 */
#define C_LN2_HI    6.931471805599452862268e-01 /* 0x3FE62E42FEFA39EF */
#define C_LN2_LO    2.319046813846299558418e-17 /* 0x3C7ABC9E3B39803F */
#define C_LOG2E_HI  1.442695040888963387005e+00 /* 0x3FF71547652B82FE */
#define C_LOG2E_LO  2.035527374093103314672e-17 /* 0x3C7777D0FFDA0D24 */
#define C_LOG10E_HI 4.342944819032518166679e-01 /* 0x3FDBCB7B1526E50E */
#define C_LOG10E_LO 1.098319650216765071248e-17 /* 0x3C695355BAAAFAD3 */

#define C_ATAN_HALF_HI 4.636476090008060935155e-01 /* 0x3FDDAC670561BB4F */
#define C_ATAN_HALF_LO 2.269877745296168709242e-17 /* 0x3C7A2B7F222F65E2 */
#define C_ATAN_TWO_HI  1.107148717794090408972e+00 /* 0x3FF1B6E192EBBE44 */
#define C_ATAN_TWO_LO  9.404471373566379413137e-17 /* 0x3C9B1B466A88828E */

#define C_TWO_OVER_SQRTPI_HI 1.128379167095512558561e+00  /* 0x3FF20DD750429B6D */
#define C_TWO_OVER_SQRTPI_LO 1.533545961316588121386e-17  /* 0x3C71AE3A914FED80 */
#define C_HALF_LN_2PI_HI     9.189385332046727805633e-01  /* 0x3FED67F1C864BEB5 */
#define C_HALF_LN_2PI_LO     -3.878294158067241449438e-17 /* 0xBC865B5A1B7FF5DF */
#define C_LN_PI_HI           1.144729885849400163877e+00  /* 0x3FF250D048E7A1BD */
#define C_LN_PI_LO           1.026595116270782635327e-17  /* 0x3C67ABF2AD8D5088 */
#define C_GAMMA_HI           5.772156649015328655494e-01  /* 0x3FE2788CFC6FB619 */
#define C_GAMMA_LO           -4.942915152430644872364e-18 /* 0xBC56CB90701FBFAB */
#define C_ONE_MINUS_GAMMA_HI 4.227843350984671344506e-01  /* 0x3FDB0EE6072093CE */
#define C_ONE_MINUS_GAMMA_LO 4.942915152430644872364e-18  /* 0x3C56CB90701FBFAB */

/* 40 32-bit words of 2/pi (1280 exact fractional bits) for Payne-Hanek range reduction */
static const uint32_t g_two_over_pi_words[40] = {
    0xA2F9836Eu, 0x4E441529u, 0xFC2757D1u, 0xF534DDC0u, 0xDB629599u, 0x3C439041u, 0xFE5163ABu,
    0xDEBBC561u, 0xB7246E3Au, 0x424DD2E0u, 0x06492EEAu, 0x09D1921Cu, 0xFE1DEB1Cu, 0xB129A73Eu,
    0xE88235F5u, 0x2EBB4484u, 0xE99C7026u, 0xB45F7E41u, 0x3991D639u, 0x835339F4u, 0x9C845F8Bu,
    0xBDF9283Bu, 0x1FF897FFu, 0xDE05980Fu, 0xEF2F118Bu, 0x5A0A6D1Fu, 0x6D367ECFu, 0x27CB09B7u,
    0x4F463F66u, 0x9E5FEA2Du, 0x7527BAC7u, 0xEBE5F17Bu, 0x3D0739F7u, 0x8A5292EAu, 0x6BFB5FB1u,
    0x1F8D5D08u, 0x56033046u, 0xFC7B6BABu, 0xF0CFBC20u, 0x9AF4361Du};

/* ================================================================ Double-Double Helpers */

typedef struct _dd_t {
    double hi;
    double lo;
} dd_t;

static __forceinline dd_t dd_two_sum(double a, double b)
{
    dd_t r;
    double s = a + b;
    double v = s - a;
    r.hi = s;
    r.lo = (a - (s - v)) + (b - v);
    return r;
}

static __forceinline dd_t dd_quick_two_sum(double a, double b)
{
    dd_t r;
    double s = a + b;
    r.hi = s;
    r.lo = b - (s - a);
    return r;
}

/* Veltkamp split (2^27 + 1) for exact error-free product without FMA3 */
static __forceinline dd_t dd_two_prod(double a, double b)
{
    static const double split = 134217729.0; /* 2^27 + 1 */
    double ca = split * a;
    double a_hi = ca - (ca - a);
    double a_lo = a - a_hi;
    double cb = split * b;
    double b_hi = cb - (cb - b);
    double b_lo = b - b_hi;
    double p = a * b;
    double e = ((a_hi * b_hi - p) + a_hi * b_lo + a_lo * b_hi) + a_lo * b_lo;
    dd_t r;
    r.hi = p;
    r.lo = e;
    return r;
}

static __forceinline dd_t dd_add(dd_t a, dd_t b)
{
    dd_t s = dd_two_sum(a.hi, b.hi);
    dd_t t = dd_two_sum(a.lo, b.lo);
    s.lo += t.hi;
    s = dd_quick_two_sum(s.hi, s.lo);
    s.lo += t.lo;
    return dd_quick_two_sum(s.hi, s.lo);
}

static __forceinline dd_t dd_add_d(dd_t a, double b)
{
    dd_t s = dd_two_sum(a.hi, b);
    s.lo += a.lo;
    return dd_quick_two_sum(s.hi, s.lo);
}

static __forceinline dd_t dd_mul(dd_t a, dd_t b)
{
    dd_t p = dd_two_prod(a.hi, b.hi);
    p.lo += a.hi * b.lo + a.lo * b.hi;
    return dd_quick_two_sum(p.hi, p.lo);
}

static __forceinline dd_t dd_mul_d(dd_t a, double b)
{
    dd_t p = dd_two_prod(a.hi, b);
    p.lo += a.lo * b;
    return dd_quick_two_sum(p.hi, p.lo);
}

static __forceinline dd_t dd_div(dd_t a, dd_t b)
{
    double q1 = a.hi / b.hi;
    dd_t r = dd_mul_d(b, q1);
    dd_t rem;
    rem.hi = -r.hi;
    rem.lo = -r.lo;
    rem = dd_add(a, rem);
    double q2 = rem.hi / b.hi;
    dd_t r2 = dd_mul_d(b, q2);
    dd_t rem2;
    rem2.hi = -r2.hi;
    rem2.lo = -r2.lo;
    rem2 = dd_add(rem, rem2);
    double q3 = rem2.hi / b.hi;
    dd_t out = dd_quick_two_sum(q1, q2);
    return dd_add_d(out, q3);
}

/* Forward declarations for internal cross-calls */
double __cdecl ucrt_fabs(double x);
double __cdecl ucrt_copysign(double x, double y);
double __cdecl ucrt_scalbn(double x, int n);
double __cdecl ucrt_ldexp(double x, int exp);
double __cdecl ucrt_floor(double x);
double __cdecl ucrt_ceil(double x);
double __cdecl ucrt_trunc(double x);
double __cdecl ucrt_round(double x);
double __cdecl ucrt_sqrt(double x);
double __cdecl ucrt_exp(double x);
double __cdecl ucrt_expm1(double x);
double __cdecl ucrt_log(double x);
double __cdecl ucrt_log1p(double x);
double __cdecl ucrt_sin(double x);
double __cdecl ucrt_cos(double x);
double __cdecl ucrt_atan(double x);

/* ================================================================ Classification */

int __cdecl ucrt_dsign(double x) { return (d2u(x) >> 63) ? 0x8000 : 0; }

int __cdecl ucrt_fdsign(float x) { return (f2u(x) >> 31) ? 0x8000 : 0; }

/* MSVC <math.h>: FP_INFINITE=1, FP_NAN=2, FP_NORMAL=-1, FP_SUBNORMAL=-2, FP_ZERO=0 */
short __cdecl ucrt_dclass(double x)
{
    uint64_t u = d2u(x);
    uint64_t exp = (u >> 52) & 0x7FFULL;
    uint64_t frac = u & 0x000FFFFFFFFFFFFFULL;

    if (exp == 0x7FFULL) {
        return frac ? (short)2 : (short)1;
    }

    if (exp == 0ULL) {
        return frac ? (short)-2 : (short)0;
    }

    return (short)-1;
}

short __cdecl ucrt_fdclass(float x)
{
    uint32_t u = f2u(x);
    uint32_t exp = (u >> 23) & 0xFFu;
    uint32_t frac = u & 0x007FFFFFu;

    if (exp == 0xFFu) {
        return frac ? (short)2 : (short)1;
    }

    if (exp == 0u) {
        return frac ? (short)-2 : (short)0;
    }

    return (short)-1;
}

short __cdecl ucrt_dtest(double *px)
{
    if (!px) {
        return 0;
    }

    return ucrt_dclass(*px);
}

short __cdecl ucrt_fdtest(float *px)
{
    if (!px) {
        return 0;
    }

    return ucrt_fdclass(*px);
}

int __cdecl ucrt_isnan(double x) { return is_nan_u64(d2u(x)) ? 1 : 0; }

int __cdecl ucrt_isnanf(float x) { return is_nan_u32(f2u(x)) ? 1 : 0; }

int __cdecl ucrt_finite(double x) { return is_finite_u64(d2u(x)) ? 1 : 0; }

int __cdecl ucrt_finitef(float x) { return ((f2u(x) & 0x7F800000u) != 0x7F800000u) ? 1 : 0; }

/* MSVC <float.h> _FPCLASS_* classification flags */
#ifndef _FPCLASS_SNAN
#define _FPCLASS_SNAN 0x0001
#define _FPCLASS_QNAN 0x0002
#define _FPCLASS_NINF 0x0004
#define _FPCLASS_NN   0x0008
#define _FPCLASS_ND   0x0010
#define _FPCLASS_NZ   0x0020
#define _FPCLASS_PZ   0x0040
#define _FPCLASS_PD   0x0080
#define _FPCLASS_PN   0x0100
#define _FPCLASS_PINF 0x0200
#endif

int __cdecl ucrt_fpclass(double x)
{
    uint64_t u = d2u(x);
    int neg = (int)(u >> 63);
    uint64_t exp = (u >> 52) & 0x7FFULL;
    uint64_t frac = u & 0x000FFFFFFFFFFFFFULL;

    if (exp == 0x7FFULL) {
        if (frac == 0ULL) {
            return neg ? _FPCLASS_NINF : _FPCLASS_PINF;
        }

        return (frac & 0x0008000000000000ULL) ? _FPCLASS_QNAN : _FPCLASS_SNAN;
    }

    if (exp == 0ULL) {
        if (frac == 0ULL) {
            return neg ? _FPCLASS_NZ : _FPCLASS_PZ;
        }

        return neg ? _FPCLASS_ND : _FPCLASS_PD;
    }

    return neg ? _FPCLASS_NN : _FPCLASS_PN;
}

/* ================================================================ FP Control & fenv */

/* MSVC <float.h> abstract control word bits */
#define U_MCW_EM        0x0008001Fu
#define U_EM_INEXACT    0x00000001u
#define U_EM_UNDERFLOW  0x00000002u
#define U_EM_OVERFLOW   0x00000004u
#define U_EM_ZERODIVIDE 0x00000008u
#define U_EM_INVALID    0x00000010u
#define U_EM_DENORMAL   0x00080000u

#define U_MCW_RC  0x00000300u
#define U_RC_NEAR 0x00000000u
#define U_RC_DOWN 0x00000100u
#define U_RC_UP   0x00000200u
#define U_RC_CHOP 0x00000300u

#define U_MCW_DN             0x03000000u
#define U_DN_SAVE            0x00000000u
#define U_DN_FLUSH           0x01000000u
#define U_DN_FLUSH_OP_SAVE_R 0x02000000u
#define U_DN_SAVE_OP_FLUSH_R 0x03000000u

/* MXCSR bits */
#define MX_IE  0x0001u
#define MX_DE  0x0002u
#define MX_ZE  0x0004u
#define MX_OE  0x0008u
#define MX_UE  0x0010u
#define MX_PE  0x0020u
#define MX_DAZ 0x0040u
#define MX_IM  0x0080u
#define MX_DM  0x0100u
#define MX_ZM  0x0200u
#define MX_OM  0x0400u
#define MX_UM  0x0800u
#define MX_PM  0x1000u
#define MX_RC  0x6000u
#define MX_FTZ 0x8000u

#ifndef INITIAL_MXCSR
#define INITIAL_MXCSR 0x1F80u
#endif

static unsigned int mxcsr_to_abstract_cw(unsigned int csr)
{
    unsigned int cw = 0;

    if (csr & MX_IM) {
        cw |= U_EM_INVALID;
    }

    if (csr & MX_DM) {
        cw |= U_EM_DENORMAL;
    }

    if (csr & MX_ZM) {
        cw |= U_EM_ZERODIVIDE;
    }

    if (csr & MX_OM) {
        cw |= U_EM_OVERFLOW;
    }

    if (csr & MX_UM) {
        cw |= U_EM_UNDERFLOW;
    }

    if (csr & MX_PM) {
        cw |= U_EM_INEXACT;
    }

    cw |= (((csr >> 13) & 3u) << 8);

    if ((csr & MX_FTZ) && (csr & MX_DAZ)) {
        cw |= U_DN_FLUSH;
    } else if (csr & MX_DAZ) {
        cw |= U_DN_FLUSH_OP_SAVE_R;
    } else if (csr & MX_FTZ) {
        cw |= U_DN_SAVE_OP_FLUSH_R;
    } else {
        cw |= U_DN_SAVE;
    }

    return cw;
}

static unsigned int abstract_cw_to_mxcsr_ctl(unsigned int cw)
{
    unsigned int csr = 0;

    if (cw & U_EM_INVALID) {
        csr |= MX_IM;
    }

    if (cw & U_EM_DENORMAL) {
        csr |= MX_DM;
    }

    if (cw & U_EM_ZERODIVIDE) {
        csr |= MX_ZM;
    }

    if (cw & U_EM_OVERFLOW) {
        csr |= MX_OM;
    }

    if (cw & U_EM_UNDERFLOW) {
        csr |= MX_UM;
    }

    if (cw & U_EM_INEXACT) {
        csr |= MX_PM;
    }

    csr |= (((cw >> 8) & 3u) << 13);

    switch (cw & U_MCW_DN) {
    case U_DN_FLUSH: csr |= MX_FTZ | MX_DAZ; break;
    case U_DN_FLUSH_OP_SAVE_R: csr |= MX_DAZ; break;
    case U_DN_SAVE_OP_FLUSH_R: csr |= MX_FTZ; break;
    default: break;
    }
    return csr;
}

static unsigned int mxcsr_to_abstract_stat(unsigned int csr)
{
    unsigned int st = 0;

    if (csr & MX_IE) {
        st |= U_EM_INVALID;
    }

    if (csr & MX_DE) {
        st |= U_EM_DENORMAL;
    }

    if (csr & MX_ZE) {
        st |= U_EM_ZERODIVIDE;
    }

    if (csr & MX_OE) {
        st |= U_EM_OVERFLOW;
    }

    if (csr & MX_UE) {
        st |= U_EM_UNDERFLOW;
    }

    if (csr & MX_PE) {
        st |= U_EM_INEXACT;
    }

    return st;
}

static unsigned int abstract_stat_to_mxcsr(unsigned int st)
{
    unsigned int mx = 0;

    if (st & U_EM_INVALID) {
        mx |= MX_IE;
    }

    if (st & U_EM_DENORMAL) {
        mx |= MX_DE;
    }

    if (st & U_EM_ZERODIVIDE) {
        mx |= MX_ZE;
    }

    if (st & U_EM_OVERFLOW) {
        mx |= MX_OE;
    }

    if (st & U_EM_UNDERFLOW) {
        mx |= MX_UE;
    }

    if (st & U_EM_INEXACT) {
        mx |= MX_PE;
    }

    return mx;
}

/* 1=nearest, 0=toward0, 2=+inf, 3=-inf */
int __cdecl ucrt_fpe_flt_rounds(void)
{
    unsigned int rc = (_mm_getcsr() >> 13) & 3u;
    switch (rc) {
    case 0u: return 1; /* FE_TONEAREST  */
    case 1u: return 3; /* FE_DOWNWARD   */
    case 2u: return 2; /* FE_UPWARD     */
    case 3u: return 0; /* FE_TOWARDZERO */
    default: return 1;
    }
}

unsigned int __cdecl ucrt_controlfp(unsigned int newcw, unsigned int mask)
{
    unsigned int eff_mask = mask & (U_MCW_EM | U_MCW_RC | U_MCW_DN);
    unsigned int csr = _mm_getcsr();
    unsigned int cur = mxcsr_to_abstract_cw(csr);

    if (eff_mask != 0u) {
        unsigned int updated = (cur & ~eff_mask) | (newcw & eff_mask);
        unsigned int new_csr = (csr & _MM_EXCEPT_MASK) | abstract_cw_to_mxcsr_ctl(updated);
        _mm_setcsr(new_csr);
        cur = mxcsr_to_abstract_cw(_mm_getcsr());
    }

    return cur;
}

errno_t __cdecl ucrt_controlfp_s(unsigned int *cur, unsigned int newcw, unsigned int mask)
{
    unsigned int res = ucrt_controlfp(newcw, mask);

    if (cur) {
        *cur = res;
    }

    return 0;
}

unsigned int __cdecl ucrt_control87(unsigned int newcw, unsigned int mask)
{
    return ucrt_controlfp(newcw, mask);
}

unsigned int __cdecl ucrt_statusfp(void) { return mxcsr_to_abstract_stat(_mm_getcsr()); }

unsigned int __cdecl ucrt_clearfp(void)
{
    unsigned int csr = _mm_getcsr();
    unsigned int prev = mxcsr_to_abstract_stat(csr);
    _mm_setcsr(csr & ~_MM_EXCEPT_MASK);
    return prev;
}

void __cdecl ucrt_fpreset(void) { _mm_setcsr(INITIAL_MXCSR); }

int __cdecl ucrt_feclearexcept(int excepts)
{
    unsigned int mx = abstract_stat_to_mxcsr((unsigned int)excepts);
    unsigned int csr = _mm_getcsr();
    _mm_setcsr(csr & ~mx);
    return 0;
}

int __cdecl ucrt_fetestexcept(int excepts)
{
    unsigned int st = mxcsr_to_abstract_stat(_mm_getcsr());
    return (int)(st & (unsigned int)excepts);
}

int __cdecl ucrt_feraiseexcept(int excepts)
{
    unsigned int mx = abstract_stat_to_mxcsr((unsigned int)excepts & 0x1Fu);
    if (mx != 0u) {
        unsigned int csr = _mm_getcsr();
        _mm_setcsr(csr | mx);
    }

    return 0;
}

int __cdecl ucrt_fegetexceptflag(unsigned long *flagp, int excepts)
{
    if (!flagp) {
        return -1;
    }

    unsigned int st = mxcsr_to_abstract_stat(_mm_getcsr());
    *flagp = (unsigned long)(st & (unsigned int)excepts);
    return 0;
}

int __cdecl ucrt_fesetexceptflag(const unsigned long *flagp, int excepts)
{
    if (!flagp) {
        return -1;
    }

    unsigned int mask_mx = abstract_stat_to_mxcsr((unsigned int)excepts);
    unsigned int set_mx = abstract_stat_to_mxcsr((unsigned int)(*flagp) & (unsigned int)excepts);
    unsigned int csr = _mm_getcsr();
    _mm_setcsr((csr & ~mask_mx) | set_mx);
    return 0;
}

/* MSVC: FE_TONEAREST=0, FE_DOWNWARD=0x100, FE_UPWARD=0x200, FE_TOWARDZERO=0x300 */
int __cdecl ucrt_fegetround(void) { return (int)(((_mm_getcsr() >> 13) & 3u) << 8); }

int __cdecl ucrt_fesetround(int round)
{
    if (round != 0x000 && round != 0x100 && round != 0x200 && round != 0x300) {
        return -1;
    }

    unsigned int csr = _mm_getcsr();
    csr = (csr & ~MX_RC) | (((unsigned int)round >> 8) << 13);
    _mm_setcsr(csr);
    return 0;
}

typedef struct _ucrt_fenv_t {
    unsigned long _Fe_ctl;
    unsigned long _Fe_stat;
} ucrt_fenv_t;

typedef char ucrt_fenv_size_check[sizeof(ucrt_fenv_t) == 8 ? 1 : -1];

int __cdecl ucrt_fegetenv(void *envp)
{
    if (!envp) {
        return -1;
    }

    ucrt_fenv_t *env = (ucrt_fenv_t *)envp;
    unsigned int csr = _mm_getcsr();
    env->_Fe_ctl = (unsigned long)mxcsr_to_abstract_cw(csr);
    env->_Fe_stat = (unsigned long)mxcsr_to_abstract_stat(csr);
    return 0;
}

int __cdecl ucrt_fesetenv(const void *envp)
{
    if (!envp) {
        return -1;
    }

    const ucrt_fenv_t *env = (const ucrt_fenv_t *)envp;
    unsigned int new_csr = abstract_cw_to_mxcsr_ctl((unsigned int)env->_Fe_ctl) |
                           abstract_stat_to_mxcsr((unsigned int)env->_Fe_stat);
    _mm_setcsr(new_csr);
    return 0;
}

int __cdecl ucrt_feholdexcept(void *envp)
{
    if (!envp) {
        return -1;
    }

    ucrt_fegetenv(envp);
    unsigned int csr = _mm_getcsr();
    csr = (csr & ~_MM_EXCEPT_MASK) | (MX_IM | MX_DM | MX_ZM | MX_OM | MX_UM | MX_PM);
    _mm_setcsr(csr);
    return 0;
}

int __cdecl ucrt_feupdateenv(const void *envp)
{
    if (!envp) {
        return -1;
    }

    int raised = ucrt_fetestexcept(0x1F);
    ucrt_fesetenv(envp);
    ucrt_feraiseexcept(raised);
    return 0;
}

void __cdecl ucrt_setusermatherr(void *fn) { (void)fn; }

/* ================================================================ Bit / Scale / Basic */

double __cdecl ucrt_fabs(double x) { return u2d(d2u(x) & 0x7FFFFFFFFFFFFFFFULL); }

float __cdecl ucrt_fabsf(float x) { return u2f(f2u(x) & 0x7FFFFFFFu); }

double __cdecl ucrt_copysign(double x, double y)
{
    return u2d((d2u(x) & 0x7FFFFFFFFFFFFFFFULL) | (d2u(y) & 0x8000000000000000ULL));
}

float __cdecl ucrt_copysignf(float x, float y)
{
    return u2f((f2u(x) & 0x7FFFFFFFu) | (f2u(y) & 0x80000000u));
}

double __cdecl ucrt_chgsign(double x) { return u2d(d2u(x) ^ 0x8000000000000000ULL); }

double __cdecl ucrt_fmax(double x, double y)
{
    uint64_t ux = d2u(x), uy = d2u(y);
    if (is_nan_u64(ux)) {
        return y;
    }

    if (is_nan_u64(uy)) {
        return x;
    }

    if (x == y) {
        /* Prefer +0.0 over -0.0 */
        if (x == 0.0) {
            return u2d(ux & uy);
        }

        return x;
    }

    return (x > y) ? x : y;
}

float __cdecl ucrt_fmaxf(float x, float y)
{
    uint32_t ux = f2u(x), uy = f2u(y);
    if (is_nan_u32(ux)) {
        return y;
    }

    if (is_nan_u32(uy)) {
        return x;
    }

    if (x == y) {
        if (x == 0.0f) {
            return u2f(ux & uy);
        }

        return x;
    }

    return (x > y) ? x : y;
}

double __cdecl ucrt_fmin(double x, double y)
{
    uint64_t ux = d2u(x), uy = d2u(y);
    if (is_nan_u64(ux)) {
        return y;
    }

    if (is_nan_u64(uy)) {
        return x;
    }

    if (x == y) {
        /* Prefer -0.0 over +0.0 */
        if (x == 0.0) {
            return u2d(ux | uy);
        }

        return x;
    }

    return (x < y) ? x : y;
}

float __cdecl ucrt_fminf(float x, float y)
{
    uint32_t ux = f2u(x), uy = f2u(y);
    if (is_nan_u32(ux)) {
        return y;
    }

    if (is_nan_u32(uy)) {
        return x;
    }

    if (x == y) {
        if (x == 0.0f) {
            return u2f(ux | uy);
        }

        return x;
    }

    return (x < y) ? x : y;
}

double __cdecl ucrt_sqrt(double x)
{
    if (x < 0.0) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    __m128d v = _mm_set_sd(x);
    return _mm_cvtsd_f64(_mm_sqrt_sd(v, v));
}

float __cdecl ucrt_sqrtf(float x)
{
    if (x < 0.0f) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    __m128 v = _mm_set_ss(x);
    return _mm_cvtss_f32(_mm_sqrt_ss(v));
}

double __cdecl ucrt_scalbn(double x, int n)
{
    uint64_t u = d2u(x);

    uint64_t abs_u = u & 0x7FFFFFFFFFFFFFFFULL;
    if (abs_u == 0ULL || abs_u >= 0x7FF0000000000000ULL || n == 0) {
        return x;
    }

    int64_t exp = (int64_t)((u >> 52) & 0x7FFULL) - 1023;
    if (exp == -1023) {
        /* Normalize subnormal input */
        x *= u2d(0x4350000000000000ULL); /* 2^54 */
        u = d2u(x);
        exp = (int64_t)((u >> 52) & 0x7FFULL) - 1023 - 54;
    }

    int64_t new_exp = exp + (int64_t)n;
    if (new_exp > 1023) {
        set_math_errno(U_ERANGE);
        return ucrt_copysign(mk_pos_inf(), x);
    }

    if (new_exp >= -1022) {
        uint64_t res_u = (u & 0x800FFFFFFFFFFFFFULL) | ((uint64_t)(new_exp + 1023) << 52);
        return u2d(res_u);
    }

    if (new_exp < -1075) {
        set_math_errno(U_ERANGE);
        return ucrt_copysign(0.0, x);
    }

    /* Subnormal output: single hardware multiply by 2^-54 for exact rounding */
    uint64_t shifted_u = (u & 0x800FFFFFFFFFFFFFULL) | ((uint64_t)(new_exp + 1023 + 54) << 52);

    double r = u2d(shifted_u) * u2d(0x3C90000000000000ULL); /* 2^-54 */
    if (r == 0.0) {
        set_math_errno(U_ERANGE);
    }

    return r;
}

double __cdecl ucrt_ldexp(double x, int exp) { return ucrt_scalbn(x, exp); }

double __cdecl ucrt_scalbln(double x, long n) { return ucrt_scalbn(x, (int)n); }

float __cdecl ucrt_scalbnf(float x, int n)
{
    uint32_t u = f2u(x);

    uint32_t abs_u = u & 0x7FFFFFFFu;
    if (abs_u == 0u || abs_u >= 0x7F800000u || n == 0) {
        return x;
    }

    int64_t exp = (int64_t)((u >> 23) & 0xFFu) - 127;
    if (exp == -127) {
        x *= u2f(0x4C000000u); /* 2^25 */
        u = f2u(x);
        exp = (int64_t)((u >> 23) & 0xFFu) - 127 - 25;
    }

    int64_t new_exp = exp + (int64_t)n;
    if (new_exp > 127) {
        set_math_errno(U_ERANGE);
        return ucrt_copysignf(mk_pos_inff(), x);
    }

    if (new_exp >= -126) {
        uint32_t res_u = (u & 0x807FFFFFu) | ((uint32_t)(new_exp + 127) << 23);
        return u2f(res_u);
    }

    if (new_exp < -150) {
        set_math_errno(U_ERANGE);
        return ucrt_copysignf(0.0f, x);
    }

    uint32_t shifted_u = (u & 0x807FFFFFu) | ((uint32_t)(new_exp + 127 + 25) << 23);

    float r = u2f(shifted_u) * u2f(0x33000000u); /* 2^-25 */
    if (r == 0.0f) {
        set_math_errno(U_ERANGE);
    }

    return r;
}

#ifndef FP_ILOGB0
#define FP_ILOGB0 INT_MIN
#endif
#ifndef FP_ILOGBNAN
#define FP_ILOGBNAN INT_MAX
#endif

int __cdecl ucrt_ilogb(double x)
{
    uint64_t u = d2u(x);

    uint64_t abs_u = u & 0x7FFFFFFFFFFFFFFFULL;
    if (abs_u == 0ULL) {
        set_math_errno(U_EDOM);
        return FP_ILOGB0;
    }

    if (abs_u >= 0x7FF0000000000000ULL) {
        set_math_errno(U_EDOM);
        return FP_ILOGBNAN;
    }

    int e = (int)(abs_u >> 52) - 1023;
    if (e == -1023) {
        unsigned long idx = 0;
        _BitScanReverse64(&idx, abs_u);
        return (int)idx - 1074;
    }

    return e;
}

double __cdecl ucrt_logb(double x)
{
    uint64_t u = d2u(x);

    uint64_t abs_u = u & 0x7FFFFFFFFFFFFFFFULL;
    if (is_nan_u64(abs_u)) {
        return x;
    }

    if (abs_u == 0ULL) {
        set_math_errno(U_ERANGE);
        return mk_neg_inf();
    }

    if (abs_u == 0x7FF0000000000000ULL) {
        return mk_pos_inf();
    }

    int e = (int)(abs_u >> 52) - 1023;
    if (e == -1023) {
        unsigned long idx = 0;
        _BitScanReverse64(&idx, abs_u);
        return (double)((int)idx - 1074);
    }

    return (double)e;
}

double __cdecl ucrt_fdim(double x, double y)
{
    if (is_nan_u64(d2u(x)) || is_nan_u64(d2u(y))) {
        return x + y;
    }

    if (x <= y) {
        return 0.0;
    }

    double r = x - y;
    if (!is_finite_u64(d2u(r)) && is_finite_u64(d2u(x)) && is_finite_u64(d2u(y))) {
        set_math_errno(U_ERANGE);
    }

    return r;
}

double __cdecl ucrt_nan(const char *tagp)
{
    if (tagp && *tagp) {
        char *end = NULL;
        uint64_t payload = ucrt_strtoui64(tagp, &end, 0);

        if (end && end != tagp && *end == '\0') {
            return u2d(0x7FF8000000000000ULL | (payload & 0x0007FFFFFFFFFFFFULL));
        }
    }

    return mk_qnan();
}

double __cdecl ucrt_frexp(double x, int *exp)
{
    uint64_t u = d2u(x);

    uint64_t abs_u = u & 0x7FFFFFFFFFFFFFFFULL;
    if (abs_u == 0ULL || abs_u >= 0x7FF0000000000000ULL) {
        if (exp) {
            *exp = 0;
        }

        return x;
    }

    int e = (int)((u >> 52) & 0x7FFULL);
    if (e == 0) {
        x *= u2d(0x4350000000000000ULL); /* 2^54 */
        u = d2u(x);
        e = (int)((u >> 52) & 0x7FFULL) - 54;
    }

    if (exp) {
        *exp = e - 1022;
    }

    return u2d((u & 0x800FFFFFFFFFFFFFULL) | 0x3FE0000000000000ULL);
}

double __cdecl ucrt_nextafter(double x, double y)
{
    uint64_t ux = d2u(x), uy = d2u(y);
    if (is_nan_u64(ux) || is_nan_u64(uy)) {
        return x + y;
    }

    if (x == y) {
        return y;
    }

    if (x == 0.0) {
        return (y > 0.0) ? u2d(1ULL) : u2d(0x8000000000000001ULL);
    }

    if ((x > 0.0) == (y > x)) {
        ux++;
    } else {
        ux--;
    }

    return u2d(ux);
}

float __cdecl ucrt_nextafterf(float x, float y)
{
    uint32_t ux = f2u(x), uy = f2u(y);
    if (is_nan_u32(ux) || is_nan_u32(uy)) {
        return x + y;
    }

    if (x == y) {
        return y;
    }

    if (x == 0.0f) {
        return (y > 0.0f) ? u2f(1u) : u2f(0x80000001u);
    }

    if ((x > 0.0f) == (y > x)) {
        ux++;
    } else {
        ux--;
    }

    return u2f(ux);
}

/* ================================================================ Rounding & Remainder */

double __cdecl ucrt_trunc(double x)
{
    uint64_t u = d2u(x);

    int exp = (int)((u >> 52) & 0x7FFULL) - 1023;
    if (exp >= 52) {
        return x;
    }

    if (exp < 0) {
        return u2d(u & 0x8000000000000000ULL);
    }

    uint64_t mask = (1ULL << (52 - exp)) - 1ULL;
    return u2d(u & ~mask);
}

float __cdecl ucrt_truncf(float x)
{
    uint32_t u = f2u(x);

    int exp = (int)((u >> 23) & 0xFFu) - 127;
    if (exp >= 23) {
        return x;
    }

    if (exp < 0) {
        return u2f(u & 0x80000000u);
    }

    uint32_t mask = (1u << (23 - exp)) - 1u;
    return u2f(u & ~mask);
}

double __cdecl ucrt_floor(double x)
{
    uint64_t u = d2u(x);

    int exp = (int)((u >> 52) & 0x7FFULL) - 1023;
    if (exp >= 52) {
        return x;
    }

    if (exp < 0) {
        if ((u & 0x7FFFFFFFFFFFFFFFULL) == 0ULL) {
            return x;
        }

        return (u >> 63) ? -1.0 : 0.0;
    }

    uint64_t mask = (1ULL << (52 - exp)) - 1ULL;
    if ((u & mask) == 0ULL) {
        return x;
    }

    if (u >> 63) {
        u += (1ULL << (52 - exp));
    }

    return u2d(u & ~mask);
}

float __cdecl ucrt_floorf(float x)
{
    uint32_t u = f2u(x);

    int exp = (int)((u >> 23) & 0xFFu) - 127;
    if (exp >= 23) {
        return x;
    }

    if (exp < 0) {
        if ((u & 0x7FFFFFFFu) == 0u) {
            return x;
        }

        return (u >> 31) ? -1.0f : 0.0f;
    }

    uint32_t mask = (1u << (23 - exp)) - 1u;
    if ((u & mask) == 0u) {
        return x;
    }

    if (u >> 31) {
        u += (1u << (23 - exp));
    }

    return u2f(u & ~mask);
}

double __cdecl ucrt_ceil(double x)
{
    uint64_t u = d2u(x);

    int exp = (int)((u >> 52) & 0x7FFULL) - 1023;
    if (exp >= 52) {
        return x;
    }

    if (exp < 0) {
        if ((u & 0x7FFFFFFFFFFFFFFFULL) == 0ULL) {
            return x;
        }

        return (u >> 63) ? mk_neg_zero() : 1.0;
    }

    uint64_t mask = (1ULL << (52 - exp)) - 1ULL;
    if ((u & mask) == 0ULL) {
        return x;
    }

    if (!(u >> 63)) {
        u += (1ULL << (52 - exp));
    }

    return u2d(u & ~mask);
}

float __cdecl ucrt_ceilf(float x)
{
    uint32_t u = f2u(x);

    int exp = (int)((u >> 23) & 0xFFu) - 127;
    if (exp >= 23) {
        return x;
    }

    if (exp < 0) {
        if ((u & 0x7FFFFFFFu) == 0u) {
            return x;
        }

        return (u >> 31) ? u2f(0x80000000u) : 1.0f;
    }

    uint32_t mask = (1u << (23 - exp)) - 1u;
    if ((u & mask) == 0u) {
        return x;
    }

    if (!(u >> 31)) {
        u += (1u << (23 - exp));
    }

    return u2f(u & ~mask);
}

double __cdecl ucrt_round(double x)
{
    uint64_t u = d2u(x);

    int exp = (int)((u >> 52) & 0x7FFULL) - 1023;
    if (exp >= 52) {
        return x;
    }

    if (exp < 0) {
        if (exp == -1) {
            return (u >> 63) ? -1.0 : 1.0;
        }

        return u2d(u & 0x8000000000000000ULL);
    }

    uint64_t half = 1ULL << (51 - exp);
    uint64_t mask = (1ULL << (52 - exp)) - 1ULL;
    u = (u + half) & ~mask;
    return u2d(u);
}

float __cdecl ucrt_roundf(float x)
{
    uint32_t u = f2u(x);

    int exp = (int)((u >> 23) & 0xFFu) - 127;
    if (exp >= 23) {
        return x;
    }

    if (exp < 0) {
        if (exp == -1) {
            return (u >> 31) ? -1.0f : 1.0f;
        }

        return u2f(u & 0x80000000u);
    }

    uint32_t half = 1u << (22 - exp);
    uint32_t mask = (1u << (23 - exp)) - 1u;
    u = (u + half) & ~mask;
    return u2f(u);
}

static long dbl_to_long_checked(double r)
{
    if (r >= -2147483648.0 && r <= 2147483647.0) {
        return (long)(int32_t)r;
    }

    set_math_errno(U_EDOM);
    return (-2147483647L - 1L);
}

static long long dbl_to_llong_checked(double r)
{
    if (r >= -9223372036854775808.0 && r < 9223372036854775808.0) {
        return (long long)r;
    }

    set_math_errno(U_EDOM);
    return (-9223372036854775807LL - 1LL);
}

long __cdecl ucrt_lround(double x) { return dbl_to_long_checked(ucrt_round(x)); }

long __cdecl ucrt_lroundf(float x) { return dbl_to_long_checked((double)ucrt_roundf(x)); }

long long __cdecl ucrt_llround(double x) { return dbl_to_llong_checked(ucrt_round(x)); }

long long __cdecl ucrt_llroundf(float x)
{
    float r = ucrt_roundf(x);
    if (r >= -9223372036854775808.0f && r < 9223372036854775808.0f) {
        return (long long)r;
    }

    set_math_errno(U_EDOM);
    return (-9223372036854775807LL - 1LL);
}

double __cdecl ucrt_rint(double x)
{
    uint64_t u = d2u(x);

    uint64_t abs_u = u & 0x7FFFFFFFFFFFFFFFULL;
    if (abs_u == 0ULL || abs_u >= 0x4330000000000000ULL) { /* 0, |x|>=2^52, Inf, NaN */
        return x;
    }

    static const double two52 = 4503599627370496.0; /* 2^52 */
    volatile double t;
    double r;

    if (u >> 63) {
        t = x - two52;
        r = t + two52;
    } else {
        t = x + two52;
        r = t - two52;
    }

    if (r == 0.0) {
        return u2d(u & 0x8000000000000000ULL);
    }

    return r;
}

static float rintf_internal(float x)
{
    uint32_t u = f2u(x);

    uint32_t abs_u = u & 0x7FFFFFFFu;
    if (abs_u == 0u || abs_u >= 0x4B000000u) { /* 0, |x|>=2^23, Inf, NaN */
        return x;
    }

    static const float two23 = 8388608.0f; /* 2^23 */
    volatile float t;
    float r;

    if (u >> 31) {
        t = x - two23;
        r = t + two23;
    } else {
        t = x + two23;
        r = t - two23;
    }

    if (r == 0.0f) {
        return u2f(u & 0x80000000u);
    }

    return r;
}

double __cdecl ucrt_nearbyint(double x)
{
    unsigned int csr = _mm_getcsr();
    double r = ucrt_rint(x);
    _mm_setcsr(csr);
    return r;
}

float __cdecl ucrt_rintf(float x) { return rintf_internal(x); }

float __cdecl ucrt_nearbyintf(float x)
{
    unsigned int csr = _mm_getcsr();
    float r = rintf_internal(x);
    _mm_setcsr(csr);
    return r;
}

long __cdecl ucrt_lrint(double x) { return dbl_to_long_checked(ucrt_rint(x)); }

long __cdecl ucrt_lrintf(float x)
{
    float r = rintf_internal(x);

    double d = (double)r;
    if (d >= -2147483648.0 && d <= 2147483647.0) {
        return (long)d;
    }

    set_math_errno(U_EDOM);
    return (-2147483647L - 1L);
}

long long __cdecl ucrt_llrint(double x) { return dbl_to_llong_checked(ucrt_rint(x)); }

long long __cdecl ucrt_llrintf(float x)
{
    float r = rintf_internal(x);
    if (r >= -9223372036854775808.0f && r < 9223372036854775808.0f) {
        return (long long)r;
    }

    set_math_errno(U_EDOM);
    return (-9223372036854775807LL - 1LL);
}

double __cdecl ucrt_modf(double x, double *iptr)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        if (iptr) {
            *iptr = x;
        }

        return x;
    }

    if (is_inf_u64(u)) {
        if (iptr) {
            *iptr = x;
        }

        return u2d(u & 0x8000000000000000ULL);
    }

    double i = ucrt_trunc(x);

    if (iptr) {
        *iptr = i;
    }

    double f = x - i;
    if (f == 0.0) {
        return u2d(u & 0x8000000000000000ULL);
    }

    return f;
}

float __cdecl ucrt_modff(float x, float *iptr)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        if (iptr) {
            *iptr = x;
        }

        return x;
    }

    if (is_inf_u32(u)) {
        if (iptr) {
            *iptr = x;
        }

        return u2f(u & 0x80000000u);
    }

    float i = ucrt_truncf(x);

    if (iptr) {
        *iptr = i;
    }

    float f = x - i;
    if (f == 0.0f) {
        return u2f(u & 0x80000000u);
    }

    return f;
}

double __cdecl ucrt_fmod(double x, double y)
{
    uint64_t ux = d2u(x), uy = d2u(y);
    uint64_t sign_x = ux & 0x8000000000000000ULL;
    ux &= 0x7FFFFFFFFFFFFFFFULL;
    uy &= 0x7FFFFFFFFFFFFFFFULL;

    if (is_nan_u64(ux) || is_nan_u64(uy)) {
        return x + y;
    }

    if (ux >= 0x7FF0000000000000ULL || uy == 0ULL) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (ux == 0ULL || uy >= 0x7FF0000000000000ULL) {
        return x;
    }

    if (ux < uy) {
        return x;
    }

    if (ux == uy) {
        return u2d(sign_x);
    }

    int ex = (int)(ux >> 52);
    uint64_t mx = ux & 0x000FFFFFFFFFFFFFULL;

    if (ex == 0) {
        unsigned long idx = 0;
        _BitScanReverse64(&idx, mx);
        int shift = 52 - (int)idx;
        mx <<= shift;
        ex = 1 - shift;
    } else {
        mx |= 0x0010000000000000ULL;
    }

    int ey = (int)(uy >> 52);
    uint64_t my = uy & 0x000FFFFFFFFFFFFFULL;

    if (ey == 0) {
        unsigned long idx = 0;
        _BitScanReverse64(&idx, my);
        int shift = 52 - (int)idx;
        my <<= shift;
        ey = 1 - shift;
    } else {
        my |= 0x0010000000000000ULL;
    }

    int n = ex - ey;
    while (n > 0) {
        if (mx >= my) {
            mx -= my;

            if (mx == 0ULL) {
                return u2d(sign_x);
            }
        }

        mx <<= 1;
        n--;
    }

    if (mx >= my) {
        mx -= my;

        if (mx == 0ULL) {
            return u2d(sign_x);
        }
    }

    /* Normalize mx at biased exponent ey */
    unsigned long idx = 0;
    _BitScanReverse64(&idx, mx);
    int shift = 52 - (int)idx;
    ey -= shift;

    if (ey > 0) {
        mx <<= shift;
        return u2d(sign_x | ((uint64_t)ey << 52) | (mx & 0x000FFFFFFFFFFFFFULL));
    } else {
        /* Subnormal result */
        int rshift = 1 - ey - shift;
        if (rshift >= 0) {
            mx >>= rshift;
        } else {
            mx <<= (-rshift);
        }

        return u2d(sign_x | mx);
    }
}

float __cdecl ucrt_fmodf(float x, float y)
{
    uint32_t ux = f2u(x), uy = f2u(y);
    uint32_t sign_x = ux & 0x80000000u;
    ux &= 0x7FFFFFFFu;
    uy &= 0x7FFFFFFFu;

    if (is_nan_u32(ux) || is_nan_u32(uy)) {
        return x + y;
    }

    if (ux >= 0x7F800000u || uy == 0u) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    if (ux == 0u || uy >= 0x7F800000u) {
        return x;
    }

    if (ux < uy) {
        return x;
    }

    if (ux == uy) {
        return u2f(sign_x);
    }

    int ex = (int)(ux >> 23);
    uint32_t mx = ux & 0x007FFFFFu;

    if (ex == 0) {
        unsigned long idx = 0;
        _BitScanReverse(&idx, mx);
        int shift = 23 - (int)idx;
        mx <<= shift;
        ex = 1 - shift;
    } else {
        mx |= 0x00800000u;
    }

    int ey = (int)(uy >> 23);
    uint32_t my = uy & 0x007FFFFFu;

    if (ey == 0) {
        unsigned long idx = 0;
        _BitScanReverse(&idx, my);
        int shift = 23 - (int)idx;
        my <<= shift;
        ey = 1 - shift;
    } else {
        my |= 0x00800000u;
    }

    int n = ex - ey;
    while (n > 0) {
        if (mx >= my) {
            mx -= my;

            if (mx == 0u) {
                return u2f(sign_x);
            }
        }

        mx <<= 1;
        n--;
    }

    if (mx >= my) {
        mx -= my;

        if (mx == 0u) {
            return u2f(sign_x);
        }
    }

    unsigned long idx = 0;
    _BitScanReverse(&idx, mx);
    int shift = 23 - (int)idx;
    ey -= shift;

    if (ey > 0) {
        mx <<= shift;
        return u2f(sign_x | ((uint32_t)ey << 23) | (mx & 0x007FFFFFu));
    } else {
        int rshift = 1 - ey - shift;
        if (rshift >= 0) {
            mx >>= rshift;
        } else {
            mx <<= (-rshift);
        }

        return u2f(sign_x | mx);
    }
}

double __cdecl ucrt_remainder(double x, double y)
{
    uint64_t ux = d2u(x), uy = d2u(y);
    uint64_t sign_x = ux & 0x8000000000000000ULL;
    uint64_t abs_x = ux & 0x7FFFFFFFFFFFFFFFULL;
    uint64_t abs_y = uy & 0x7FFFFFFFFFFFFFFFULL;

    if (is_nan_u64(abs_x) || is_nan_u64(abs_y)) {
        return x + y;
    }

    if (abs_x >= 0x7FF0000000000000ULL || abs_y == 0ULL) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (abs_y >= 0x7FF0000000000000ULL || abs_x == 0ULL) {
        return x;
    }

    double ax = u2d(abs_x);
    double ay = u2d(abs_y);
    double r;
    int q_odd = 0;

    if (abs_y < 0x7FE0000000000000ULL) { /* ay < 2^1023, so 2*ay is exact */
        r = ucrt_fmod(ax, 2.0 * ay);
        if (r >= ay) {
            r -= ay;
            q_odd = 1;
        }
    } else {
        r = ax;
        if (r >= ay) {
            r -= ay;
            q_odd = 1;
        }
    }

    /* Compare r vs ay/2 without underflow or overflow */
    int round_up = 0;

    if (abs_y < 0x7FD0000000000000ULL) { /* 2*r won't overflow */
        double r2 = 2.0 * r;
        if (r2 > ay || (r2 == ay && q_odd)) {
            round_up = 1;
        }
    } else {
        double hy = 0.5 * ay;
        if (r > hy || (r == hy && q_odd)) {
            round_up = 1;
        }
    }

    if (round_up) {
        r -= ay;
    }

    if (r == 0.0) {
        return u2d(sign_x);
    }

    return u2d(d2u(r) ^ sign_x);
}

float __cdecl ucrt_remainderf(float x, float y)
{
    uint32_t ux = f2u(x), uy = f2u(y);
    uint32_t sign_x = ux & 0x80000000u;
    uint32_t abs_x = ux & 0x7FFFFFFFu;
    uint32_t abs_y = uy & 0x7FFFFFFFu;

    if (is_nan_u32(abs_x) || is_nan_u32(abs_y)) {
        return x + y;
    }

    if (abs_x >= 0x7F800000u || abs_y == 0u) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    if (abs_y >= 0x7F800000u || abs_x == 0u) {
        return x;
    }

    float ax = u2f(abs_x);
    float ay = u2f(abs_y);
    float r;
    int q_odd = 0;

    if (abs_y < 0x7F000000u) { /* ay < 2^127 */
        r = ucrt_fmodf(ax, 2.0f * ay);
        if (r >= ay) {
            r -= ay;
            q_odd = 1;
        }
    } else {
        r = ax;
        if (r >= ay) {
            r -= ay;
            q_odd = 1;
        }
    }

    int round_up = 0;

    if (abs_y < 0x7E800000u) { /* 2*r won't overflow */
        float r2 = 2.0f * r;
        if (r2 > ay || (r2 == ay && q_odd)) {
            round_up = 1;
        }
    } else {
        float hy = 0.5f * ay;
        if (r > hy || (r == hy && q_odd)) {
            round_up = 1;
        }
    }

    if (round_up) {
        r -= ay;
    }

    if (r == 0.0f) {
        return u2f(sign_x);
    }

    return u2f(f2u(r) ^ sign_x);
}

double __cdecl ucrt_remquo(double x, double y, int *quo)
{
    uint64_t ux = d2u(x), uy = d2u(y);
    uint64_t sign_x = ux & 0x8000000000000000ULL;
    uint64_t sign_y = uy & 0x8000000000000000ULL;
    uint64_t abs_x = ux & 0x7FFFFFFFFFFFFFFFULL;
    uint64_t abs_y = uy & 0x7FFFFFFFFFFFFFFFULL;

    if (is_nan_u64(abs_x) || is_nan_u64(abs_y)) {
        if (quo) {
            *quo = 0;
        }

        return x + y;
    }

    if (abs_x >= 0x7FF0000000000000ULL || abs_y == 0ULL) {
        if (quo) {
            *quo = 0;
        }

        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (abs_y >= 0x7FF0000000000000ULL || abs_x == 0ULL) {
        if (quo) {
            *quo = 0;
        }

        return x;
    }

    double ax = u2d(abs_x);
    double ay = u2d(abs_y);
    double r = 0.0;
    uint32_t q = 0;

    if (abs_x < abs_y) {
        r = ax;
    } else if (abs_x == abs_y) {
        r = 0.0;
        q = 1u;
    } else {
        int ex = (int)(abs_x >> 52);
        uint64_t mx = abs_x & 0x000FFFFFFFFFFFFFULL;

        if (ex == 0) {
            unsigned long idx = 0;
            _BitScanReverse64(&idx, mx);
            int shift = 52 - (int)idx;
            mx <<= shift;
            ex = 1 - shift;
        } else {
            mx |= 0x0010000000000000ULL;
        }

        int ey = (int)(abs_y >> 52);
        uint64_t my = abs_y & 0x000FFFFFFFFFFFFFULL;

        if (ey == 0) {
            unsigned long idx = 0;
            _BitScanReverse64(&idx, my);
            int shift = 52 - (int)idx;
            my <<= shift;
            ey = 1 - shift;
        } else {
            my |= 0x0010000000000000ULL;
        }

        int n = ex - ey;
        while (n > 0) {
            q <<= 1;

            if (mx >= my) {
                mx -= my;
                q |= 1u;

                if (mx == 0ULL) {
                    q = (n < 32) ? (q << n) : 0u;
                    break;
                }
            }

            mx <<= 1;
            n--;
        }

        if (mx != 0ULL) {
            q <<= 1;

            if (mx >= my) {
                mx -= my;
                q |= 1u;
            }
        }

        if (mx == 0ULL) {
            r = 0.0;
        } else {
            unsigned long idx = 0;
            _BitScanReverse64(&idx, mx);
            int shift = 52 - (int)idx;
            ey -= shift;

            if (ey > 0) {
                mx <<= shift;
                r = u2d(((uint64_t)ey << 52) | (mx & 0x000FFFFFFFFFFFFFULL));
            } else {
                int rshift = 1 - ey - shift;
                if (rshift >= 0) {
                    mx >>= rshift;
                } else {
                    mx <<= (-rshift);
                }

                r = u2d(mx);
            }
        }
    }

    int round_up = 0;

    if (abs_y < 0x7FD0000000000000ULL) {
        double r2 = 2.0 * r;
        if (r2 > ay || (r2 == ay && (q & 1u))) {
            round_up = 1;
        }
    } else {
        double hy = 0.5 * ay;
        if (r > hy || (r == hy && (q & 1u))) {
            round_up = 1;
        }
    }

    if (round_up) {
        r -= ay;
        q++;
    }

    if (quo) {
        q &= 0x7FFFFFFFu;
        *quo = ((sign_x ^ sign_y) != 0ULL) ? -(int)q : (int)q;
    }

    if (r == 0.0) {
        return u2d(sign_x);
    }

    return u2d(d2u(r) ^ sign_x);
}

/* ================================================================ FMA (Exact IEEE-754) */

float __cdecl ucrt_fmaf(float x, float y, float z)
{
    uint32_t ux = f2u(x), uy = f2u(y), uz = f2u(z);
    if (is_nan_u32(ux) || is_nan_u32(uy) || is_nan_u32(uz)) {
        return (x * y) + z;
    }

    if (is_inf_u32(ux) || is_inf_u32(uy) || is_inf_u32(uz)) {
        return (x * y) + z;
    }

    double p = (double)x * (double)y; /* Exact: 24+24 = 48 <= 53 bits */

    double dz = (double)z;
    if (p == 0.0 && dz == 0.0) {
        return (x * y) + z;
    }

    dd_t s = dd_two_sum(p, dz);
    if (s.hi == 0.0) {
        return (float)(p + dz);
    }

    if (s.lo == 0.0) {
        return (float)s.hi;
    }

    /* Break exact halfway ties in double->float conversion using sign of s.lo */
    uint64_t uhi = d2u(s.hi);
    if ((uhi & 0x1FFFFFFFULL) == 0x10000000ULL) {
        if ((s.hi > 0.0) == (s.lo > 0.0)) {
            uhi++;
        } else {
            uhi--;
        }
    }

    return (float)u2d(uhi);
}

/* Unpack positive finite double into m in [1, 2) and unbiased exponent e */
static double unpack_norm(double x, int *e_out)
{
    uint64_t u = d2u(x);

    int e = (int)((u >> 52) & 0x7FFULL) - 1023;
    if (e == -1023) {
        x *= u2d(0x4350000000000000ULL); /* 2^54 */
        u = d2u(x);
        e = (int)((u >> 52) & 0x7FFULL) - 1023 - 54;
    }

    *e_out = e;
    return u2d((u & 0x800FFFFFFFFFFFFFULL) | 0x3FF0000000000000ULL);
}

static double fma_fix_subnormal_tie(double r, double err, int e_xy)
{
    if (err == 0.0) {
        return r;
    }

    int e_r;
    unpack_norm(r, &e_r);

    int shift = -1022 - (e_r + e_xy);
    if (shift > 0 && shift <= 53) {
        uint64_t ur = d2u(r);
        int is_tie;

        if (shift == 53) {
            is_tie = ((ur & 0x000FFFFFFFFFFFFFULL) == 0ULL);
        } else {
            uint64_t tie_mask = (1ULL << shift) - 1ULL;
            uint64_t tie_val = 1ULL << (shift - 1);
            is_tie = ((ur & tie_mask) == tie_val);
        }

        if (is_tie) {
            if ((r > 0.0) == (err > 0.0)) {
                ur++;
            } else {
                ur--;
            }

            r = u2d(ur);
        }
    }

    return r;
}

double __cdecl ucrt_fma(double x, double y, double z)
{
    uint64_t ux = d2u(x), uy = d2u(y), uz = d2u(z);
    if (!is_finite_u64(ux) || !is_finite_u64(uy) || !is_finite_u64(uz)) {
        return (x * y) + z;
    }

    if (x == 0.0 || y == 0.0) {
        return (x * y) + z;
    }

    if (z == 0.0) {
        return (x * y) + z;
    }

    int ex, ey, ez;
    double mx = unpack_norm(x, &ex);
    double my = unpack_norm(y, &ey);
    double mz = unpack_norm(z, &ez);
    int e_xy = ex + ey;
    int diff = ez - e_xy;

    if (diff > 56) {
        /* |z| >> |x*y|: sticky perturbation with sign of x*y */
        double tiny = ucrt_copysign(u2d(0x3C70000000000000ULL), mx * my); /* +-2^-56 */
        return ucrt_scalbn(mz + tiny, ez);
    }

    dd_t p = dd_two_prod(mx, my); /* Exact: mx, my in (-2, 2), zero overflow/underflow */

    if (diff < -110) {
        /* |x*y| >> |z|: nudge exact power-of-2 p.lo toward mz, or use tiny when p.lo == 0 */
        double lo = p.lo;
        if (lo != 0.0) {
            uint64_t ulo = d2u(lo);
            if ((ulo & 0x000FFFFFFFFFFFFFULL) == 0ULL) {
                if ((lo > 0.0) == (mz > 0.0)) {
                    lo = u2d(ulo + 1ULL);
                } else {
                    lo = u2d(ulo - 1ULL);
                }
            }
        } else {
            lo = ucrt_copysign(u2d(0x3910000000000000ULL), mz); /* +-2^-110 */
        }

        dd_t s = dd_two_sum(p.hi, lo);
        int e_res;
        unpack_norm(s.hi, &e_res);

        int final_e = e_res + e_xy;
        if (final_e <= -1022 && final_e >= -1076) {
            double err = (s.lo != 0.0) ? s.lo : mz;
            s.hi = fma_fix_subnormal_tie(s.hi, err, e_xy);
        }

        return ucrt_scalbn(s.hi, e_xy);
    }

    /* General case: -110 <= diff <= 56, scale z into x*y's exponent frame */
    double sz = ucrt_scalbn(mz, diff);

    /* Exact 3-way non-overlapping sum: p.hi + p.lo + sz */
    dd_t s1 = dd_two_sum(p.hi, sz);
    dd_t s2 = dd_two_sum(p.lo, s1.lo);
    dd_t t1 = dd_two_sum(s1.hi, s2.hi);
    dd_t t2 = dd_two_sum(t1.lo, s2.lo);
    dd_t top = dd_two_sum(t1.hi, t2.hi);
    double rem = t2.lo;

    if (top.hi == 0.0) {
        /* Exact cancellation: IEEE-754 returns +0.0 unless FE_DOWNWARD */
        return (ucrt_fegetround() == 0x100) ? mk_neg_zero() : 0.0;
    }

    /* Break exact half-ULP tie in top.hi + top.lo using rem */
    double lo = top.lo;
    if (lo != 0.0 && rem != 0.0) {
        uint64_t ulo = d2u(lo);
        if ((ulo & 0x000FFFFFFFFFFFFFULL) == 0ULL) {
            if ((lo > 0.0) == (rem > 0.0)) {
                lo = u2d(ulo + 1ULL);
            } else {
                lo = u2d(ulo - 1ULL);
            }
        }
    }

    /* Check if final result will be subnormal to avoid double rounding */
    int e_top;
    unpack_norm(top.hi, &e_top);

    int final_e = e_top + e_xy;
    if (final_e <= -1022 && final_e >= -1076) {
        double r = top.hi + lo;

        double err = (top.hi - r) + lo;
        if (err == 0.0) {
            err = rem;
        }

        r = fma_fix_subnormal_tie(r, err, e_xy);
        return ucrt_scalbn(r, e_xy);
    }

    return ucrt_scalbn(top.hi + lo, e_xy);
}

/* ================================================================ Exp / Log / Pow / Cbrt / Hypot
 */

/* Fast rounding & exponent helpers (immune to MXCSR rounding mode) */
static __forceinline int64_t fast_nearest_i64(double x)
{
    return (int64_t)(x + (x >= 0.0 ? 0.5 : -0.5));
}

static __forceinline double fast_ldexp_d(double y, int k)
{
    if (k >= -1021 && k <= 1023) {
        return y * u2d((uint64_t)(k + 1023) << 52);
    }

    return ucrt_scalbn(y, k);
}

/* exp(r) - 1 for |r| <= 0.35 (Estrin evaluation, < 0.05 ULP) */
static __forceinline double expm1_poly(double r)
{
    static const double c3 = 1.66666666666666657e-01;  /* 1/3!  */
    static const double c4 = 4.16666666666666644e-02;  /* 1/4!  */
    static const double c5 = 8.33333333333333322e-03;  /* 1/5!  */
    static const double c6 = 1.38888888888888894e-03;  /* 1/6!  */
    static const double c7 = 1.98412698412698413e-04;  /* 1/7!  */
    static const double c8 = 2.48015873015873016e-05;  /* 1/8!  */
    static const double c9 = 2.75573192239858925e-06;  /* 1/9!  */
    static const double c10 = 2.75573192239858883e-07; /* 1/10! */
    static const double c11 = 2.50521083854417202e-08; /* 1/11! */
    static const double c12 = 2.08767569878681002e-09; /* 1/12! */
    static const double c13 = 1.60590438368216133e-10; /* 1/13! */

    double r2 = r * r;
    double r4 = r2 * r2;
    double p0 = (0.5 + c3 * r) + r2 * (c4 + c5 * r);
    double p1 = (c6 + c7 * r) + r2 * (c8 + c9 * r);
    double p2 = (c10 + c11 * r) + r2 * (c12 + c13 * r);
    return r + r2 * (p0 + r4 * (p1 + r4 * p2));
}

/* Short exp(r) in double for float precision (|r| <= 0.35, err < 1e-10) */
static __forceinline double exp_poly_f(double r)
{
    static const double c3 = 1.66666666666666657e-01;
    static const double c4 = 4.16666666666666644e-02;
    static const double c5 = 8.33333333333333322e-03;
    static const double c6 = 1.38888888888888894e-03;
    static const double c7 = 1.98412698412698413e-04;
    double r2 = r * r;
    double r4 = r2 * r2;
    return (1.0 + r) + r2 * ((0.5 + c3 * r) + r2 * (c4 + c5 * r) + r4 * (c6 + c7 * r));
}

double __cdecl ucrt_exp(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (is_inf_u64(u)) {
        return (u >> 63) ? 0.0 : mk_pos_inf();
    }

    if (x == 0.0) {
        return 1.0;
    }

    if (x > 709.78271289338397) {
        set_math_errno(U_ERANGE);
        return mk_pos_inf();
    }

    if (x < -745.13321910194122) {
        set_math_errno(U_ERANGE);
        return 0.0;
    }

    if (ucrt_fabs(x) < 1.0e-17) {
        return 1.0 + x;
    }

    int k = (int)fast_nearest_i64(x * C_LOG2E_HI);
    double r = (x - (double)k * C_LN2_HI33) - (double)k * C_LN2_LO33;
    double y = 1.0 + expm1_poly(r);
    return fast_ldexp_d(y, k);
}

float __cdecl ucrt_expf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (is_inf_u32(u)) {
        return (u >> 31) ? 0.0f : mk_pos_inff();
    }

    if (x == 0.0f) {
        return 1.0f;
    }

    if (x > 88.722839f) {
        set_math_errno(U_ERANGE);
        return mk_pos_inff();
    }

    if (x < -104.0f) {
        set_math_errno(U_ERANGE);
        return 0.0f;
    }

    double dx = (double)x;
    int k = (int)fast_nearest_i64(dx * C_LOG2E_HI);
    double r = (dx - (double)k * C_LN2_HI33) - (double)k * C_LN2_LO33;
    double y = exp_poly_f(r) * u2d((uint64_t)(k + 1023) << 52);

    float f = (float)y;
    if (is_inf_u32(f2u(f)) || f == 0.0f) {
        set_math_errno(U_ERANGE);
    }

    return f;
}

double __cdecl ucrt_exp2(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (is_inf_u64(u)) {
        return (u >> 63) ? 0.0 : mk_pos_inf();
    }

    if (x == 0.0) {
        return 1.0;
    }

    if (x >= 1024.0) {
        set_math_errno(U_ERANGE);
        return mk_pos_inf();
    }

    if (x < -1075.0) {
        set_math_errno(U_ERANGE);
        return 0.0;
    }

    int k = (int)fast_nearest_i64(x);

    double f = x - (double)k; /* Exact: |f| <= 0.5 */
    if (f == 0.0) {
        return fast_ldexp_d(1.0, k);
    }

    double r_hi = f * C_LN2_HI;
    double r_lo = f * C_LN2_LO;
    double er = expm1_poly(r_hi) + r_lo * (1.0 + r_hi);
    return fast_ldexp_d(1.0 + er, k);
}

float __cdecl ucrt_exp2f(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (is_inf_u32(u)) {
        return (u >> 31) ? 0.0f : mk_pos_inff();
    }

    if (x == 0.0f) {
        return 1.0f;
    }

    if (x >= 128.0f) {
        set_math_errno(U_ERANGE);
        return mk_pos_inff();
    }

    if (x < -150.0f) {
        set_math_errno(U_ERANGE);
        return 0.0f;
    }

    double dx = (double)x;
    int k = (int)fast_nearest_i64(dx);
    double r = (dx - (double)k) * C_LN2_HI;
    double y = exp_poly_f(r) * u2d((uint64_t)(k + 1023) << 52);

    float f = (float)y;
    if (is_inf_u32(f2u(f)) || f == 0.0f) {
        set_math_errno(U_ERANGE);
    }

    return f;
}

double __cdecl ucrt_expm1(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (is_inf_u64(u)) {
        return (u >> 63) ? -1.0 : mk_pos_inf();
    }

    if (x == 0.0) {
        return x; /* Preserve -0.0 */
    }

    if (x > 709.78271289338397) {
        set_math_errno(U_ERANGE);
        return mk_pos_inf();
    }

    if (x < -38.816242111356937) { /* -56 * ln(2) */
        return -1.0;
    }

    if (ucrt_fabs(x) < 1.0e-17) {
        return x;
    }

    if (ucrt_fabs(x) <= 0.34657359027997264) { /* ln(2)/2 */
        return expm1_poly(x);
    }

    int k = (int)ucrt_floor(x * C_LOG2E_HI + 0.5);
    double hi = x - (double)k * C_LN2_HI33;
    double lo = (double)k * C_LN2_LO33;
    double r = hi - lo;
    double er = expm1_poly(r);

    if (k >= 54) {
        return ucrt_scalbn(1.0 + er, k);
    }

    if (k > 0) {
        double one_minus_2mk = 1.0 - ucrt_scalbn(1.0, -k);
        return ucrt_scalbn(one_minus_2mk + er, k);
    }

    return ucrt_scalbn(1.0 + er, k) - 1.0;
}

float __cdecl ucrt_expm1f(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (is_inf_u32(u)) {
        return (u >> 31) ? -1.0f : mk_pos_inff();
    }

    if (x == 0.0f) {
        return x;
    }

    float f = (float)ucrt_expm1((double)x);
    if (is_inf_u32(f2u(f)) || f == 0.0f) {
        set_math_errno(U_ERANGE);
    }

    return f;
}

/* Fast ~65-bit double-double natural log for x > 0 (used by pow, log2, log10, log1p) */
static dd_t log_dd_pos_fast(double x)
{
    uint64_t u = d2u(x);

    int k = (int)((u >> 52) & 0x7FFULL) - 1023;
    if (k == -1023) {
        x *= u2d(0x4350000000000000ULL); /* 2^54 */
        u = d2u(x);
        k = (int)((u >> 52) & 0x7FFULL) - 1023 - 54;
    }

    uint64_t mu = (u & 0x000FFFFFFFFFFFFFULL) | 0x3FF0000000000000ULL;

    double m = u2d(mu);
    if (mu > 0x3FF6A09E667F3BCDULL) { /* m > sqrt(2) */
        m *= 0.5;
        k += 1;
    }

    double f = m - 1.0;
    if (f == 0.0) {
        dd_t ln2 = {C_LN2_HI, C_LN2_LO};
        return dd_mul_d(ln2, (double)k);
    }

    dd_t f_dd = {f, 0.0};
    dd_t denom = dd_two_sum(2.0, f);
    dd_t s = dd_div(f_dd, denom);
    dd_t w = dd_mul(s, s);

    double wh = w.hi;
    double tail = (((((((1.0 / 23.0 * wh + 1.0 / 21.0) * wh + 1.0 / 19.0) * wh + 1.0 / 17.0) * wh +
                      1.0 / 15.0) *
                         wh +
                     1.0 / 13.0) *
                        wh +
                    1.0 / 11.0) *
                       wh +
                   1.0 / 9.0);
    dd_t c3 = {3.33333333333333315e-01, 1.85037170770859407e-17};
    dd_t c5 = {2.00000000000000011e-01, -1.11022302462515654e-17};
    dd_t c7 = {1.42857142857142849e-01, 7.93016446160826101e-18};

    dd_t poly = {tail, 0.0};
    poly = dd_add(dd_mul(poly, w), c7);
    poly = dd_add(dd_mul(poly, w), c5);
    poly = dd_add(dd_mul(poly, w), c3);
    poly = dd_add_d(dd_mul(poly, w), 1.0);

    dd_t log_m = dd_mul(dd_mul_d(s, 2.0), poly);

    if (k == 0) {
        return log_m;
    }

    dd_t ln2 = {C_LN2_HI, C_LN2_LO};
    return dd_add(dd_mul_d(ln2, (double)k), log_m);
}

/* High-precision double-double natural log for x > 0 (finite), accurate to ~105 bits (lgamma) */
static dd_t log_dd_pos(double x)
{
    uint64_t u = d2u(x);

    int k = (int)((u >> 52) & 0x7FFULL) - 1023;
    if (k == -1023) {
        x *= u2d(0x4350000000000000ULL); /* 2^54 */
        u = d2u(x);
        k = (int)((u >> 52) & 0x7FFULL) - 1023 - 54;
    }

    uint64_t mu = (u & 0x000FFFFFFFFFFFFFULL) | 0x3FF0000000000000ULL;

    double m = u2d(mu);
    if (mu > 0x3FF6A09E667F3BCDULL) { /* m > sqrt(2) */
        m *= 0.5;
        k += 1;
    }

    double f = m - 1.0; /* Exact, m in [sqrt(0.5), sqrt(2)] */
    if (f == 0.0) {
        dd_t ln2 = {C_LN2_HI, C_LN2_LO};
        return dd_mul_d(ln2, (double)k);
    }

    /* s = f / (2 + f) in double-double, |s| <= 0.171573 */
    dd_t f_dd = {f, 0.0};
    dd_t denom = dd_two_sum(2.0, f);
    dd_t s = dd_div(f_dd, denom);
    dd_t w = dd_mul(s, s);

    /* ln(1+f) = 2*s * (1 + w/3 + w^2/5 + ... + w^16/33), full ~105-bit double-double */
    static const dd_t c_odd[9] = {
        {+3.33333333333333315e-01, +1.85037170770859413e-17}, /* 1/3  */
        {+2.00000000000000011e-01, -1.11022302462515660e-17}, /* 1/5  */
        {+1.42857142857142849e-01, +7.93016446160826056e-18}, /* 1/7  */
        {+1.11111111111111105e-01, +6.16790569236198044e-18}, /* 1/9  */
        {+9.09090909090909116e-02, -2.52323414687535584e-18}, /* 1/11 */
        {+7.69230769230769273e-02, -4.27008855625060232e-18}, /* 1/13 */
        {+6.66666666666666657e-02, +9.25185853854297104e-19}, /* 1/15 */
        {+5.88235294117647051e-02, +8.16340459283203327e-19}, /* 1/17 */
        {+5.26315789473684181e-02, +2.92163953848725389e-18}  /* 1/19 */
    };
    double wh = w.hi;
    double tail = ((((((1.0 / 33.0 * wh + 1.0 / 31.0) * wh + 1.0 / 29.0) * wh + 1.0 / 27.0) * wh +
                     1.0 / 25.0) *
                        wh +
                    1.0 / 23.0) *
                       wh +
                   1.0 / 21.0);

    dd_t poly = {tail, 0.0};
    for (int i = 8; i >= 0; i--) {
        poly = dd_add(dd_mul(poly, w), c_odd[i]);
    }
    poly = dd_add_d(dd_mul(poly, w), 1.0);

    dd_t log_m = dd_mul(dd_mul_d(s, 2.0), poly);

    if (k == 0) {
        return log_m;
    }

    dd_t ln2 = {C_LN2_HI, C_LN2_LO};
    return dd_add(dd_mul_d(ln2, (double)k), log_m);
}

/* Fast 53-bit natural log for x > 0 finite (< 0.55 ULP, zero double-double) */
static __forceinline double log_fast_pos(double x)
{
    uint64_t u = d2u(x);

    int k = (int)((u >> 52) & 0x7FFULL) - 1023;
    if (k == -1023) {
        x *= u2d(0x4350000000000000ULL); /* 2^54 */
        u = d2u(x);
        k = (int)((u >> 52) & 0x7FFULL) - 1023 - 54;
    }

    uint64_t mu = (u & 0x000FFFFFFFFFFFFFULL) | 0x3FF0000000000000ULL;

    double m = u2d(mu);
    if (mu > 0x3FF6A09E667F3BCDULL) { /* m > sqrt(2) */
        m *= 0.5;
        k += 1;
    }

    double f = m - 1.0;
    double s = f / (2.0 + f);
    double w = s * s;
    double w2 = w * w;
    double p0 = (1.0 / 3.0 + (1.0 / 5.0) * w) + w2 * (1.0 / 7.0 + (1.0 / 9.0) * w);
    double p1 = (1.0 / 11.0 + (1.0 / 13.0) * w) + w2 * (1.0 / 15.0 + (1.0 / 17.0) * w);
    double R = w * (p0 + w2 * w2 * (p1 + w2 * w2 * (1.0 / 19.0 + (1.0 / 21.0) * w)));
    double hfsq = 0.5 * f * f;
    double log_m = f - (hfsq - s * (hfsq + 2.0 * R));
    return (double)k * C_LN2_HI + ((double)k * C_LN2_LO + log_m);
}

/* Fast natural log in double for positive finite float x (err < 1e-11, < 0.501 float ULP) */
static __forceinline double log_fast_f(float x)
{
    uint32_t u = f2u(x);

    int k = (int)((u >> 23) & 0xFFu) - 127;
    if (k == -127) {
        x *= u2f(0x4B800000u); /* 2^24 */
        u = f2u(x);
        k = (int)((u >> 23) & 0xFFu) - 127 - 24;
    }

    uint32_t frac = u & 0x007FFFFFu;

    double m = (double)u2f(frac | 0x3F800000u);
    if (frac > 0x003504F3u) { /* m > sqrt(2) */
        m *= 0.5;
        k += 1;
    }

    double f = m - 1.0;
    double s = f / (2.0 + f);
    double w = s * s;
    double w2 = w * w;
    double poly = (1.0 + (1.0 / 3.0) * w) + w2 * ((1.0 / 5.0) + (1.0 / 7.0) * w + w2 * (1.0 / 9.0));
    return (double)k * C_LN2_HI + 2.0 * s * poly;
}

double __cdecl ucrt_log(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        set_math_errno(U_ERANGE);
        return mk_neg_inf();
    }

    if (u >> 63) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (is_inf_u64(u)) {
        return mk_pos_inf();
    }

    if (x == 1.0) {
        return 0.0;
    }

    return log_fast_pos(x);
}

float __cdecl ucrt_logf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (x == 0.0f) {
        set_math_errno(U_ERANGE);
        return u2f(0xFF800000u);
    }

    if (u >> 31) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    if (is_inf_u32(u)) {
        return mk_pos_inff();
    }

    if (x == 1.0f) {
        return 0.0f;
    }

    return (float)log_fast_f(x);
}

double __cdecl ucrt_log2(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        set_math_errno(U_ERANGE);
        return mk_neg_inf();
    }

    if (u >> 63) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (is_inf_u64(u)) {
        return mk_pos_inf();
    }

    if (x == 1.0) {
        return 0.0;
    }

    /* Exact for powers of 2 */
    int k = (int)((u >> 52) & 0x7FFULL) - 1023;
    if (k != -1023 && (u & 0x000FFFFFFFFFFFFFULL) == 0ULL) {
        return (double)k;
    }

    dd_t lx = log_dd_pos_fast(x);
    dd_t log2e = {C_LOG2E_HI, C_LOG2E_LO};
    return dd_mul(lx, log2e).hi;
}

float __cdecl ucrt_log2f(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (x == 0.0f) {
        set_math_errno(U_ERANGE);
        return u2f(0xFF800000u);
    }

    if (u >> 31) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    if (is_inf_u32(u)) {
        return mk_pos_inff();
    }

    if (x == 1.0f) {
        return 0.0f;
    }

    int k = (int)((u >> 23) & 0xFFu) - 127;
    if (k != -127 && (u & 0x007FFFFFu) == 0u) {
        return (float)k;
    }

    return (float)(log_fast_f(x) * C_LOG2E_HI);
}

double __cdecl ucrt_log10(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        set_math_errno(U_ERANGE);
        return mk_neg_inf();
    }

    if (u >> 63) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (is_inf_u64(u)) {
        return mk_pos_inf();
    }

    if (x == 1.0) {
        return 0.0;
    }

    dd_t lx = log_dd_pos_fast(x);
    dd_t log10e = {C_LOG10E_HI, C_LOG10E_LO};
    return dd_mul(lx, log10e).hi;
}

float __cdecl ucrt_log10f(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (x == 0.0f) {
        set_math_errno(U_ERANGE);
        return u2f(0xFF800000u);
    }

    if (u >> 31) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    if (is_inf_u32(u)) {
        return mk_pos_inff();
    }

    if (x == 1.0f) {
        return 0.0f;
    }

    return (float)(log_fast_f(x) * C_LOG10E_HI);
}

double __cdecl ucrt_log1p(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        return x; /* Preserve -0.0 */
    }

    if (x < -1.0) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (x == -1.0) {
        set_math_errno(U_ERANGE);
        return mk_neg_inf();
    }

    if (is_inf_u64(u)) {
        return mk_pos_inf();
    }

    if (ucrt_fabs(x) < 1.0e-17) {
        return x;
    }

    /* Direct series without 1+x rounding when x in [sqrt(0.5)-1, sqrt(2)-1] */
    if (x >= -0.2928932188134525 && x <= 0.4142135623730951) {
        double f = x;
        double s = f / (2.0 + f);
        double w = s * s;
        double hfsq = 0.5 * f * f;
        double R =
            w * (((((((((1.0 / 21.0 * w + 1.0 / 19.0) * w + 1.0 / 17.0) * w + 1.0 / 15.0) * w +
                      1.0 / 13.0) *
                         w +
                     1.0 / 11.0) *
                        w +
                    1.0 / 9.0) *
                       w +
                   1.0 / 7.0) *
                      w +
                  1.0 / 5.0) *
                     w +
                 1.0 / 3.0);
        return f - (hfsq - s * (hfsq + 2.0 * R));
    }

    if (x >= 1.8014398509481984e+16) { /* >= 2^54 */
        return log_dd_pos_fast(x).hi;
    }

    dd_t one_p_x = dd_two_sum(1.0, x);
    dd_t l = log_dd_pos_fast(one_p_x.hi);
    return dd_add_d(l, one_p_x.lo / one_p_x.hi).hi;
}

float __cdecl ucrt_log1pf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (x == 0.0f) {
        return x;
    }

    if (x < -1.0f) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    if (x == -1.0f) {
        set_math_errno(U_ERANGE);
        return u2f(0xFF800000u);
    }

    if (is_inf_u32(u)) {
        return mk_pos_inff();
    }

    return (float)ucrt_log1p((double)x);
}

/* Returns 0=not integer, 1=odd integer, 2=even integer (for finite y) */
static int classify_int_double(double y)
{
    uint64_t u = d2u(y) & 0x7FFFFFFFFFFFFFFFULL;

    int exp = (int)(u >> 52) - 1023;
    if (exp >= 53) {
        return 2; /* All doubles >= 2^53 are even integers */
    }

    if (exp == 52) {
        return (u & 1ULL) ? 1 : 2;
    }

    if (exp < 0) {
        return 0;
    }

    uint64_t frac_mask = (1ULL << (52 - exp)) - 1ULL;
    if (u & frac_mask) {
        return 0;
    }

    uint64_t lsb = 1ULL << (52 - exp);
    return (u & lsb) ? 1 : 2;
}

double __cdecl ucrt_pow(double x, double y)
{
    uint64_t ux = d2u(x), uy = d2u(y);

    /* IEEE-754 / C99 mandatory edge cases */
    if (y == 0.0) {
        return 1.0; /* pow(any, +-0) = 1, even if x is NaN */
    }

    if (x == 1.0) {
        return 1.0; /* pow(+1, any) = 1, even if y is NaN/Inf */
    }

    if (is_nan_u64(ux) || is_nan_u64(uy)) {
        return x + y;
    }

    int y_inf = is_inf_u64(uy);
    int y_neg = (int)(uy >> 63);
    int y_int = y_inf ? 0 : classify_int_double(y);

    if (x == 0.0) {
        if (y_neg) {
            set_math_errno(U_ERANGE);
            return (y_int == 1) ? ucrt_copysign(mk_pos_inf(), x) : mk_pos_inf();
        }

        return (y_int == 1) ? x : 0.0;
    }

    double ax = ucrt_fabs(x);

    if (y_inf) {
        if (ax == 1.0) {
            return 1.0; /* pow(-1, +-Inf) = 1 */
        }

        if ((ax < 1.0) == (y_neg != 0)) {
            return mk_pos_inf();
        }

        return 0.0;
    }

    if (is_inf_u64(ux)) {
        if (!(ux >> 63)) {
            return y_neg ? 0.0 : mk_pos_inf();
        }

        if (y_neg) {
            return (y_int == 1) ? mk_neg_zero() : 0.0;
        }

        return (y_int == 1) ? mk_neg_inf() : mk_pos_inf();
    }

    int neg_res = 0;

    if (ux >> 63) {
        if (y_int == 0) {
            set_math_errno(U_EDOM);
            return mk_qnan();
        }

        neg_res = (y_int == 1);
    }

    if (ax == 1.0) {
        return neg_res ? -1.0 : 1.0;
    }

    if (y == 1.0) {
        return x;
    }

    if (y == 2.0) {
        double r = x * x;
        if (r == 0.0 || !is_finite_u64(d2u(r))) {
            set_math_errno(U_ERANGE);
        }

        return r;
    }

    if (y == 0.5 && !neg_res) {
        return ucrt_sqrt(ax);
    }

    /* Guard against Veltkamp split overflow in dd_two_prod when |y| is huge.
     * For ax != 1.0, |log2(ax)| >= 2^-53 / ln(2) > 1.6e-16, so |y| > 1.8e19
     * guarantees |y * log2(ax)| > 2800 >> 1075.5 (definite overflow/underflow). */
    if (ucrt_fabs(y) > 1.8e19) {
        set_math_errno(U_ERANGE);

        if ((ax > 1.0) == (y > 0.0)) {
            return neg_res ? mk_neg_inf() : mk_pos_inf();
        }

        return neg_res ? mk_neg_zero() : 0.0;
    }

    /* Compute y * log2(ax) in double-double precision */
    dd_t lx = log_dd_pos_fast(ax);
    dd_t log2e = {C_LOG2E_HI, C_LOG2E_LO};
    dd_t log2x = dd_mul(lx, log2e);
    dd_t t = dd_mul_d(log2x, y);

    if (t.hi > 1024.5) {
        set_math_errno(U_ERANGE);
        return neg_res ? mk_neg_inf() : mk_pos_inf();
    }

    if (t.hi < -1075.5) {
        set_math_errno(U_ERANGE);
        return neg_res ? mk_neg_zero() : 0.0;
    }

    int k = (int)ucrt_floor(t.hi + 0.5);
    dd_t f = dd_add_d(t, -(double)k); /* |f| <= 0.5 */
    dd_t ln2 = {C_LN2_HI, C_LN2_LO};
    dd_t r = dd_mul(f, ln2);

    double er = expm1_poly(r.hi) + r.lo * (1.0 + r.hi);
    double res = ucrt_scalbn(1.0 + er, k);
    return neg_res ? -res : res;
}

static __declspec(noinline) float __cdecl powf_slow(float x, float y)
{
    if (y == 0.0f) {
        return 1.0f;
    }

    if (x == 1.0f) {
        return 1.0f;
    }

    uint32_t ux = f2u(x), uy = f2u(y);
    if (is_nan_u32(ux) || is_nan_u32(uy)) {
        return x + y;
    }

    double r = ucrt_pow((double)x, (double)y);
    float f = (float)r;

    if (!is_inf_u32(ux) && !is_inf_u32(uy) && x != 0.0f) {
        if (is_inf_u32(f2u(f)) || f == 0.0f) {
            set_math_errno(U_ERANGE);
        }
    }

    return f;
}

float __cdecl ucrt_powf(float x, float y)
{
    uint32_t ux = f2u(x), uy = f2u(y);

    /* Fast path: positive normal x and finite y (zero division, zero stack spills). */
    if ((ux - 0x00800000u) < 0x7F000000u && (uy & 0x7FFFFFFFu) < 0x7F800000u) {
        uint32_t top = ux + 0x00010000u;
        int e = (int)(top >> 23) - 127;
        uint32_t i = (top >> 17) & 63u;
        uint32_t m_bits = ux - ((uint32_t)(e + 127) << 23) + 0x3F800000u;
        double z = (double)u2f(m_bits) * g_powf_log2_tab[i].inv_c - 1.0;
        double z2 = z * z;
        double lpoly = (C_POWF_L2_1 + z * C_POWF_L2_2) +
                       z2 * ((C_POWF_L2_3 + z * C_POWF_L2_4) + z2 * C_POWF_L2_5);
        double log2x = ((double)e + g_powf_log2_tab[i].log2_c) + z * lpoly;

        double t = (double)y * log2x;
        if (!(fast_fabs_sse2(t) < 126.0)) {
            return powf_slow(x, y);
        }

#ifdef _M_IX86
        int64_t ki = (int64_t)_mm_cvtsd_si32(_mm_set_sd(t * 32.0));
#else
        int64_t ki = _mm_cvtsd_si64(_mm_set_sd(t * 32.0));
#endif
        double r = t - (double)ki * (1.0 / 32.0);
        uint32_t j = (uint32_t)ki & 31u;
        int64_t exp_q = (ki - (int64_t)j) / 32;
        uint64_t scale_bits = g_powf_exp2_tab[j] + ((uint64_t)exp_q << 52);
        double ep = 1.0 + r * (C_POWF_E2_1 + r * (C_POWF_E2_2 + r * C_POWF_E2_3));
        return (float)(ep * u2d(scale_bits));
    }

    return powf_slow(x, y);
}

double __cdecl ucrt_cbrt(double x)
{
    uint64_t u = d2u(x);

    uint64_t abs_u = u & 0x7FFFFFFFFFFFFFFFULL;
    if (abs_u == 0ULL || abs_u >= 0x7FF0000000000000ULL) {
        return x;
    }

    int e;
    double m = unpack_norm(u2d(abs_u), &e); /* m in [1, 2) */

    /* Write e = 3*q + rem with rem in {0, 1, 2} */
    int q = e / 3;

    int rem = e - 3 * q;
    if (rem < 0) {
        rem += 3;
        q -= 1;
    }

    if (rem == 1) {
        m *= 2.0;
    } else if (rem == 2) {
        m *= 4.0;
    }

    /* Now m in [1, 8) */

    /* Initial polynomial approximation on [1, 8) */
    double y = 0.659633 + m * (0.371161 - m * (0.043977 - 0.002379 * m));

    /* 3 Halley iterations (cubic convergence: ~5 -> ~15 -> ~45 -> 53+ bits) */
    int i;
    for (i = 0; i < 3; i++) {
        double y3 = y * y * y;
        y = y * (y3 + 2.0 * m) / (2.0 * y3 + m);
    }

    /* Final double-double Newton polish for <= 0.6 ULP */
    dd_t y2 = dd_two_prod(y, y);
    dd_t y3 = dd_mul_d(y2, y);
    double diff = (y3.hi - m) + y3.lo;
    y -= diff / (3.0 * y2.hi);

    return ucrt_copysign(ucrt_scalbn(y, q), x);
}

float __cdecl ucrt_cbrtf(float x)
{
    uint32_t u = f2u(x);

    uint32_t abs_u = u & 0x7FFFFFFFu;
    if (abs_u == 0u || abs_u >= 0x7F800000u) {
        return x;
    }

    return (float)ucrt_cbrt((double)x);
}

double __cdecl ucrt_hypot(double x, double y)
{
    uint64_t ux = d2u(x), uy = d2u(y);

    /* IEEE-754: Inf wins even over NaN */
    if (is_inf_u64(ux) || is_inf_u64(uy)) {
        return mk_pos_inf();
    }

    if (is_nan_u64(ux) || is_nan_u64(uy)) {
        return x + y;
    }

    double a = ucrt_fabs(x);

    double b = ucrt_fabs(y);
    if (a < b) {
        double t = a;
        a = b;
        b = t;
    }

    if (b == 0.0) {
        return a;
    }

    int ea, eb;
    unpack_norm(a, &ea);
    unpack_norm(b, &eb);

    if (ea - eb > 55) {
        return a;
    }

    int scale = 0;

    if (ea > 500) {
        scale = 600;
        a = ucrt_scalbn(a, -600);
        b = ucrt_scalbn(b, -600);
    } else if (ea < -500) {
        scale = -600;
        a = ucrt_scalbn(a, 600);
        b = ucrt_scalbn(b, 600);
    }

    dd_t s = dd_add(dd_two_prod(a, a), dd_two_prod(b, b));
    double r = ucrt_sqrt(s.hi);
    dd_t r2 = dd_two_prod(r, r);
    double rem = (s.hi - r2.hi) + (s.lo - r2.lo);
    r += rem / (2.0 * r);

    return (scale != 0) ? ucrt_scalbn(r, scale) : r;
}

float __cdecl ucrt_hypotf(float x, float y)
{
    uint32_t ux = f2u(x), uy = f2u(y);
    if (is_inf_u32(ux) || is_inf_u32(uy)) {
        return mk_pos_inff();
    }

    if (is_nan_u32(ux) || is_nan_u32(uy)) {
        return x + y;
    }

    double dx = (double)x, dy = (double)y;

    float f = (float)ucrt_sqrt(dx * dx + dy * dy);
    if (is_inf_u32(f2u(f))) {
        set_math_errno(U_ERANGE);
    }

    return f;
}

/* ================================================================ Trig Range Reduction */

/* Read 64 bits from 288-bit little-endian array p[0..8] starting at bit offset `lsb_bit` */
static uint64_t ph_get_u64(const uint32_t p[9], int lsb_bit)
{
    int limb = lsb_bit >> 5;
    int bit = lsb_bit & 31;
    uint64_t lo = p[limb];
    uint64_t mid = (limb + 1 < 9) ? (uint64_t)p[limb + 1] : 0ULL;
    uint64_t hi = (limb + 2 < 9) ? (uint64_t)p[limb + 2] : 0ULL;

    if (bit == 0) {
        return lo | (mid << 32);
    }

    return (lo >> bit) | (mid << (32 - bit)) | (hi << (64 - bit));
}

/* Payne-Hanek range reduction for |x| >= 2^20; returns quadrant mod 4 and r = (r_hi, r_lo) in
 * [-pi/4, pi/4] */
static __declspec(noinline) int trig_reduce_large(double x, double *r_hi_out, double *r_lo_out)
{
    uint64_t u = d2u(x);
    int neg_x = (int)(u >> 63);
    int biased_exp = (int)((u >> 52) & 0x7FFULL);
    uint64_t m = (u & 0x000FFFFFFFFFFFFFULL) | 0x0010000000000000ULL;
    int e = biased_exp - 1023 - 52; /* |x| = m * 2^e, e >= -32 */

    int j0 = (e >= 34) ? ((e - 2) / 32) : 0;

    /* Multiply 53-bit m by 7 words g_two_over_pi_words[j0..j0+6] into 288-bit p[0..8] (LSB first);
       7 words keep >= 138 fractional bits so even worst-case 61-bit cancellation stays <= 0.5 ULP.
     */
    uint32_t m0 = (uint32_t)m;
    uint32_t m1 = (uint32_t)(m >> 32);
    uint32_t p[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};

    int i;
    for (i = 0; i < 7; i++) {
        uint64_t w = (uint64_t)g_two_over_pi_words[j0 + 6 - i]; /* LSB word at i=0 */
        uint64_t t0 = (uint64_t)m0 * w + (uint64_t)p[i];
        p[i] = (uint32_t)t0;
        uint64_t carry = t0 >> 32;
        uint64_t t1 = (uint64_t)m1 * w + (uint64_t)p[i + 1] + carry;
        p[i + 1] = (uint32_t)t1;
        uint64_t c2 = t1 >> 32;
        int k = i + 2;
        while (c2 != 0ULL && k < 9) {
            uint64_t s = (uint64_t)p[k] + c2;
            p[k] = (uint32_t)s;
            c2 = s >> 32;
            k++;
        }
    }

    /* Bit B0 is weight 2^0; B0 in [191, 256] */
    int B0 = 32 * (j0 + 7) - e;
    int q = (int)(ph_get_u64(p, B0) & 3ULL);
    uint64_t f_hi = ph_get_u64(p, B0 - 64);
    uint64_t f_lo = ph_get_u64(p, B0 - 128);

    int neg_f = 0;

    if (f_hi & 0x8000000000000000ULL) {
        q = (q + 1) & 3;
        f_lo = (~f_lo) + 1ULL;
        f_hi = (~f_hi) + (f_lo == 0ULL ? 1ULL : 0ULL);
        neg_f = 1;
    }

    if (f_hi == 0ULL && f_lo == 0ULL) {
        *r_hi_out = 0.0;
        *r_lo_out = 0.0;
        return neg_x ? ((-q) & 3) : q;
    }

    /* Normalize 128-bit (f_hi, f_lo) so MSB is at bit 63 of f_hi */
    int lz = 0;

    if (f_hi == 0ULL) {
        f_hi = f_lo;
        f_lo = 0ULL;
        lz = 64;
    }

    unsigned long msb = 0;
    _BitScanReverse64(&msb, f_hi);

    int sh = 63 - (int)msb;
    if (sh > 0) {
        f_hi = (f_hi << sh) | (f_lo >> (64 - sh));
        f_lo <<= sh;
        lz += sh;
    }

    /* Split 128-bit normalized mantissa into double-double (top 53 bits + next 53 bits) */
    uint64_t top53 = f_hi >> 11;
    uint64_t rem53 = ((f_hi & 0x7FFULL) << 42) | (f_lo >> 22);
    double d_hi = ucrt_scalbn((double)top53, -53 - lz);
    double d_lo = ucrt_scalbn((double)rem53, -106 - lz);
    dd_t frac = dd_quick_two_sum(d_hi, d_lo);

    if (neg_f) {
        frac.hi = -frac.hi;
        frac.lo = -frac.lo;
    }

    dd_t pio2 = {C_PIO2_HI, C_PIO2_LO};
    dd_t r = dd_mul(frac, pio2);

    if (neg_x) {
        q = (-q) & 3;
        r.hi = -r.hi;
        r.lo = -r.lo;
    }

    *r_hi_out = r.hi;
    *r_lo_out = r.lo;
    return q;
}

/* Unified range reduction: x = q*(pi/2) + (r_hi + r_lo), |r| <= pi/4 */
static __forceinline int trig_reduce(double x, double *r_hi_out, double *r_lo_out)
{
    double ax = fast_fabs_sse2(x);
    if (ax <= C_PIO4_HI) {
        *r_hi_out = x;
        *r_lo_out = 0.0;
        return 0;
    }

    if (ax < 1048576.0) { /* |x| < 2^20: 4-part exact Cody-Waite mod pi/2 (RT-3) */
        int64_t k = fast_nearest_i64(x * C_TWO_OVER_PI);
        double fn = (double)k;
        double t1 = x - fn * (16.0 * C_PIO32_1);
        dd_t s1 = dd_two_sum(t1, -(fn * (16.0 * C_PIO32_2)));
        dd_t s2 = dd_two_sum(s1.hi, -(fn * (16.0 * C_PIO32_3)));
        dd_t rr = dd_two_sum(s2.hi, (s1.lo + s2.lo) - fn * (16.0 * C_PIO32_4));
        *r_hi_out = rr.hi;
        *r_lo_out = rr.lo;
        return (int)(k & 3LL);
    }

    return trig_reduce_large(x, r_hi_out, r_lo_out);
}

/* Short packed SSE2 Estrin sin/cos in double for float precision (< 0.501 float ULP). */
static __forceinline __m128d kernel_sincos_f_pd(double x)
{
    static const __m128d k0 = {-1.66666666666666657e-01, 4.16666666666666644e-02};
    static const __m128d k1 = {8.33333333333333322e-03, -1.38888888888888894e-03};
    static const __m128d k2 = {-1.98412698412698413e-04, 2.48015873015873016e-05};
    static const __m128d k3 = {2.75573192239858925e-06, -2.75573192239858883e-07};
    static const __m128d k4 = {-2.50521083854417202e-08, 0.0};

    double zs = x * x;
    double z2s = zs * zs;
    __m128d z = _mm_set1_pd(zs);
    __m128d z2 = _mm_set1_pd(z2s);
    __m128d hi = _mm_add_pd(_mm_add_pd(k2, _mm_mul_pd(k3, z)), _mm_mul_pd(z2, k4));
    __m128d poly = _mm_add_pd(_mm_add_pd(k0, _mm_mul_pd(k1, z)), _mm_mul_pd(z2, hi));

    __m128d scale = _mm_set_pd(z2s, x * zs);
    __m128d base = _mm_set_pd(1.0 - 0.5 * zs, x);
    return _mm_add_pd(base, _mm_mul_pd(scale, poly));
}

static __forceinline double select_sincos_lane(__m128d sc, int use_cos, int neg)
{
    int m = -(use_cos & 1);
    __m128d mask = _mm_castsi128_pd(_mm_set_epi32(0, 0, m, m));
    __m128d hi = _mm_unpackhi_pd(sc, sc);
    __m128d sel = _mm_or_pd(_mm_andnot_pd(mask, sc), _mm_and_pd(mask, hi));
    __m128d sgn = _mm_castsi128_pd(_mm_set_epi32(0, 0, (int)((uint32_t)(neg & 1) << 31), 0));
    return _mm_cvtsd_f64(_mm_xor_pd(sel, sgn));
}

/* Fast ~65-bit kernel sin(r_hi + r_lo) for |r| <= pi/4 (used by tan and large-arg sin/cos) */
static dd_t kernel_sin_dd_fast(double x, double y)
{
    static const double s1 = -1.66666666666666657e-01; /* -1/3!  */
    static const double s2 = 8.33333333333333322e-03;  /*  1/5!  */
    static const double s3 = -1.98412698412698413e-04; /* -1/7!  */
    static const double s4 = 2.75573192239858925e-06;  /*  1/9!  */
    static const double s5 = -2.50521083854417202e-08; /* -1/11! */
    static const double s6 = 1.60590438368216133e-10;  /*  1/13! */
    static const double s7 = -7.64716373181981641e-13; /* -1/15! */
    static const double s8 = 2.81145725434552060e-15;  /*  1/17! */
    static const double s9 = -8.22063524662432950e-18; /* -1/19! */

    double z = x * x;
    double r = ((((((s9 * z + s8) * z + s7) * z + s6) * z + s5) * z + s4) * z + s3) * z + s2;
    dd_t z_dd = dd_two_prod(x, x);
    dd_t x3 = dd_mul_d(z_dd, x);
    dd_t c_s1 = {s1, -9.25185853854297066e-18}; /* exact -1/6 */
    dd_t term3 = dd_mul(x3, c_s1);
    dd_t res = dd_add_d(term3, x);
    double tail = x * (z * z * r) + y * (1.0 - 0.5 * z);
    return dd_add_d(res, tail);
}

/* Fast ~65-bit kernel cos(r_hi + r_lo) for |r| <= pi/4 (used by tan and large-arg sin/cos) */
static dd_t kernel_cos_dd_fast(double x, double y)
{
    static const double c1 = 4.16666666666666644e-02;  /*  1/4!  */
    static const double c2 = -1.38888888888888894e-03; /* -1/6!  */
    static const double c3 = 2.48015873015873016e-05;  /*  1/8!  */
    static const double c4 = -2.75573192239858883e-07; /* -1/10! */
    static const double c5 = 2.08767569878681002e-09;  /*  1/12! */
    static const double c6 = -1.14707455977297245e-11; /* -1/14! */
    static const double c7 = 4.77947733238738525e-14;  /*  1/16! */
    static const double c8 = -1.56192069685862253e-16; /* -1/18! */

    double z = x * x;
    double r = ((((((c8 * z + c7) * z + c6) * z + c5) * z + c4) * z + c3) * z + c2) * z + c1;
    dd_t hz = dd_two_prod(-0.5 * x, x);
    dd_t res = dd_add_d(hz, 1.0);
    double tail = z * z * r - x * y;
    return dd_add_d(res, tail);
}

/* Kernel sin(r_hi + r_lo) for |r| <= pi/4 returning ~105-bit double-double (lgamma/tgamma only) */
static dd_t kernel_sin_dd(double x, double y)
{
    static const dd_t sc[9] = {
        {-1.66666666666666657e-01, -9.25185853854297066e-18}, /* -1/3!  */
        {+8.33333333333333322e-03, +1.15648231731787138e-19}, /* +1/5!  */
        {-1.98412698412698413e-04, -1.72095582934207053e-22}, /* -1/7!  */
        {+2.75573192239858925e-06, -1.85839327404647208e-22}, /* +1/9!  */
        {-2.50521083854417202e-08, +1.44881407093591197e-24}, /* -1/11! */
        {+1.60590438368216133e-10, +1.25852945887520981e-26}, /* +1/13! */
        {-7.64716373181981641e-13, -7.03872877733453001e-30}, /* -1/15! */
        {+2.81145725434552060e-15, +1.65088427308614326e-31}, /* +1/17! */
        {-8.22063524662432950e-18, -2.21418941196042654e-34}  /* -1/19! */
    };

    dd_t z = dd_two_prod(x, x);
    double zh = z.hi;
    /* 1/21! - z/23! + z^2/25! - z^3/27! + z^4/29! (error < 1e-34 < 2^-112) */
    double tail = 1.95729410633912612e-20 +
                  zh * (-3.86817017063068404e-23 +
                        zh * (6.44695028438447340e-26 +
                              zh * (-9.18368986379554615e-29 + zh * 1.13099628864477169e-31)));
    dd_t poly = {tail, 0.0};
    for (int i = 8; i >= 0; i--) {
        poly = dd_add(dd_mul(poly, z), sc[i]);
    }
    dd_t x3 = dd_mul_d(z, x);
    dd_t res = dd_add_d(dd_mul(x3, poly), x);
    /* Full 53-bit cos(x) so y * cos(x) is accurate to ~106 bits (RT-1) */
    double cos_x =
        1.0 +
        zh * (-0.5 + zh * (4.16666666666666644e-02 +
                           zh * (-1.38888888888888894e-03 +
                                 zh * (2.48015873015873016e-05 +
                                       zh * (-2.75573192239858883e-07 +
                                             zh * (2.08767569878681002e-09 +
                                                   zh * (-1.14707455977297245e-11 +
                                                         zh * (4.77947733238738525e-14 -
                                                               zh * 1.56192069685862253e-16))))))));
    return dd_add(res, dd_two_prod(y, cos_x));
}

/* Kernel cos(r_hi + r_lo) for |r| <= pi/4 returning ~105-bit double-double (lgamma/tgamma only) */
static dd_t kernel_cos_dd(double x, double y)
{
    static const dd_t cc[8] = {
        {+4.16666666666666644e-02, +2.31296463463574266e-18}, /* +1/4!  */
        {-1.38888888888888894e-03, +5.30054395437357706e-20}, /* -1/6!  */
        {+2.48015873015873016e-05, +2.15119478667758816e-23}, /* +1/8!  */
        {-2.75573192239858883e-07, -2.37677146222502973e-23}, /* -1/10! */
        {+2.08767569878681002e-09, -1.20734505911325997e-25}, /* +1/12! */
        {-1.14707455977297245e-11, -2.06555127528307454e-28}, /* -1/14! */
        {+4.77947733238738525e-14, +4.39920548583408126e-31}, /* +1/16! */
        {-1.56192069685862253e-16, -1.19106796602737540e-32}  /* -1/18! */
    };

    dd_t z = dd_two_prod(x, x);
    double zh = z.hi;
    /* 1/20! - z/22! + z^2/24! - z^3/26! + z^4/28! (error < 4e-33 < 2^-107, RT-1) */
    double tail = 4.11031762331216486e-19 +
                  zh * (-8.89679139245057329e-22 +
                        zh * (1.61173757109611835e-24 +
                              zh * (-2.47959626322479746e-27 + zh * 3.27988923706983791e-30)));
    dd_t poly = {tail, 0.0};
    for (int i = 7; i >= 0; i--) {
        poly = dd_add(dd_mul(poly, z), cc[i]);
    }
    dd_t z2 = dd_mul(z, z);
    dd_t hz = dd_two_prod(-0.5 * x, x);
    dd_t res = dd_add(dd_add_d(hz, 1.0), dd_mul(z2, poly));
    /* Full 53-bit sin(x) so -y * sin(x) is accurate to ~106 bits (RT-1) */
    double sin_x =
        x * (1.0 + zh * (-1.66666666666666657e-01 +
                         zh * (8.33333333333333322e-03 +
                               zh * (-1.98412698412698413e-04 +
                                     zh * (2.75573192239858925e-06 +
                                           zh * (-2.50521083854417202e-08 +
                                                 zh * (1.60590438368216133e-10 +
                                                       zh * (-7.64716373181981641e-13 +
                                                             zh * 2.81145725434552060e-15))))))));
    return dd_add(res, dd_two_prod(-y, sin_x));
}

static __declspec(noinline) double trig_sin_slow(double x)
{
    uint64_t u = d2u(x);
    if (!is_finite_u64(u)) {
        if (is_inf_u64(u)) {
            set_math_errno(U_EDOM);
        }

        return is_nan_u64(u) ? x : mk_qnan();
    }

    double r_hi, r_lo;
    int q = trig_reduce_large(x, &r_hi, &r_lo);
    /* RT-4: use double-double kernel so |x| >= 2^20 achieves <= 0.505 ULP even near zero crossings
     */
    dd_t v = (q & 1) ? kernel_cos_dd_fast(r_hi, r_lo) : kernel_sin_dd_fast(r_hi, r_lo);
    double r = v.hi;
    return (q & 2) ? -r : r;
}

static __declspec(noinline) double trig_cos_slow(double x)
{
    uint64_t u = d2u(x);
    if (!is_finite_u64(u)) {
        if (is_inf_u64(u)) {
            set_math_errno(U_EDOM);
        }

        return is_nan_u64(u) ? x : mk_qnan();
    }

    double r_hi, r_lo;
    int q = trig_reduce_large(x, &r_hi, &r_lo);
    dd_t v = (q & 1) ? kernel_sin_dd_fast(r_hi, r_lo) : kernel_cos_dd_fast(r_hi, r_lo);
    double r = v.hi;
    return ((q + 1) & 2) ? -r : r;
}

/* ================================================================ Trig Functions */

double __cdecl ucrt_sin(double x)
{
    double ax = fast_fabs_sse2(x);
    if (!(ax < 1048576.0)) {
        return trig_sin_slow(x);
    }

    if (ax < 1.0e-10) {
        return x; /* Preserves -0.0 and tiny values */
    }

    /* 4-part exact Cody-Waite reduction mod pi/32: |fn| < 2^24, so fn*C_PIO32_1..3 are exact */
    int64_t k = fast_nearest_i64(x * C_32_OVER_PI);
    double fn = (double)k;
    double t1 = x - fn * C_PIO32_1;
    dd_t s1 = dd_two_sum(t1, -(fn * C_PIO32_2));
    dd_t s2 = dd_two_sum(s1.hi, -(fn * C_PIO32_3));
    dd_t rr = dd_two_sum(s2.hi, (s1.lo + s2.lo) - fn * C_PIO32_4);
    double r = rr.hi;
    double r_lo = rr.lo;

    uint32_t idx = (uint32_t)k & 63u;
    const sincos_tab_entry_t *s_e = &g_sincos_tab[idx];
    const sincos_tab_entry_t *c_e = &g_sincos_tab[idx + 16u];

    double z = r * r;
    double sr_tail = r * z *
                         (-1.66666666666666657e-01 +
                          z * (8.33333333333333322e-03 +
                               z * (-1.98412698412698413e-04 + z * 2.75573192239858925e-06))) +
                     r_lo;
    double cr = z * (-0.5 + z * (4.16666666666666644e-02 +
                                 z * (-1.38888888888888894e-03 + z * 2.48015873015873016e-05))) -
                r * r_lo;
    /* RT-9: avoid Dekker split on bins where |s_e->hi| >= sin(6*pi/32) ~= 0.556 (or 0);
       use exact two_prod for bins 1..5 and 27..31 so max error stays <= 0.53 ULP everywhere. */
    uint32_t m32 = idx & 31u;
    double p_hi, p_lo;

    if (m32 >= 1u && (m32 <= 5u || m32 >= 27u)) {
        dd_t pp = dd_two_prod(c_e->hi, r);
        p_hi = pp.hi;
        p_lo = pp.lo;
    } else {
        p_hi = c_e->hi * r;
        p_lo = 0.0;
    }

    double h_hi = s_e->hi + p_hi;
    double h_lo = p_hi - (h_hi - s_e->hi);
    double corr = (s_e->hi * cr + c_e->hi * sr_tail) + ((h_lo + p_lo) + (s_e->lo + c_e->lo * r));
    return h_hi + corr;
}

double __cdecl ucrt_cos(double x)
{
    double ax = fast_fabs_sse2(x);
    if (!(ax < 1048576.0)) {
        return trig_cos_slow(x);
    }

    if (ax < 1.0e-10) {
        return 1.0;
    }

    /* 4-part exact Cody-Waite reduction mod pi/32: |fn| < 2^24, so fn*C_PIO32_1..3 are exact */
    int64_t k = fast_nearest_i64(x * C_32_OVER_PI);
    double fn = (double)k;
    double t1 = x - fn * C_PIO32_1;
    dd_t s1 = dd_two_sum(t1, -(fn * C_PIO32_2));
    dd_t s2 = dd_two_sum(s1.hi, -(fn * C_PIO32_3));
    dd_t rr = dd_two_sum(s2.hi, (s1.lo + s2.lo) - fn * C_PIO32_4);
    double r = rr.hi;
    double r_lo = rr.lo;

    uint32_t idx = (uint32_t)k & 63u;
    const sincos_tab_entry_t *s_e = &g_sincos_tab[idx];
    const sincos_tab_entry_t *c_e = &g_sincos_tab[idx + 16u];

    double z = r * r;
    double sr_tail = r * z *
                         (-1.66666666666666657e-01 +
                          z * (8.33333333333333322e-03 +
                               z * (-1.98412698412698413e-04 + z * 2.75573192239858925e-06))) +
                     r_lo;
    double cr = z * (-0.5 + z * (4.16666666666666644e-02 +
                                 z * (-1.38888888888888894e-03 + z * 2.48015873015873016e-05))) -
                r * r_lo;
    /* RT-9: avoid Dekker split on bins where |c_e->hi| >= sin(6*pi/32) ~= 0.556 (or 0);
       use exact two_prod for bins 1..5 and 27..31 so max error stays <= 0.53 ULP everywhere. */
    uint32_t m32 = (idx + 16u) & 31u;
    double p_hi, p_lo;

    if (m32 >= 1u && (m32 <= 5u || m32 >= 27u)) {
        dd_t pp = dd_two_prod(-s_e->hi, r);
        p_hi = pp.hi;
        p_lo = pp.lo;
    } else {
        p_hi = -s_e->hi * r;
        p_lo = 0.0;
    }

    double h_hi = c_e->hi + p_hi;
    double h_lo = p_hi - (h_hi - c_e->hi);
    double corr = (c_e->hi * cr - s_e->hi * sr_tail) + ((h_lo + p_lo) + (c_e->lo - s_e->lo * r));
    return h_hi + corr;
}

double __cdecl ucrt_tan(double x)
{
    uint64_t u = d2u(x);
    if (!is_finite_u64(u)) {
        if (is_inf_u64(u)) {
            set_math_errno(U_EDOM);
        }

        return is_nan_u64(u) ? x : mk_qnan();
    }

    if (x == 0.0) {
        return x; /* Preserve -0.0 */
    }

    if (ucrt_fabs(x) < 1.0e-10) {
        return x;
    }

    double r_hi, r_lo;
    int q = trig_reduce(x, &r_hi, &r_lo);
    dd_t s = kernel_sin_dd_fast(r_hi, r_lo);
    dd_t c = kernel_cos_dd_fast(r_hi, r_lo);

    if (q & 1) {
        dd_t neg_c = {-c.hi, -c.lo};
        return dd_div(neg_c, s).hi;
    }

    return dd_div(s, c).hi;
}

float __cdecl ucrt_sinf(float x)
{
    uint32_t u = f2u(x);

    uint32_t abs_u = u & 0x7FFFFFFFu;
    if (abs_u >= 0x7F800000u) {
        if (abs_u == 0x7F800000u) {
            set_math_errno(U_EDOM);
            return mk_qnanf();
        }

        return x;
    }

    if (abs_u < 0x39000000u) {
        return x; /* |x| < 2^-13: sinf(x) == x */
    }

    double dx = (double)x;
    if (abs_u <= 0x3F490FDBu) { /* |x| <= pi/4 */
        return (float)_mm_cvtsd_f64(kernel_sincos_f_pd(dx));
    }

    if (abs_u < 0x49800000u) { /* |x| < 2^20 */
        int64_t k = fast_nearest_i64(dx * C_TWO_OVER_PI);
        double fn = (double)k;
        double r = (dx - fn * C_PIO2_1) - fn * C_PIO2_2;
        int q = (int)(k & 3LL);
        return (float)select_sincos_lane(kernel_sincos_f_pd(r), q & 1, (q >> 1) & 1);
    }

    return (float)ucrt_sin(dx);
}

float __cdecl ucrt_cosf(float x)
{
    uint32_t u = f2u(x);

    uint32_t abs_u = u & 0x7FFFFFFFu;
    if (abs_u >= 0x7F800000u) {
        if (abs_u == 0x7F800000u) {
            set_math_errno(U_EDOM);
            return mk_qnanf();
        }

        return x;
    }

    if (abs_u < 0x39000000u) {
        return 1.0f;
    }

    double dx = (double)x;
    if (abs_u <= 0x3F490FDBu) { /* |x| <= pi/4 */
        __m128d sc = kernel_sincos_f_pd(dx);
        return (float)_mm_cvtsd_f64(_mm_unpackhi_pd(sc, sc));
    }

    if (abs_u < 0x49800000u) { /* |x| < 2^20 */
        int64_t k = fast_nearest_i64(dx * C_TWO_OVER_PI);
        double fn = (double)k;
        double r = (dx - fn * C_PIO2_1) - fn * C_PIO2_2;
        int q = (int)(k & 3LL);
        return (float)select_sincos_lane(kernel_sincos_f_pd(r), (q & 1) ^ 1, ((q + 1) >> 1) & 1);
    }

    return (float)ucrt_cos(dx);
}

float __cdecl ucrt_tanf(float x)
{
    uint32_t u = f2u(x);

    uint32_t abs_u = u & 0x7FFFFFFFu;
    if (abs_u >= 0x7F800000u) {
        if (abs_u == 0x7F800000u) {
            set_math_errno(U_EDOM);
            return mk_qnanf();
        }

        return x;
    }

    if (abs_u < 0x39000000u) {
        return x;
    }

    double dx = (double)x;
    if (abs_u < 0x49800000u) { /* |x| < 2^20 */
        int64_t k = fast_nearest_i64(dx * C_TWO_OVER_PI);
        double fn = (double)k;
        double r = (dx - fn * C_PIO2_1) - fn * C_PIO2_2;
        __m128d sc = kernel_sincos_f_pd(r);
        double s = _mm_cvtsd_f64(sc);
        double c = _mm_cvtsd_f64(_mm_unpackhi_pd(sc, sc));
        return (float)((k & 1LL) ? (-c / s) : (s / c));
    }

    return (float)ucrt_tan(dx);
}

/* Kernel atan(t) for |t| <= 0.25 using Estrin series (err < 2e-19) */
static __forceinline double atan_poly(double t)
{
    double w = t * t;
    double w2 = w * w;
    double w4 = w2 * w2;
    double p0 = (-1.0 / 3.0 + (1.0 / 5.0) * w) + w2 * (-1.0 / 7.0 + (1.0 / 9.0) * w);
    double p1 = (-1.0 / 11.0 + (1.0 / 13.0) * w) + w2 * (-1.0 / 15.0 + (1.0 / 17.0) * w);
    double p2 =
        (-1.0 / 19.0 + (1.0 / 21.0) * w) + w2 * (-1.0 / 23.0 + (1.0 / 25.0 - (1.0 / 27.0) * w) * w);
    return t + t * (w * (p0 + w4 * (p1 + w4 * p2)));
}

/* Short atan(t) in double for float precision (|t| <= 0.25, err < 1e-10) */
static __forceinline double atan_poly_f(double t)
{
    double w = t * t;
    double w2 = w * w;
    double p0 = (-1.0 / 3.0 + (1.0 / 5.0) * w) + w2 * (-1.0 / 7.0 + (1.0 / 9.0) * w);
    double p1 = (-1.0 / 11.0 + (1.0 / 13.0) * w);
    return t + t * w * (p0 + w2 * w2 * p1);
}

static __forceinline double atan_fast_pos_f(double ax)
{
    double base, t;

    if (ax < 0.25) {
        return atan_poly_f(ax);
    } else if (ax < 0.6875) {
        base = C_ATAN_HALF_HI;
        t = (2.0 * ax - 1.0) / (2.0 + ax);
    } else if (ax < 1.5) {
        base = C_PIO4_HI;
        t = (ax - 1.0) / (ax + 1.0);
    } else if (ax < 4.0) {
        base = C_ATAN_TWO_HI;
        t = (ax - 2.0) / (1.0 + 2.0 * ax);
    } else {
        base = C_PIO2_HI;
        t = -1.0 / ax;
    }

    return base + atan_poly_f(t);
}

double __cdecl ucrt_atan(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        return x; /* Preserve -0.0 */
    }

    double ax = ucrt_fabs(x);
    if (is_inf_u64(u) || ax > 1.8014398509481984e+16) { /* >= 2^54 */
        return ucrt_copysign(C_PIO2_HI, x);
    }

    if (ax < 1.0e-10) {
        return x;
    }

    double base_hi, base_lo, t;

    if (ax < 0.25) {
        return ucrt_copysign(atan_poly(ax), x);
    } else if (ax < 0.6875) {
        base_hi = C_ATAN_HALF_HI;
        base_lo = C_ATAN_HALF_LO;
        t = (2.0 * ax - 1.0) / (2.0 + ax);
    } else if (ax < 1.5) {
        base_hi = C_PIO4_HI;
        base_lo = C_PIO4_LO;
        t = (ax - 1.0) / (ax + 1.0);
    } else if (ax < 4.0) {
        base_hi = C_ATAN_TWO_HI;
        base_lo = C_ATAN_TWO_LO;
        t = (ax - 2.0) / (1.0 + 2.0 * ax);
    } else {
        base_hi = C_PIO2_HI;
        base_lo = C_PIO2_LO;
        t = -1.0 / ax;
    }

    double res = base_hi + (base_lo + atan_poly(t));
    return ucrt_copysign(res, x);
}

float __cdecl ucrt_atanf(float x)
{
    uint32_t u = f2u(x);
    uint32_t abs_u = u & 0x7FFFFFFFu;

    if (is_nan_u32(u)) {
        return x;
    }

    if (abs_u < 0x39000000u) {
        return x;
    }

    if (abs_u >= 0x4C000000u) { /* >= 2^25 or Inf */
        return ucrt_copysignf((float)C_PIO2_HI, x);
    }

    double ax = (double)u2f(abs_u);
    return ucrt_copysignf((float)atan_fast_pos_f(ax), x);
}

double __cdecl ucrt_atan2(double y, double x)
{
    uint64_t uy = d2u(y), ux = d2u(x);
    if (is_nan_u64(uy) || is_nan_u64(ux)) {
        return x + y;
    }

    int x_neg = (int)(ux >> 63);
    int y_inf = is_inf_u64(uy);
    int x_inf = is_inf_u64(ux);

    if (y == 0.0) {
        return x_neg ? ucrt_copysign(C_PI_HI, y) : y;
    }

    if (x == 0.0) {
        return ucrt_copysign(C_PIO2_HI, y);
    }

    if (y_inf && x_inf) {
        return ucrt_copysign(x_neg ? (3.0 * C_PIO4_HI) : C_PIO4_HI, y);
    }

    if (y_inf) {
        return ucrt_copysign(C_PIO2_HI, y);
    }

    if (x_inf) {
        return x_neg ? ucrt_copysign(C_PI_HI, y) : ucrt_copysign(0.0, y);
    }

    double ax = ucrt_fabs(x);
    double ay = ucrt_fabs(y);

    /* Rescale if both exponents are extreme to prevent intermediate overflow/underflow */
    int ex, ey;
    unpack_norm(ax, &ex);
    unpack_norm(ay, &ey);
    int ediff = ey - ex;

    double res;

    if (ediff > 60) {
        res = C_PIO2_HI;
    } else if (ediff < -60) {
        if (x_neg) {
            res = C_PI_HI;
        } else {
            /* ay / ax may underflow cleanly */
            res = ucrt_scalbn(ay, -ex) / ucrt_scalbn(ax, -ex);
        }
    } else {
        if (ex > 900 || ex < -900) {
            ax = ucrt_scalbn(ax, -ex);
            ay = ucrt_scalbn(ay, -ex);
        }

        if (ay > ax) {
            double r = ucrt_atan(ax / ay);
            res = x_neg ? (C_PIO2_HI + (C_PIO2_LO + r)) : (C_PIO2_HI - (r - C_PIO2_LO));
        } else {
            double r = ucrt_atan(ay / ax);
            res = x_neg ? (C_PI_HI - (r - C_PI_LO)) : r;
        }
    }

    return ucrt_copysign(res, y);
}

float __cdecl ucrt_atan2f(float y, float x)
{
    uint32_t uy = f2u(y), ux = f2u(x);
    if (is_nan_u32(uy) || is_nan_u32(ux)) {
        return x + y;
    }

    if ((uy & 0x7FFFFFFFu) < 0x7F800000u && (ux & 0x7FFFFFFFu) < 0x7F800000u && y != 0.0f &&
        x != 0.0f) {
        double ay = (double)u2f(uy & 0x7FFFFFFFu);
        double ax = (double)u2f(ux & 0x7FFFFFFFu);
        double res;

        if (ay > ax) {
            double r = atan_fast_pos_f(ax / ay);
            res = (ux >> 31) ? (C_PIO2_HI + r) : (C_PIO2_HI - r);
        } else {
            double r = atan_fast_pos_f(ay / ax);
            res = (ux >> 31) ? (C_PI_HI - r) : r;
        }

        return ucrt_copysignf((float)res, y);
    }

    return (float)ucrt_atan2((double)y, (double)x);
}

double __cdecl ucrt_asin(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        return x; /* Preserve -0.0 */
    }

    double ax = ucrt_fabs(x);
    if (ax > 1.0) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (ax == 1.0) {
        return ucrt_copysign(C_PIO2_HI, x);
    }

    if (ax < 1.0e-10) {
        return x;
    }

    double res;

    if (ax <= 0.5) {
        dd_t x2 = dd_two_prod(ax, ax);
        dd_t omx2 = dd_add_d((dd_t){-x2.hi, -x2.lo}, 1.0);
        double s = ucrt_sqrt(omx2.hi);
        dd_t s2 = dd_two_prod(s, s);
        s += ((omx2.hi - s2.hi) + (omx2.lo - s2.lo)) / (2.0 * s);
        res = ucrt_atan(ax / s);
    } else {
        /* 1 - ax is exact by Sterbenz's lemma; use pi/2 - 2*atan(sqrt((1-ax)/(1+ax))) */
        double om = 1.0 - ax;
        dd_t op = dd_two_sum(1.0, ax);
        dd_t ratio = dd_div((dd_t){om, 0.0}, op);
        double s = ucrt_sqrt(ratio.hi);
        dd_t s2 = dd_two_prod(s, s);
        s += ((ratio.hi - s2.hi) + (ratio.lo - s2.lo)) / (2.0 * s);
        res = C_PIO2_HI - (2.0 * ucrt_atan(s) - C_PIO2_LO);
    }

    return ucrt_copysign(res, x);
}

float __cdecl ucrt_asinf(float x)
{
    uint32_t u = f2u(x);
    uint32_t abs_u = u & 0x7FFFFFFFu;

    if (is_nan_u32(u)) {
        return x;
    }

    if (abs_u < 0x39000000u) {
        return x;
    }

    if (abs_u > 0x3F800000u) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    if (abs_u == 0x3F800000u) {
        return ucrt_copysignf((float)C_PIO2_HI, x);
    }

    double ax = (double)u2f(abs_u);
    double res;

    if (ax <= 0.5) {
        res = atan_fast_pos_f(ax / ucrt_sqrt(1.0 - ax * ax));
    } else {
        res = C_PIO2_HI - 2.0 * atan_fast_pos_f(ucrt_sqrt((1.0 - ax) / (1.0 + ax)));
    }

    return ucrt_copysignf((float)res, x);
}

double __cdecl ucrt_acos(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    double ax = ucrt_fabs(x);
    if (ax > 1.0) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (x == 1.0) {
        return 0.0;
    }

    if (x == -1.0) {
        return C_PI_HI;
    }

    if (ax <= 0.5) {
        return C_PIO2_HI - (ucrt_asin(x) - C_PIO2_LO);
    }

    /* |x| > 0.5: 1 - |x| is exact */
    double om = 1.0 - ax;
    dd_t op = dd_two_sum(1.0, ax);
    dd_t ratio = dd_div((dd_t){om, 0.0}, op);
    double s = ucrt_sqrt(ratio.hi);
    dd_t s2 = dd_two_prod(s, s);
    s += ((ratio.hi - s2.hi) + (ratio.lo - s2.lo)) / (2.0 * s);
    double a = 2.0 * ucrt_atan(s);

    if (x > 0.0) {
        return a;
    }

    return C_PI_HI - (a - C_PI_LO);
}

float __cdecl ucrt_acosf(float x)
{
    uint32_t u = f2u(x);
    uint32_t abs_u = u & 0x7FFFFFFFu;

    if (is_nan_u32(u)) {
        return x;
    }

    if (abs_u > 0x3F800000u) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    if (x == 1.0f) {
        return 0.0f;
    }

    if (x == -1.0f) {
        return (float)C_PI_HI;
    }

    double ax = (double)u2f(abs_u);
    if (ax <= 0.5) {
        double a = atan_fast_pos_f(ax / ucrt_sqrt(1.0 - ax * ax));
        return (float)((u >> 31) ? (C_PIO2_HI + a) : (C_PIO2_HI - a));
    }

    double a = 2.0 * atan_fast_pos_f(ucrt_sqrt((1.0 - ax) / (1.0 + ax)));
    return (float)((u >> 31) ? (C_PI_HI - a) : a);
}

/* ================================================================ Hyperbolic Functions */

double __cdecl ucrt_sinh(double x)
{
    uint64_t u = d2u(x);
    if (!is_finite_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        return x;
    }

    double ax = ucrt_fabs(x);
    if (ax < 3.725290298461914e-09) { /* 2^-28 */
        return x;
    }

    double res;

    if (ax < 22.0) {
        double t = ucrt_expm1(ax);
        res = 0.5 * (t + t / (t + 1.0));
    } else if (ax < 709.78271289338397) {
        res = 0.5 * ucrt_exp(ax);
    } else if (ax <= 710.47586007394394) {
        double w = ucrt_exp(0.5 * ax);
        res = (0.5 * w) * w;
    } else {
        set_math_errno(U_ERANGE);
        res = mk_pos_inf();
    }

    return ucrt_copysign(res, x);
}

float __cdecl ucrt_sinhf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u) || is_inf_u32(u) || x == 0.0f) {
        return x;
    }

    float f = (float)ucrt_sinh((double)x);
    if (is_inf_u32(f2u(f)) || f == 0.0f) {
        set_math_errno(U_ERANGE);
    }

    return f;
}

double __cdecl ucrt_cosh(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (is_inf_u64(u)) {
        return mk_pos_inf();
    }

    double ax = ucrt_fabs(x);
    if (ax == 0.0) {
        return 1.0;
    }

    if (ax < 0.34657359027997264) {
        double t = ucrt_expm1(ax);
        return 1.0 + (t * t) / (2.0 * (1.0 + t));
    }

    if (ax < 22.0) {
        double t = ucrt_exp(ax);
        return 0.5 * (t + 1.0 / t);
    }

    if (ax < 709.78271289338397) {
        return 0.5 * ucrt_exp(ax);
    }

    if (ax <= 710.47586007394394) {
        double w = ucrt_exp(0.5 * ax);
        return (0.5 * w) * w;
    }

    set_math_errno(U_ERANGE);
    return mk_pos_inf();
}

float __cdecl ucrt_coshf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (is_inf_u32(u)) {
        return mk_pos_inff();
    }

    float f = (float)ucrt_cosh((double)x);
    if (is_inf_u32(f2u(f))) {
        set_math_errno(U_ERANGE);
    }

    return f;
}

double __cdecl ucrt_tanh(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        return x;
    }

    if (is_inf_u64(u)) {
        return ucrt_copysign(1.0, x);
    }

    double ax = ucrt_fabs(x);
    if (ax < 3.725290298461914e-09) {
        return x;
    }

    if (ax >= 20.0) {
        return ucrt_copysign(1.0, x);
    }

    double t = ucrt_expm1(2.0 * ax);
    return ucrt_copysign(t / (t + 2.0), x);
}

float __cdecl ucrt_tanhf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (x == 0.0f) {
        return x;
    }

    if (is_inf_u32(u)) {
        return ucrt_copysignf(1.0f, x);
    }

    return (float)ucrt_tanh((double)x);
}

double __cdecl ucrt_asinh(double x)
{
    uint64_t u = d2u(x);
    if (!is_finite_u64(u) || x == 0.0) {
        return x;
    }

    double ax = ucrt_fabs(x);
    if (ax < 3.725290298461914e-09) {
        return x;
    }

    double res;

    if (ax > 268435456.0) { /* > 2^28 */
        res = ucrt_log(ax) + C_LN2_HI;
    } else if (ax > 2.0) {
        res = ucrt_log(2.0 * ax + 1.0 / (ucrt_sqrt(ax * ax + 1.0) + ax));
    } else {
        double t = ax * ax;
        res = ucrt_log1p(ax + t / (1.0 + ucrt_sqrt(1.0 + t)));
    }

    return ucrt_copysign(res, x);
}

float __cdecl ucrt_asinhf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u) || is_inf_u32(u) || x == 0.0f) {
        return x;
    }

    return (float)ucrt_asinh((double)x);
}

double __cdecl ucrt_acosh(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x < 1.0) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (x == 1.0) {
        return 0.0;
    }

    if (is_inf_u64(u)) {
        return mk_pos_inf();
    }

    if (x > 268435456.0) { /* > 2^28 */
        return ucrt_log(x) + C_LN2_HI;
    }

    if (x > 2.0) {
        return ucrt_log(2.0 * x - 1.0 / (x + ucrt_sqrt(x * x - 1.0)));
    }

    double t = x - 1.0;
    return ucrt_log1p(t + ucrt_sqrt(2.0 * t + t * t));
}

float __cdecl ucrt_acoshf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (x < 1.0f) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    if (x == 1.0f) {
        return 0.0f;
    }

    if (is_inf_u32(u)) {
        return mk_pos_inff();
    }

    return (float)ucrt_acosh((double)x);
}

double __cdecl ucrt_atanh(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        return x;
    }

    double ax = ucrt_fabs(x);
    if (ax > 1.0) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    if (ax == 1.0) {
        set_math_errno(U_ERANGE);
        return ucrt_copysign(mk_pos_inf(), x);
    }

    if (ax < 3.725290298461914e-09) {
        return x;
    }

    double res = 0.5 * ucrt_log1p((2.0 * ax) / (1.0 - ax));
    return ucrt_copysign(res, x);
}

float __cdecl ucrt_atanhf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (x == 0.0f) {
        return x;
    }

    float ax = ucrt_fabsf(x);
    if (ax > 1.0f) {
        set_math_errno(U_EDOM);
        return mk_qnanf();
    }

    if (ax == 1.0f) {
        set_math_errno(U_ERANGE);
        return ucrt_copysignf(mk_pos_inff(), x);
    }

    return (float)ucrt_atanh((double)x);
}

/* ================================================================ Special Functions */

/* Double-double exp(x) for moderate x (|x| <= 500), ~95 bits accurate */
static dd_t exp_dd_mod(dd_t x)
{
    int k = (int)ucrt_floor(x.hi * C_LOG2E_HI + 0.5);
    dd_t ln2 = {C_LN2_HI, C_LN2_LO};
    dd_t kln2 = dd_mul_d(ln2, (double)k);
    dd_t neg_kln2 = {-kln2.hi, -kln2.lo};
    dd_t r = dd_add(x, neg_kln2);

    /* exp(r) = 1 + r + r^2/2 + ... + r^20/20! in double-double */
    dd_t sum = {1.0, 0.0};
    dd_t term = {1.0, 0.0};
    int n;
    for (n = 1; n <= 20; n++) {
        term = dd_div(dd_mul(term, r), (dd_t){(double)n, 0.0});
        sum = dd_add(sum, term);

        if (ucrt_fabs(term.hi) < 1.0e-32) {
            break;
        }
    }
    dd_t out;
    out.hi = ucrt_scalbn(sum.hi, k);
    out.lo = ucrt_scalbn(sum.lo, k);
    return out;
}

/* All-positive double-double series for erf(ax), ax in (0, 2.25]:
 * erf(x) = (2/sqrt(pi)) * x * exp(-x^2) * sum_{k=0}^{N} (2*x^2)^k / (2k+1)!!
 */
static dd_t erf_series_pos_dd(double ax)
{
    dd_t x2 = dd_two_prod(ax, ax);
    dd_t two_x2 = {2.0 * x2.hi, 2.0 * x2.lo};
    dd_t sum = {1.0, 0.0};
    dd_t term = {1.0, 0.0};
    int k;
    for (k = 1; k <= 70; k++) {
        term = dd_div(dd_mul(term, two_x2), (dd_t){(double)(2 * k + 1), 0.0});

        sum = dd_add(sum, term);
        if (term.hi < sum.hi * 1.0e-31) {
            break;
        }
    }

    dd_t neg_x2 = {-x2.hi, -x2.lo};
    dd_t e = exp_dd_mod(neg_x2);

    dd_t c = {C_TWO_OVER_SQRTPI_HI, C_TWO_OVER_SQRTPI_LO};
    dd_t p = dd_mul_d(c, ax);
    return dd_mul(dd_mul(p, e), sum);
}

/* Laplace continued fraction for erfc(ax), ax > 2.2:
 * sqrt(pi) * exp(x^2) * erfc(x) = 2*x / (2*x^2 + 1 - 1*2/(2*x^2 + 5 - 3*4/(2*x^2 + 9 - ...)))
 * Backward evaluation is unconditionally stable (< 1 ULP).
 */
static double erfc_cf_pos(double ax)
{
    if (ax >= 27.3) {
        set_math_errno(U_ERANGE);
        return 0.0;
    }

    double z = 2.0 * ax * ax;
    int N = (ax < 3.5) ? 60 : ((ax < 6.0) ? 35 : ((ax < 12.0) ? 20 : 12));
    double cf = 0.0;
    int n;
    for (n = N; n >= 1; n--) {
        double a = -(double)(2 * n - 1) * (double)(2 * n);
        double b = z + (double)(4 * n + 1);
        cf = a / (b + cf);
    }
    double f = (z + 1.0) + cf;

    /* cf_val = erfc(ax) * exp(ax^2) = (2/sqrt(pi)) * ax / f */
    dd_t c = {C_TWO_OVER_SQRTPI_HI, C_TWO_OVER_SQRTPI_LO};
    dd_t cf_val = dd_div(dd_mul_d(c, ax), (dd_t){f, 0.0});

    /* Exact double-double -ax^2 for exp(-ax^2) avoiding rounding amplification & underflow */
    dd_t x2 = dd_two_prod(ax, ax);
    dd_t neg_x2 = {-x2.hi, -x2.lo};

    if (x2.hi > 512.0) {
        dd_t e1 = exp_dd_mod((dd_t){-512.0, 0.0});
        dd_t rem = dd_add_d(neg_x2, 512.0);
        dd_t e2 = exp_dd_mod(rem);
        dd_t p = dd_mul(e2, cf_val);

        double r = e1.hi * p.hi;
        if (r == 0.0) {
            set_math_errno(U_ERANGE);
        }

        return r;
    }

    dd_t e = exp_dd_mod(neg_x2);
    return dd_mul(e, cf_val).hi;
}

double __cdecl ucrt_erf(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        return x; /* Preserve -0.0 */
    }

    if (is_inf_u64(u)) {
        return ucrt_copysign(1.0, x);
    }

    double ax = ucrt_fabs(x);
    if (ax < 1.0e-17) {
        return C_TWO_OVER_SQRTPI_HI * x;
    }

    if (ax >= 6.0) {
        return ucrt_copysign(1.0, x);
    }

    if (ax <= 2.2) {
        return ucrt_copysign(erf_series_pos_dd(ax).hi, x);
    }

    return ucrt_copysign(1.0 - erfc_cf_pos(ax), x);
}

double __cdecl ucrt_erfc(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        return 1.0;
    }

    if (is_inf_u64(u)) {
        return (u >> 63) ? 2.0 : 0.0;
    }

    if (x <= -6.0) {
        return 2.0;
    }

    double ax = ucrt_fabs(x);
    if (ax < 1.0e-17) {
        return 1.0;
    }

    if (ax <= 2.2) {
        dd_t e = erf_series_pos_dd(ax);

        if (x < 0.0) {
            return dd_add_d(e, 1.0).hi;
        }

        dd_t neg_e = {-e.hi, -e.lo};
        return dd_add_d(neg_e, 1.0).hi;
    }

    double ec = erfc_cf_pos(ax);
    return (x < 0.0) ? (2.0 - ec) : ec;
}

float __cdecl ucrt_erff(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (x == 0.0f) {
        return x;
    }

    if (is_inf_u32(u)) {
        return ucrt_copysignf(1.0f, x);
    }

    return (float)ucrt_erf((double)x);
}

float __cdecl ucrt_erfcf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (x == 0.0f) {
        return 1.0f;
    }

    if (is_inf_u32(u)) {
        return (u >> 31) ? 2.0f : 0.0f;
    }

    float f = (float)ucrt_erfc((double)x);
    if (f == 0.0f && x > 0.0f) {
        set_math_errno(U_ERANGE);
    }

    return f;
}

/* Stirling asymptotic series coefficients: B_{2k} / (2k * (2k - 1)) for k = 1..8 */
static const double g_stirling[8] = {
    +8.33333333333333287e-02, /*  1/12          */
    -2.77777777777777788e-03, /* -1/360         */
    +7.93650793650793650e-04, /*  1/1260        */
    -5.95238095238095292e-04, /* -1/1680        */
    +8.41750841750841714e-04, /*  1/1188        */
    -1.91752691752691763e-03, /* -691/360360    */
    +6.41025641025641003e-03, /*  1/156         */
    -2.95506535947712423e-02  /* -3617/122400   */
};

/* (-1)^k * (zeta(k) - 1) / k for k = 2..28 in double-double */
static const dd_t g_lgamma_zeta_dd[27] = {
    {+3.22467033424113203e-01, +1.52033617519923808e-17}, /* k=2  */
    {-6.73523010531981020e-02, +6.87667631175898986e-18}, /* k=3  */
    {+2.05808084277845464e-02, +1.46293925127756951e-18}, /* k=4  */
    {-7.38555102867398568e-03, +4.10513708917886167e-19}, /* k=5  */
    {+2.89051033074152336e-03, -7.35795016190191219e-20}, /* k=6  */
    {-1.19275391170326102e-03, +4.17478523525139989e-20}, /* k=7  */
    {+5.09669524743042450e-04, -2.78035417505701321e-20}, /* k=8  */
    {-2.23154758453579386e-04, +6.03207829935084763e-21}, /* k=9  */
    {+9.94575127818085310e-05, +2.73426113069031400e-21}, /* k=10 */
    {-4.49262367381331420e-05, +3.45778482485129540e-22}, /* k=11 */
    {+2.05072127756706911e-05, +4.86417457761961646e-22}, /* k=12 */
    {-9.43948827526839672e-06, +8.11198587997324324e-22}, /* k=13 */
    {+4.37486678990748817e-06, -3.70218511379620527e-22}, /* k=14 */
    {-2.03921575380136619e-06, -4.70891370095010992e-23}, /* k=15 */
    {+9.55141213040741935e-07, +4.79851261758896717e-23}, /* k=16 */
    {-4.49246919876456619e-07, +1.42193405780323167e-23}, /* k=17 */
    {+2.12071848055546646e-07, +1.22431936137876656e-23}, /* k=18 */
    {-1.00432248239680991e-07, -5.24672806273224813e-24}, /* k=19 */
    {+4.76981016936398040e-08, +1.67473496591981835e-24}, /* k=20 */
    {-2.27110946089431635e-08, -1.40606581281129893e-24}, /* k=21 */
    {+1.08386592148969546e-08, -5.01824214880415108e-25}, /* k=22 */
    {-5.18347504197004664e-09, -1.08913025356352309e-26}, /* k=23 */
    {+2.48367454380247848e-09, -1.58050488379329322e-25}, /* k=24 */
    {-1.19214014058609115e-09, -5.26986141899363361e-26}, /* k=25 */
    {+5.73136724167886225e-10, -2.38108665782237239e-26}, /* k=26 */
    {-2.75952288512423336e-10, +2.10725788307329902e-26}, /* k=27 */
    {+1.33047643742444888e-10, +6.61461477520823591e-27}  /* k=28 */
};

/* (-1)^k * (zeta(k) - 1) / k for k = 29..55 (double tail for 106-bit accuracy at |z| <= 0.5) */
static const double g_lgamma_zeta_tail[27] = {
    -6.42296456383809960e-11, /* k=29 */
    +3.10442477473222756e-11, /* k=30 */
    -1.50213840807541417e-11, /* k=31 */
    +7.27597448023907917e-12, /* k=32 */
    -3.52774247657591507e-12, /* k=33 */
    +1.71199179055961798e-12, /* k=34 */
    -8.31538584142028498e-13, /* k=35 */
    +4.04220052528944019e-13, /* k=36 */
    -1.96647563109661653e-13, /* k=37 */
    +9.57363038783855557e-14, /* k=38 */
    -4.66407602642837444e-14, /* k=39 */
    +2.27373696006597242e-14, /* k=40 */
    -1.10913994708345222e-14, /* k=41 */
    +5.41365915672536329e-15, /* k=42 */
    -2.64388001786099486e-15, /* k=43 */
    +1.29189590627899665e-15, /* k=44 */
    -6.31593550419844815e-16, /* k=45 */
    +3.08931626696339301e-16, /* k=46 */
    -1.51179306281081982e-16, /* k=47 */
    +7.40148685695231987e-17, /* k=48 */
    -3.62521804812065382e-17, /* k=49 */
    +1.77635684218616332e-17, /* k=50 */
    -8.70763157479179055e-18, /* k=51 */
    +4.27008855922700379e-18, /* k=52 */
    -2.09476042479446429e-18, /* k=53 */
    +1.02798428237879280e-18, /* k=54 */
    -5.04646829479295333e-19  /* k=55 */
};

/* ln(Gamma(2 + z)) for |z| <= 0.5 as full ~105-bit double-double */
static dd_t lgamma_2plusz_dd_ex(dd_t z)
{
    double zh = z.hi;
    double p_d = g_lgamma_zeta_tail[26];
    int i;
    for (i = 25; i >= 0; i--) {
        p_d = p_d * zh + g_lgamma_zeta_tail[i];
    }
    dd_t p = {p_d, 0.0};
    for (i = 26; i >= 0; i--) {
        p = dd_add(dd_mul(p, z), g_lgamma_zeta_dd[i]);
    }
    dd_t omg = {C_ONE_MINUS_GAMMA_HI, C_ONE_MINUS_GAMMA_LO};
    dd_t lin = dd_mul(omg, z);
    dd_t quad = dd_mul(dd_mul(z, z), p);
    return dd_add(lin, quad);
}

static dd_t lgamma_2plusz_dd(double z) { return lgamma_2plusz_dd_ex((dd_t){z, 0.0}); }

/* Double-double natural log of a positive double-double a */
static dd_t log_dd_of_dd(dd_t a)
{
    dd_t l = log_dd_pos(a.hi);
    return dd_add_d(l, a.lo / a.hi);
}

/* lgamma for positive finite x, returned as double-double for cancellation-free reflection/shift */
static dd_t lgamma_pos_dd(double x)
{
    if (x == 1.0 || x == 2.0) {
        return (dd_t){0.0, 0.0};
    }

    if (x > 2.556348163871691e+305) {
        set_math_errno(U_ERANGE);
        return (dd_t){mk_pos_inf(), 0.0};
    }

    if (x < 0.5) {
        /* lgamma(x) = lgamma(2 + x) - ln(1 + x) - ln(x) */
        dd_t lg2 = lgamma_2plusz_dd(x);
        dd_t l1px = log_dd_of_dd(dd_two_sum(1.0, x));
        dd_t lx = log_dd_pos(x);
        dd_t s1 = dd_add(lg2, (dd_t){-l1px.hi, -l1px.lo});
        return dd_add(s1, (dd_t){-lx.hi, -lx.lo});
    }

    if (x <= 1.5) {
        double z = x - 1.0; /* Exact */
        if (ucrt_fabs(z) < 1.0e-4) {
            double p = g_lgamma_zeta_dd[26].hi;
            int i;
            for (i = 25; i >= 0; i--) {
                p = p * z + g_lgamma_zeta_dd[i].hi;
            }
            double z_minus_l1p = z * z * (0.5 - z * (1.0 / 3.0 - z * (0.25 - z * 0.2)));
            dd_t ng = {-C_GAMMA_HI, -C_GAMMA_LO};
            dd_t lin = dd_mul_d(ng, z);
            return dd_add_d(lin, z_minus_l1p + z * z * p);
        }

        /* lgamma(1 + z) = lgamma(2 + z) - ln(x) in double-double */
        dd_t lg2 = lgamma_2plusz_dd(z);
        dd_t lx = log_dd_pos(x);
        return dd_add(lg2, (dd_t){-lx.hi, -lx.lo});
    }

    if (x <= 2.5) {
        return lgamma_2plusz_dd(x - 2.0);
    }

    /* Shift x up to >= 12.0 via exact double-double arithmetic (no x+1 rounding drift!) */
    dd_t prod = {1.0, 0.0};
    int n_shift = 0;
    while (x + (double)n_shift < 12.0) {
        dd_t xi = dd_two_sum(x, (double)n_shift);
        prod = dd_mul(prod, xi);
        n_shift++;
    }
    dd_t x_dd = dd_two_sum(x, (double)n_shift);

    /* Stirling asymptotic expansion for x_dd >= 12.0 */
    dd_t res;

    if (x_dd.hi > 1.0e+18) {
        /* Avoid (x - 0.5)*lx overflowing prematurely near 1e305 */
        double lx = ucrt_log(x_dd.hi);
        res.hi = x_dd.hi * (lx - 1.0);
        res.lo = 0.0;
    } else {
        double inv_x = 1.0 / x_dd.hi;
        double inv_x2 = inv_x * inv_x;
        double s =
            ((((((g_stirling[7] * inv_x2 + g_stirling[6]) * inv_x2 + g_stirling[5]) * inv_x2 +
                g_stirling[4]) *
                   inv_x2 +
               g_stirling[3]) *
                  inv_x2 +
              g_stirling[2]) *
                 inv_x2 +
             g_stirling[1]) *
                inv_x2 +
            g_stirling[0];
        dd_t lx_dd = log_dd_of_dd(x_dd);
        dd_t xmhalf = dd_add_d(x_dd, -0.5);
        dd_t term1 = dd_mul(lx_dd, xmhalf);
        dd_t term2 = dd_add(term1, (dd_t){-x_dd.hi, -x_dd.lo});
        dd_t c_hl = {C_HALF_LN_2PI_HI, C_HALF_LN_2PI_LO};
        res = dd_add_d(dd_add(term2, c_hl), inv_x * s);
    }

    if (n_shift > 0) {
        dd_t lprod = log_dd_of_dd(prod);
        res = dd_add(res, (dd_t){-lprod.hi, -lprod.lo});
    }

    return res;
}

double __cdecl ucrt_lgamma(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (is_inf_u64(u)) {
        return mk_pos_inf(); /* lgamma(+-Inf) = +Inf */
    }

    if (x > 0.0) {
        return lgamma_pos_dd(x).hi;
    }

    /* Non-positive integers are poles -> +Inf */
    if (x == ucrt_floor(x)) {
        set_math_errno(U_ERANGE);
        return mk_pos_inf();
    }

    /* Tiny negative x (-2^-60 < x < 0, including negative subnormals):
     * lgamma(x) = -ln(-x) + O(|x|); avoids pi*t subnormal underflow for |x| < 1e-309. */
    if (x > -8.673617379884035e-19) {
        return -log_dd_pos(-x).hi;
    }

    /* Euler reflection: lgamma(x) = ln(pi) - ln(|sin(pi*x)|) - lgamma(1 - x) */
    double t = ucrt_fabs(x - ucrt_round(x)); /* Exact, t in (0, 0.5] */
    dd_t pi_dd = {C_PI_HI, C_PI_LO};
    dd_t sp;

    if (t <= 0.25) {
        dd_t a = dd_mul_d(pi_dd, t);
        sp = kernel_sin_dd(a.hi, a.lo);
    } else {
        dd_t a = dd_mul_d(pi_dd, 0.5 - t);
        sp = kernel_cos_dd(a.hi, a.lo);
    }

    /* For -20 <= x < 0 (covers all binary64 negative zeros of lgamma), combine the
     * reflected product before taking log so ln(pi / (|sin(pi*t)| * prod)) and
     * lgamma(2 + z) are both O(0.3) in ~105-bit double-double with no cancellation loss. */
    if (x >= -20.0) {
        dd_t y = dd_two_sum(1.0, -x); /* Exact 1 - x in (1, 21] */
        if (y.hi < 1.5) {
            dd_t ratio = dd_div(dd_mul(pi_dd, y), sp);
            dd_t lg2 = lgamma_2plusz_dd_ex(dd_add_d(y, -1.0));
            return dd_add(log_dd_of_dd(ratio), (dd_t){-lg2.hi, -lg2.lo}).hi;
        }

        dd_t prod = {1.0, 0.0};
        dd_t y_cur = y;
        while (y_cur.hi > 2.5) {
            y_cur = dd_add_d(y_cur, -1.0);
            prod = dd_mul(prod, y_cur);
        }
        dd_t ratio = dd_div(pi_dd, dd_mul(sp, prod));
        dd_t lg2 = lgamma_2plusz_dd_ex(dd_add_d(y_cur, -2.0));
        return dd_add(log_dd_of_dd(ratio), (dd_t){-lg2.hi, -lg2.lo}).hi;
    }

    dd_t ln_pi = {C_LN_PI_HI, C_LN_PI_LO};
    dd_t ln_sp = log_dd_of_dd(sp);
    dd_t num = dd_add(ln_pi, (dd_t){-ln_sp.hi, -ln_sp.lo});
    /* lgamma(1 - x) = lgamma(-x) + ln(-x) for all x < 0 */
    dd_t lg1mx = dd_add(lgamma_pos_dd(-x), log_dd_pos(-x));
    return dd_add(num, (dd_t){-lg1mx.hi, -lg1mx.lo}).hi;
}

float __cdecl ucrt_lgammaf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (is_inf_u32(u)) {
        return mk_pos_inff();
    }

    float f = (float)ucrt_lgamma((double)x);
    if (is_inf_u32(f2u(f))) {
        set_math_errno(U_ERANGE);
    }

    return f;
}

double __cdecl ucrt_tgamma(double x)
{
    uint64_t u = d2u(x);
    if (is_nan_u64(u)) {
        return x;
    }

    if (x == 0.0) {
        set_math_errno(U_ERANGE);
        return ucrt_copysign(mk_pos_inf(), x);
    }

    if (is_inf_u64(u)) {
        if (u >> 63) {
            set_math_errno(U_EDOM);
            return mk_qnan();
        }

        return mk_pos_inf();
    }

    if (x > 0.0) {
        if (x > 171.624376956302725) {
            set_math_errno(U_ERANGE);
            return mk_pos_inf();
        }

        if (x <= 23.0 && x == ucrt_floor(x)) {
            int n = (int)x;
            double f = 1.0;
            for (int k = 2; k < n; k++) {
                f *= (double)k;
            }
            return f;
        }

        if (x < 1.0e-17) {
            double r = 1.0 / x;
            if (!is_finite_u64(d2u(r))) {
                set_math_errno(U_ERANGE);
            }

            return r;
        }

        dd_t lg = lgamma_pos_dd(x);
        if (lg.hi > 709.78271289338397) {
            set_math_errno(U_ERANGE);
            return mk_pos_inf();
        }

        double r = exp_dd_mod(lg).hi;
        if (!is_finite_u64(d2u(r))) {
            set_math_errno(U_ERANGE);
        }

        return r;
    }

    /* Negative x */
    double fl = ucrt_floor(x);
    if (x == fl) {
        set_math_errno(U_EDOM);
        return mk_qnan();
    }

    int neg_sign = (classify_int_double(fl) == 1) ? 1 : 0;

    if (x < -184.0) {
        set_math_errno(U_ERANGE);
        return neg_sign ? mk_neg_zero() : 0.0;
    }

    if (x > -1.0e-17) {
        double r = 1.0 / x;
        if (!is_finite_u64(d2u(r))) {
            set_math_errno(U_ERANGE);
        }

        return r;
    }

    double t = ucrt_fabs(x - ucrt_round(x));
    dd_t sp;

    if (t <= 0.25) {
        dd_t pi_dd = {C_PI_HI, C_PI_LO};
        dd_t a = dd_mul_d(pi_dd, t);
        sp = kernel_sin_dd(a.hi, a.lo);
    } else {
        dd_t pi_dd = {C_PI_HI, C_PI_LO};
        dd_t a = dd_mul_d(pi_dd, 0.5 - t);
        sp = kernel_cos_dd(a.hi, a.lo);
    }

    dd_t ln_pi = {C_LN_PI_HI, C_LN_PI_LO};
    dd_t ln_sp = log_dd_of_dd(sp);
    dd_t num = dd_add(ln_pi, (dd_t){-ln_sp.hi, -ln_sp.lo});
    /* lgamma(1 - x) = lgamma(-x) + ln(-x) for all x < 0, avoiding 1 - x rounding near 0 */
    dd_t lg1mx = dd_add(lgamma_pos_dd(-x), log_dd_pos(-x));

    dd_t lg_abs = dd_add(num, (dd_t){-lg1mx.hi, -lg1mx.lo});
    if (lg_abs.hi > 709.78271289338397) {
        set_math_errno(U_ERANGE);
        return neg_sign ? mk_neg_inf() : mk_pos_inf();
    }

    if (lg_abs.hi < -745.13321910194122) {
        set_math_errno(U_ERANGE);
        return neg_sign ? mk_neg_zero() : 0.0;
    }

    double mag = exp_dd_mod(lg_abs).hi;
    if (mag == 0.0 || !is_finite_u64(d2u(mag))) {
        set_math_errno(U_ERANGE);
    }

    return neg_sign ? -mag : mag;
}

float __cdecl ucrt_tgammaf(float x)
{
    uint32_t u = f2u(x);
    if (is_nan_u32(u)) {
        return x;
    }

    if (x == 0.0f) {
        set_math_errno(U_ERANGE);
        return ucrt_copysignf(mk_pos_inff(), x);
    }

    if (is_inf_u32(u)) {
        if (u >> 31) {
            set_math_errno(U_EDOM);
            return mk_qnanf();
        }

        return mk_pos_inff();
    }

    double r = ucrt_tgamma((double)x);

    float f = (float)r;
    if (!is_nan_u32(f2u(f)) && (is_inf_u32(f2u(f)) || f == 0.0f)) {
        set_math_errno(U_ERANGE);
    }

    return f;
}
