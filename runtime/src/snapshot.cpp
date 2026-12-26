#include "ps2/snapshot.hpp"
#include "ps2/state.hpp"
#include "dispatch_cache.hpp"
#include "snapshot_pages.hpp"

#include <cstdio>
#include <utility>

namespace ps2 {
void machine_state(state::Stream &);

namespace snapshot {
namespace {

// Keep the small register / device image allocated across frames. The backing
// arrays registered by pages() have static lifetimes or stable allocations.
Pages memory;
bool active = false;
std::vector<std::pair<void *, std::size_t>> regions;
std::vector<std::uint8_t> image;

struct Checkpoint final : state::Stream {
    explicit Checkpoint(bool writing) : Stream(writing, true) {}

    void bytes(void *data, std::size_t size) override {
        if (!size) return;
        if (saving()) {
            if (at + size > image.size()) image.resize(at + size);
            std::memcpy(image.data() + at, data, size);
        } else {
            if (at + size > image.size()) throw std::logic_error("short checkpoint");
            std::memcpy(data, image.data() + at, size);
        }
        at += size;
    }

    void pages(void *data, std::size_t size) override {
        // A first save rejected halfway through (e.g. inside a guest call)
        // may already have registered a prefix of the regions.
        if (saving() && index == regions.size()) {
            if (!memory.add(data, size)) throw std::runtime_error("invalid checkpoint memory range");
            regions.emplace_back(data, size);
        } else if (index >= regions.size() || regions[index] != std::pair{data, size}) {
            throw std::logic_error("checkpoint memory moved");
        }
        ++index;
    }

    void transfer() {
        machine_state(*this);
        if (saving()) image.resize(at);
        if (at != image.size() || index != regions.size()) throw std::logic_error("checkpoint layout changed");
    }

    std::size_t at = 0, index = 0;
};

} // namespace

bool save(bool live) {
    if (active) return false;
    try {
        Checkpoint(true).transfer();
        if (!memory.begin()) throw std::runtime_error("page tracking unavailable");
        checkpoint_dispatch(true);
        active = true;
        predicting = !live;
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[snapshot] %s\n", e.what());
        memory.discard();
        return false;
    }
}

void restore() {
    if (!active) throw std::logic_error("no active checkpoint");
    memory.rollback();
    Checkpoint(false).transfer();
    checkpoint_dispatch(false);
    predicting = active = false;
}

void commit() {
    if (!active || predicting) throw std::logic_error("no live checkpoint");
    memory.discard();
    active = false;
}

void discard() {
    if (active) restore();
    memory.discard();
}

std::size_t dirty_pages() { return memory.dirty_pages(); }

} // namespace snapshot
} // namespace ps2
