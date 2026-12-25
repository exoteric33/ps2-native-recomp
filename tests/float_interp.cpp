// The main processor's interpreter (runtime/src/interp.cpp) for tests/float_fuzz.cpp: its one-instruction function is private to that file.
#include "../runtime/src/interp.cpp"

#include "float_ops.hpp"

namespace {

using namespace fuzz;

const std::vector<recomp::Insn> &decoded() {
    static const std::vector<recomp::Insn> list = [] {
        std::vector<recomp::Insn> v;
        for (const auto &op : ee_ops()) v.push_back(recomp::decode(op.word, 0x00100000u));
        for (const auto &op : vu_ops()) v.push_back(recomp::decode(0x4A000000u | op.word, 0x00100000u));
        return v;
    }();
    return list;
}
void ee(unsigned op, Cpu &c) {
    if (!ps2::simple(c, decoded()[op])) __builtin_trap();
}
void macro(unsigned op, Vu0Regs &r) {
    static thread_local Cpu c;
    c.vu0 = r;
    ee(static_cast<unsigned>(ee_ops().size()) + op, c);
    r = c.vu0;
}

}

fuzz::Extra fuzz::extra_interp() {
    Extra e;
    e.ee_interpreter = ee;
    e.macro_interpreter = macro;
    return e;
}
