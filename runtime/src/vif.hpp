#pragma once

#include <cstdint>

namespace ps2::state {
class Stream;
}
namespace ps2::gs {
struct TripTicket;
}

namespace ps2::vif {

void state(ps2::state::Stream &s);

void reset();
void reset_vu_side();

// PS2_VU_PIPE=1: the vector-unit side is two threads. The first reads VIF1's stream and unpacks; it writes nothing the vector
// programs can see. Every effect goes, in order, to the second (gs::queue::exec), which applies it with pipe_exec. Nothing runs
// early, so the second thread sees vector memory exactly as the single thread did. Set before the threads start.
inline bool g_pipe = false;
void pipe_idle();  // parsing thread: the flush VIF1 owes when it goes idle (gif::vif1_idle), ahead of the message that says so
void pipe_exec(std::uint32_t type, std::uint32_t arg0, std::uint32_t arg1, const std::uint8_t *data, std::uint32_t bytes);
// The ITOP VU0 sees (XITOP): the one VIF0 latched at its last MSCAL. VU0 has its own, apart from VU1's TOP and ITOP.
std::uint32_t itop(int unit);
void stats();
// VIF1 as VU1's thread sees it, for the report of a packet that does not end (vu_micro.cpp).
void describe_vu1();
void transfer(int unit, const std::uint8_t *data, std::uint32_t qwc);
void transfer_words(int unit, const std::uint32_t *words, std::uint32_t count);
// The depth round trip (gs.cpp): a VIF1 DMA (REF tag) whose qwc quadwords at `data` in main memory are exactly a
// depth download's bytes, still missing there. When VIF1 waits in a DIRECT for exactly these quadwords, they go to the GIF as the
// ticket, without being copied (a copy would touch them and wait for the drawing thread), and it returns true; otherwise false, and
// the DMA copies them as always.
bool transfer_trip(int unit, const std::uint8_t *data, std::uint32_t qwc, const gs::TripTicket &ticket);
bool stalled(int unit);
std::uint32_t read(int unit, std::uint32_t reg);
void write(int unit, std::uint32_t reg, std::uint32_t value);
void flush(int unit);

}
