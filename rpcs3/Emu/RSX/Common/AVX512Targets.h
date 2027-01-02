#pragma once

// Xbox's pinned Clang 20 represents the vector width separately from the AVX-512 subsets.
#if defined(RPCS3_UWP) && defined(__clang__) && __clang_major__ == 20
#define RSX_AVX512_TARGET "avx512f,avx512bw,avx512dq,avx512cd,avx512vl,evex512"
#else
#define RSX_AVX512_TARGET "avx512f,avx512bw,avx512dq,avx512cd,avx512vl"
#endif

#define RSX_AVX512_ICL_TARGET RSX_AVX512_TARGET ",avx512bitalg,avx512ifma,avx512vbmi,avx512vbmi2,avx512vnni,avx512vpopcntdq"
