// The reference: PCSX2's SPU2 core (pcsx2/, unchanged) behind the test's Chip. SPU2read/SPU2write, the DMA ends and the reset follow
// pcsx2/SPU2/spu2.cpp and pcsx2/IopDma.cpp of the same version (GPL-3.0+, PCSX2 Dev Team), without the sound output.
// SPDX-License-Identifier: GPL-3.0+
#include "ref_shim.hpp"

#include "chip.hpp"

#include "SPU2/defs.h"

const StereoOut32 StereoOut32::Empty(0, 0);
RefIopRegs psxRegs;
RefIopCounter psxCounters[8];
u32 psxNextDeltaCounter = 0xFFFFFFFFu;
u64 psxNextStartCounter = 0;
u32 HW_DMA4_MADR, HW_DMA4_TADR, HW_DMA7_MADR, HW_DMA7_TADR;
u64 lClocks = 0;

#include "pcsx2/RegTable.cpp"

#include "pcsx2/ADSR.cpp"
#include "pcsx2/Dma.cpp"
#include "pcsx2/Mixer.cpp"
#include "pcsx2/ReadInput.cpp"
#include "pcsx2/Reverb.cpp"
#include "pcsx2/ReverbResample.cpp"
#include "pcsx2/spu2sys.cpp"

void spu2Output(StereoOut32 out) {
    Chip &c = reference();
    c.out.push_back(static_cast<s16>(clamp_mix(out.Left)));
    c.out.push_back(static_cast<s16>(clamp_mix(out.Right)));
}

void *iopPhysMem(u32 address) { return g_iop_memory + (address & 0x1FFFFF); }
void spu2Irq() { reference().events.push_back({Event::kIrq, psxRegs.cycle, 0}); }

namespace {
bool g_running[2];

void interrupt_dma(int core) {
    V_Core &k = Cores[core];
    if (k.DmaMode) k.Regs.STATX |= 0x80;
    k.Regs.STATX &= ~0x400;
    k.TSA = k.ActiveTSA;
    if (g_running[core]) {
        g_running[core] = false;
        reference().events.push_back({Event::kDmaEnd, psxRegs.cycle, core ? 7 : 4});
    }
}

class Reference final : public Chip {
public:
    const char *name() const override { return "PCSX2"; }
    void reset() override {
        out.clear();
        events.clear();
        spu2Mix = isa_native::spu2Mix;
        ReverbDownsample = isa_native::ReverbDownsample_reference;  // the sum of the products, then the shift
        ReverbUpsample = isa_native::ReverbUpsample_reference;
        std::memset(spu2regs, 0, sizeof spu2regs);
        std::memset(_spu2mem, 0, sizeof _spu2mem);
        std::memset(_spu2mem + 0x2800, 7, 0x10);
        std::memset(_spu2mem + 0xe870, 7, 0x10);
        for (PcmCacheEntry &e : pcm_cache_data) e.Validated = false;
        Spdif = V_SPDIF{};
        PlayMode = 0;
        for (int c = 0; c < 2; ++c) {
            std::memset(static_cast<void *>(&Cores[c]), 0, sizeof Cores[c]);
            Cores[c].Init(c);
            has_to_call_irq_dma[c] = false;
            g_running[c] = false;
        }
        // our chip makes 32 samples at a time and names the first batch after the ring position 32 (it ends at that time)
        Cycles = 31;
        ::OutPos = 32;
        psxRegs.cycle = 0;
        lClocks = 0;
        HW_DMA4_MADR = HW_DMA4_TADR = HW_DMA7_MADR = HW_DMA7_TADR = 0;
        psxCounters[6] = RefIopCounter{};
    }
    void write(std::uint32_t offset, std::uint32_t value) override {
        // PCSX2's table of write functions has the two sources of the reverb's cross reflection the wrong way round for core 1 only (spu2sys.cpp,
        // CoreParamsPair(1, R_DIFF_R_SRC) at 0x0324; core 0's entries and the table it reads from are in the chip's order).
        if (offset >= 0x724 && offset < 0x72C) offset ^= 0x724 ^ 0x728;
        TimeUpdate(psxRegs.cycle);
        SPU2_FastWrite(offset, static_cast<u16>(value));
    }
    std::uint32_t read(std::uint32_t offset) override {
        TimeUpdate(psxRegs.cycle);
        const u16 *at = regtable[offset >> 1];
        return at ? *at : spu2Ru16(offset);
    }
    void dma(int core, std::uint32_t address, std::uint32_t bytes, bool to_spu) override {
        (core ? HW_DMA7_MADR : HW_DMA4_MADR) = address;
        g_running[core] = true;
        TimeUpdate(psxRegs.cycle);
        u16 *at = static_cast<u16 *>(iopPhysMem(address));
        if (to_spu) Cores[core].DoDMAwrite(at, bytes / 2);
        else Cores[core].DoDMAread(at, bytes / 2);
    }
    void stop_dma(int core) override { g_running[core] = false; }
    std::uint32_t madr(int core) override {
        TimeUpdate(psxRegs.cycle);
        return core ? HW_DMA7_MADR : HW_DMA4_MADR;
    }
    void run_to(std::uint64_t cycle) override {
        while (psxRegs.cycle < cycle) {
            u64 next = std::min<u64>(cycle, (psxRegs.cycle / kSample + 1) * kSample);
            for (V_Core &k : Cores)
                if (k.DMAICounter > 0) next = std::min<u64>(next, std::max<u64>(psxRegs.cycle + 1, k.LastClock + k.DMAICounter));
            psxRegs.cycle = next;
            TimeUpdate(next);
        }
    }
    std::uint64_t now() const override { return psxRegs.cycle; }
    std::uint16_t *ram() override { return reinterpret_cast<std::uint16_t *>(_spu2mem); }
};
}

void spu2DMA4Irq() { interrupt_dma(0); }
void spu2DMA7Irq() { interrupt_dma(1); }

Chip &reference() {
    static Reference chip;
    return chip;
}
