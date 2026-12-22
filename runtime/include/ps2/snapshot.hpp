#pragma once

#include <cstddef>

namespace ps2::snapshot {

// Prediction runs synchronously on the emulation thread. Host output from
// these frames must never escape into the committed timeline.
inline thread_local bool predicting = false;
inline bool speculating() { return predicting; }

// One reversible branch of the running machine. The caller must be on the
// emulation thread with CPU graphics and no outstanding worker commands.
// restore consumes the checkpoint. discard releases all page guards.
bool save();
void restore();
void discard();
std::size_t dirty_pages();

} // namespace ps2::snapshot
