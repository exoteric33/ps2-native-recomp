// The two upper-instruction interpreters of the vector units (runtime/src/vu_micro.cpp) for tests/float_fuzz.cpp.
#include "../runtime/src/vu_micro.cpp"

#include "float_ops.hpp"

namespace {

const std::vector<ps2::vu::Decoded> &decoded_ops() {
    static const std::vector<ps2::vu::Decoded> list = [] {
        std::vector<ps2::vu::Decoded> v;
        for (const auto &op : fuzz::vu_ops()) v.push_back(ps2::vu::decode_upper(0x8000033Cu, op.fdiv() ? 0x2FFu : op.word));
        return v;
    }();
    return list;
}
const std::vector<fuzz::VuOp> &ops() {
    static const std::vector<fuzz::VuOp> list = fuzz::vu_ops();
    return list;
}
void finish(ps2::Vu0Regs &r, const ps2::vu::UpperOut &o) {
    ps2::vu::commit(r, o);
    if (o.has_clip) r.clip = o.clip;
}
void exact(unsigned op, ps2::Vu0Regs &r) { finish(r, ps2::vu::upper(r, ops()[op].word)); }
void fast(unsigned op, ps2::Vu0Regs &r) {
    const ps2::fp::HostFloats host;  // it runs VU1 on the vector-unit thread, which never has the game's settings (ps2/fpu.hpp)
    ps2::vu::UpperOut o;
    ps2::vu::fast_upper(r, decoded_ops()[op], o);
    finish(r, o);
}

}

fuzz::Extra fuzz::extra_vu_micro() {
    Extra e;
    e.exact_interpreter = exact;
    e.fast_interpreter = fast;
    return e;
}
