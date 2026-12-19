#pragma once

// DirectInput8 COM wrapper for AOT3.exe input (Agent B: controls & ADS).
//
// Evidence (research/controls_and_ads.md):
//   AOT3.exe reads keyboard AND mouse through DirectInput8 (IID_IDirectInput8A,
//   c_dfDIKeyboard @ .rdata 0x361C900, c_dfDIMouse2 @ 0x361C920, c_dfDIJoystick2 @ 0x361C940).
//   Mouse = IDirectInputDevice8A::GetDeviceState(sizeof(DIMOUSESTATE2)) polled every frame
//   (AOT3.exe+0xBB42A6 / +0xBB42ED); keyboard = buffered GetDeviceData (AOT3.exe+0xBB5138).
//   No GetAsyncKeyState / raw input / WM_*BUTTON* handling exists in the game.
//
// Because this DLL *is* the game's dinput8.dll, Proxy_DirectInput8Create wraps the returned
// IDirectInput8A, and every device it creates, with exact 1:1 forwarding wrappers. Only
// these things are ever changed:
//   1. Mouse GetDeviceState/GetDeviceData: rgbButtons[0] (LMB) is hidden from the game while the
//      RPG-7V scope is active, so an LMB "fire" click never doubles as a vanilla blade attack.
//      Masking is latched per physical press (no phantom press/release at scope edges).
//   2. [PauseMenu] An LMB press that starts on the pause-menu fallback toggle panel (shown only when
//      the pause list has no free row slot) toggles the mod and is hidden from the game until released.
//   3. [Round 8] MaskWhileDrawnVKs keys/buttons are hidden from the game while the RPG is in hand.
//   4. [Round 9] FreezeMoveWhileAiming: movement keys are held back while aiming / firing on the ground,
//      with synthetic release / re-press events so the game's key state never sticks.
//   Joystick data is never touched; keyboard/mouse data is otherwise only *observed*.
//
// Fail-closed: any unexpected interface/aggregation/allocation failure returns the real object.

#include <windows.h>
#include <cstdint>

namespace rpg7 {

// Wraps a freshly created IDirectInput8A (riid == IID_IDirectInput8A). Returns the pointer that
// must be handed back to the game (wrapper, or the original pointer on any failure).
void* WrapDirectInput8(void* realDirectInput8, REFIID riid);

// --- Observed physical state (true hardware state, BEFORE any masking) ---------------------

// Mouse button i (0=LMB, 1=RMB, 2=MMB, 3=Mouse4/XBUTTON1, 4=Mouse5/XBUTTON2) as last polled by
// the game. Returns false if not pressed or if the game has not polled the mouse within maxAgeMs.
bool DiMouseButtonDown(int index, uint32_t maxAgeMs = 250);

// True if the game polled a wrapped mouse within maxAgeMs.
bool DiMouseFresh(uint32_t maxAgeMs = 250);

// Keyboard key by DIK scan code (0..255) as observed from the game's buffered keyboard reads.
bool DiKeyDown(int dik, uint32_t maxAgeMs = 250);
bool DiKeyboardFresh(uint32_t maxAgeMs = 250);

// Clears observed keyboard/mouse state (call on focus loss so no key can stick).
void DiResetObservedState();

// Monotonic count of LMB presses that began while the scope was active (i.e. presses that were
// masked from the game). The input worker fires once per increment.
uint32_t DiScopedLmbPressCount();

// [Round 8] Number of key / button presses hidden from the game by [Input] MaskWhileDrawnVKs (diagnostics).
uint32_t DiDrawnMaskedPressCount();

// [Round 9] FreezeMoveWhileAiming diagnostics (monotonic): synthetic movement-key releases / re-presses sent to
// the game, and real movement-key events hidden from it while the lock was on.
void DiMoveLockCounts(uint32_t& releases, uint32_t& presses, uint32_t& hidden);

// Diagnostics for the worker thread to log (never logged from the game thread).
struct DiWrapStats {
    uint32_t wrappedInterfaces = 0;
    uint32_t wrappedDevices = 0;
    uint32_t mouseDevices = 0;
    uint32_t keyboardDevices = 0;
    uint32_t maskedLmbPresses = 0;
};
DiWrapStats GetDiWrapStats();

} // namespace rpg7
