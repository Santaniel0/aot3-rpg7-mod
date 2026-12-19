#pragma once

#include <windows.h>
#include <cstdint>

namespace rpg7 {

// Installs the AOB-verified x64 inline hook on Katana Engine's
// SetPartsModelGroupVisibility (RVA 0xF75D10, 16-byte zero-RIP-relative prologue).
//
// Provides two core runtime features:
//   1. TRUE Titan Head Decapitation:
//      The exact frame a Titan's nape breaks or is killed (P_Nape_01/P_Nape_02 shown or
//      P_Nape_00 hidden), immediately hides P_Head (0x5526a88f) + P_Face (0x8d3d4e4c) +
//      P_Hair_00/01 (0x6e55f9d2 / 0x629f6af1) and prevents data0[455] from re-showing
//      the head while the Titan collapses! Safely clears handle when P_Nape_00 reappears.
//   2. Frame-Exact Engine Launch Detection:
//      Detects real in-engine Thunder Spear / RPG-7 shots when a single visible warhead
//      part (P_R_TS..03 / P_L_TS..03) transitions 1 -> 0 (works for KBM and controllers).
bool InstallDecapHook(HMODULE hExe);

// Returns true if a new Titan head decapitation occurred since the last check.
bool ConsumeDecapEvent(ULONGLONG* outTickMs = nullptr);

// Returns true if an in-engine Thunder Spear / RPG-7 launch was detected since the last check.
bool ConsumeEngineLaunchEvent(ULONGLONG* outTickMs = nullptr);

// Optional: tell the decap gate ([Combat] DecapRequiresRpgShot / DecapLaunchWindowSec) that an
// RPG shot was fired from another detector (key fire, unlock hook). Thread-safe, lock-free.
// Without any launch signal the gate fails open (any nape break bursts the head).
void NotifyRpgLaunch();

// Called by fx_bullet_hook at a REAL rocket detonation (engine game thread). Picks the tracked titan
// nearest to the blast (horizontal distance to its vertical axis) as the only titan allowed to lose its
// head for this rocket (nape break within 1.5 s). Returns hitTitan: nearest titan within ~9 m
// horizontally (engine units assumed cm; the log prints the raw distance for calibration).
bool DecapOnDetonation(const float* pos, ULONGLONG nowMs);

// Crosshair depth (fx_aim): nearest tracked titan (seen < 1 s ago) whose axis segment (root .. root + 20 m
// along its up vector) passes within maxPerp of the ray eye + t*dir (|dir| = 1), minT <= t <= maxT.
// Returns the smallest such t (engine units). Thread-safe.
bool DecapRayTitanDepth(const float* eye, const float* dir, float maxPerp, float minT, float maxT,
                        float* tOut, float* perpOut);

} // namespace rpg7
