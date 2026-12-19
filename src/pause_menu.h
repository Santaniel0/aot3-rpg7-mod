#pragma once
// [PauseMenu] In-game toggle of the whole mod in AOT3's Esc (pause) menu (research/pause_menu_re.md).
//
// Native path (preferred): a real 11th candidate row "Мод РПГ-7: ВКЛ / ВЫКЛ" appended to the game's
// own pause list (10 layout slots, the game fills 8..10). Mouse, keyboard and gamepad work exactly
// like the vanilla rows because the engine's own cursor controller drives it.
// Fallback path: when all 10 slots are taken (or the row could not be verified), a small panel is
// drawn by the overlay while the pause menu is really open; click it or press [F9].
//
// Contract: only rpg7::ModEnabled() / rpg7::SetModEnabled(on, "pause-menu") are used (mod_state.h).
#include <windows.h>
#include <cstdint>

namespace rpg7 {

// Installs the AOB-verified pause-menu hooks (fails closed, logs every skipped part).
// Call once from the init thread after the other hooks (see research/pause_menu_re.md, "Wiring").
bool InitPauseMenu(HMODULE hExe);

// User-fillable hint shown as an overlay toast right after a toggle from the pause menu
// (what reverts immediately vs. at the next mission load). Empty string = no toast.
extern const wchar_t* const kPauseToggleHintOff;
extern const wchar_t* const kPauseToggleHintOn;

// ---- Fallback panel (overlay + input side; any thread) ------------------------------------------
struct PausePanelInfo {
    bool wanted = false; // pause menu really open AND it has no native row
    bool modOn = true;   // current rpg7::ModEnabled()
};
PausePanelInfo GetPausePanelInfo();

// Panel rectangle in game-client pixels for a client of w x h (shared by renderer and hit test).
void GetPausePanelRect(int w, int h, float& x0, float& y0, float& x1, float& y1);

// Called by the mouse wrapper on a physical LMB press. If the panel is up and the cursor is over it,
// toggles the mod and returns true (the press must then be hidden from the game until released).
bool PausePanelTryClick();

// True while the pause menu UI is open (heartbeat from the menu's own per-frame update).
bool PauseMenuOpen();

} // namespace rpg7
