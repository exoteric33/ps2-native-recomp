// Part of ps2-native-recomp, GPL-3.0-or-later.
// Linux: a window that is never shown, for tests of a renderer's swap chain. From SDL, as the runner's own window (host/window.cpp);
// SDL_VIDEODRIVER=x11 or wayland chooses the kind.
#pragma once

#include <SDL.h>
#include <SDL_syswm.h>

#include <cstdint>
#include <cstdio>

struct HiddenWindow {
    SDL_Window *sdl = nullptr;
    bool wayland = false;
    void *display = nullptr, *surface = nullptr;  // surface: Wayland
    std::uint64_t window = 0;                     // X11

    bool open(int width, int height) {
        SDL_SetMainReady();
        if (SDL_Init(SDL_INIT_VIDEO) == 0) sdl = SDL_CreateWindow("", 0, 0, width, height, SDL_WINDOW_HIDDEN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
        SDL_SysWMinfo info;
        SDL_VERSION(&info.version);
        if (!sdl || !SDL_GetWindowWMInfo(sdl, &info)) {
            std::printf("no window: %s\n", SDL_GetError());
            return false;
        }
#if defined(SDL_VIDEO_DRIVER_X11)
        if (info.subsystem == SDL_SYSWM_X11) {
            display = info.info.x11.display;
            window = static_cast<std::uint64_t>(info.info.x11.window);
        }
#endif
#if defined(SDL_VIDEO_DRIVER_WAYLAND)
        if (info.subsystem == SDL_SYSWM_WAYLAND) {
            wayland = true;
            display = info.info.wl.display;
            surface = info.info.wl.surface;
        }
#endif
        std::printf("a hidden %s window\n", SDL_GetCurrentVideoDriver());
        return display && (window || surface);
    }
    void resize(int width, int height) {
        SDL_SetWindowSize(sdl, width, height);
        SDL_PumpEvents();
    }
};
