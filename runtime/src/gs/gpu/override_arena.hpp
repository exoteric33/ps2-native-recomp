// SPDX-License-Identifier: GPL-3.0-or-later
// Free-list VRAM override arena for resident texture pack replacements.
// The arena of the texture replacements: the decoded pixels of the live .png overrides and of the pack replacements.
// A block is freed when its replacement is evicted and its range goes to the free list for the next one. A reset of the whole arena
// instead threw every replacement away: a 4x pack of a game holds 73 replacements (73 MiB) in an arena of 76 MiB, so the reset came
// back every few frames, every frame decoded and uploaded all 73 replacements again, and the textures that did not fit showed the
// native art.
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ps2::gs::gpu {

struct OverrideBlock {
    std::uint32_t rel = 0;        // the first word of the block, counted from the start of the arena
    std::uint32_t words = 0;
    std::uint64_t last_frame = 0; // the frame that last drew it; the block drawn least recently goes first
    std::string pack_key;         // the pack file (plus region) the block belongs to ("" for a live .png override)
    std::uint64_t tex_key = 0;    // the live .png texture the block belongs to (0 for a pack entry)
};

class OverrideArena {
public:
    void configure(std::uint32_t capacity_words) {
        capacity_ = capacity_words;
        reset();
    }
    void reset() {
        blocks_.clear();
        free_.clear();
        if (capacity_) free_.push_back({0, capacity_, false});
    }
    std::uint32_t capacity() const { return capacity_; }
    std::uint32_t used() const {
        std::uint32_t left = 0;
        for (const auto &r : free_) left += r.words;
        return capacity_ - left;
    }
    std::size_t resident() const { return blocks_.size(); }

    // Takes a range for a replacement: the first range of the free list that holds it. reused says the range comes from an evicted
    // block, so the caller waits for the GPU before it writes over pixels a pending draw may still read.
    bool take(std::uint32_t words, std::uint32_t &out_rel, bool &reused) {
        reused = false;
        for (std::size_t i = 0; i < free_.size(); ++i) {
            auto &blk = free_[i];
            if (blk.words < words) continue;
            out_rel = blk.rel;
            reused = blk.written;
            if (blk.words == words) {
                free_.erase(free_.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                blk.rel += words;
                blk.words -= words;
            }
            return true;
        }
        return false;
    }

    // Frees a block; its range goes to the free list, joined with the ranges next to it, so the room of two evicted blocks can hold one
    // block. The block itself is gone afterwards.
    void release(OverrideBlock *block) {
        if (!block) return;
        const std::uint32_t rel = block->rel, words = block->words;
        bool found = false;
        for (std::size_t i = 0; i < blocks_.size(); ++i) {
            if (blocks_[i].get() == block) {
                blocks_.erase(blocks_.begin() + static_cast<std::ptrdiff_t>(i));
                found = true;
                break;
            }
        }
        if (!found) return;  // the block is not in the arena: its range must not go to the free list a second time
        std::size_t at = 0;
        while (at < free_.size() && free_[at].rel < rel) ++at;
        free_.insert(free_.begin() + static_cast<std::ptrdiff_t>(at), {rel, words, true});
        if (at > 0 && free_[at - 1].rel + free_[at - 1].words == free_[at].rel) {
            free_[at - 1].words += free_[at].words;
            free_[at - 1].written = free_[at - 1].written || free_[at].written;
            free_.erase(free_.begin() + static_cast<std::ptrdiff_t>(at));
            --at;
        }
        if (at + 1 < free_.size() && free_[at].rel + free_[at].words == free_[at + 1].rel) {
            free_[at].words += free_[at + 1].words;
            free_[at].written = free_[at].written || free_[at + 1].written;
            free_.erase(free_.begin() + static_cast<std::ptrdiff_t>(at + 1));
        }
    }

    // Reserves room for a replacement: evicts the blocks drawn least recently (never one the frame in the making draws) until the room is
    // there. The evicted blocks are reported so the caller can drop the replacements that pointed at them.
    bool reserve(std::uint32_t words, std::uint64_t frame, const std::string &pack_key, std::uint64_t tex_key,
                 OverrideBlock *&out_block, std::uint32_t &out_rel, bool &reused, std::vector<OverrideBlock> &evicted) {
        if (words > capacity_) return false;  // it can never fit
        if (!take(words, out_rel, reused)) {
            if (!make_room(words, frame, evicted)) return false;  // the room cannot be made: the replacements that are there stay
            if (!take(words, out_rel, reused)) return false;
        }
        auto block = std::make_unique<OverrideBlock>();
        block->rel = out_rel;
        block->words = words;
        block->last_frame = frame;
        block->pack_key = pack_key;
        block->tex_key = tex_key;
        out_block = block.get();
        blocks_.push_back(std::move(block));
        return true;
    }

private:
    // Makes room for a request by evicting the blocks drawn least recently (never one the frame in the making draws). The victims are
    // chosen before any of them is released: a request that cannot fit leaves the replacements that are there alone.
    bool make_room(std::uint32_t words, std::uint64_t frame, std::vector<OverrideBlock> &evicted) {
        std::vector<OverrideBlock *> victims;
        for (const auto &b : blocks_) {
            if (b->last_frame < frame) victims.push_back(b.get());
        }
        std::stable_sort(victims.begin(), victims.end(),
                         [](const OverrideBlock *a, const OverrideBlock *b) { return a->last_frame < b->last_frame; });
        // Merge each victim into the interval map once: no re-sorting of the whole span list per victim.
        std::map<std::uint32_t, std::uint32_t> merged;
        std::uint32_t largest = 0;
        for (const auto &r : free_) {
            merged[r.rel] = r.rel + r.words;
            largest = std::max(largest, r.words);
        }
        const auto add_span = [&](std::uint32_t start, std::uint32_t end) {
            auto it = merged.lower_bound(start);
            if (it != merged.begin()) {
                auto prev = std::prev(it);
                if (prev->second >= start) {
                    start = prev->first;
                    end = std::max(end, prev->second);
                    merged.erase(prev);
                }
            }
            it = merged.lower_bound(start);
            while (it != merged.end() && it->first <= end) {
                end = std::max(end, it->second);
                it = merged.erase(it);
            }
            merged[start] = end;
            largest = std::max(largest, end - start);
        };
        std::size_t need = 0;
        for (std::size_t n = 0; n < victims.size(); ++n) {
            add_span(victims[n]->rel, victims[n]->rel + victims[n]->words);
            if (largest >= words) { need = n + 1; break; }
        }
        if (!need) return false;  // the room cannot be made
        std::unordered_set<OverrideBlock *> gone;
        for (std::size_t n = 0; n < need; ++n) {
            evicted.push_back(*victims[n]);
            gone.insert(victims[n]);
            free_.push_back({victims[n]->rel, victims[n]->words, true});
        }
        blocks_.erase(std::remove_if(blocks_.begin(), blocks_.end(),
                                     [&](const auto &b) { return gone.count(b.get()) != 0; }),
                      blocks_.end());
        std::sort(free_.begin(), free_.end(), [](const FreeRange &a, const FreeRange &b) { return a.rel < b.rel; });
        std::vector<FreeRange> joined;
        for (const FreeRange &r : free_) {
            if (!joined.empty() && joined.back().rel + joined.back().words == r.rel) {
                joined.back().words += r.words;
                joined.back().written = joined.back().written || r.written;
            } else {
                joined.push_back(r);
            }
        }
        free_.swap(joined);
        return true;
    }

    struct FreeRange {
        std::uint32_t rel = 0;
        std::uint32_t words = 0;
        bool written = false;  // the range holds pixels a pending draw may still read
    };
    std::uint32_t capacity_ = 0;
    std::vector<std::unique_ptr<OverrideBlock>> blocks_;
    std::vector<FreeRange> free_;  // the ranges the arena has left, sorted and joined
};

}  // namespace ps2::gs::gpu
