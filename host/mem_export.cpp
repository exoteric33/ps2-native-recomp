// Export pointers to EE and IOP RAM using PCSX2's symbol names and ABI (issue #133), so external tools such as
// MouseInjectorDolphinDuck and debuggers can locate guest memory through the executable's export table without
// scanning process memory. Initialized directly to the static RAM arrays so the addresses are populated at load time.
// The arrays never move, so a tool has to look only once.
// Limits for a tool that writes: pages with code the game loaded are read-only (code_watch.cpp), and with run-ahead or rollback netplay
// nearly all pages are (snapshot_pages.cpp). Windows refuses a WriteProcessMemory there (error 998); the same write a little later may
// go through. In netplay a write on one PC makes the two games differ, and the session ends.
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
