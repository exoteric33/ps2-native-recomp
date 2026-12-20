#include "ps2/usb_hid.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>

namespace ps2::usb_hid {

namespace {

struct HidState {
    std::mutex mu;
    std::uint8_t modifiers = 0;
    std::array<std::uint8_t, 6> keys{};
    std::array<std::uint8_t, 8> last_kbd_report{};
    bool kbd_polled = false;

    std::uint8_t mouse_buttons = 0;
    std::uint8_t last_mouse_buttons = 0;
    int mouse_dx = 0;
    int mouse_dy = 0;
    int mouse_wheel = 0;
    bool mouse_polled = false;
};

std::atomic<bool> g_passthrough{false};

HidState& state() {
    static HidState s;
    return s;
}

std::int8_t drain_clamped(int& accum) {
    const int clamped = std::clamp(accum, -127, 127);
    accum -= clamped;
    return static_cast<std::int8_t>(clamped);
}

std::uint8_t sdl_mouse_button_mask(int button) {
    switch (button) {
        case 1: return 0x01;  // SDL_BUTTON_LEFT   -> HID bit 0
        case 3: return 0x02;  // SDL_BUTTON_RIGHT  -> HID bit 1
        case 2: return 0x04;  // SDL_BUTTON_MIDDLE -> HID bit 2
        case 4: return 0x08;  // SDL_BUTTON_X1     -> HID bit 3
        case 5: return 0x10;  // SDL_BUTTON_X2     -> HID bit 4
        default: return 0x00;
    }
}

}  // namespace

void set_passthrough(bool enabled) {
    g_passthrough.store(enabled, std::memory_order_release);
    if (!enabled) {
        reset();
    }
}

bool is_passthrough() {
    return g_passthrough.load(std::memory_order_acquire);
}

void reset() {
    HidState& s = state();
    std::lock_guard<std::mutex> lock(s.mu);
    s.modifiers = 0;
    s.keys.fill(0);
    s.last_kbd_report.fill(0);
    s.kbd_polled = false;
    s.mouse_buttons = 0;
    s.last_mouse_buttons = 0;
    s.mouse_dx = 0;
    s.mouse_dy = 0;
    s.mouse_wheel = 0;
    s.mouse_polled = false;
}

std::uint8_t sdl_scancode_to_hid_usage(int sdl_scancode) {
    // SDL2 scancodes are defined directly from USB HID Usage Page 0x07.
    if (sdl_scancode >= 0x04 && sdl_scancode <= 0x65) {
        return static_cast<std::uint8_t>(sdl_scancode);
    }
    if (sdl_scancode >= 0xE0 && sdl_scancode <= 0xE7) {
        return static_cast<std::uint8_t>(sdl_scancode);
    }
    return 0;
}

std::uint8_t hid_usage_to_modifier_mask(std::uint8_t usage) {
    if (usage >= 0xE0 && usage <= 0xE7) {
        return static_cast<std::uint8_t>(1u << (usage - 0xE0));
    }
    return 0;
}

void push_key(int sdl_scancode, bool down) {
    const std::uint8_t usage = sdl_scancode_to_hid_usage(sdl_scancode);
    if (usage == 0) {
        return;
    }

    HidState& s = state();
    std::lock_guard<std::mutex> lock(s.mu);

    const std::uint8_t mod_mask = hid_usage_to_modifier_mask(usage);
    if (mod_mask != 0) {
        if (down) {
            s.modifiers |= mod_mask;
        } else {
            s.modifiers &= static_cast<std::uint8_t>(~mod_mask);
        }
        return;
    }

    if (down) {
        // Ignore if already held.
        for (std::uint8_t k : s.keys) {
            if (k == usage) {
                return;
            }
        }
        // Place in first empty slot (6-key rollover).
        for (std::uint8_t& k : s.keys) {
            if (k == 0) {
                k = usage;
                return;
            }
        }
    } else {
        // Remove and compact.
        for (std::size_t i = 0; i < s.keys.size(); ++i) {
            if (s.keys[i] == usage) {
                for (std::size_t j = i + 1; j < s.keys.size(); ++j) {
                    s.keys[j - 1] = s.keys[j];
                }
                s.keys.back() = 0;
                return;
            }
        }
    }
}

void push_mouse_motion(int dx, int dy) {
    if (dx == 0 && dy == 0) {
        return;
    }
    HidState& s = state();
    std::lock_guard<std::mutex> lock(s.mu);
    s.mouse_dx += dx;
    s.mouse_dy += dy;
}

void push_mouse_button(int button, bool down) {
    const std::uint8_t mask = sdl_mouse_button_mask(button);
    if (mask == 0) {
        return;
    }
    HidState& s = state();
    std::lock_guard<std::mutex> lock(s.mu);
    if (down) {
        s.mouse_buttons |= mask;
    } else {
        s.mouse_buttons &= static_cast<std::uint8_t>(~mask);
    }
}

void push_mouse_wheel(int dy) {
    if (dy == 0) {
        return;
    }
    HidState& s = state();
    std::lock_guard<std::mutex> lock(s.mu);
    s.mouse_wheel += dy;
}

bool poll_keyboard_report(std::uint8_t out[8]) {
    HidState& s = state();
    std::lock_guard<std::mutex> lock(s.mu);

    std::array<std::uint8_t, 8> report{};
    report[0] = s.modifiers;
    report[1] = 0;
    for (std::size_t i = 0; i < s.keys.size(); ++i) {
        report[2 + i] = s.keys[i];
    }

    std::memcpy(out, report.data(), report.size());
    const bool changed = !s.kbd_polled || (report != s.last_kbd_report);
    s.last_kbd_report = report;
    s.kbd_polled = true;
    return changed;
}

bool poll_mouse_report(std::uint8_t out[4]) {
    HidState& s = state();
    std::lock_guard<std::mutex> lock(s.mu);

    const std::int8_t dx = drain_clamped(s.mouse_dx);
    const std::int8_t dy = drain_clamped(s.mouse_dy);
    const std::int8_t wheel = drain_clamped(s.mouse_wheel);

    out[0] = s.mouse_buttons;
    out[1] = static_cast<std::uint8_t>(dx);
    out[2] = static_cast<std::uint8_t>(dy);
    out[3] = static_cast<std::uint8_t>(wheel);

    const bool changed = !s.mouse_polled || (s.mouse_buttons != s.last_mouse_buttons) ||
                         (dx != 0) || (dy != 0) || (wheel != 0);
    s.last_mouse_buttons = s.mouse_buttons;
    s.mouse_polled = true;
    return changed;
}

}  // namespace ps2::usb_hid
