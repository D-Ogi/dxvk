#pragma once

#if defined(__GNUC__) || defined(__clang__)
#define likely(x) __builtin_expect(bool(x),1)
#define unlikely(x) __builtin_expect(bool(x),0)
#define force_inline inline __attribute__((always_inline))
#define no_inline __attribute__((noinline))
#else
#define likely(x)   (x)
#define unlikely(x) (x)
#define force_inline inline
#ifdef _MSC_VER
#define no_inline __declspec(noinline)
#else
#define no_inline
#endif
#endif
