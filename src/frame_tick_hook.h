#pragma once
// [Round 8b] Thunder-Spear-independent game-thread tick for the RPG-7 mod.
//
// Before: the ONLY game-thread tick was Hook_CanFireThunderSpear filtered to the two Thunder-Spear HUD
// widget call sites (0x142BD8891 / 0x142C22901). Those widgets only update when the TS HUD widget exists,
// so in missions where vanilla Thunder Spears are locked OnEquipMainThreadTick never ran (no draw action,
// no fire, no player actor; test 01:04 log).
//
// Now: detour HudMgr_Update 0x14307ADC0 (rcx = HUD manager, xmm1 = dt) and tick ONLY when it is called from
// its per-frame call site in DataManager_Update 0x143371C80 (call at 0x143372201, rcx = [0x143F9AFA8]).
// That same HudMgr_Update calls the TS widget update 0x142BD8060 (at 0x14307AF4F, only if the widget
// [mgr+0x70] exists), which calls CanFireThunderSpear at 0x142BD8891 = the old tick site. So the new tick
// runs on the same thread, in the same frame phase, one call level higher, whether or not TS exist.
//
// The player actor comes from the engine's GetPlayerActor chain (0x1434024F0, read-only via
// ReadProcessMemory; layout pinned by its AOB): world = [[[top scene entry]+0x10]]+0x50,
// actor = [world+0x3E80] if its [+0x1F4] & 2 else [world+0x3E88]; validated as human (+0x1F4 & 0x40)
// with an ActionCtrl (+0x2D0).
//
// Fail closed: if any signature does not match, nothing is patched and the old TS-HUD path stays the only
// tick. While the frame tick is live (ticked < 250 ms ago) the TS-HUD path does not tick (dedupe).

#include <windows.h>
#include <cstdint>

namespace rpg7 {

// Installs the HudMgr_Update detour ([Equip] FrameTickHook=1). Returns true when installed.
bool InstallFrameTickHook(HMODULE hExe);

// Called by the TS-HUD path (unlock_hook.cpp) before it ticks: returns true when the frame tick
// delivered a tick within the last 250 ms, i.e. the HUD path must NOT tick again this frame.
// `hudActor` is only used for a rate-limited mismatch diagnostic. MAIN GAME THREAD ONLY.
bool FrameTickOwnsEquipTick(void* hudActor);

// Rate-limited "[EquipEngine] tick source=..." log (immediately on a source change, else every 30 s).
void NoteEquipTickSource(const char* source, void* actor);

} // namespace rpg7
