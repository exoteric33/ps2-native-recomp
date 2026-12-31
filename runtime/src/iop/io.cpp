#include "io.hpp"
#include "kernel.hpp"

#include "ps2/disc.hpp"

#include "checkpoint.hpp"
#include "../log_fold.hpp"
#include "ps2/snapshot.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <tuple>

namespace ps2::iop::io {

namespace {

constexpr int kNoEntry = -2;
constexpr int kBadFd = -9;
constexpr int kTooMany = -24;

struct File {
    std::uint32_t sector = 0;
    std::uint32_t size = 0;
    std::uint64_t position = 0;
    std::vector<std::uint8_t> memory;
    bool in_memory = false;
};

// An open folder is a File too, in the fields older states already have: `memory` holds its entries (kDirentSize bytes each), `position` is
// the next one's number, and `sector` (the folder's own) tells it from a file of the ROM, whose sector is 0. `size` stays 0.
bool is_folder(const File &f) { return f.in_memory && f.sector != 0; }

// The mode bits of the older ioman (FIO_SO_IFDIR, FIO_SO_IFREG). FILEIO's newer packet layout turns them into the newer ones when the game's
// IOP image has a disc module that answers those (sif.cpp, fileio_mode); ioman and the older layout always get these.
std::uint32_t mode_of(bool directory) { return directory ? 0x0027u : 0x0017u; }

std::map<int, File> g_files;

// The drivers that games' modules add with AddDrv (ioman 1.4, the iomanX layout: an iop_device_t with the name at +0 and the ops table
// at +16, whose first two entries are init and deinit; 16 places, ps2sdk iomanX.c, AFL-2.0). Only AddDrv and DelDrv use it so far:
// file calls on such a device are not passed to the driver yet (open says so). Not in save states, whose layout stays: after a state is
// loaded, a DelDrv of a driver added before it fails, as it did before this table.
struct Device {
    std::string name;
    std::uint32_t address;
};
constexpr std::size_t kMaxDevices = 16;
std::vector<Device> g_devices;

std::string lower_device(std::string d) {
    for (char &ch : d) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    while (!d.empty() && std::isdigit(static_cast<unsigned char>(d.back()))) d.pop_back();
    return d;
}

std::string device_of(const std::string &path) {
    const auto colon = path.find(':');
    return lower_device(colon == std::string::npos ? "" : path.substr(0, colon));
}

// The region letter of rom0:ROMVER ("0220EC20060210": version 2.20, region E, retail, built 2006-02-10) follows the disc: the game
// ID in front of the boot file in SYSTEM.CNF's BOOT2 line says where a disc was sold (SCUS, SLUS, PBPX: America; SLES, SCES, PCPX:
// Europe; SLPS, SCPS, SLPM, PAPX: Japan; SLKA, SCKA: Korea (K); SLAJ, SCAJ: Asia (H)). A game reads it to pick its language or video mode.
// Without a disc or a name this tells nothing and the European one stays, as before.
char disc_region() {
    const auto cnf = disc::find("SYSTEM.CNF");
    if (!cnf || cnf->directory || cnf->size == 0 || cnf->size > 65536) return 'E';
    std::vector<std::uint8_t> bytes((cnf->size + disc::kSector - 1) / disc::kSector * disc::kSector);
    if (!disc::read(cnf->sector, static_cast<std::uint32_t>(bytes.size() / disc::kSector), bytes.data())) return 'E';
    std::string text(bytes.begin(), bytes.begin() + cnf->size);
    for (char &ch : text) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    const auto boot = text.find("BOOT2");
    const auto colon = boot == std::string::npos ? boot : text.find(':', boot);
    if (colon == std::string::npos) return 'E';
    auto at = colon + 1;
    while (at < text.size() && (text[at] == '\\' || text[at] == '/' || text[at] == ' ')) ++at;
    const std::string id = text.substr(at, 4);
    static const struct { const char *prefix; char region; } kRegions[] = {
        {"SCUS", 'A'}, {"SLUS", 'A'}, {"PBPX", 'A'}, {"SLES", 'E'}, {"SCES", 'E'}, {"SLED", 'E'}, {"SCED", 'E'}, {"PCPX", 'E'},
        {"SLPS", 'J'}, {"SCPS", 'J'}, {"SLPM", 'J'}, {"SCPM", 'J'}, {"PAPX", 'J'}, {"SLKA", 'K'}, {"SCKA", 'K'}, {"SLAJ", 'H'}, {"SCAJ", 'H'},
    };
    for (const auto &r : kRegions)
        if (id == r.prefix) return r.region;
    return 'E';
}

int allocate() {
    for (int fd = 3; fd < 64; ++fd)
        if (!g_files.count(fd)) return fd;
    return kTooMany;
}

}

int open(const std::string &path, std::uint32_t flags) {
    const std::string device = device_of(path);
    File f;
    if (device == "cdrom") {
        const auto entry = disc::find(path);
        if (!entry || entry->directory) return kNoEntry;
        f.sector = entry->sector;
        f.size = entry->size;
    } else if (device == "rom") {
        std::string name = path.substr(path.find(':') + 1);
        if (name == "ROMVER") {
            std::string text = "0220EC20060210\n";
            text[4] = disc_region();
            f.memory.assign(text.begin(), text.end());
        } else if (name == "OSDSYS" || name.rfind("rom0:", 0) == 0) {
            return kNoEntry;
        } else {
            return kNoEntry;
        }
        f.in_memory = true;
        f.size = static_cast<std::uint32_t>(f.memory.size());
    } else {
        const bool driver = std::any_of(g_devices.begin(), g_devices.end(), [&](const Device &d) { return lower_device(d.name) == device; });
        std::fprintf(stderr, "[io] open %s (flags 0x%X) on unsupported device%s\n", path.c_str(), flags,
                     driver ? " (a game driver added it with AddDrv; its file calls are not passed to it yet)" : "");
        return kNoEntry;
    }
    const int fd = allocate();
    if (fd < 0) return fd;
    g_files[fd] = std::move(f);
    if (kernel::g_trace_hle) std::fprintf(stderr, "[io] open %s -> %d\n", path.c_str(), fd);
    return fd;
}

int close(int fd) { return g_files.erase(fd) ? 0 : kBadFd; }

int read(int fd, std::uint8_t *out, std::uint32_t size) {
    auto it = g_files.find(fd);
    if (it == g_files.end() || is_folder(it->second)) return kBadFd;
    File &f = it->second;
    if (f.position >= f.size) return 0;
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::uint64_t>(size, f.size - f.position));
    if (f.in_memory) {
        std::memcpy(out, f.memory.data() + f.position, n);
    } else {
        const std::uint64_t start = f.position, end = f.position + n;
        const std::uint32_t first = static_cast<std::uint32_t>(start / disc::kSector);
        const std::uint32_t last = static_cast<std::uint32_t>((end + disc::kSector - 1) / disc::kSector);
        std::vector<std::uint8_t> buffer(static_cast<std::size_t>(last - first) * disc::kSector);
        disc::read(f.sector + first, last - first, buffer.data());
        std::memcpy(out, buffer.data() + (start - static_cast<std::uint64_t>(first) * disc::kSector), n);
    }
    f.position += n;
    return static_cast<int>(n);
}

int write(int fd, const std::uint8_t *, std::uint32_t size) {
    if (fd == 1 || fd == 2) return static_cast<int>(size);
    return g_files.count(fd) ? static_cast<int>(size) : kBadFd;
}

std::int64_t seek(int fd, std::int64_t offset, int whence) {
    auto it = g_files.find(fd);
    if (it == g_files.end() || is_folder(it->second)) return kBadFd;
    File &f = it->second;
    std::int64_t base = whence == 1 ? static_cast<std::int64_t>(f.position) : whence == 2 ? f.size : 0;
    const std::int64_t target = std::clamp<std::int64_t>(base + offset, 0, f.size);
    f.position = static_cast<std::uint64_t>(target);
    return target;
}

bool stat(const std::string &path, std::uint32_t &mode, std::uint32_t &size) {
    if (device_of(path) != "cdrom") return false;
    const auto entry = disc::find(path);
    if (!entry) return false;
    mode = mode_of(entry->directory);
    size = entry->size;
    return true;
}

// As cdvdman's cdrom_dopen, cdrom_dread and cdrom_close do it (ps2sdk cdvdman.c, AFL-2.0; which names it takes and what it lists: disc.cpp,
// list_folder). A folder takes one of the 16 handles the disc's open files use too (none left: -24), a third drive or a folder that is not
// there is -2. Behind the last entry dread returns 0 and an entry with an empty name, size 0 and the mode of a file.
int dopen(const char *who, const std::string &path) {
    constexpr int kUnsupported = -1;
    constexpr std::ptrdiff_t kDiscHandles = 16;
    int result = kUnsupported;
    std::size_t count = 0;
    if (is_disc_device(path)) {
        const auto colon = path.find(':');
        auto digit = colon;
        while (digit > 0 && std::isdigit(static_cast<unsigned char>(path[digit - 1]))) --digit;
        const std::string unit = path.substr(digit, colon - digit);
        const auto handles = std::count_if(g_files.begin(), g_files.end(), [](const auto &f) { return !f.second.in_memory || is_folder(f.second); });
        if (handles >= kDiscHandles) {
            result = kTooMany;
        } else if (const auto folder = unit.size() > 1 ? std::nullopt : disc::list_folder(path.substr(colon + 1), unit.empty() ? 0 : unit[0] - '0'); !folder) {
            result = kNoEntry;
        } else if ((result = allocate()) >= 0) {
            count = folder->entries.size();
            File f;
            f.sector = folder->sector;
            f.in_memory = true;
            f.memory.resize(count * kDirentSize);
            std::uint8_t *at = f.memory.data();
            for (const auto &entry : folder->entries) {
                const std::uint32_t mode = mode_of(entry.directory);
                std::memcpy(at, &mode, 4);
                std::memcpy(at + 8, &entry.size, 4);
                for (int time = 0; time < 3; ++time) std::memcpy(at + 12 + 8 * time, entry.date, 8);
                std::memcpy(at + kDirentName, entry.name.data(), std::min<std::size_t>(entry.name.size(), 255));
                at += kDirentSize;
            }
            g_files[result] = std::move(f);
        }
    }
    static int lines = 0;  // a game that asks again and again must not fill the log
    if (!snapshot::speculating() && lines < 200) {
        ++lines;
        std::fprintf(stderr, "[io] %s dopen(%s) -> %d", who, path.c_str(), result);
        if (result >= 0) std::fprintf(stderr, " (%zu entries)\n", count);
        else std::fprintf(stderr, " (%s)\n", result == kTooMany ? "no free handle" : result == kNoEntry ? "no such folder" : "only the disc's folders can be listed");
    }
    return result;
}

int dread(int fd, std::uint8_t (&out)[kDirentSize]) {
    const auto it = g_files.find(fd);
    if (it == g_files.end() || !is_folder(it->second)) return kBadFd;
    File &f = it->second;
    std::memset(out, 0, kDirentSize);
    if (f.position >= f.memory.size() / kDirentSize) {
        const std::uint32_t mode = mode_of(false);
        std::memcpy(out, &mode, 4);
        return 0;
    }
    std::memcpy(out, f.memory.data() + f.position * kDirentSize, kDirentSize);
    ++f.position;
    return static_cast<int>(std::strlen(reinterpret_cast<const char *>(out + kDirentName)));
}

int dclose(int fd) { return close(fd); }

void reset() {
    g_files.clear();
    g_devices.clear();
}

bool is_disc_device(const std::string &path) { return device_of(path) == "cdrom"; }

// The requests and answers follow ps2sdk's cdrom_devctl (iop/cdvd/cdvdman/src/cdvdman.c, names from common/include/cdvd-ioctl.h, AFL-2.0): most
// of them are one call of the disc library, so they go to that library's own function here (by its number) and share its state.
Devctl disc_devctl(std::uint32_t request, const std::uint32_t (&in)[3]) {
    constexpr std::int32_t kIoError = -5;  // EIO
    Devctl d;
    const auto library = [&in](std::uint32_t index) {
        Cpu c{};
        c.r[4] = in[0]; c.r[5] = in[1]; c.r[6] = in[2];
        return kernel::call_library(c, "cdvdman", index) && c.r[2] == 1;
    };
    const auto answer = [&d](std::uint32_t value) { d.out[0] = value; d.out_size = 4; };
    const auto command = [&](std::uint32_t index) {  // a command of the drive: refused while another one runs
        if (library(index)) d.wait = true;
        else d.result = kIoError;
    };
    switch (request) {
    case 0x430C:  // CDIOC_READCLOCK
        if (kernel::cd_clock(reinterpret_cast<std::uint8_t *>(d.out))) d.out_size = 8;
        else d.result = kIoError;
        break;
    case 0x431F: answer(0x14); break;                    // CDIOC_GETDISKTYP: a PS2 DVD, as sceCdGetDiskType says
    case 0x4320: answer(kernel::cd_error()); break;      // CDIOC_GETERROR
    case 0x4321: answer(kernel::cd_tray_req(in[0])); break;  // CDIOC_TRAYREQ
    case 0x4322: answer(kernel::cd_status()); break;     // CDIOC_STATUS
    case 0x4323: answer(0); break;                       // CDIOC_POWEROFF: nothing to switch off, as in sceCdPowerOff
    case 0x4324: break;                                  // CDIOC_MMODE: the kind of disc to expect, as in sceCdMmode
    case 0x4325:                                         // CDIOC_DISKRDY: sceCdDiskReady, whose mode 0 waits and then says ready (2), else 6: not ready
        d.wait = in[0] == 0;
        answer(!d.wait && in[0] != 8 && kernel::cd_status() == 0x06u ? 6u : 2u);
        break;
    case 0x4327: if (!library(56)) d.result = kIoError; break;  // CDIOC_STREAMINIT: sceCdStInit(sectors, banks, buffer)
    case 0x4328: kernel::cd_break(); d.wait = true; break;  // CDIOC_BREAK: sceCdBreak
    // CDIOC_SPINNOM, CDIOC_SPINSTM, CDIOC_TRYCNT and the drive speeds 1, 2, 4, 12 and the fastest: how to read files; a read here has one speed
    // and does not fail.
    case 0x4380: case 0x4381: case 0x4382: case 0x438C: case 0x438D: case 0x438E: case 0x438F: case 0x4390: break;
    case 0x4383: command(7); break;                      // sceCdSeek
    case 0x4384: command(5); break;                      // CDIOC_STANDBY
    case 0x4385: command(15); break;                     // CDIOC_STOP
    case 0x4386: command(38); break;                     // CDIOC_PAUSE
    case 0x4387: break;                                  // CDIOC_GETTOC: only a CD has one; for a DVD the console writes nothing and answers 0
    case 0x4388: break;                                  // CDIOC_SETTIMEOUT: no command takes too long here
    case 0x4389: answer(disc::layer1_start()); break;    // CDIOC_READDVDDUALINFO: where the second layer starts
    case 0x438A: break;                                  // CDIOC_INIT: nothing to set up, as in sceCdInit
    case 0x4391: answer(0); break;                       // the interrupt's event flag: none here, as sceCdSC 0xFFFFFFF5 says
    // CDIOC_FSCACHEINIT and CDIOC_FSCACHEDELETE: a table of the disc's folders that makes the search faster. The search here needs none.
    case 0x4395: case 0x4397: break;
    // Not done: 0x431D, 0x431E and 0x4326 (console and disc ids; a cdvdman without them answers the same) and 0x4392 (a raw command to the
    // drive's second processor). They and every number cdvdman does not know get its answer for an unknown request.
    default: d.result = kIoError; break;
    }
    return d;
}

void log_devctl(const char *who, const std::string &path, std::uint32_t request, std::uint32_t in_size, std::uint32_t out_size, std::int32_t result, std::uint32_t ra) {
    static std::set<std::tuple<std::string, std::string, std::uint32_t>> said;
    if (snapshot::speculating() || said.size() >= 64 || !said.emplace(who, path, request).second) return;
    std::fprintf(stderr, "[io] %s devctl(%s) request 0x%X (%u bytes in, %u out) answered %d (shown once", who, path.c_str(), request, in_size, out_size, result);
    if (ra) std::fprintf(stderr, ", ra 0x%08X", ra);  // the EE's call has no caller on the IOP
    std::fprintf(stderr, ")\n");
}

}

namespace ps2::iop {
// libs.cpp: a guest size that reaches past the end of memory is said (rate-limited), and a fill stays inside the IOP's memory.
void bad_span(const char *what, std::uint32_t address, std::uint64_t size, const char *outcome);
void fill_ram(const char *what, std::uint32_t dst, std::uint8_t value, std::uint64_t n);
}

namespace ps2::iop::kernel {

namespace {

std::uint32_t arg(const Cpu &c, int i) { return i < 4 ? c.r[4 + i] : read32(c.r[29] + 16u + static_cast<std::uint32_t>(i - 4) * 4u); }

void def(const char *library, std::uint32_t index, const char *name, std::function<void(Cpu &)> body) {
    register_hle(library, index, [library, name, body = std::move(body)](Cpu &c) {
        trace_hle(library, name, c);
        body(c);
    });
}

// A driver's init or deinit runs inside the ioman call, as on the console: the HLE call goes on into the driver's function, with the
// device as its argument, and that returns to `back`, which finishes the ioman call. The caller's return address and the device wait on
// the guest stack (above the 16 bytes the callee may use for its arguments), so a state saved while the driver runs keeps them.
void call_driver(Cpu &c, std::uint32_t function, std::uint32_t device, std::uint32_t back) {
    c.r[29] -= 32;
    write32(c.r[29] + 16, c.r[31]);
    write32(c.r[29] + 20, device);
    c.r[4] = device;
    c.r[31] = back;
    c.pc = function;
    c.npc = function + 4;
}

void back_from_driver(Cpu &c, std::uint32_t &device) {
    const std::uint32_t ra = read32(c.r[29] + 16);
    device = read32(c.r[29] + 20);
    c.r[29] += 32;
    c.r[31] = ra;
    c.pc = ra;
    c.npc = ra + 4;
}

std::uint32_t g_added_back = 0, g_deleted_back = 0;    // where the two return stubs are now
std::uint32_t g_added_boot = 0, g_deleted_boot = 0;    // where this boot made them (set by install_io_stubs)

}

void install_io() {
    io::reset();
    register_hle_library("ioman", 0x0104);
    def("ioman", 4, "open", [](Cpu &c) { c.r[2] = static_cast<std::uint32_t>(io::open(ram_string(arg(c, 0)), arg(c, 1))); });
    def("ioman", 5, "close", [](Cpu &c) { c.r[2] = static_cast<std::uint32_t>(io::close(static_cast<int>(arg(c, 0)))); });
    def("ioman", 6, "read", [](Cpu &c) {
        // More than the IOP's whole memory cannot land anywhere: cut, so a bad size does not ask the host for up to 4 GiB.
        std::uint32_t size = arg(c, 2);
        if (size > kRamSize) { bad_span("ioman read", arg(c, 1), size, "cut to 2 MiB"); size = kRamSize; }
        std::vector<std::uint8_t> buffer(size);
        const int n = io::read(static_cast<int>(arg(c, 0)), buffer.data(), size);
        for (int i = 0; i < n; ++i) write8(arg(c, 1) + static_cast<std::uint32_t>(i), buffer[static_cast<std::size_t>(i)]);
        c.r[2] = static_cast<std::uint32_t>(n);
    });
    def("ioman", 7, "write", [](Cpu &c) {
        if (!snapshot::speculating() && (arg(c, 0) == 1 || arg(c, 0) == 2)) {
            ps2::iop_tty_fold().end([](const std::string &s) { std::fprintf(stderr, "[iop-tty] %s\n", s.c_str()); });
            std::fprintf(stderr, "[iop-tty] %s", ram_string(arg(c, 1), arg(c, 2)).c_str());
        }
        c.r[2] = static_cast<std::uint32_t>(io::write(static_cast<int>(arg(c, 0)), nullptr, arg(c, 2)));
    });
    def("ioman", 8, "lseek", [](Cpu &c) {
        c.r[2] = static_cast<std::uint32_t>(io::seek(static_cast<int>(arg(c, 0)), static_cast<std::int32_t>(arg(c, 1)), static_cast<int>(arg(c, 2))));
    });
    def("ioman", 13, "dopen", [](Cpu &c) { c.r[2] = static_cast<std::uint32_t>(io::dopen("ioman", ram_string(arg(c, 0)))); });
    def("ioman", 14, "dclose", [](Cpu &c) { c.r[2] = static_cast<std::uint32_t>(io::dclose(static_cast<int>(arg(c, 0)))); });
    def("ioman", 15, "dread", [](Cpu &c) {
        std::uint8_t entry[io::kDirentSize];
        const int n = io::dread(static_cast<int>(arg(c, 0)), entry);
        if (n >= 0) for (std::uint32_t i = 0; i < io::kDirentSize; ++i) write8(arg(c, 1) + i, entry[i]);
        c.r[2] = static_cast<std::uint32_t>(n);
    });
    def("ioman", 16, "getstat", [](Cpu &c) {
        std::uint32_t mode = 0, size = 0;
        if (!io::stat(ram_string(arg(c, 0)), mode, size)) { c.r[2] = static_cast<std::uint32_t>(-2); return; }
        const std::uint32_t p = arg(c, 1);
        fill_ram("ioman getstat", p, 0, 40);
        write32(p, mode);
        write32(p + 8, size);
        c.r[2] = 0;
    });
    // AddDrv(device) and DelDrv(name) as ps2sdk's iomanX does them: a free place (16) or the name, then the driver's init (deinit), whose
    // result below 0 makes the call fail and keeps the table as it was. Every call is shown: a game adds few drivers, and a driver that is
    // missing or fails is worth seeing in a tester's log. Their two return stubs come from install_io_stubs, after the rest of the boot.
    def("ioman", 20, "AddDrv", [](Cpu &c) {
        const std::uint32_t device = arg(c, 0), ops = read32(device + 16), init = ops ? read32(ops) : 0;
        const std::string name = ram_string(read32(device));
        std::fprintf(stderr, "[io] AddDrv %s (device 0x%08X, init 0x%08X, ra 0x%08X)\n", name.c_str(), device, init, c.r[31]);
        if (io::g_devices.size() >= io::kMaxDevices) { c.r[2] = static_cast<std::uint32_t>(-1); return; }
        io::g_devices.push_back(io::Device{name, device});
        if (init) call_driver(c, init, device, g_added_back);
        else c.r[2] = 0;
    });
    def("ioman", 21, "DelDrv", [](Cpu &c) {
        const std::string name = ram_string(arg(c, 0));
        const auto it = std::find_if(io::g_devices.begin(), io::g_devices.end(), [&](const io::Device &d) { return d.name == name; });
        std::fprintf(stderr, "[io] DelDrv %s%s\n", name.c_str(), it == io::g_devices.end() ? ": no such driver" : "");
        if (it == io::g_devices.end()) { c.r[2] = static_cast<std::uint32_t>(-1); return; }
        const std::uint32_t device = it->address, ops = read32(device + 16), deinit = ops ? read32(ops + 4) : 0;
        if (deinit) { call_driver(c, deinit, device, g_deleted_back); return; }
        io::g_devices.erase(it);
        c.r[2] = 0;
    });
    // The rest is not done: each answers -1 and says so the first time a game calls it, by default, so a tester's normal log shows a
    // driver or a game that needs it. Names from ps2sdk's ioman 1.4 export table (iomanX exports.tab).
    struct Missing {
        std::uint32_t index;
        const char *name;
        bool path; // the first argument is a path or a name (else a file or directory descriptor)
    };
    static const Missing kMissing[] = {{9, "ioctl", false},  {10, "remove", true}, {11, "mkdir", true}, {12, "rmdir", true},
                                       {17, "chstat", true}, {25, "rename", true}, {27, "sync", true}};
    for (const Missing &m : kMissing)
        def("ioman", m.index, m.name, [&m](Cpu &c) {
            static bool said[64] = {};
            if (!said[m.index] && !snapshot::speculating()) {
                said[m.index] = true;
                if (m.path) std::fprintf(stderr, "[io] ioman %s(%s) is not supported, answered -1 (shown once, ra 0x%08X)\n", m.name, ram_string(arg(c, 0)).c_str(), c.r[31]);
                else std::fprintf(stderr, "[io] ioman %s(%d) is not supported, answered -1 (shown once, ra 0x%08X)\n", m.name, static_cast<int>(arg(c, 0)), c.r[31]);
            }
            c.r[2] = static_cast<std::uint32_t>(-1);
        });
    // devctl(name, request, argument, its size, buffer, its size): the disc's device answers, any other one -1 as before.
    def("ioman", 31, "devctl", [](Cpu &c) {
        const std::string path = ram_string(arg(c, 0));
        const std::uint32_t request = arg(c, 1), from = arg(c, 2), in_size = arg(c, 3), to = arg(c, 4), out_size = arg(c, 5);
        if (!io::is_disc_device(path)) {
            c.r[2] = static_cast<std::uint32_t>(-1);
            io::log_devctl("ioman", path, request, in_size, out_size, -1, c.r[31]);
            return;
        }
        std::uint32_t in[3] = {};
        if (from) for (std::uint32_t i = 0; i < 3; ++i) in[i] = read32(from + 4 * i);
        const io::Devctl d = io::disc_devctl(request, in);
        io::log_devctl("ioman", path, request, in_size, out_size, d.result, c.r[31]);
        if (to) for (std::uint32_t i = 0; i < d.out_size; ++i) write8(to + i, reinterpret_cast<const std::uint8_t *>(d.out)[i]);
        c.r[2] = static_cast<std::uint32_t>(d.result);
        // sceCdSync(0): the thread sleeps until the drive is free and wakes with 0, which is this call's own answer whenever it waits. An
        // interrupt handler cannot sleep: the console starts the command there too, then turns in sceCdSync for ever, since WaitEventFlag
        // refuses to wait. Here the handler gets its answer at once.
        if (d.wait && !in_interrupt()) {
            c.r[4] = 0;
            call_library(c, "cdvdman", 11);
        }
    });
}

// The return stubs of AddDrv and DelDrv. The boot hands out the kernel area's stubs one after the other, and a saved state keeps
// their addresses and the words in them in its memory image, so a stub that comes before the others moves all of them: a state
// saved before these two existed then loaded with the RPC loop's stubs at other addresses and the IOP's sound and disc calls
// never finished. These come last (after install_sif), so every older address stays where it was.
void install_io_stubs() {
    g_added_back = hle_stub([](Cpu &c) {
        std::uint32_t device = 0;
        back_from_driver(c, device);
        const auto result = static_cast<std::int32_t>(c.r[2]);
        if (result < 0) {
            std::erase_if(io::g_devices, [&](const io::Device &d) { return d.address == device; });
            std::fprintf(stderr, "[io] AddDrv: the init of driver 0x%08X failed (%d)\n", device, result);
        }
        c.r[2] = result < 0 ? static_cast<std::uint32_t>(-1) : 0;
    });
    g_deleted_back = hle_stub([](Cpu &c) {
        std::uint32_t device = 0;
        back_from_driver(c, device);
        const auto result = static_cast<std::int32_t>(c.r[2]);
        if (result < 0) std::fprintf(stderr, "[io] DelDrv: the deinit of driver 0x%08X failed (%d)\n", device, result);
        else std::erase_if(io::g_devices, [&](const io::Device &d) { return d.address == device; });
        c.r[2] = result < 0 ? static_cast<std::uint32_t>(-1) : 0;
    });
    g_added_boot = g_added_back;
    g_deleted_boot = g_deleted_back;
}

// A state saved when these two stubs came first in the kernel area (before the RPC loop's) keeps them at `first` and `first + 16`; any
// other state has them where this boot made them (`first` is 0). Adds the moves from where they are now, and notes the new places.
void plan_io_stubs(std::vector<std::pair<std::uint32_t, std::uint32_t>> &moves, std::uint32_t first) {
    const std::uint32_t added = first ? first : g_added_boot, deleted = first ? first + 16 : g_deleted_boot;
    moves.emplace_back(g_added_back, added);
    moves.emplace_back(g_deleted_back, deleted);
    g_added_back = added;
    g_deleted_back = deleted;
}

}

namespace ps2::iop::io {

void state(ps2::state::Stream &s) {
    s.tag("iopio");
    if (s.transient()) {
        checkpoint_object<g_files>(s);
        checkpoint_object<g_devices>(s);
        s.pod(kernel::g_added_back);
        s.pod(kernel::g_deleted_back);
        s.pod(kernel::g_added_boot);
        s.pod(kernel::g_deleted_boot);
        return;
    }
    s.map(g_files, [&s](File &f) {
        s.pod(f.sector);
        s.pod(f.size);
        s.pod(f.position);
        s.vec(f.memory);
        s.pod(f.in_memory);
    });
}

}
