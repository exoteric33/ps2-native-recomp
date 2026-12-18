// The arena of the texture replacements (runtime/src/gs/gpu/override_arena.hpp): the blocks it holds, the order the eviction follows and
// the ranges the evicted blocks leave. No game and no graphics card needed: ninja ps2arenatest
#include "gs/gpu/override_arena.hpp"

#include <cstdio>
#include <vector>

using namespace ps2::gs::gpu;

int main()
{
    int failures = 0;
    const auto check = [&failures](bool ok, const char *what) {
        if (!ok) {
            std::printf("FAIL %s\n", what);
            ++failures;
        }
    };

    // Three blocks of 4 words in an arena of 16 words: they fill it, each at its own place.
    OverrideArena arena;
    arena.configure(16);
    OverrideBlock *a = nullptr, *b = nullptr, *c = nullptr, *d = nullptr;
    std::uint32_t rel = 0;
    bool reused = false;
    std::vector<OverrideBlock> evicted;
    check(arena.reserve(4, 1, "a", 0, a, rel, reused, evicted), "reserve the first block");
    check(a && a->rel == 0 && !reused, "the first block starts at the beginning of the arena");
    check(arena.reserve(4, 1, "b", 0, b, rel, reused, evicted), "reserve the second block");
    check(b && b->rel == 4, "the second block follows the first");
    check(arena.reserve(4, 1, "c", 0, c, rel, reused, evicted), "reserve the third block");
    check(c && c->rel == 8, "the third block follows the second");
    check(arena.used() == 12 && arena.resident() == 3, "the arena counts the words it holds and the blocks in it");

    // A block of 8 words does not fit next to the three: the two blocks drawn least recently leave, their ranges join, and the new block
    // takes them.
    evicted.clear();
    check(!arena.reserve(20, 2, "big", 0, d, rel, reused, evicted), "a block bigger than the arena is refused");
    check(arena.resident() == 3 && evicted.empty(), "a block that can never fit leaves the arena alone");
    check(arena.reserve(8, 2, "big", 0, d, rel, reused, evicted), "the arena makes room by evicting the oldest blocks");
    check(evicted.size() == 2 && evicted[0].pack_key == "a" && evicted[1].pack_key == "b",
          "the two blocks drawn least recently leave");
    check(d && d->rel == 0 && reused, "the joined range holds the new block");
    check(arena.resident() == 2 && arena.used() == 12, "the arena holds the same words after the eviction");

    // A block the frame in the making draws is never taken: the draws of that frame read it.
    c->last_frame = 7;
    d->last_frame = 7;
    evicted.clear();
    check(!arena.reserve(16, 7, "e", 0, a, rel, reused, evicted), "no block is taken while every block is in use");
    check(evicted.empty() && arena.resident() == 2, "nothing is evicted while every block is in use");
    check(arena.reserve(4, 7, "e", 0, a, rel, reused, evicted), "the room that is left is taken without an eviction");
    check(evicted.empty() && a && a->rel == 12, "the new block takes the range the arena had left");

    // A block freed by hand leaves its range for the next one.
    arena.configure(16);
    evicted.clear();
    check(arena.reserve(8, 1, "x", 7, a, rel, reused, evicted), "reserve a block to free by hand");
    arena.release(a);
    check(arena.resident() == 0 && arena.used() == 0, "the freed block is gone and its words are free");
    check(arena.reserve(8, 2, "y", 0, b, rel, reused, evicted), "the freed range holds the next block");
    check(b && b->rel == 0 && reused, "the next block takes the range the freed block left");

    // A request that cannot fit leaves the replacements that are there alone: the room is checked before a block is thrown away.
    arena.configure(16);
    evicted.clear();
    check(arena.reserve(8, 2, "protected", 0, a, rel, reused, evicted), "reserve the block the frame in the making draws");
    check(arena.reserve(4, 1, "old", 0, b, rel, reused, evicted), "reserve the block drawn earlier");
    evicted.clear();
    check(!arena.reserve(12, 2, "too big", 0, c, rel, reused, evicted), "a request that cannot fit is refused");
    check(evicted.empty() && arena.resident() == 2, "the block that does not make room is not thrown away");
    check(b && b->rel == 8 && b->pack_key == "old", "the old block is still there");

    // Thousands of small fragmented replacements exercise the linear-map/batch-eviction path without quadratic re-sorting.
    arena.configure(2048);
    evicted.clear();
    bool reserved_all = true;
    for (std::uint32_t i = 0; i < 2048; ++i) {
        if (!arena.reserve(1, 1, "small", 0, a, rel, reused, evicted)) { reserved_all = false; break; }
    }
    check(reserved_all && arena.resident() == 2048, "reserve 2048 small blocks");
    evicted.clear();
    check(arena.reserve(2048, 2, "joined", 0, d, rel, reused, evicted), "join 2048 evicted blocks in one batch");
    check(evicted.size() == 2048 && arena.resident() == 1 && arena.used() == 2048 && d && d->rel == 0,
          "batch eviction returns every range and preserves accounting");

    std::printf(failures ? "FAILURES %d\n" : "OK\n", failures);
    return failures ? 1 : 0;
}
