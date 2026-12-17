// Part of ps2-native-recomp, GPL-3.0-or-later. Stands in for the PCSX2 header of the same name: only what its graphics part uses.
#pragma once

#include "common/Threading.h"

// Our runner counts frames itself.
namespace PerformanceMetrics
{
	enum class InternalFPSMethod { None, GSPrivilegedRegister, DISPFBBlit };

	inline void Update(bool, bool, bool) {}
	// The chip's time of the pictures shown in a window goes here, not to whoever asks the device for it (wire.cpp, stats)
	inline double g_presented_gpu_ms = 0.0;
	inline void OnGPUPresent(float gpu_ms, u64, u64) { g_presented_gpu_ms += gpu_ms; }
	inline InternalFPSMethod GetInternalFPSMethod() { return InternalFPSMethod::GSPrivilegedRegister; }
	inline void SetGSSWThreadCount(u32) {}
	inline void SetGSSWThread(u32, Threading::ThreadHandle) {}
} // namespace PerformanceMetrics
