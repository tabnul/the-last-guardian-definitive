// tlg: the game window. Created by the VideoOut driver on first open; the
// event pump runs on the port's window thread (see window.cpp).
#pragma once
#include <atomic>
#include "base/types.h"

struct SDL_Window;
union SDL_Event;

namespace Frontend {

enum class WindowSystemType : u8 { Headless, Windows, X11, Wayland, Metal };

struct WindowSystemInfo {
    void* display_connection = nullptr;
    void* render_surface = nullptr;
    float render_surface_scale = 1.0f;
    WindowSystemType type = WindowSystemType::Headless;
};

/// Who else looks at the window's events: the menu, the developer keys and the game's quit. As it stands nobody does. Window thread only.
struct WindowListener {
    virtual ~WindowListener() = default;
    /// At the start of each pump, before the first event
    virtual void BeforeEvents(SDL_Window* /*window*/) {}
    /// A developer key: true when the event is used up. Asked before F11 and before HandleEvent
    virtual bool DeveloperKey(const SDL_Event& /*event*/) { return false; }
    /// The menu: true when the event is used up. Asked before the game's mouse
    virtual bool HandleEvent(const SDL_Event& /*event*/) { return false; }
    /// Whether the menu takes the mouse from the game now
    virtual bool CapturesInput() { return false; }
    /// The player closed the window: whether the game was already asked to quit, and asking it
    virtual bool QuitRequested() { return false; }
    virtual void RequestQuit() {}
};

class WindowSDL {
public:
    /// `listener` must live as long as the window
    WindowSDL(s32 width, s32 height, const char* title, WindowListener& listener);
    ~WindowSDL();
    s32 GetWidth() const { return width.load(std::memory_order_relaxed); }
    s32 GetHeight() const { return height.load(std::memory_order_relaxed); }
    SDL_Window* GetSDLWindow() const { return window; }
    WindowSystemInfo GetWindowInfo() const { return window_info; }
    bool IsOpen() const { return is_open.load(std::memory_order_relaxed); }
    /// Processes pending window events. Returns false once the user closed the window.
    bool PollEvents();

private:
    std::atomic<s32> width, height;
    std::atomic<bool> is_open{true};
    int display_mode = -1; ///< applied TlgSettings display mode (window thread)
    void ApplyDisplayMode(int mode);
    // Mouse for the game (tlggpu_mouse_take): relative mode while focused, the menu closed and
    // not released with Esc. Window thread only.
    bool focused{}, mouse_captured{}, mouse_released{};
    u32 mouse_swallow{}; ///< buttons whose release belongs to the click that took the mouse
    float wheel_x{}, wheel_y{};
    u64 mouse_test_start{}, mouse_test_last{}; ///< TLG_MOUSE_TEST: synthetic motion and clicks
    bool HandleMouse(const SDL_Event& event);
    void UpdateMouseCapture();
    /// Steam Deck, Desktop Mode: true for Steam's keyboard/mouse copy of the Deck's own controls.
    bool DropDeckEcho(const SDL_Event& event);
    void MouseTest();
    WindowListener& listener;
    SDL_Window* window{};
    WindowSystemInfo window_info{};
};

} // namespace Frontend
