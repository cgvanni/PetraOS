/* vcruntime_mem_avx2.c -- AVX2 256-bit memory copy & fill routines
 * for vcruntime140.dll. Compiled separately with /arch:AVX2 and dispatched only
 * after CPUID(AVX2 + OSXSAVE) + XGETBV(XCR0[2:1]==3) succeeds at runtime.
 */
#include <stddef.h>
#include <stdint.h>
#include <intrin.h>
#include <immintrin.h>

#pragma warning(disable : 4273)

/* On Haswell/Broadwell/Zen+, 32-byte aligned AVX2 stores match or beat ERMS
 * up to L2 size (~256 KB) and avoid rep movsb slowdown on unaligned/WC buffers. */
#define AVX2_ERMS_THRESHOLD 262144u

void *__cdecl vcrt_memmove_large_avx2(unsigned char *d, const unsigned char *s, size_t n)
{
    if (n <= 128) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *)(s + 0));
        __m256i v1 = _mm256_loadu_si256((const __m256i *)(s + 32));
        __m256i v2 = _mm256_loadu_si256((const __m256i *)(s + n - 64));
        __m256i v3 = _mm256_loadu_si256((const __m256i *)(s + n - 32));
        _mm256_storeu_si256((__m256i *)(d + 0), v0);
        _mm256_storeu_si256((__m256i *)(d + 32), v1);
        _mm256_storeu_si256((__m256i *)(d + n - 64), v2);
        _mm256_storeu_si256((__m256i *)(d + n - 32), v3);
        return d;
    }

    if (n <= 256) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *)(s + 0));
        __m256i v1 = _mm256_loadu_si256((const __m256i *)(s + 32));
        __m256i v2 = _mm256_loadu_si256((const __m256i *)(s + 64));
        __m256i v3 = _mm256_loadu_si256((const __m256i *)(s + 96));
        __m256i v4 = _mm256_loadu_si256((const __m256i *)(s + n - 128));
        __m256i v5 = _mm256_loadu_si256((const __m256i *)(s + n - 96));
        __m256i v6 = _mm256_loadu_si256((const __m256i *)(s + n - 64));
        __m256i v7 = _mm256_loadu_si256((const __m256i *)(s + n - 32));
        _mm256_storeu_si256((__m256i *)(d + 0), v0);
        _mm256_storeu_si256((__m256i *)(d + 32), v1);
        _mm256_storeu_si256((__m256i *)(d + 64), v2);
        _mm256_storeu_si256((__m256i *)(d + 96), v3);
        _mm256_storeu_si256((__m256i *)(d + n - 128), v4);
        _mm256_storeu_si256((__m256i *)(d + n - 96), v5);
        _mm256_storeu_si256((__m256i *)(d + n - 64), v6);
        _mm256_storeu_si256((__m256i *)(d + n - 32), v7);
        return d;
    }

    if (d == s) {
        return d;
    }

    /* Non-overlapping (99.99% of calls): zero callee-saved XMM spills, 32-byte aligned stores. */
    if (d + n <= s || d >= s + n) {
        if (n >= AVX2_ERMS_THRESHOLD) {
            __movsb(d, s, n);
            return d;
        }

        __m256i head = _mm256_loadu_si256((const __m256i *)s);
        size_t adv = 32u - ((uintptr_t)d & 31u);
        unsigned char *dp = d + adv;
        const unsigned char *sp = s + adv;
        size_t rem = n - adv;
        _mm256_storeu_si256((__m256i *)d, head);

        while (rem >= 128) {
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(sp + 0));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(sp + 32));
            __m256i v2 = _mm256_loadu_si256((const __m256i *)(sp + 64));
            __m256i v3 = _mm256_loadu_si256((const __m256i *)(sp + 96));
            _mm256_store_si256((__m256i *)(dp + 0), v0);
            _mm256_store_si256((__m256i *)(dp + 32), v1);
            _mm256_store_si256((__m256i *)(dp + 64), v2);
            _mm256_store_si256((__m256i *)(dp + 96), v3);
            sp += 128;
            dp += 128;
            rem -= 128;
        }

        if (rem >= 64) {
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(sp + 0));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(sp + 32));
            _mm256_store_si256((__m256i *)(dp + 0), v0);
            _mm256_store_si256((__m256i *)(dp + 32), v1);
            sp += 64;
            dp += 64;
            rem -= 64;
        }

        if (rem >= 32) {
            _mm256_store_si256((__m256i *)dp, _mm256_loadu_si256((const __m256i *)sp));
            rem -= 32;
        }

        if (rem > 0) {
            _mm256_storeu_si256((__m256i *)(d + n - 32),
                                _mm256_loadu_si256((const __m256i *)(s + n - 32)));
        }

        return d;
    }

    if (d < s) {
        /* Overlapping forward copy: snapshot tail 128 B before overwriting. */
        __m256i t0 = _mm256_loadu_si256((const __m256i *)(s + n - 128));
        __m256i t1 = _mm256_loadu_si256((const __m256i *)(s + n - 96));
        __m256i t2 = _mm256_loadu_si256((const __m256i *)(s + n - 64));
        __m256i t3 = _mm256_loadu_si256((const __m256i *)(s + n - 32));
        unsigned char *dp = d;
        const unsigned char *sp = s;
        size_t rem = n - 128;
        while (rem >= 128) {
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(sp + 0));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(sp + 32));
            __m256i v2 = _mm256_loadu_si256((const __m256i *)(sp + 64));
            __m256i v3 = _mm256_loadu_si256((const __m256i *)(sp + 96));
            _mm256_storeu_si256((__m256i *)(dp + 0), v0);
            _mm256_storeu_si256((__m256i *)(dp + 32), v1);
            _mm256_storeu_si256((__m256i *)(dp + 64), v2);
            _mm256_storeu_si256((__m256i *)(dp + 96), v3);
            sp += 128;
            dp += 128;
            rem -= 128;
        }
        while (rem >= 32) {
            _mm256_storeu_si256((__m256i *)dp, _mm256_loadu_si256((const __m256i *)sp));
            sp += 32;
            dp += 32;
            rem -= 32;
        }

        if (rem > 0) {
            _mm256_storeu_si256((__m256i *)dp, _mm256_loadu_si256((const __m256i *)sp));
        }

        _mm256_storeu_si256((__m256i *)(d + n - 128), t0);
        _mm256_storeu_si256((__m256i *)(d + n - 96), t1);
        _mm256_storeu_si256((__m256i *)(d + n - 64), t2);
        _mm256_storeu_si256((__m256i *)(d + n - 32), t3);
    } else {
        /* Overlapping backward copy: snapshot head 128 B before overwriting. */
        __m256i h0 = _mm256_loadu_si256((const __m256i *)(s + 0));
        __m256i h1 = _mm256_loadu_si256((const __m256i *)(s + 32));
        __m256i h2 = _mm256_loadu_si256((const __m256i *)(s + 64));
        __m256i h3 = _mm256_loadu_si256((const __m256i *)(s + 96));
        unsigned char *dp = d + n;
        const unsigned char *sp = s + n;
        size_t rem = n - 128;
        while (rem >= 128) {
            sp -= 128;
            dp -= 128;
            __m256i v3 = _mm256_loadu_si256((const __m256i *)(sp + 96));
            __m256i v2 = _mm256_loadu_si256((const __m256i *)(sp + 64));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(sp + 32));
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(sp + 0));
            _mm256_storeu_si256((__m256i *)(dp + 96), v3);
            _mm256_storeu_si256((__m256i *)(dp + 64), v2);
            _mm256_storeu_si256((__m256i *)(dp + 32), v1);
            _mm256_storeu_si256((__m256i *)(dp + 0), v0);
            rem -= 128;
        }
        while (rem >= 32) {
            sp -= 32;
            dp -= 32;
            _mm256_storeu_si256((__m256i *)dp, _mm256_loadu_si256((const __m256i *)sp));
            rem -= 32;
        }

        if (rem > 0) {
            sp -= 32;
            dp -= 32;
            _mm256_storeu_si256((__m256i *)dp, _mm256_loadu_si256((const __m256i *)sp));
        }

        _mm256_storeu_si256((__m256i *)(d + 0), h0);
        _mm256_storeu_si256((__m256i *)(d + 32), h1);
        _mm256_storeu_si256((__m256i *)(d + 64), h2);
        _mm256_storeu_si256((__m256i *)(d + 96), h3);
    }

    return d;
}

void *__cdecl vcrt_memset_large_avx2(unsigned char *d, int c, size_t n)
{
    __m256i v = _mm256_set1_epi8((char)c);

    if (n <= 128) {
        _mm256_storeu_si256((__m256i *)(d + 0), v);
        _mm256_storeu_si256((__m256i *)(d + 32), v);
        _mm256_storeu_si256((__m256i *)(d + n - 64), v);
        _mm256_storeu_si256((__m256i *)(d + n - 32), v);
        return d;
    }

    if (n <= 256) {
        _mm256_storeu_si256((__m256i *)(d + 0), v);
        _mm256_storeu_si256((__m256i *)(d + 32), v);
        _mm256_storeu_si256((__m256i *)(d + 64), v);
        _mm256_storeu_si256((__m256i *)(d + 96), v);
        _mm256_storeu_si256((__m256i *)(d + n - 128), v);
        _mm256_storeu_si256((__m256i *)(d + n - 96), v);
        _mm256_storeu_si256((__m256i *)(d + n - 64), v);
        _mm256_storeu_si256((__m256i *)(d + n - 32), v);
        return d;
    }

    if (n >= AVX2_ERMS_THRESHOLD) {
        __stosb(d, (unsigned char)c, n);
        return d;
    }

    _mm256_storeu_si256((__m256i *)d, v);
    size_t adv = 32u - ((uintptr_t)d & 31u);
    unsigned char *dp = d + adv;
    size_t rem = n - adv;
    while (rem >= 128) {
        _mm256_store_si256((__m256i *)(dp + 0), v);
        _mm256_store_si256((__m256i *)(dp + 32), v);
        _mm256_store_si256((__m256i *)(dp + 64), v);
        _mm256_store_si256((__m256i *)(dp + 96), v);
        dp += 128;
        rem -= 128;
    }

    if (rem >= 64) {
        _mm256_store_si256((__m256i *)(dp + 0), v);
        _mm256_store_si256((__m256i *)(dp + 32), v);
        dp += 64;
        rem -= 64;
    }

    if (rem >= 32) {
        _mm256_store_si256((__m256i *)dp, v);
        rem -= 32;
    }

    if (rem > 0) {
        _mm256_storeu_si256((__m256i *)(d + n - 32), v);
    }

    return d;
}
