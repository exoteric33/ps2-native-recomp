// The few things of PCSX2 that its SPU2 core (pcsx2/) asks for, as small stand-ins, so that core compiles on its own as the reference
// of this test. Only what the core really uses; the IOP's DMA registers, its clock and its interrupt line are plain variables here.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using s8 = std::int8_t;
using u8 = std::uint8_t;
using s16 = std::int16_t;
using u16 = std::uint16_t;
using s32 = std::int32_t;
using u32 = std::uint32_t;
using s64 = std::int64_t;
using u64 = std::uint64_t;
using uint = unsigned int;

#undef __forceinline
#define __forceinline
#define __fi
#define pxAssume(x) ((void)0)
#define jNO_DEFAULT \
    default:        \
        break
static constexpr bool IsDevBuild = false;

#define MULTI_ISA_COMPILE_ONCE 1
#define MULTI_ISA_UNSHARED_START namespace isa_native {
#define MULTI_ISA_UNSHARED_END }
#define MULTI_ISA_DEF(...) namespace isa_native { __VA_ARGS__ }
#define MULTI_ISA_SELECT(fn) (isa_native::fn)

struct RefConsole {
    template <typename... A> void WriteLn(A...) {}
    template <typename... A> void Warning(A...) {}
};
static RefConsole Console, DevCon;

struct RefIopRegs {
    u64 cycle = 0;
};
struct RefIopCounter {
    u64 startCycle = 0;
    u32 deltaCycles = 0xFFFFFFFFu;
};
extern RefIopRegs psxRegs;
extern RefIopCounter psxCounters[8];
extern u32 psxNextDeltaCounter;
extern u64 psxNextStartCounter;
extern u32 HW_DMA4_MADR, HW_DMA4_TADR, HW_DMA7_MADR, HW_DMA7_TADR;
extern u64 lClocks;
void *iopPhysMem(u32 address);
void spu2Irq();
void spu2DMA4Irq();
void spu2DMA7Irq();
extern void CounterUpdate(u32 DMAICounter);
extern void TimeUpdate(u64 cClocks);
extern void SPU2_FastWrite(u32 rmem, u16 value);

namespace SPU2 {
static constexpr bool MsgToConsole() { return false; }
static constexpr bool MsgKeyOnOff() { return false; }
static constexpr bool MsgVoiceOff() { return false; }
static constexpr bool MsgDMA() { return false; }
static constexpr bool MsgAutoDMA() { return false; }
static constexpr bool MsgCache() { return false; }
static constexpr bool DMALog() { return false; }
static constexpr bool IsRunningPSXMode() { return false; }
inline void FileLog(const char *, ...) {}
inline void ConLog(const char *, ...) {}
}

// PCSX2's 128-bit vector class, only the operations of the reverb's resampler (the test takes the resampler's plain version, see ref.cpp)
struct GSVector4i {
    s16 I16[8];
    template <bool aligned> static GSVector4i load(const void *p) {
        GSVector4i v;
        std::memcpy(v.I16, p, sizeof v.I16);
        return v;
    }
    static s16 sat(s32 v) { return static_cast<s16>(std::clamp(v, -32768, 32767)); }
    GSVector4i mul16hrs(const GSVector4i &o) const {
        GSVector4i v;
        for (int i = 0; i < 8; ++i) v.I16[i] = static_cast<s16>((I16[i] * o.I16[i] + 0x4000) >> 15);
        return v;
    }
    GSVector4i adds16(const GSVector4i &o) const {
        GSVector4i v;
        for (int i = 0; i < 8; ++i) v.I16[i] = sat(I16[i] + o.I16[i]);
        return v;
    }
    GSVector4i hadds16(const GSVector4i &o) const {
        GSVector4i v;
        for (int i = 0; i < 4; ++i) {
            v.I16[i] = sat(I16[i * 2] + I16[i * 2 + 1]);
            v.I16[i + 4] = sat(o.I16[i * 2] + o.I16[i * 2 + 1]);
        }
        return v;
    }
};
