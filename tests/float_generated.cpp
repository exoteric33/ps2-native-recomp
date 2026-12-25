// What the two recompilers wrote for the instructions of tests/float_ops.hpp, callable one by one (see tests/float_gen.cpp).
#include "float_ops.hpp"

#include "ps2/generated.hpp"
#include "ps2/vu_ops.hpp"

#include <cstdlib>

#define gen gen_new  // eerecomp's usual output
#include "new/unit_0000.cpp"
#undef gen

namespace float_programs {  // looks names up the way a file of the recompiler does (recomp/vurecomp_gen.cpp)
using namespace ps2;
using namespace ps2::vuops;
#include "vu.inc"
}

namespace {

using namespace fuzz;
namespace programs = float_programs;

void call(unsigned index, Cpu &c) {
    const u32 at = programs::kFunctions + 12 * index;
    c.budget = 1 << 20;
    gen_new::unit_0000(c, gen_new::entries_0000[(at & 0x3FFFu) >> 2], 0);
}
void ee(unsigned op, Cpu &c) { call(op, c); }
void macro(unsigned op, Vu0Regs &r) {
    static thread_local Cpu c;
    c.vu0 = r;
    call(static_cast<unsigned>(ee_ops().size()) + op, c);
    r = c.vu0;
}
alignas(64) thread_local std::uint8_t t_memory[16384];
template <const ps2::vu::ProgramFn *Table>
void program(unsigned op, Vu0Regs &r) { Table[op](r, t_memory); }

}

fuzz::Extra fuzz::extra_generated() {
    Extra e;
    e.ee_generated = ee;
    e.macro_generated = macro;
    e.vu0_generated = program<programs::kVu0>;
    e.vu1_generated = program<programs::kVu1>;
    e.vu1_generated_long = program<programs::kVu1Long>;
    return e;
}
bool fuzz::has_program(unsigned op) { return programs::kVu1[op] != nullptr; }
