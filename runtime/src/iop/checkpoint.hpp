#pragma once

#include "ps2/state.hpp"

#include <type_traits>
#include <utility>

namespace ps2::iop {

// The emulation thread has one outstanding checkpoint. Keep the actual C++
// containers for callbacks and queued work that cannot go in a disk state.
// Swapping on restore also leaves storage to reuse on the next save.
template <auto &Value>
void checkpoint_object(ps2::state::Stream &s) {
    static std::remove_reference_t<decltype(Value)> saved{};
    if (s.saving()) saved = Value;
    else std::swap(saved, Value);
}

}
