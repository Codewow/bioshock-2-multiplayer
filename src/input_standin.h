#pragma once
// A stand-in DirectInput device for when the PC has no mouse (or keyboard). The game's startup code creates
// the system mouse and uses it without checking the result, so with no mouse attached it crashes (2026-12-29,
// remote streaming with nothing plugged in). The stand-in accepts every setup call and never has input.
#include <windows.h>

namespace coop {
enum class StandInKind { Mouse, Keyboard };

// A new stand-in device with one reference: an IDirectInputDevice8W* if wide, else an IDirectInputDevice8A*
// (the version the game's IDirectInput8 hands out). Null if out of memory.
void* CreateStandInDevice(StandInKind kind, bool wide);
// dev is a live DirectInput device (real or stand-in).
bool IsStandInDevice(const void* dev);

// Optional: run after each stand-in read with its result, as the input isolation does for real devices
// (blocking in the background, test injection). cap = the caller's buffer size in items.
using StandInStateHook = HRESULT (*)(void* dev, DWORD cb, void* data, HRESULT hr);
using StandInDataHook = HRESULT (*)(void* dev, DWORD cb, void* buf, DWORD* inOut, DWORD flags, DWORD cap, HRESULT hr);
void SetStandInReadHooks(StandInStateHook state, StandInDataHook data);

// IIDs (the same values as dinput.h, kept here so no GUID library is needed).
extern const GUID kIID_IDirectInput8A, kIID_IDirectInput8W, kIID_IDirectInputDevice8A, kIID_IDirectInputDevice8W;
}  // namespace coop
