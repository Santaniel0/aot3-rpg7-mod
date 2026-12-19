#pragma once
// Master runtime on/off switch of the RPG-7 mod.
// CONTRACT between the in-game pause-menu toggle (pause_menu.*) and every subsystem.
// Owner of the implementation (mod_state.cpp): the "off-switch" agent. The pause-menu side only calls
// ModEnabled() / SetModEnabled(); it never touches GetConfig().enabled directly.
#include <cstdint>

namespace rpg7 {

// Current state. Lock-free, callable from any thread and from per-frame hooks.
bool ModEnabled();

// Switch the mod on/off at runtime. `source` is a short log tag ("pause-menu", "hotkey", "ini").
// Thread-safe and idempotent (setting the current value is a no-op: no log, no listeners, no write).
// Listeners run synchronously on the calling thread: they must be short and must not call into the
// game; anything that needs the game thread is deferred to the subsystem's own tick.
// persist=true writes [General] Enabled=0/1 back to rpg7_mod.ini (best effort, logged on failure).
void SetModEnabled(bool on, const char* source, bool persist = true);

// Incremented on every effective change, so per-frame code can detect transitions cheaply.
uint32_t ModStateGeneration();

// Transition callback; register during init only (max 16, returns false when full).
using ModStateListener = void (*)(bool on);
bool AddModStateListener(ModStateListener cb);

// Called once from init right after LoadConfig(): seeds the state from the INI value.
void InitModState();

} // namespace rpg7
