#include "ps2/achievements.hpp"
#include "ps2/cpu.hpp"
#include "ps2/generated.hpp"
#include "ps2/memory.hpp"
#include "ps2/state.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace ps2::achievements::json {

struct Value {
    enum class Type { Null, Bool, Int, Double, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    std::int64_t i = 0;
    double d = 0.0;
    std::string s;
    std::vector<Value> arr;
    std::map<std::string, Value> obj;
};

bool parse(std::string_view input, std::string_view filename, Value &out, std::string &err);
std::string stringify(const Value &v);

}  // namespace ps2::achievements::json

namespace {

std::int32_t g_test_transient = 0;
int g_test_hook_fires = 0;

const ps2::achievements::TrophyDef kTestDefs[] = {
    {0, "TROPHY_ZERO", "Zero", "First test trophy"},
    {1, "TROPHY_ONE", "One", "Second test trophy"},
};

const ps2::achievements::Module::Anchor kTestAnchors[] = {
    {0x00100000u, 0x27BDFFC0u},
    {0x00100010u, 0x03E00008u},
};

void test_dispatch(ps2::Cpu &, std::uint32_t pc, ps2::achievements::Runtime &rt) {
    ++g_test_hook_fires;
    if (pc == 0x00100000u) {
        rt.unlock(0);
        rt.set_save_int("counter", rt.get_save_int("counter", 0) + 1);
    }
}

void test_reset_transient() { g_test_transient = 0; }

void test_serialize_transient(ps2::state::Stream &s) { s.pod(g_test_transient); }

const ps2::achievements::Module kTestModule = {
    "TEST-00001",
    kTestDefs,
    sizeof(kTestDefs) / sizeof(kTestDefs[0]),
    kTestAnchors,
    sizeof(kTestAnchors) / sizeof(kTestAnchors[0]),
    test_dispatch,
    test_reset_transient,
    test_serialize_transient,
};

void write_u32_ram(std::uint32_t off, std::uint32_t v) {
    std::memcpy(ps2::g_ram + off, &v, sizeof v);
}

void test_peek() {
    write_u32_ram(0x100u, 0x11223344u);
    assert(ps2::achievements::peek32(0x00000100u) == 0x11223344u);
    assert(ps2::achievements::peek32(0x20000100u) == 0x11223344u);
    assert(ps2::achievements::peek32(0x30000100u) == 0x11223344u);
    assert(ps2::achievements::peek32(0x80000100u) == 0x11223344u);
    assert(ps2::achievements::peek32(0xA0000100u) == 0x11223344u);

    // Scratchpad boundary checks at 0x70003FFD
    ps2::g_spr[0x3FFDu] = 0xAAu;
    ps2::g_spr[0x3FFEu] = 0xBBu;
    ps2::g_spr[0x3FFFu] = 0xCCu;
    assert(ps2::achievements::peek8(0x70003FFDu) == 0xAAu);
    assert(ps2::achievements::peek16(0x70003FFDu) == 0xBBAAu);
    assert(ps2::achievements::peek32(0x70003FFDu) == 0u);  // overflows 16 KiB SPR
    assert(ps2::achievements::peek64(0x70003FFDu) == 0u);

    // MMIO / BIOS / IOP RAM return 0
    assert(ps2::achievements::peek32(0x00000000u) == 0u);
    assert(ps2::achievements::peek32(0x10000000u) == 0u);
    assert(ps2::achievements::peek32(0x1FC00000u) == 0u);
    assert(ps2::achievements::peek32(0x1C000000u) == 0u);

    // peek_str
    const char *msg = "hello";
    std::memcpy(ps2::g_ram + 0x200u, msg, 6);
    assert(ps2::achievements::peek_str(0x30000200u) == "hello");
    assert(ps2::achievements::peek_str(0x00000000u).empty());
    assert(ps2::achievements::peek_str(0x10000000u).empty());
}

void test_json() {
    using namespace ps2::achievements::json;
    Value v;
    std::string err;

    // Round-trip
    assert(parse(R"({"a": 1, "b": "hi", "c": [true, null]})", "ok.json", v, err));
    const std::string out = stringify(v);
    Value v2;
    assert(parse(out, "ok2.json", v2, err));
    assert(v2.obj.at("a").i == 1);
    assert(v2.obj.at("b").s == "hi");

    // > 1 MiB rejected
    std::string big(1024u * 1024u + 16u, ' ');
    big[0] = '{';
    big.back() = '}';
    assert(!parse(big, "big.json", v, err));
    assert(err.find("1 MiB") != std::string::npos);

    // Depth > 32 rejected
    std::string deep;
    for (int i = 0; i < 40; ++i) deep.push_back('[');
    for (int i = 0; i < 40; ++i) deep.push_back(']');
    assert(!parse(deep, "deep.json", v, err));
    assert(err.find("depth") != std::string::npos);

    // Duplicate key rejected
    assert(!parse(R"({"k": 1, "k": 2})", "dup.json", v, err));
    assert(err.find("duplicate key") != std::string::npos);
}

void test_hooks_and_list_and_test_trophy() {
    ps2::achievements::register_module(kTestModule);
    assert(ps2::achievements::has_module());

    ps2::Cpu cpu{};
    // Matching anchor fires
    write_u32_ram(0x00100000u, 0x27BDFFC0u);
    ps2::trophy_hook(cpu, 0x00100000u);
    assert(g_test_hook_fires == 1);

    // Mismatched anchor does not fire
    write_u32_ram(0x00100010u, 0xDEADBEEFu);
    ps2::trophy_hook(cpu, 0x00100010u);
    assert(g_test_hook_fires == 1);

    auto list = ps2::achievements::list_trophies();
    assert(list.size() == 2);
    assert(list[0].unlocked);
    assert(!list[1].unlocked);

    // enqueue_test_trophy must not mutate unlocked state
    ps2::achievements::ToastEvent ev;
    while (ps2::achievements::pop_toast(ev)) {}
    ps2::achievements::enqueue_test_trophy(1);
    assert(ps2::achievements::pop_toast(ev));
    assert(ev.id == 1);
    assert(!ps2::achievements::list_trophies()[1].unlocked);
}

void test_serialize_state() {
    ps2::achievements::register_module(kTestModule);
    g_test_transient = 42;

    // Save v13 achv section followed by "end" tag
    ps2::state::Writer w;
    w.set_version(13);
    w.tag("achv");
    ps2::achievements::serialize_state(w);
    w.tag("end");

    // Load back cleanly
    g_test_transient = 0;
    ps2::state::Reader r(w.out.data(), w.out.size());
    r.set_version(13);
    r.tag("achv");
    ps2::achievements::serialize_state(r);
    r.tag("end");
    assert(g_test_transient == 42);

    // Corrupt oversized payload_bytes recovers to "end" tag
    ps2::state::Writer bad_big;
    bad_big.tag("achv");
    std::uint32_t huge = 0x7FFFFFFFu;
    bad_big.pod(huge);
    bad_big.tag("end");
    ps2::state::Reader r_big(bad_big.out.data(), bad_big.out.size());
    r_big.tag("achv");
    ps2::achievements::serialize_state(r_big);
    r_big.tag("end");
    assert(g_test_transient == 0);

    // Corrupt undersized payload_bytes recovers to "end" tag
    ps2::state::Writer bad_small;
    bad_small.tag("achv");
    std::uint32_t small_len = 2u;
    bad_small.pod(small_len);
    std::uint16_t junk = 0;
    bad_small.pod(junk);
    bad_small.tag("end");
    ps2::state::Reader r_small(bad_small.out.data(), bad_small.out.size());
    r_small.tag("achv");
    ps2::achievements::serialize_state(r_small);
    r_small.tag("end");
    assert(g_test_transient == 0);

    // StrictSave mode accepted
    ps2::achievements::set_save_mode(ps2::achievements::SaveMode::StrictSave);
    ps2::achievements::set_save_mode(ps2::achievements::SaveMode::Merge);
}

}  // namespace

int main() {
    test_peek();
    test_json();
    test_hooks_and_list_and_test_trophy();
    test_serialize_state();
    std::printf("ps2achievementstest: all tests passed\n");
    return 0;
}
