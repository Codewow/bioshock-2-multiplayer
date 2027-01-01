#pragma once

namespace coop {
// With multiple instances allowed (and [Testing] BackgroundInput=0), only the foreground copy
// receives keyboard, mouse and gamepad input. Call once from DllMain after LoadConfig.
void InstallInputIsolation();
// Holds a key (DIK scan code) down for ms through the DirectInput keyboard, also in the background (autopilot).
void InjectKey(int dikScan, int ms, int vk = 0);
// Tests: queued DirectInput events on the devices the game reads ("mouse0 150", "move -5 143", "key 21 120").
void InputInjectCommand(const char* args);
// Game thread, any time after startup (loads/hooks XInput).
void InstallXInputIsolation();
// Called by the dinput8 proxy with each IDirectInput8 the game creates (wide: the W interface was asked for).
void OnDirectInputCreated(void* directInput8, bool wide);

// UI input capture (multiplayer menu). While on, the game sees no keyboard/mouse/gamepad input
// through DirectInput, raw input, Get(Async)KeyState or XInput. Any thread.
void SetUiInputCapture(bool on);
// Debug: turn isolation off per path (bits: 1 keys, 2 raw, 4 XInput, 8 DI state, 16 DI data, 32 cursor).
void SetIsolationOffMask(int mask);
bool UiInputCaptured();
// Mouse movement/buttons the game's mouse device produced while captured (DirectInput, or raw
// input if the game never polled a DirectInput mouse). Taking resets the deltas.
struct UiMouseInput {
    long dx = 0, dy = 0, wheel = 0;
    bool buttons[3] = {};
    bool buttonsKnown = false;  // buttons[] reflect real device state
    bool valid = false;         // anything arrived since the last take
};
UiMouseInput TakeUiMouseInput();
}  // namespace coop
