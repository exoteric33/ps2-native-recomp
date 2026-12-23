#pragma once
// The short queue between a microphone and the game (host/mic.cpp): the sound device's own thread pushes, the thread that runs the game pulls.
// It has no SDL in it, so a test can use it alone (tests/usb_singstar.cpp).
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace ps2host {

class MicRing {
public:
    static constexpr int kRate = 48000;
    static constexpr int kMax = kRate / 10;        // 100 ms: more than this is waiting only when the game does not listen, or runs slower than real time
    static constexpr int kKeep = kRate * 3 / 100;  // 30 ms: what stays then, and what has to be there before the game gets the first sample. The
                                                   // game asks for a whole picture's worth (17 ms) at once and a device delivers about 11 ms at a time.

    // `channels` interleaved channels; the first two are kept. A device with one channel has nothing for player 2.
    void push(const std::int16_t *in, int frames, int channels) {
        if (channels < 1 || frames < 1) return;
        const std::lock_guard<std::mutex> lock(mutex_);
        channels_ = channels;
        for (int i = 0; i < frames; ++i) {
            const std::int16_t *f = in + static_cast<std::ptrdiff_t>(i) * channels;
            buffer_[static_cast<std::size_t>((first_ + count_) % kMax)] = {f[0], channels > 1 ? f[1] : std::int16_t{0}};
            if (count_ < kMax) ++count_;
            else {  // full: the oldest sound goes
                first_ = (first_ + 1) % kMax;
                late_ = true;
            }
        }
    }

    // Fills `frames` stereo frames, with silence where there is no sound. Returns the number of channels of the device (0: it has sent nothing yet).
    int pull(std::int16_t *out, int frames) {
        std::fill(out, out + 2 * static_cast<std::ptrdiff_t>(frames), std::int16_t{0});
        const std::lock_guard<std::mutex> lock(mutex_);
        if (late_ && count_ > kKeep) {
            first_ = (first_ + count_ - kKeep) % kMax;
            count_ = kKeep;
        }
        late_ = false;
        if (!running_ && count_ < kKeep) return channels_;
        const int n = std::min(frames, count_);
        for (int i = 0; i < n; ++i) {
            const auto &f = buffer_[static_cast<std::size_t>((first_ + i) % kMax)];
            out[2 * i] = f[0];
            out[2 * i + 1] = f[1];
        }
        first_ = (first_ + n) % kMax;
        count_ -= n;
        running_ = n == frames;  // ran dry: gather 30 ms again instead of one gap after the other
        return channels_;
    }

    void clear() {
        const std::lock_guard<std::mutex> lock(mutex_);
        first_ = count_ = channels_ = 0;
        running_ = late_ = false;
    }

private:
    std::mutex mutex_;
    std::array<std::array<std::int16_t, 2>, kMax> buffer_{};
    int first_ = 0, count_ = 0, channels_ = 0;
    bool running_ = false, late_ = false;
};

}
