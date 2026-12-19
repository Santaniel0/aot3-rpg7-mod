#pragma once

#include "camera_hook.h"
#include "equip_hook.h"
#include <windows.h>
#include <cstdint>
#include <string>

namespace rpg7 {

// Starts the click-through per-pixel-alpha PGO-7V optical sight & minimal HUD overlay
// (layered window locked to the AOT3.exe client area; never takes focus or input).
bool InitAdsOverlay();

// Cleanly destroys the overlay thread and window on DLL detach.
void ShutdownAdsOverlay();

// Passes the live BazookaState into the overlay renderer (lock-free, thread-safe).
void SetOverlayBazookaState(BazookaState state);

// Wakes the overlay thread immediately when scope, flash, toast, hint, or pause panel activates.
void WakeAdsOverlay();

// Russian HUD label for a Windows VK code ("5", "Мышь4", "Мышь5", "ЛКМ", "ПКМ", ...).
std::wstring FormatVkShortName(int vk);

// Full key-hint line built from the live config (log / F10 toast), e.g.
// "[Мышь4]/[6] Прицел • [ЛКМ в прицеле]/[Мышь5] Огонь • [5] Убрать".
std::wstring BuildControlsHint(bool includeDrawVerb);

// Compact hint shown once on draw, e.g. "[Мышь4] прицел · [ЛКМ]/[Мышь5] огонь · [5] убрать".
// Bracketed parts are rendered as small key caps.
std::wstring BuildCompactHint();

// Small top-center status toast (F9/F10/stow ...). Bracketed parts render as key caps.
void ShowOverlayToast(const wchar_t* text, float durationSec = 2.0f);

// Small bottom-center key hint that fades in, holds, and fades out (hidden while scoped).
void ShowOverlayHint(const wchar_t* text, float durationSec = 3.5f);

// Offline preview / test hook: renders exactly what the overlay window would show for the given
// state into a caller-provided premultiplied BGRA buffer (w*h pixels). hintAge = seconds since the
// hint appeared (<0 = no hint), toastRemaining = seconds left on the toast (<=0 = none).
bool RenderOverlayPreview(int w, int h, const CameraFxState& fx, BazookaState st,
                          const wchar_t* hint, float hintAge, float hintDuration,
                          const wchar_t* toast, float toastRemaining,
                          uint32_t* outPremulBGRA);

// [PauseMenu] Offline preview of the pause-menu fallback panel alone into a premultiplied BGRA buffer
// (the panel is placed by GetPausePanelRect for a w x h client).
bool RenderPausePanelPreview(int w, int h, bool modOn, float alpha, uint32_t* outPremulBGRA);

} // namespace rpg7
