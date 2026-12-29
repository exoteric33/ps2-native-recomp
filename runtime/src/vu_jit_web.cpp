#include "vu_jit_web.hpp"

#include "ps2/vu_code.hpp"
#include "vu_jit.hpp"

#include <cstdlib>
#include <cstring>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace ps2::vu::jit {

bool g_dry = false;
std::int64_t g_escape = -1;

int mode() {
    static const int value = [] {
#ifdef __EMSCRIPTEN__
        const char *env = std::getenv("PS2_VU_JIT");
        if (!env) return 1;
        if (std::strcmp(env, "all") == 0) return 2;
        if (std::strcmp(env, "check") == 0) return 3;
        return std::strcmp(env, "0") == 0 ? 0 : 1;
#else
        return 0;
#endif
    }();
    return value;
}

#ifdef __EMSCRIPTEN__

namespace {

struct State {
    vuops::FlagPipe fl;
    std::uint8_t waits[1 + 2 * kPipeQ];
};

State g_state;

}

EM_JS_DEPS(ps2jit, "$addFunction");

EM_JS(int, ps2jit_instantiate, (const std::uint8_t *bytes, int size), {
    try {
        const module = new WebAssembly.Module(HEAPU8.slice(bytes, bytes + size));
        const env = {memory: wasmMemory};
        for (const entry of WebAssembly.Module.imports(module))
            if (entry.kind === 'function') env[entry.name] = wasmExports['ps2jit_' + entry.name];
        const instance = new WebAssembly.Instance(module, {env: env});
        return addFunction(instance.exports.run, 'vii');
    } catch (e) {
        console.warn('VU JIT failed', e);
        return 0;
    }
});

ProgramFn compile(const std::uint8_t *code, std::uint32_t entry) {
    std::vector<std::uint8_t> bytes;
    const Layout layout{
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&g_state.fl)),
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&vu::entry())),
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(g_state.waits)),
    };
    if (!translate(code, entry, layout, bytes)) return nullptr;
    const int index = ps2jit_instantiate(bytes.data(), static_cast<int>(bytes.size()));
    if (!index) return nullptr;
    return reinterpret_cast<ProgramFn>(static_cast<std::uintptr_t>(index));
}

#else

ProgramFn compile(const std::uint8_t *, std::uint32_t) { return nullptr; }

#endif

}

#ifdef __EMSCRIPTEN__

static_assert(sizeof(ps2::vu::Entry::pending) == 4);

using namespace ps2;

extern "C" {

EMSCRIPTEN_KEEPALIVE std::uint32_t ps2jit_mac(vuops::FlagPipe *fl) { return fl->mac(); }
EMSCRIPTEN_KEEPALIVE std::uint32_t ps2jit_status(vuops::FlagPipe *fl) { return fl->status(); }
EMSCRIPTEN_KEEPALIVE std::uint32_t ps2jit_clip(vuops::FlagPipe *fl) { return fl->clip(); }
EMSCRIPTEN_KEEPALIVE void ps2jit_force_mac(vuops::FlagPipe *fl, Vu0Regs *r) { fl->force_mac(r->mac, r->status); }
EMSCRIPTEN_KEEPALIVE void ps2jit_efu(Vu0Regs *r, unsigned index, unsigned fs, unsigned fsf) { vuops::efu(*r, index, fs, fsf); }
EMSCRIPTEN_KEEPALIVE void ps2jit_kick(std::uint32_t address, std::uint32_t now) {
    auto &packet = vu::entry().packet;
    if (packet.active()) vu::kick(packet);
    packet = {address, now, vu::entry().pc};
}
EMSCRIPTEN_KEEPALIVE void ps2jit_store(std::uint32_t index, std::uint32_t now) {
    auto &packet = vu::entry().packet;
    if (const auto count = packet.before_store(index, now)) vu::kick(packet, count);
}
EMSCRIPTEN_KEEPALIVE void ps2jit_finish() {
    if (vu::entry().packet.active()) vu::kick(vu::entry().packet);
}
EMSCRIPTEN_KEEPALIVE std::uint32_t ps2jit_top() { return vu::top(); }
EMSCRIPTEN_KEEPALIVE std::uint32_t ps2jit_itop() { return vu::itop(); }
EMSCRIPTEN_KEEPALIVE void ps2jit_interpret(Vu0Regs *r, std::uint32_t pc) {
    vu::jit::g_state.fl.flush_q(*r);
    vu::entry().cycle = vu::jit::g_state.fl.t;
    if (vu::jit::g_dry) {
        vu::jit::g_escape = pc;
        return;
    }
    vu::interpret(1, pc);
}

}

#endif
