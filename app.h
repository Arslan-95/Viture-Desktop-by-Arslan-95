// What the window (ui.cpp) and the part that draws in the glasses (main.cpp) share.
#pragma once
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>

struct Settings {
    std::atomic<bool> sixDof{true}, locked{true}, sharp{true}, predict{true};
    std::atomic<double> scale{1.0}, distance{2.0};  // times 1:1 pixels; metres
    std::atomic<bool> dark{false};  // laptop screen off; never saved, every launch starts with it on
    std::atomic<unsigned> recenter{0};              // every increment centers the screen once
};
constexpr double kScaleMin = 0.5, kScaleMax = 2.0, kDistMin = 0.5, kDistMax = 6.0;

enum class State { Off, WaitGlasses, Connecting, Busy, OtherGlasses, Running, NoDisplay, NoLaptop, Failed };
struct Status {
    std::atomic<State> state{State::Off};
    std::atomic<bool> tracking{false}, unstable{false};
    std::atomic<bool> dark{false};   // the laptop screen is off; whoever survives a crash turns it back on
    std::atomic<unsigned> beat{0};   // grows with every frame
    std::atomic<float> fps{0}, latencyMs{0};
    std::atomic<float> yaw{0}, pitch{0};  // where the head looks from the middle of the screen, radians
    std::atomic<unsigned> missed{0};
};

// The glasses are handled by a second process of the same exe (--engine). VITURE's library can hang while
// it lets the glasses go; then only that process is ended. This memory is shared by both.
struct Shared {
    Settings set;
    Status status;
    std::atomic<bool> stop{false};
    std::atomic<HWND> ui{nullptr};  // the window, if there is one
};
extern Shared* g_sh;

// Starts and ends the glasses process. None of these wait, except ScreenShutdown.
void ScreenInit();
void ScreenOn(bool on);
bool ScreenIsOn();
void ScreenRestart(bool frozen = false);  // frozen: do not wait for it to end nicely
void ScreenShutdown();
bool GlassesPlugged();

constexpr UINT WM_APP_SHOW = WM_APP + 1, WM_APP_TRAY = WM_APP + 2, WM_APP_QUIT = WM_APP + 3;
int RunUi(const wchar_t* dir);
