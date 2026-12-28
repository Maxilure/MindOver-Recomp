// =============================================================================
// decomp/cpu_features.h -- does this CPU have the FMA instruction? And an
// exact fused multiply-add of floats for CPUs that don't.
// =============================================================================
// The game's code is compiled for plain x86-64 (no FMA instruction), so
// std::fma is a maths-library call there. Our bit-identical rewrites
// (skinning.cpp, matrices.cpp) build a second copy of their maths with
// target("fma") and pick it once with this check (same correctly rounded
// result either way: fma rounds once by definition).
// FMA usable = CPUID.1:ECX bit 12 (FMA) + bit 27 (the OS saves the AVX
// registers) + XCR0 says it does (bits 1-2).
// <cpuid.h> + inline asm with any clang / GCC (also clang-cl on Windows,
// where MSVC's _xgetbv intrinsic would need -mxsave); MSVC's own intrinsics
// only with MSVC itself.
//
// FmaOfFloats (findings/57 s.12): the fused multiply-add of three values
// that hold FLOATS, exact without the FMA instruction. On a CPU without FMA
// (Intel before Haswell, AMD before Piledriver) std::fma is the maths library
// computing the exact result in software, many times the cost of a multiply
// and an add. But when a and b are floats, a * b is EXACT in double (24 + 24
// significant bits fit in 53, and float's exponent range squared fits
// double's), so a * b + c rounds once, at the add: the same single rounding
// as fma. A nonzero result is a multiple of 2^-298, never one of double's
// denormals, so the flush-to-zero / denormals-are-zero modes can't tell the
// two apart either. The only possible difference is WHICH NaN comes out when
// an input is NaN (the library and the SSE add may pick different payloads):
// a NaN result takes std::fma, like before.
// Inside a target("fma") copy, a * b + c is contracted to the FMA instruction
// itself (contract(on) below): that copy keeps one fused instruction, plus a
// NaN branch that is never taken.
// =============================================================================
#pragma once

#include <cmath>

#if defined(__clang__) || defined(__GNUC__)
#include <cpuid.h>
#define DECOMP_GNU_CPUID 1
#else
#include <intrin.h>
#define DECOMP_GNU_CPUID 0
#endif

namespace decomp {

// CPUID.1:ECX bits (all of `wanted`), with the OS saving the AVX registers.
inline bool CpuHas(unsigned wanted) {
  unsigned c = 0;
#if DECOMP_GNU_CPUID
  unsigned a = 0, b = 0, d = 0;
  if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
#else
  int r[4];
  __cpuid(r, 1);
  c = unsigned(r[2]);
#endif
  wanted |= 1u << 27;  // OSXSAVE: xgetbv may be asked
  if ((c & wanted) != wanted) return false;
#if DECOMP_GNU_CPUID
  unsigned lo = 0, hi = 0;
  __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
  const unsigned long long xcr0 = (static_cast<unsigned long long>(hi) << 32) | lo;
#else
  const unsigned long long xcr0 = _xgetbv(0);
#endif
  return (xcr0 & 6) == 6;
}
inline bool CpuHasFma() { return CpuHas(1u << 12); }
// AVX without FMA: Intel 2011-2012 (Sandy / Ivy Bridge), AMD Bulldozer.
inline bool CpuHasAvx() { return CpuHas(1u << 28); }

// a, b, c MUST hold float values (callers pass double(float)): see the header.
#if defined(__clang__) || defined(__GNUC__)
__attribute__((always_inline))
#endif
inline double FmaOfFloats(double a, double b, double c) {
#if defined(__clang__)
#pragma clang fp contract(on)
#endif
  const double r = a * b + c;  // exact product, one rounding (= fma)
#if defined(__clang__) || defined(__GNUC__)
  if (__builtin_expect(r == r, 1)) return r;
#else
  if (r == r) return r;
#endif
  return std::fma(a, b, c);  // a NaN: the same NaN as before
}

}  // namespace decomp
