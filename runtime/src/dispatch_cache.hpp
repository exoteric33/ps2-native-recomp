#pragma once

#include <cstdint>

namespace ps2 {
// Discard cached window-to-native-code matches after the guest invalidates its
// instruction cache. Retain compiled libraries; their checks select the new image.
void invalidate_window_instances();
void checkpoint_dispatch(bool saving);
// Dispatch checks RAM on every soft lookup. Direct native transfers can reuse a successful
// check until FlushCache/iFlushCache(2 or 3), a state restore, a module change, a failed
// instance check or the next frame. Stores and DMA alone do not publish new instructions.
const std::uint64_t *soft_epoch_ptr();
void bump_soft_epoch();
}
