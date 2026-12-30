/* crt32_helpers.c -- 32-bit x86 MSVC /nodefaultlib compiler helper routines.
 *
 * When compiling 32-bit x86 code with /Zl and linking /nodefaultlib, MSVC
 * emits calls to these runtime helpers for 64-bit integer arithmetic/shifts,
 * x87 float-to-int truncation, and large stack-frame probing.
 */
#ifdef _M_IX86

#include <stdint.h>

#pragma warning(disable : 4100)

/* Pure 32-bit unsigned 64/64 division and remainder (no 64-bit div/shift ops). */
static void __cdecl udivmod64_parts(uint32_t n_lo, uint32_t n_hi, uint32_t d_lo, uint32_t d_hi,
                                    uint32_t *q_lo_out, uint32_t *q_hi_out, uint32_t *r_lo_out,
                                    uint32_t *r_hi_out)
{
    if (d_hi == 0 && d_lo == 0) {
        /* Trigger hardware #DE just like native div by zero */
        volatile uint32_t z = 0;
        *q_lo_out = n_lo / z;
        *q_hi_out = 0;
        *r_lo_out = 0;
        *r_hi_out = 0;
        return;
    }

    uint32_t q_lo = 0, q_hi = 0;
    uint32_t r_lo = 0, r_hi = 0;

    for (int i = 63; i >= 0; i--) {
        /* r = (r << 1) | bit_i(n) */
        uint32_t bit = (i >= 32) ? ((n_hi >> (i - 32)) & 1u) : ((n_lo >> i) & 1u);
        r_hi = (r_hi << 1) | (r_lo >> 31);
        r_lo = (r_lo << 1) | bit;

        /* if (r >= d) { r -= d; set bit_i(q); } */
        if (r_hi > d_hi || (r_hi == d_hi && r_lo >= d_lo)) {
            uint32_t borrow = (r_lo < d_lo) ? 1u : 0u;
            r_lo -= d_lo;
            r_hi -= d_hi + borrow;

            if (i >= 32) {
                q_hi |= (1u << (i - 32));
            } else {
                q_lo |= (1u << i);
            }
        }
    }

    *q_lo_out = q_lo;
    *q_hi_out = q_hi;
    *r_lo_out = r_lo;
    *r_hi_out = r_hi;
}

static void __cdecl neg64(uint32_t *lo, uint32_t *hi)
{
    uint32_t l = ~(*lo) + 1u;
    uint32_t h = ~(*hi) + (l == 0 ? 1u : 0u);
    *lo = l;
    *hi = h;
}

static void __cdecl sdivmod64_parts(uint32_t n_lo, uint32_t n_hi, uint32_t d_lo, uint32_t d_hi,
                                    uint32_t *q_lo_out, uint32_t *q_hi_out, uint32_t *r_lo_out,
                                    uint32_t *r_hi_out)
{
    int n_neg = (n_hi & 0x80000000u) != 0;
    int d_neg = (d_hi & 0x80000000u) != 0;

    if (n_neg) {
        neg64(&n_lo, &n_hi);
    }

    if (d_neg) {
        neg64(&d_lo, &d_hi);
    }

    udivmod64_parts(n_lo, n_hi, d_lo, d_hi, q_lo_out, q_hi_out, r_lo_out, r_hi_out);

    if (n_neg ^ d_neg) {
        neg64(q_lo_out, q_hi_out);
    }

    if (n_neg) {
        neg64(r_lo_out, r_hi_out);
    }
}

/* 64-bit multiply: callee pops 16 bytes (MSVC x86 _allmul ABI). */
__declspec(naked) void __cdecl _allmul(void)
{
    __asm {
        mov  eax, [esp + 8]     ; a_hi
        mov  ecx, [esp + 16]    ; b_hi
        or   ecx, eax
        mov  ecx, [esp + 12]    ; b_lo
        jnz  mul_full
        mov  eax, [esp + 4]     ; a_lo
        mul  ecx
        ret  16
    mul_full:
        push ebx
        mul  ecx                ; eax = a_hi * b_lo (low 32)
        mov  ebx, eax
        mov  eax, [esp + 8]     ; a_lo
        mul  dword ptr [esp + 20] ; eax = a_lo * b_hi (low 32)
        add  ebx, eax
        mov  eax, [esp + 8]     ; a_lo
        mul  ecx                ; edx:eax = a_lo * b_lo
        add  edx, ebx
        pop  ebx
        ret  16
    }
}

__declspec(naked) void __cdecl _aulldiv(void)
{
    __asm {
        sub  esp, 16            ; [esp+0]=q_lo, [esp+4]=q_hi, [esp+8]=r_lo, [esp+12]=r_hi
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        push dword ptr [esp + 48] ; d_hi
        push dword ptr [esp + 48] ; d_lo
        push dword ptr [esp + 48] ; n_hi
        push dword ptr [esp + 48] ; n_lo
        call udivmod64_parts
        add  esp, 32
        mov  eax, [esp + 0]
        mov  edx, [esp + 4]
        add  esp, 16
        ret  16
    }
}

__declspec(naked) void __cdecl _aullrem(void)
{
    __asm {
        sub  esp, 16
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        push dword ptr [esp + 48] ; d_hi
        push dword ptr [esp + 48] ; d_lo
        push dword ptr [esp + 48] ; n_hi
        push dword ptr [esp + 48] ; n_lo
        call udivmod64_parts
        add  esp, 32
        mov  eax, [esp + 8]
        mov  edx, [esp + 12]
        add  esp, 16
        ret  16
    }
}

__declspec(naked) void __cdecl _alldiv(void)
{
    __asm {
        sub  esp, 16
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        push dword ptr [esp + 48] ; d_hi
        push dword ptr [esp + 48] ; d_lo
        push dword ptr [esp + 48] ; n_hi
        push dword ptr [esp + 48] ; n_lo
        call sdivmod64_parts
        add  esp, 32
        mov  eax, [esp + 0]
        mov  edx, [esp + 4]
        add  esp, 16
        ret  16
    }
}

__declspec(naked) void __cdecl _allrem(void)
{
    __asm {
        sub  esp, 16
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        push dword ptr [esp + 48] ; d_hi
        push dword ptr [esp + 48] ; d_lo
        push dword ptr [esp + 48] ; n_hi
        push dword ptr [esp + 48] ; n_lo
        call sdivmod64_parts
        add  esp, 32
        mov  eax, [esp + 8]
        mov  edx, [esp + 12]
        add  esp, 16
        ret  16
    }
}

__declspec(naked) void __cdecl _aulldvrm(void)
{
    /* Returns quotient in EDX:EAX and remainder in EBX:ECX (MSVC x86 ABI). */
    __asm {
        sub  esp, 16
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        push dword ptr [esp + 48] ; d_hi
        push dword ptr [esp + 48] ; d_lo
        push dword ptr [esp + 48] ; n_hi
        push dword ptr [esp + 48] ; n_lo
        call udivmod64_parts
        add  esp, 32
        mov  eax, [esp + 0]
        mov  edx, [esp + 4]
        mov  ecx, [esp + 8]
        mov  ebx, [esp + 12]
        add  esp, 16
        ret  16
    }
}

__declspec(naked) void __cdecl _alldvrm(void)
{
    /* Returns quotient in EDX:EAX and remainder in EBX:ECX (MSVC x86 ABI). */
    __asm {
        sub  esp, 16
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        lea  eax, [esp + 12]
        push eax
        push dword ptr [esp + 48] ; d_hi
        push dword ptr [esp + 48] ; d_lo
        push dword ptr [esp + 48] ; n_hi
        push dword ptr [esp + 48] ; n_lo
        call sdivmod64_parts
        add  esp, 32
        mov  eax, [esp + 0]
        mov  edx, [esp + 4]
        mov  ecx, [esp + 8]
        mov  ebx, [esp + 12]
        add  esp, 16
        ret  16
    }
}

/* 64-bit shifts: value in EDX:EAX, count in CL -> EDX:EAX */
__declspec(naked) void __cdecl _allshl(void)
{
    __asm {
        cmp  cl, 64
        jae  shl_zero
        cmp  cl, 32
        jae  shl_big
        shld edx, eax, cl
        shl  eax, cl
        ret
    shl_big:
        mov  edx, eax
        xor  eax, eax
        and  cl, 31
        shl  edx, cl
        ret
    shl_zero:
        xor  eax, eax
        xor  edx, edx
        ret
    }
}

__declspec(naked) void __cdecl _aullshr(void)
{
    __asm {
        cmp  cl, 64
        jae  ushr_zero
        cmp  cl, 32
        jae  ushr_big
        shrd eax, edx, cl
        shr  edx, cl
        ret
    ushr_big:
        mov  eax, edx
        xor  edx, edx
        and  cl, 31
        shr  eax, cl
        ret
    ushr_zero:
        xor  eax, eax
        xor  edx, edx
        ret
    }
}

__declspec(naked) void __cdecl _allshr(void)
{
    __asm {
        cmp  cl, 64
        jae  sshr_sign
        cmp  cl, 32
        jae  sshr_big
        shrd eax, edx, cl
        sar  edx, cl
        ret
    sshr_big:
        mov  eax, edx
        sar  edx, 31
        and  cl, 31
        sar  eax, cl
        ret
    sshr_sign:
        sar  edx, 31
        mov  eax, edx
        ret
    }
}

/* x87 ST(0) -> signed 64-bit integer in EDX:EAX (truncate toward zero). */
__declspec(naked) void __cdecl _ftol2(void)
{
    __asm {
        sub  esp, 16
        fnstcw word ptr [esp + 8]
        mov  ax, word ptr [esp + 8]
        or   ax, 0C00h
        mov  word ptr [esp + 12], ax
        fldcw word ptr [esp + 12]
        fistp qword ptr [esp]
        fldcw word ptr [esp + 8]
        mov  eax, [esp]
        mov  edx, [esp + 4]
        add  esp, 16
        ret
    }
}

__declspec(naked) void __cdecl _ftol2_sse(void)
{
    __asm {
        jmp _ftol2
    }
}

static const double g_two64 = 18446744073709551616.0;
static const double g_two63 = 9223372036854775808.0;

/* MSVC x86 SSE2 int64 (EDX:ECX) -> double (XMM0) */
__declspec(naked) void __cdecl _ltod3(void)
{
    __asm {
        push edx
        push ecx
        fild qword ptr [esp]
        fstp qword ptr [esp]
        movsd xmm0, qword ptr [esp]
        add  esp, 8
        ret
    }
}

/* MSVC x86 SSE2 uint64 (EDX:ECX) -> double (XMM0).
   x87 80-bit precision holds all 64 bits exactly before fstp rounds once to double. */
__declspec(naked) void __cdecl _ultod3(void)
{
    __asm {
        push edx
        push ecx
        fild qword ptr [esp]
        test edx, edx
        jns  ultod_pos
        fadd qword ptr [g_two64]
    ultod_pos:
        fstp qword ptr [esp]
        movsd xmm0, qword ptr [esp]
        add  esp, 8
        ret
    }
}

/* MSVC x86 SSE2 double (XMM0) -> int64 (EDX:EAX) */
__declspec(naked) void __cdecl _dtol3(void)
{
    __asm {
        sub  esp, 8
        movsd qword ptr [esp], xmm0
        fld  qword ptr [esp]
        add  esp, 8
        jmp  _ftol2
    }
}

/* MSVC x86 SSE2 float (XMM0) -> int64 (EDX:EAX) */
__declspec(naked) void __cdecl _ftol3(void)
{
    __asm {
        sub  esp, 4
        movss dword ptr [esp], xmm0
        fld  dword ptr [esp]
        add  esp, 4
        jmp  _ftol2
    }
}

/* MSVC x86 SSE2 double (XMM0) -> uint64 (EDX:EAX) */
__declspec(naked) void __cdecl _dtoul3(void)
{
    __asm {
        sub  esp, 8
        movsd qword ptr [esp], xmm0
        fld  qword ptr [esp]
        add  esp, 8
        fcomp qword ptr [g_two63]
        fnstsw ax
        test ah, 41h
        jnz  dtoul_small
        sub  esp, 8
        movsd qword ptr [esp], xmm0
        fld  qword ptr [esp]
        fsub qword ptr [g_two63]
        add  esp, 8
        call _ftol2
        xor  edx, 80000000h
        ret
    dtoul_small:
        jmp  _dtol3
    }
}

/* MSVC x86 SSE2 float (XMM0) -> uint64 (EDX:EAX) */
__declspec(naked) void __cdecl _ftoul3(void)
{
    __asm {
        cvtss2sd xmm0, xmm0
        jmp  _dtoul3
    }
}

__declspec(naked) void __cdecl _dtoui3(void)
{
    __asm {
        jmp  _dtol3
    }
}

__declspec(naked) void __cdecl _ftoui3(void)
{
    __asm {
        jmp  _ftol3
    }
}

__declspec(naked) void __cdecl _libm_sse2_sqrt_precise(void)
{
    __asm {
        sqrtsd xmm0, xmm0
        ret
    }
}

/* Stack probe: EAX = frame size in bytes; probes every 4 KB page and
   returns with ESP decremented by EAX, preserving all registers except EAX. */
__declspec(naked) void __cdecl _chkstk(void)
{
    __asm {
        push ecx
        lea  ecx, [esp + 8]
        sub  ecx, eax
        sbb  eax, eax
        not  eax
        and  ecx, eax
        mov  eax, esp
        and  eax, 0FFFFF000h
    chk_loop:
        cmp  ecx, eax
        jb   chk_probe
        mov  eax, ecx
        pop  ecx
        xchg esp, eax
        mov  eax, [eax]
        jmp  eax
    chk_probe:
        sub  eax, 4096
        test dword ptr [eax], eax
        jmp  chk_loop
    }
}

__declspec(naked) void __cdecl _alloca_probe(void)
{
    __asm {
        jmp _chkstk
    }
}

__declspec(naked) void __cdecl _alloca_probe_16(void)
{
    __asm {
        push ecx
        lea  ecx, [esp + 8]
        sub  ecx, eax
        and  ecx, 15
        add  eax, ecx
        sbb  ecx, ecx
        or   eax, ecx
        pop  ecx
        jmp  _chkstk
    }
}

#endif /* _M_IX86 */
