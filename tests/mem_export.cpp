// PCSX2-compatible EEmem and IOPmem pointer exports (issue #133): verifies both symbols appear in the executable's
// export table, dereference to ps2::g_ram and ps2::iop::g_ram, and reflect reads and writes in both directions.
// No game needed: ninja ps2memexporttest.
#include "iop/iop.hpp"
#include "ps2/memory.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

int g_failed = 0;

void check(bool ok, const char *what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

#ifdef _WIN32
// Walk our own in-memory PE Export Directory the same way external tools (e.g. MouseInjectorDolphinDuck) locate
// EEmem inside a remote process via ReadProcessMemory.
void *find_pe_export(HMODULE mod, const char *name) {
    if (!mod || !name) return nullptr;
    const auto *base = reinterpret_cast<const std::uint8_t *>(mod);
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    const IMAGE_DATA_DIRECTORY &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dir.VirtualAddress == 0 || dir.Size == 0) return nullptr;
    const auto *exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY *>(base + dir.VirtualAddress);
    const auto *names = reinterpret_cast<const DWORD *>(base + exp->AddressOfNames);
    const auto *ordinals = reinterpret_cast<const WORD *>(base + exp->AddressOfNameOrdinals);
    const auto *funcs = reinterpret_cast<const DWORD *>(base + exp->AddressOfFunctions);
    for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
        const char *entry = reinterpret_cast<const char *>(base + names[i]);
        if (std::strcmp(entry, name) == 0) {
            const DWORD rva = funcs[ordinals[i]];
            return const_cast<std::uint8_t *>(base + rva);
        }
    }
    return nullptr;
}
#endif

void *lookup_export(const char *name) {
#ifdef _WIN32
    HMODULE self = GetModuleHandleW(nullptr);
    FARPROC proc = GetProcAddress(self, name);
    return reinterpret_cast<void *>(proc);
#else
    return dlsym(RTLD_DEFAULT, name);
#endif
}

}  // namespace

int main() {
    std::printf("PCSX2-compatible EEmem / IOPmem export table check:\n");

    void *ee_sym = lookup_export("EEmem");
    void *iop_sym = lookup_export("IOPmem");
    check(ee_sym != nullptr, "EEmem resolves from executable export table");
    check(iop_sym != nullptr, "IOPmem resolves from executable export table");

#ifdef _WIN32
    HMODULE self = GetModuleHandleW(nullptr);
    void *ee_pe = find_pe_export(self, "EEmem");
    void *iop_pe = find_pe_export(self, "IOPmem");
    check(ee_pe != nullptr && ee_pe == ee_sym, "EEmem found via PE export directory and matches GetProcAddress");
    check(iop_pe != nullptr && iop_pe == iop_sym, "IOPmem found via PE export directory and matches GetProcAddress");
#endif

    if (!ee_sym || !iop_sym) {
        std::printf("mem export: %d checks FAILED\n", g_failed);
        return 1;
    }

    // External tools read a pointer-sized base address from the exported variable (PCSX2 ABI: uptr EEmem, IOPmem).
    std::uintptr_t ee_base = 0;
    std::uintptr_t iop_base = 0;
    std::memcpy(&ee_base, ee_sym, sizeof(ee_base));
    std::memcpy(&iop_base, iop_sym, sizeof(iop_base));

    check(ee_base == reinterpret_cast<std::uintptr_t>(ps2::g_ram), "dereferenced EEmem equals &ps2::g_ram[0]");
    check(iop_base == reinterpret_cast<std::uintptr_t>(ps2::iop::g_ram), "dereferenced IOPmem equals &ps2::iop::g_ram[0]");

    // Verify bidirectional reads/writes through the exported EE base pointer (using 0x200000 like MouseInjectorDolphinDuck).
    constexpr std::uint32_t kEeOffset = 0x200000u;
    constexpr std::uint32_t kEeFromExternal = 0xCAFE1234u;
    constexpr std::uint32_t kEeFromGuest = 0xBEEF5678u;
    auto *ee_ram = reinterpret_cast<std::uint8_t *>(ee_base);
    std::memcpy(ee_ram + kEeOffset, &kEeFromExternal, sizeof(kEeFromExternal));
    check(ps2::ld32(kEeOffset) == kEeFromExternal, "write via EEmem is visible to ps2::ld32");
    ps2::st32(kEeOffset + 4u, kEeFromGuest);
    std::uint32_t ee_readback = 0;
    std::memcpy(&ee_readback, ee_ram + kEeOffset + 4u, sizeof(ee_readback));
    check(ee_readback == kEeFromGuest, "write via ps2::st32 is visible through EEmem");

    // Verify bidirectional reads/writes through the exported IOP base pointer.
    constexpr std::uint32_t kIopOffset = 0x1000u;
    constexpr std::uint32_t kIopFromExternal = 0x13572468u;
    constexpr std::uint32_t kIopFromGuest = 0x9BDF8ACEu;
    auto *iop_ram = reinterpret_cast<std::uint8_t *>(iop_base);
    std::memcpy(iop_ram + kIopOffset, &kIopFromExternal, sizeof(kIopFromExternal));
    check(ps2::iop::ram32(kIopOffset) == kIopFromExternal, "write via IOPmem is visible to ps2::iop::ram32");
    ps2::iop::set_ram32(kIopOffset + 4u, kIopFromGuest);
    std::uint32_t iop_readback = 0;
    std::memcpy(&iop_readback, iop_ram + kIopOffset + 4u, sizeof(iop_readback));
    check(iop_readback == kIopFromGuest, "write via ps2::iop::set_ram32 is visible through IOPmem");

    if (g_failed) {
        std::printf("mem export: %d checks FAILED\n", g_failed);
        return 1;
    }
    std::printf("mem export: PASS\n");
    return 0;
}
