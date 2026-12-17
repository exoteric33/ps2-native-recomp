// Part of ps2-native-recomp, GPL-3.0-or-later. Stands in for the PCSX2 header of the same name: only what its graphics part uses.
#pragma once

// The few questions PCSX2 asks the cpuinfo library, answered by the compiler's own runtime.
#if defined(__x86_64__)
#include <cpuid.h>
#include <cstring>

enum { cpuinfo_vendor_unknown, cpuinfo_vendor_intel };
enum { cpuinfo_uarch_unknown, cpuinfo_uarch_haswell };
struct cpuinfo_core { int vendor; };
struct cpuinfo_uarch_info { int uarch; };

inline bool cpuinfo_initialize() { __builtin_cpu_init(); return true; }
inline bool cpuinfo_has_x86_sse4_1() { return __builtin_cpu_supports("sse4.1"); }
inline bool cpuinfo_has_x86_avx() { return __builtin_cpu_supports("avx"); }
inline bool cpuinfo_has_x86_avx2() { return __builtin_cpu_supports("avx2"); }
inline bool cpuinfo_has_x86_avx512f() { return __builtin_cpu_supports("avx512f"); }
inline bool cpuinfo_has_x86_fma3() { return __builtin_cpu_supports("fma"); }
inline bool cpuinfo_has_x86_bmi() { return __builtin_cpu_supports("bmi"); }
inline bool cpuinfo_has_x86_bmi2() { return __builtin_cpu_supports("bmi2"); }
inline unsigned cpuinfo_get_cores_count() { return 1; }
inline unsigned cpuinfo_get_uarchs_count() { return 1; }

inline const cpuinfo_core* cpuinfo_get_core(unsigned)
{
	static const cpuinfo_core core{__builtin_cpu_is("intel") ? cpuinfo_vendor_intel : cpuinfo_vendor_unknown};
	return &core;
}

inline const cpuinfo_uarch_info* cpuinfo_get_uarch(unsigned)
{
	static const cpuinfo_uarch_info info{__builtin_cpu_is("haswell") ? cpuinfo_uarch_haswell : cpuinfo_uarch_unknown};
	return &info;
}
#else
inline bool cpuinfo_initialize() { return true; }
#endif
