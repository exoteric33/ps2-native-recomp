// Export pointers to EE and IOP RAM using PCSX2's symbol names and ABI (issue #133), so external tools such as
// MouseInjectorDolphinDuck and debuggers can locate guest memory through the executable's export table without
// scanning process memory. Initialized directly to the static RAM arrays so the addresses are populated at load time.
#include "ps2/memory.hpp"
#include "../runtime/src/iop/iop.hpp"

#include <cstdint>

#ifdef _WIN32
#define PS2_MEM_EXPORT __declspec(dllexport)
#else
#define PS2_MEM_EXPORT __attribute__((visibility("default"), used))
#endif

extern "C" {
PS2_MEM_EXPORT std::uint8_t *EEmem = ps2::g_ram;
PS2_MEM_EXPORT std::uint8_t *IOPmem = ps2::iop::g_ram;
}

#undef PS2_MEM_EXPORT
