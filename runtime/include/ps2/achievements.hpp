#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ps2 {
namespace state { class Stream; }
struct Cpu;
}

// Global namespace (matching register_generated_code() and register_generated_vu()):
void register_generated_trophies();

namespace ps2::achievements {

enum class TrophyGrade : std::uint8_t { Unknown = 0, Bronze = 1, Silver = 2, Gold = 3, Platinum = 4 };
enum class SaveMode : std::uint8_t { Merge = 0, StrictSave = 1 };

struct TrophyDef {
    std::uint32_t id;
    const char *const_name; // e.g. "TROPHY_ENERGY_BOOST"
    const char *title;      // e.g. "Energy Boost"
    const char *desc;       // from inline Lua comment or ""
};

struct ToastEvent {
    std::uint32_t id = 0;
    TrophyGrade grade = TrophyGrade::Unknown;
    bool hidden = false;
    std::string title;
    std::string desc;
    std::string icon_path;  // empty from runtime; overlaid by host/trophy_toast.cpp
};

class Runtime {
public:
    bool unlock(std::uint32_t id);                       // idempotent; sets bit, queues ToastEvent, marks profile dirty
    bool is_unlocked(std::uint32_t id) const;
    bool has_save_key(const std::string &key) const;
    std::int64_t get_save_int(const std::string &key, std::int64_t def = 0) const;
    void set_save_int(const std::string &key, std::int64_t value);
    void mark_save_dirty();                              // emuObj.SaveConfig -> sets dirty flag only (NO disk I/O)
    void debug_log(const std::string &msg) const;        // emits to stderr only when PS2_ACHIEVEMENTS_DEBUG=1
};

struct Module {
    const char *game_id;                                 // e.g. "SCUS-97142" or script stem
    const TrophyDef *defs;
    std::size_t def_count;
    struct Anchor { std::uint32_t pc; std::uint32_t word; };
    const Anchor *anchors;                               // one entry per hooked PC: the (addr, expected_word) pairs
    std::size_t anchor_count;                            // from trophy_hooks.txt; validated at build time (§4.1)
    void (*dispatch)(Cpu &c, std::uint32_t pc, Runtime &rt);
    void (*reset_transient)();
    void (*serialize_transient)(state::Stream &s);       // writes/reads module transient fields
    void (*on_vblank)(Runtime &rt) = nullptr;
};

void register_module(const Module &mod);
bool has_module();
void set_save_mode(SaveMode mode);                       // relaxed std::atomic<SaveMode> store; exempt from mutex contract
void reset_transient();                                  // called on boot and LoadExecPS2 boot_itself
void on_vblank();                                        // called once per vblank from runtime/src/system.cpp
void load_profile();                                     // called once before emulation starts
void flush_profile(bool force = false);                  // atomic write via ps2::os::replace_file; g_write_mutex -> g_state_mutex
void serialize_state(state::Stream &s);                  // called inside machine_state() under s.tag("achv")
bool pop_toast(ToastEvent &out);                         // mutex-protected dequeue for window thread

struct TrophyStatus {
    std::uint32_t id = 0;
    std::string title;
    std::string desc;
    bool unlocked = false;
};
std::vector<TrophyStatus> list_trophies();               // read-only snapshot of kTrophyDefs[] + unlocked bits (g_state_mutex)
void enqueue_test_trophy(std::uint32_t id);              // dev trigger: queues synthetic ToastEvent without mutating unlocked_mask/profile

// Side-effect-free EE memory readers (safe on any address; never call ps2::ld*):
std::uint8_t  peek8(std::uint32_t addr);
std::uint16_t peek16(std::uint32_t addr);
std::uint32_t peek32(std::uint32_t addr);
std::uint64_t peek64(std::uint32_t addr);
std::string   peek_str(std::uint32_t addr, std::size_t max_len = 256);

}  // namespace ps2::achievements
