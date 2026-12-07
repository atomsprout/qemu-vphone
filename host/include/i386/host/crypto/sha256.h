/*
 * x86 specific SHA-256 acceleration (SHA-NI).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The state and the message are in Arm's order: { a, b, c, d }, { e, f, g, h },
 * each with the first word in the lowest lane.
 */

#ifndef X86_HOST_CRYPTO_SHA256_H
#define X86_HOST_CRYPTO_SHA256_H

#include "host/cpuinfo.h"
#include <immintrin.h>

#define HAVE_SHA256_ACCEL  likely(cpuinfo & CPUINFO_SHA)
#define ATTR_SHA256_ACCEL  __attribute__((target("sha,sse4.1")))

/* Four rounds. Returns the new { a, b, c, d }, or the new { e, f, g, h } for @want_efgh. */
static inline __m128i ATTR_SHA256_ACCEL
sha256_rounds_accel(__m128i abcd, __m128i efgh, __m128i wk, bool want_efgh)
{
    __m128i badc = _mm_shuffle_epi32(abcd, 0xb1);
    __m128i fehg = _mm_shuffle_epi32(efgh, 0xb1);
    __m128i abef = _mm_unpacklo_epi64(fehg, badc);
    __m128i cdgh = _mm_unpackhi_epi64(fehg, badc);
    __m128i two = _mm_sha256rnds2_epu32(cdgh, abef, wk);
    __m128i four = _mm_sha256rnds2_epu32(abef, two, _mm_unpackhi_epi64(wk, wk));
    __m128i r = want_efgh ? _mm_unpacklo_epi64(four, two)
                          : _mm_unpackhi_epi64(four, two);

    return _mm_shuffle_epi32(r, 0xb1);
}

static inline void ATTR_SHA256_ACCEL
sha256h_accel(void *d, const void *n, const void *m)
{
    _mm_storeu_si128(d, sha256_rounds_accel(_mm_loadu_si128(d), _mm_loadu_si128(n),
                                            _mm_loadu_si128(m), false));
}

static inline void ATTR_SHA256_ACCEL
sha256h2_accel(void *d, const void *n, const void *m)
{
    _mm_storeu_si128(d, sha256_rounds_accel(_mm_loadu_si128(n), _mm_loadu_si128(d),
                                            _mm_loadu_si128(m), true));
}

static inline void ATTR_SHA256_ACCEL
sha256su0_accel(void *d, const void *m)
{
    _mm_storeu_si128(d, _mm_sha256msg1_epu32(_mm_loadu_si128(d), _mm_loadu_si128(m)));
}

static inline void ATTR_SHA256_ACCEL
sha256su1_accel(void *d, const void *n, const void *m)
{
    __m128i w12 = _mm_loadu_si128(m);
    __m128i w9 = _mm_alignr_epi8(w12, _mm_loadu_si128(n), 4);

    _mm_storeu_si128(d, _mm_sha256msg2_epu32(_mm_add_epi32(_mm_loadu_si128(d), w9), w12));
}

#endif /* X86_HOST_CRYPTO_SHA256_H */
