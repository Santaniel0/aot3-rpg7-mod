// Attack on Titan 3 (A.O.T. 3) — RPG-7V «АРГУМЕНТ-01» Runtime Mod
// Clean x64 dinput8.dll Proxy Entry Point
//
// Why dinput8.dll?
//   - Directly imported by AOT3.exe (single import: DirectInput8Create)
//   - NOT in Windows KnownDLLs
//   - Zero conflict with steam_api64.dll, sl.interposer.dll (DLSS/Streamline), or amd_ags_x64.dll
//   - Exact 6 exports matching C:\Windows\System32\dinput8.dll

#include "ads_overlay.h"
#include "camera_hook.h"
#include "decap_hook.h"
#include "decrypt_hook.h"
#include "equip_hook.h"
#include "frame_tick_hook.h"
#include "fx_director.h"
#include "hook_util.h"
#include "input_wrap.h"
#include "mod_config.h"
#include "mod_state.h"
#include "pause_menu.h"
#include "action_trace.h"
#include "equip_data_patch.h"
#include "self_blast_guard.h"
#include "sfx_player.h"
#include "unlock_hook.h"

#include <windows.h>
#include <unknwn.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>

namespace {

HMODULE g_realDinput8 = nullptr;
HMODULE g_selfMod = nullptr;
HANDLE g_workerThread = nullptr;
HANDLE g_stopEvent = nullptr;
std::atomic<bool> g_modRunning{false};
INIT_ONCE g_dinputInitOnce = INIT_ONCE_STATIC_INIT;

using DirectInput8Create_t  = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using DllCanUnloadNow_t     = HRESULT(WINAPI*)();
using DllGetClassObject_t   = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
using DllRegisterServer_t   = HRESULT(WINAPI*)();
using DllUnregisterServer_t = HRESULT(WINAPI*)();
using GetdfDIJoystick_t     = void*(WINAPI*)();

DirectInput8Create_t  pDirectInput8Create  = nullptr;
DllCanUnloadNow_t     pDllCanUnloadNow     = nullptr;
DllGetClassObject_t   pDllGetClassObject   = nullptr;
DllRegisterServer_t   pDllRegisterServer   = nullptr;
DllUnregisterServer_t pDllUnregisterServer = nullptr;
GetdfDIJoystick_t     pGetdfDIJoystick     = nullptr;

BOOL CALLBACK LoadRealDinput8Once(PINIT_ONCE, PVOID, PVOID*) {
    wchar_t sysDir[MAX_PATH]{};
    UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 16) return TRUE;

    std::wstring realPath = std::wstring(sysDir) + L"\\dinput8.dll";
    g_realDinput8 = LoadLibraryW(realPath.c_str());
    if (!g_realDinput8) return TRUE;

    pDirectInput8Create   = reinterpret_cast<DirectInput8Create_t>(reinterpret_cast<void*>(GetProcAddress(g_realDinput8, "DirectInput8Create")));
    pDllCanUnloadNow      = reinterpret_cast<DllCanUnloadNow_t>(reinterpret_cast<void*>(GetProcAddress(g_realDinput8, "DllCanUnloadNow")));
    pDllGetClassObject    = reinterpret_cast<DllGetClassObject_t>(reinterpret_cast<void*>(GetProcAddress(g_realDinput8, "DllGetClassObject")));
    pDllRegisterServer    = reinterpret_cast<DllRegisterServer_t>(reinterpret_cast<void*>(GetProcAddress(g_realDinput8, "DllRegisterServer")));
    pDllUnregisterServer  = reinterpret_cast<DllUnregisterServer_t>(reinterpret_cast<void*>(GetProcAddress(g_realDinput8, "DllUnregisterServer")));
    pGetdfDIJoystick      = reinterpret_cast<GetdfDIJoystick_t>(reinterpret_cast<void*>(GetProcAddress(g_realDinput8, "GetdfDIJoystick")));
    return TRUE;
}

void EnsureRealDinput8Loaded() {
    InitOnceExecuteOnce(&g_dinputInitOnce, LoadRealDinput8Once, nullptr, nullptr);
}

// Dynamic XInput loader (zero static dependency on xinput DLLs)
struct Rpg7XInputGamepad {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};

struct Rpg7XInputState {
    DWORD dwPacketNumber;
    Rpg7XInputGamepad Gamepad;
};

using XInputGetState_t = DWORD(WINAPI*)(DWORD dwUserIndex, Rpg7XInputState* pState);

HMODULE g_xinputMod = nullptr;
XInputGetState_t g_pXInputGetState = nullptr;

void InitDynamicXInput() {
    g_xinputMod = LoadLibraryW(L"xinput1_4.dll");
    if (!g_xinputMod) g_xinputMod = LoadLibraryW(L"xinput9_1_0.dll");
    if (g_xinputMod) {
        g_pXInputGetState = reinterpret_cast<XInputGetState_t>(
            reinterpret_cast<void*>(GetProcAddress(g_xinputMod, "XInputGetState")));
        if (g_pXInputGetState) {
            rpg7::Log("[Input] XInput gamepad support enabled");
        }
    }
}

struct PadSnapshot {
    bool connected = false;
    WORD buttons = 0;
    BYTE leftTrigger = 0;
    BYTE rightTrigger = 0;
};

int g_connectedPadSlot = -1;
ULONGLONG g_lastPadProbeMs = 0;

PadSnapshot PollGamepad(ULONGLONG now) {
    PadSnapshot s;
    if (!g_pXInputGetState) return s;
    if (g_connectedPadSlot >= 0) {
        Rpg7XInputState st{};
        if (g_pXInputGetState(static_cast<DWORD>(g_connectedPadSlot), &st) == ERROR_SUCCESS) {
            s.connected = true;
            s.buttons = st.Gamepad.wButtons;
            s.leftTrigger = st.Gamepad.bLeftTrigger;
            s.rightTrigger = st.Gamepad.bRightTrigger;
            return s;
        }
        g_connectedPadSlot = -1;
        g_lastPadProbeMs = now;
        return s;
    }
    // Avoid hammering disconnected XInput slots 480x/s (known Windows microstutter source): probe at 1 Hz.
    if (g_lastPadProbeMs != 0 && now - g_lastPadProbeMs < 1000) return s;
    g_lastPadProbeMs = now;
    for (DWORD i = 0; i < 4; ++i) {
        Rpg7XInputState st{};
        if (g_pXInputGetState(i, &st) == ERROR_SUCCESS) {
            g_connectedPadSlot = static_cast<int>(i);
            s.connected = true;
            s.buttons = st.Gamepad.wButtons;
            s.leftTrigger = st.Gamepad.bLeftTrigger;
            s.rightTrigger = st.Gamepad.bRightTrigger;
            break;
        }
    }
    return s;
}

// VK -> DirectInput DIK scan code (cached per VK to avoid per-tick MapVirtualKeyW syscalls)
int g_vkToDikCache[256];
bool g_vkToDikInit = false;

void ResetVkToDikCache() {
    for (int i = 0; i < 256; ++i) g_vkToDikCache[i] = -1;
    g_vkToDikInit = true;
}

int VkToDik(int vk) {
    if (vk <= 0 || vk >= 256) return 0;
    if (!g_vkToDikInit) ResetVkToDikCache();
    int cached = g_vkToDikCache[vk];
    if (cached >= 0) return cached;
    const UINT sc = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC_EX);
    int dik = 0;
    if (sc != 0) {
        dik = static_cast<int>(sc & 0x7F);
        if ((sc & 0xFF00) == 0xE000 || (sc & 0xFF00) == 0xE100) dik |= 0x80;
    }
    g_vkToDikCache[vk] = dik;
    return dik;
}

// Physical key/button state: OS async state OR the state AOT3 itself just read through DirectInput
// (the game reads keyboard+mouse via DirectInput8; if it ever acquires exclusively, the async
// state may stay silent, but our dinput8 wrapper still sees the true hardware state).
bool IsVkDown(int vk) {
    if (vk <= 0 || vk > 0xFE) return false;
    if ((GetAsyncKeyState(vk) & 0x8000) != 0) return true;
    switch (vk) {
        case VK_LBUTTON:  return rpg7::DiMouseButtonDown(0);
        case VK_RBUTTON:  return rpg7::DiMouseButtonDown(1);
        case VK_MBUTTON:  return rpg7::DiMouseButtonDown(2);
        case VK_XBUTTON1: return rpg7::DiMouseButtonDown(3);
        case VK_XBUTTON2: return rpg7::DiMouseButtonDown(4);
        default: break;
    }
    const int dik = VkToDik(vk);
    return dik > 0 && rpg7::DiKeyDown(dik);
}

struct EdgeDetector {
    bool prev = false;
    bool Rising(bool now) {
        const bool r = now && !prev;
        prev = now;
        return r;
    }
};

// Debounced key: "held" from the first down sample, "released" only after the key has been seen UP
// continuously for settleMs. Update() returns true exactly once per physical press, so a key whose
// observed state flickers (two input paths, a dropped DI release, a focus blip) cannot re-trigger.
struct DebouncedKey {
    bool held = false;
    ULONGLONG lastDownMs = 0;
    bool Update(bool rawDown, ULONGLONG now, int settleMs) {
        if (rawDown) {
            lastDownMs = now;
            if (!held) {
                held = true;
                return true;
            }
            return false;
        }
        if (held && now - lastDownMs >= static_cast<ULONGLONG>(std::max(0, settleMs))) held = false;
        return false;
    }
};

// Native Thunder Spear key injection (fallback while no direct engine fire hook is bound).
// Scan-code injection so AOT3's DirectInput keyboard sees it; held for >= 1 frame (NativeFireHoldMs).
void SendNativeKey(int vk, bool down) {
    const UINT scan = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC);
    if (scan == 0) return;
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = static_cast<WORD>(scan);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0u : static_cast<DWORD>(KEYEVENTF_KEYUP));
    SendInput(1, &in, sizeof(INPUT));
}

bool IsHostWindowForeground() {
    HWND fg = GetForegroundWindow();
    if (!fg || IsIconic(fg)) return false;
    static DWORD s_selfPid = 0;
    static HWND s_cachedHwnd = nullptr;
    static bool s_cachedOurs = false;
    if (fg == s_cachedHwnd) return s_cachedOurs;
    if (s_selfPid == 0) s_selfPid = GetCurrentProcessId();
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    s_cachedHwnd = fg;
    s_cachedOurs = (pid == s_selfPid);
    return s_cachedOurs;
}

std::wstring BuildStartupToast() {
    const auto& cfg = rpg7::GetConfig();
    return L"РПГ-7В «АРГУМЕНТ-01»   ·   [" + rpg7::FormatVkShortName(cfg.vkDrawToggleKey) + L"] достать   ·   [" +
           rpg7::FormatVkShortName(cfg.vkToggleMod) + L"] вкл/выкл";
}

// Background mod coordinator thread:
//   1. Installs AOB-verified Decrypt + Camera + Titan Decapitation + Unlock hooks at startup
//   2. Starts 48 kHz polyphonic SFX player & PGO-7V optical sight overlay (AOT3.exe host only)
//   3. Runs a 120 Hz input loop: Draw/Stow -> RequestToggleBazooka, Aim -> SetAimHeld,
//      Fire -> RequestFireBazooka, plus eased ADS camera, scope overlay, and launch/blast FX timing.
DWORD WINAPI ModWorkerThread(LPVOID) {
    rpg7::LoadConfig(g_selfMod);
    rpg7::InitLogger(rpg7::GetConfig().gameDir);
    rpg7::InitModState(); // master ON/OFF switch (pause menu row, F9); seeded from [General] Enabled

    HMODULE hExe = GetModuleHandleW(nullptr);
    rpg7::Log("[Init] Host base = %p | ini = %s | sfxDir = %s",
              hExe,
              rpg7::WideToUtf8(rpg7::GetConfig().iniPath).c_str(),
              rpg7::WideToUtf8(rpg7::GetConfig().sfxDir).c_str());

    // Install AOB-validated engine hooks immediately (bounds-checked; safe on any PE host)
    {
        rpg7::EquipDataPatchOptions edo;
        edo.aimNoMoveStance = rpg7::GetConfig().aimStanceWindowPatch;
        edo.fireHostGroundClass = rpg7::GetConfig().fireHostGroundClass;
        edo.aimDropFocusStatus = rpg7::GetConfig().aimDropFocusStatus;
        rpg7::SetEquipDataPatchOptions(edo); // before any ActionData is decrypted
    }
    const bool decryptOk = rpg7::InstallDecryptHook(hExe);
    const bool cameraOk  = rpg7::InstallCameraHook(hExe);
    const bool decapOk   = rpg7::InstallDecapHook(hExe);
    const bool unlockOk  = rpg7::InstallUnlockHook(hExe);

    const auto& initCfg = rpg7::GetConfig();
    const bool hostMatchesAot3 =
        decryptOk ||
        (initCfg.enableCameraHook && cameraOk) ||
        (initCfg.enableDecapHook && decapOk) ||
        (initCfg.enableUnlockHook && unlockOk);

    if (!hostMatchesAot3) {
        rpg7::Log("[Init] Host executable does not match AOT3.exe signatures; running in clean dinput8.dll passthrough mode.");
        return 0;
    }

    // Bazooka state machine (Stowed -> Drawing -> Equipped -> Aiming -> Firing -> Stowing)
    const bool equipOk = rpg7::InstallEquipHook(hExe);
    // [Round 8b] Game-thread tick that does not depend on the Thunder-Spear HUD (fail-closed: on any
    // mismatch the old CanFireThunderSpear HUD path stays the only tick)
    const bool frameTickOk = rpg7::InstallFrameTickHook(hExe);
    // Own RPG blast never knocks the local player down (hit-queue guard, fail-closed)
    if (initCfg.selfBlastGuard) rpg7::InstallSelfBlastGuard(hExe);
    // Native "Мод РПГ-7: ВКЛ/ВЫКЛ" row in the game's Esc menu (+ fallback panel); fail-closed
    rpg7::InitPauseMenu(hExe);

    rpg7::Log("[Init] Hooks active: decrypt=%d camera=%d decap=%d unlock=%d equip=%d frameTick=%d (AlwaysUnlockRpg7=%d InfiniteRpgAmmo=%d)",
              decryptOk ? 1 : 0, cameraOk ? 1 : 0, decapOk ? 1 : 0, unlockOk ? 1 : 0, equipOk ? 1 : 0, frameTickOk ? 1 : 0,
              initCfg.alwaysUnlockRpg7 ? 1 : 0, initCfg.infiniteRpgAmmo ? 1 : 0);
    rpg7::Log("[Input] Layout: Draw/Stow VK=%d | Aim VK=%d alt=%d toggle=%d | Fire VK=%d alt=%d, LMB-in-scope=%d mask=%d | "
              "Pad draw=0x%04x aim=0x%04x trig=%d fire=0x%04x",
              initCfg.vkDrawToggleKey, initCfg.vkAimKey, initCfg.vkAimAltKey, initCfg.aimToggleMode ? 1 : 0,
              initCfg.vkFireKey, initCfg.vkFireAltKey, initCfg.lmbFiresWhenAiming ? 1 : 0, initCfg.maskLmbWhileAiming ? 1 : 0,
              initCfg.padDrawButtons, initCfg.padAimButtons, initCfg.padAimTrigger, initCfg.padFireButtons);

    // Initialize audio, gamepad polling, and PGO-7V optical sight overlay
    InitDynamicXInput();
    rpg7::InitSfxPlayer(initCfg.sfxDir);
    rpg7::FxDirector_Init();
    rpg7::InitAdsOverlay();
    rpg7::ShowOverlayToast(BuildStartupToast().c_str(), 4.0f);

    EdgeDetector edgePreview, edgeToggle, edgeReload, edgeLmbAsync;
    DebouncedKey drawKey, aimKey, fireKey;
    ULONGLONG lastToggleMs = 0;
    ULONGLONG lastIgnoreLogMs = 0;
    bool drawHintShown = false;
    bool aimLatched = false;
    bool prevAimIntent = false;
    bool prevFocused = false;
    rpg7::BazookaState prevState = rpg7::GetBazookaState();
    rpg7::SetOverlayBazookaState(prevState);
    uint32_t lastScopedLmbCount = rpg7::DiScopedLmbPressCount();
    rpg7::DiWrapStats lastStats{};

    ULONGLONG previewUntilMs = 0;
    ULONGLONG previewFireAtMs = 0;
    ULONGLONG nativeKeyUpAtMs = 0;
    int nativeKeyHeldVk = 0;
    float prevScopeAlpha = 0.0f;
    bool prevAdsWanted = false;
    bool scopeClickedIn = false;
    ULONGLONG scopeContactMs = 0;
    ULONGLONG lastTickMs = GetTickCount64();
    uint32_t lastModGen = rpg7::ModStateGeneration();
    // [Round 8] dead-input diagnostics: why a physically pressed mod key was not used
    ULONGLONG lastInactiveLogMs = 0;
    uint32_t lastMaskedCount = rpg7::DiDrawnMaskedPressCount();
    ULONGLONG lastMaskedLogMs = 0;
    // [Round 9] FreezeMoveWhileAiming diagnostics
    uint32_t lastMoveRel = 0, lastMovePress = 0, lastMoveHidden = 0;
    rpg7::DiMoveLockCounts(lastMoveRel, lastMovePress, lastMoveHidden);
    ULONGLONG lastMoveLogMs = 0;
    const HANDLE waitHandles[2] = {g_stopEvent, rpg7::FxDirector_WakeEvent()};

    auto releaseNativeKey = [&]() {
        if (nativeKeyHeldVk != 0) {
            SendNativeKey(nativeKeyHeldVk, false);
            nativeKeyHeldVk = 0;
        }
        nativeKeyUpAtMs = 0;
    };

    while (g_modRunning.load(std::memory_order_relaxed)) {
        const ULONGLONG now = GetTickCount64();
        const float dt = static_cast<float>(now - lastTickMs) * 0.001f;
        lastTickMs = now;

        auto& cfg = rpg7::GetConfig();
        const bool focused = IsHostWindowForeground();
        if (!focused && prevFocused) {
            rpg7::DiResetObservedState(); // no key can "stick" across alt-tab
            aimLatched = false;
        }
        if (focused != prevFocused) {
            rpg7::Log("[Input] game window %s", focused ? "focused -> mod keys live" : "not foreground -> mod keys ignored");
        }
        prevFocused = focused;

        // Release an injected native fire key on schedule (always, even if focus/mod state changed)
        if (nativeKeyUpAtMs != 0 && now >= nativeKeyUpAtMs) {
            releaseNativeKey();
        }

        // DirectInput wrapper diagnostics (logged from this thread only)
        const rpg7::DiWrapStats stats = rpg7::GetDiWrapStats();
        if (stats.wrappedInterfaces != lastStats.wrappedInterfaces || stats.wrappedDevices != lastStats.wrappedDevices ||
            stats.mouseDevices != lastStats.mouseDevices || stats.keyboardDevices != lastStats.keyboardDevices) {
            rpg7::Log("[DInput] Wrapped IDirectInput8A=%u devices=%u (mouse=%u keyboard=%u); LMB masking %s",
                      stats.wrappedInterfaces, stats.wrappedDevices, stats.mouseDevices, stats.keyboardDevices,
                      cfg.maskLmbWhileAiming ? "ENABLED while scoped" : "disabled");
            lastStats = stats;
        }

        // 1. Director Hotkey F8: Preview PGO-7V sight + fire recoil + explosion FX
        if (edgePreview.Rising(focused && IsVkDown(cfg.vkPreviewFx))) {
            if (!rpg7::ModEnabled()) rpg7::SetModEnabled(true, "F8 preview");
            previewUntilMs = now + 1800;
            previewFireAtMs = now + 650; // after the eased zoom + scope fade-in
            rpg7::PlaySfx(rpg7::SfxId::Draw, 0.90f);
            rpg7::Log("[Director] F8 FX Preview triggered (PGO-7V + fire + detonation)");
            rpg7::ShowOverlayToast(L"[F8] превью: прицел + выстрел + взрыв", 1.8f);
        }

        // 2. Director Hotkey F9: Toggle RPG-7 Mod ON/OFF live (TickEquipState force-stows when OFF)
        if (edgeToggle.Rising(focused && IsVkDown(cfg.vkToggleMod))) {
            rpg7::SetModEnabled(!rpg7::ModEnabled(), "hotkey F9");
            rpg7::ShowOverlayToast(
                rpg7::ModEnabled() ? L"РПГ-7В «АРГУМЕНТ-01» включён" : L"РПГ-7В «АРГУМЕНТ-01» выключен",
                2.0f);
        }

        // 3. Director Hotkey F10: Live-reload rpg7_mod.ini without restarting the game
        if (edgeReload.Rising(focused && IsVkDown(cfg.vkReloadIni))) {
            bool ok = rpg7::ReloadConfig();
            {
                // ReloadConfig() rewrote cfg.enabled from the INI: route it through the master switch
                // so listeners/pause-menu label stay in sync (no-op when unchanged, not re-persisted).
                const bool iniOn = cfg.enabled;
                cfg.enabled = rpg7::ModEnabled();
                rpg7::SetModEnabled(iniOn, "F10 ini reload", false);
            }
            aimLatched = false;
            ResetVkToDikCache();
            rpg7::Log("[Config] F10 live-reload rpg7_mod.ini -> %s (Draw=%d Aim=%d/%d Fire=%d/%d LMB=%d Mask=%d Toggle=%d)",
                      ok ? "OK" : "DEFAULTS", cfg.vkDrawToggleKey, cfg.vkAimKey, cfg.vkAimAltKey,
                      cfg.vkFireKey, cfg.vkFireAltKey, cfg.lmbFiresWhenAiming ? 1 : 0,
                      cfg.maskLmbWhileAiming ? 1 : 0, cfg.aimToggleMode ? 1 : 0);
            const std::wstring msg = ok ? L"rpg7_mod.ini перезагружен" : L"rpg7_mod.ini не найден — стандартные настройки";
            rpg7::ShowOverlayToast(msg.c_str(), 2.0f);
            drawHintShown = false; // show the (possibly changed) key hint again on the next draw
        }

        // 3b. Master switch transitions (pause menu / F9 / F10 / F8): drop worker-local mod state on OFF
        {
            const uint32_t gen = rpg7::ModStateGeneration();
            if (gen != lastModGen) {
                lastModGen = gen;
                if (!rpg7::ModEnabled()) {
                    previewUntilMs = 0;
                    previewFireAtMs = 0;
                    aimLatched = false;
                    releaseNativeKey();
                    rpg7::DiResetObservedState();
                    rpg7::Log("[Input] mod OFF -> mod inputs released, game input passes through");
                } else {
                    rpg7::Log("[Input] mod ON -> mod inputs active");
                }
            }
        }

        // 4. Advance timed equip transitions (Drawing->Equipped, Stowing->Stowed, Firing->...)
        rpg7::TickEquipState(now);
        rpg7::ActionTrace_Tick(now); // diagnostics: logs player action-mode / channel-key transitions only

        // 5. Read mod inputs. Only while the game window is focused and the mod is ON;
        //    RMB / MMB are never read unless explicitly opted in via INI.
        const bool active = focused && rpg7::ModEnabled() && cfg.enableEquipHook;
        PadSnapshot pad;
        if (active && cfg.enableGamepadInput) pad = PollGamepad(now);

        const WORD padDrawMask = static_cast<WORD>(cfg.padDrawButtons);
        const bool padDraw = pad.connected && padDrawMask != 0 && (pad.buttons & padDrawMask) == padDrawMask;
        const bool padAim = pad.connected && (
            (cfg.padAimButtons != 0 && (pad.buttons & cfg.padAimButtons) != 0) ||
            (cfg.padAimTrigger == 1 && pad.leftTrigger > 60) ||
            (cfg.padAimTrigger == 2 && pad.rightTrigger > 60));
        const bool padFire = pad.connected && cfg.padFireButtons != 0 && (pad.buttons & cfg.padFireButtons) != 0;

        // [Round 8] A mod key is physically down but the mod ignores it: say why (max once per 3 s).
        if (!active && now - lastInactiveLogMs > 3000) {
            const int keys[4] = {cfg.vkDrawToggleKey, cfg.vkAimKey, cfg.vkAimAltKey, cfg.vkFireKey};
            int downVk = 0;
            for (int k : keys) {
                if (k > 0 && k <= 0xFE && (GetAsyncKeyState(k) & 0x8000) != 0) { downVk = k; break; }
            }
            if (downVk != 0) {
                HWND fg = GetForegroundWindow();
                DWORD fgPid = 0;
                if (fg) GetWindowThreadProcessId(fg, &fgPid);
                rpg7::Log("[Input] VK %d is down but mod input is inactive (focused=%d modOn=%d equipHook=%d; foreground pid %lu, ours %lu)",
                          downVk, focused ? 1 : 0, rpg7::ModEnabled() ? 1 : 0, cfg.enableEquipHook ? 1 : 0,
                          static_cast<unsigned long>(fgPid), static_cast<unsigned long>(GetCurrentProcessId()));
                lastInactiveLogMs = now;
            }
        }
        {
            const uint32_t mc = rpg7::DiDrawnMaskedPressCount();
            if (mc != lastMaskedCount && now - lastMaskedLogMs > 1000) {
                rpg7::Log("[Input] %u key/button press(es) hidden from the game while the RPG is in hand (MaskWhileDrawnVKs)",
                          mc - lastMaskedCount);
                lastMaskedCount = mc;
                lastMaskedLogMs = now;
            }
        }
        {
            uint32_t rel = 0, prs = 0, hid = 0;
            rpg7::DiMoveLockCounts(rel, prs, hid);
            if ((rel != lastMoveRel || prs != lastMovePress || hid != lastMoveHidden) && now - lastMoveLogMs > 1000) {
                rpg7::Log("[Input] move lock (FreezeMoveWhileAiming): %u synthetic release(s), %u re-press(es), "
                          "%u movement key event(s) hidden from the game",
                          rel - lastMoveRel, prs - lastMovePress, hid - lastMoveHidden);
                lastMoveRel = rel;
                lastMovePress = prs;
                lastMoveHidden = hid;
                lastMoveLogMs = now;
            }
        }

        // 5a. Draw / Stow (press): full draw animation, aim is only possible once drawn.
        //     Debounced press + minimum interval + ignored while a draw/stow transition runs, so a
        //     flickering key state or key mashing can never ping-pong Drawing <-> Stowing.
        auto tryToggle = [&](const char* src) {
            const rpg7::BazookaState s0 = rpg7::GetBazookaState();
            const bool busy = (s0 == rpg7::BazookaState::Drawing || s0 == rpg7::BazookaState::Stowing ||
                               s0 == rpg7::BazookaState::Firing);
            const char* why = nullptr;
            if (lastToggleMs != 0 && now - lastToggleMs < static_cast<ULONGLONG>(cfg.drawToggleMinIntervalMs)) {
                why = "too soon";
            } else if (busy && !cfg.drawToggleDuringTransition) {
                why = "transition in progress";
            }
            if (why) {
                if (now - lastIgnoreLogMs > 250) {
                    rpg7::Log("[Input] Draw/Stow press ignored (%s, src=%s, state=%s, %llu ms since last toggle)",
                              why, src, rpg7::BazookaStateToString(s0),
                              static_cast<unsigned long long>(lastToggleMs ? now - lastToggleMs : 0));
                    lastIgnoreLogMs = now;
                }
                return;
            }
            rpg7::Log("[Input] Draw/Stow press accepted (src=%s, state=%s)", src, rpg7::BazookaStateToString(s0));
            lastToggleMs = now;
            rpg7::RequestToggleBazooka();
            aimLatched = false;
        };
        const int dvk = cfg.vkDrawToggleKey;
        const bool drawAsync = dvk > 0 && dvk <= 0xFE && (GetAsyncKeyState(dvk) & 0x8000) != 0;
        const bool drawDi = !drawAsync && IsVkDown(dvk);
        const bool drawDown = active && (drawAsync || drawDi || padDraw);
        if (drawKey.Update(drawDown, now, cfg.keyReleaseSettleMs)) {
            tryToggle(drawAsync ? "kbd" : (drawDi ? "kbd-dinput" : "pad"));
        }

        // 5b. Aim (hold by default, AimToggleMode=1 -> press to toggle)
        rpg7::BazookaState st = rpg7::GetBazookaState();
        const bool stowedLocked = (st == rpg7::BazookaState::Stowed) && cfg.requireBazookaDrawn;
        const bool drawnOrDrawing = st == rpg7::BazookaState::Drawing || st == rpg7::BazookaState::Equipped ||
                                    st == rpg7::BazookaState::Aiming || st == rpg7::BazookaState::Firing;
        bool aimRise = false;
        bool aimKeyDown = false;
        if (!stowedLocked || aimKey.held) {
            const bool aimRawDown = active && !stowedLocked && (
                IsVkDown(cfg.vkAimKey) || IsVkDown(cfg.vkAimAltKey) ||
                (cfg.rmbTriggersAds && IsVkDown(VK_RBUTTON)) ||
                (cfg.mmbTriggersAds && IsVkDown(VK_MBUTTON)) ||
                padAim);
            aimRise = aimKey.Update(aimRawDown, now, cfg.keyReleaseSettleMs);
            aimKeyDown = aimKey.held;
        }

        if (aimRise && st == rpg7::BazookaState::Stowed && !cfg.requireBazookaDrawn) {
            tryToggle("aim-quickdraw"); // RequireBazookaDrawn=0: aim key quick-draws, then aims when drawn
            if (cfg.aimToggleMode) aimLatched = true;
        } else if (cfg.aimToggleMode && aimRise && drawnOrDrawing) {
            aimLatched = !aimLatched;
        }
        if (!active || st == rpg7::BazookaState::Stowing || stowedLocked) {
            aimLatched = false;
        }
        const bool aimIntent = active && !stowedLocked && (cfg.aimToggleMode ? aimLatched : aimKeyDown);
        if (aimIntent != prevAimIntent || (aimIntent && st == rpg7::BazookaState::Equipped)) {
            rpg7::SetAimHeld(aimIntent);
            prevAimIntent = aimIntent;
        }

        // 5c. Fire. LMB counts only while the PGO-7V scope is active: the dinput8 wrapper counts
        //     those presses on AOT3's own mouse poll and hides them from the game (no blade attack).
        st = rpg7::GetBazookaState();
        const bool scoped = rpg7::IsBazookaScopeActive();
        const bool drawn = rpg7::IsBazookaDrawn();

        const char* modFireSrc = nullptr;
        bool allowNativeInject = true;

        const uint32_t scopedCount = rpg7::DiScopedLmbPressCount();
        const bool diScopedClick = (scopedCount != lastScopedLmbCount);
        lastScopedLmbCount = scopedCount;

        if (drawn || scoped || fireKey.held) {
            const bool lmbAsyncRise = scoped && edgeLmbAsync.Rising(focused && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);

            if (active && cfg.lmbFiresWhenAiming && diScopedClick) {
                modFireSrc = "LMB-Scoped";
            } else if (active && cfg.lmbFiresWhenAiming && scoped && lmbAsyncRise && !rpg7::DiMouseFresh()) {
                modFireSrc = "LMB-Scoped(async)"; // no wrapped DI mouse seen: fire, but cannot mask
            }

            const bool fireKeyDown = active && (drawn || scoped) && (IsVkDown(cfg.vkFireKey) || IsVkDown(cfg.vkFireAltKey) || padFire);
            const bool fireKeyRise = fireKey.Update(fireKeyDown, now, cfg.keyReleaseSettleMs);
            if (!modFireSrc && fireKeyRise && (cfg.fireKeyRequiresAim ? scoped : drawn)) {
                const bool fromPad = padFire && !IsVkDown(cfg.vkFireKey) && !IsVkDown(cfg.vkFireAltKey);
                modFireSrc = fromPad ? "Gamepad-Fire" : "Key-Fire";
                // Pad B / a fire key equal to native R already reach the game natively: never inject R twice
                if (fromPad || cfg.vkFireKey == cfg.vkNativeFire || cfg.vkFireAltKey == cfg.vkNativeFire) {
                    allowNativeInject = false;
                }
            }
        } else {
            edgeLmbAsync.prev = false;
        }

        const bool engineLaunched = rpg7::ConsumeEngineLaunchEvent();
        const bool unlockFired    = rpg7::ConsumeUnlockFireEvent();
        if (previewUntilMs != 0 && now >= previewUntilMs) previewUntilMs = 0;
        const bool previewAim = (previewUntilMs != 0);

        // Fire request -> the FX director plays launch/blast FX on the REAL engine events
        // (fx_events.h, emitted from the game thread), with logged fallbacks only if none arrive.
        if (rpg7::ModEnabled() && previewFireAtMs != 0 && now >= previewFireAtMs) {
            previewFireAtMs = 0;
            rpg7::FxDirector_PreviewShot(now);
        } else if (rpg7::ModEnabled() && modFireSrc) { // reload cooldown + Firing gate live in RequestFireBazooka
            if (rpg7::RequestFireBazooka()) {
                rpg7::Log("[Combat] RPG-7 fire request accepted (%s)", modFireSrc);
                rpg7::FxDirector_OnFireRequested(now, modFireSrc);
                if (allowNativeInject && cfg.nativeFireFallback && !rpg7::HasDirectEngineFireHook() &&
                    cfg.vkNativeFire > 0 && nativeKeyHeldVk == 0) {
                    SendNativeKey(cfg.vkNativeFire, true);
                    nativeKeyHeldVk = cfg.vkNativeFire;
                    nativeKeyUpAtMs = now + static_cast<ULONGLONG>(cfg.nativeFireHoldMs);
                }
            }
        }

        // 6+7. Launch / detonation / titan-kill reactions (event queue + legacy poll signals + fallbacks)
        const bool titanDecap = rpg7::ConsumeDecapEvent();
        rpg7::FxDirector_Tick(now, engineLaunched, unlockFired, titanDecap);

        // 8. State-transition feedback: SFX aligned with the state machine, HUD toast, overlay state.
        //    (Draw/Stow SFX + shoulder heave are played by equip_hook at the start of Drawing/Stowing.)
        st = rpg7::GetBazookaState();
        if (st != prevState) {
            if (st == rpg7::BazookaState::Drawing) {
                // One small key hint (bottom-center, fades) - first draw per session by default
                if (cfg.drawHintMode == 2 || (cfg.drawHintMode == 1 && !drawHintShown)) {
                    rpg7::ShowOverlayHint(rpg7::BuildCompactHint().c_str(), cfg.drawHintSeconds);
                    drawHintShown = true;
                }
            }
            rpg7::SetOverlayBazookaState(st);
            prevState = st;
        }

        // 9. Eased camera ADS zoom (ease-in-out, synced with the shoulder blend), shake, hitstop (~120 Hz active / ~30 Hz idle)
        const bool adsWanted = (rpg7::ModEnabled() && rpg7::IsBazookaScopeActive()) || previewAim;
        rpg7::UpdateCameraFx(dt, adsWanted);

        // 10. Scope in/out clicks follow the eyepiece animation itself (not the key)
        const rpg7::CameraFxState fxSnap = rpg7::GetCameraFxSnapshot();
        {
            const float sa = fxSnap.scopeAlpha;
            // Ignore partial raises and rapid reversals. Only a sustained
            // contact earns a sound pair, including when ODM cancels aim.
            if (!adsWanted || sa < 0.5f) scopeContactMs = 0;
            else if (!scopeContactMs) scopeContactMs = now;
            if (!scopeClickedIn && scopeContactMs && now - scopeContactMs >= 70) {
                scopeClickedIn = true;
                if (cfg.scopeSfxVolume > 0.001f) rpg7::PlaySfx(rpg7::SfxId::ScopeIn, cfg.scopeSfxVolume);
            } else if (scopeClickedIn && !adsWanted && sa < 0.1f) {
                scopeClickedIn = false;
                if (cfg.scopeSfxVolume > 0.001f) rpg7::PlaySfx(rpg7::SfxId::ScopeOut, cfg.scopeSfxVolume);
            }
            if ((adsWanted != prevAdsWanted) || (sa > 0.004f && sa != prevScopeAlpha) || fxSnap.screenFlash > 0.004f) {
                rpg7::WakeAdsOverlay();
            }
            prevAdsWanted = adsWanted;
            prevScopeAlpha = sa;
        }

        const bool camFxActive =
            fxSnap.adsAlpha > 0.001f || fxSnap.scopeAlpha > 0.001f || fxSnap.shakeAmplitude > 0.0002f ||
            fxSnap.recoilKick > 0.0005f || fxSnap.recoilKick < -0.0005f || fxSnap.screenFlash > 0.004f ||
            fxSnap.hitstopRemaining > 0.0f || fxSnap.killCam > 0.0f ||
            fxSnap.shoulderHeaveY > 0.0005f || fxSnap.shoulderHeaveY < -0.0005f ||
            fxSnap.timeScale < 0.999f;
        const bool workerActive =
            (st != rpg7::BazookaState::Stowed) || previewAim || (previewFireAtMs != 0) ||
            (nativeKeyUpAtMs != 0) || rpg7::FxDirector_IsActive() || camFxActive ||
            drawKey.held || aimKey.held || fireKey.held;
        const DWORD waitMs = workerActive ? 8u : (focused ? 16u : 50u); // [Round 10] 16 ms idle: a quick tap of the draw key (GetAsyncKeyState) is never missed

        if (waitHandles[0] && waitHandles[1]) {
            if (WaitForMultipleObjects(2, waitHandles, FALSE, waitMs) == WAIT_OBJECT_0) break;
        } else if (g_stopEvent) {
            if (WaitForSingleObject(g_stopEvent, waitMs) == WAIT_OBJECT_0) break;
        } else {
            Sleep(waitMs);
        }
    }

    releaseNativeKey();
    rpg7::ShutdownAdsOverlay();
    rpg7::ShutdownSfxPlayer();
    rpg7::ShutdownLogger();
    return 0;
}

} // namespace

// Reads [Input] WrapDirectInput directly from the INI (thread-safe, independent of the worker's
// config load which may still be running when the game calls DirectInput8Create).
static bool ShouldWrapDirectInput() {
    wchar_t modPath[MAX_PATH]{};
    if (!g_selfMod || GetModuleFileNameW(g_selfMod, modPath, MAX_PATH) == 0) return true;
    std::wstring dir(modPath);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir = dir.substr(0, slash);
    std::wstring ini = dir + L"\\rpg7_mod.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) ini = dir + L"\\rpg7_mod\\rpg7_mod.ini";
    return GetPrivateProfileIntW(L"Input", L"WrapDirectInput", 1, ini.c_str()) != 0;
}

// === Forwarded System32 dinput8.dll Exports ===
extern "C" {

HRESULT WINAPI Proxy_DirectInput8Create(
    HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID* ppvOut, LPUNKNOWN punkOuter
) {
    EnsureRealDinput8Loaded();
    if (!pDirectInput8Create) return E_FAIL;
    const HRESULT hr = pDirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter);
    // Wrap IDirectInput8A (AOT3 uses the ANSI interface) so the mouse LMB can be hidden from the
    // game while the RPG-7V scope is active. Anything unexpected -> hand back the real object.
    if (SUCCEEDED(hr) && ppvOut && *ppvOut && !punkOuter && ShouldWrapDirectInput()) {
        *ppvOut = rpg7::WrapDirectInput8(*ppvOut, riidltf);
    }
    return hr;
}

HRESULT WINAPI Proxy_DllCanUnloadNow() {
    EnsureRealDinput8Loaded();
    return pDllCanUnloadNow ? pDllCanUnloadNow() : S_FALSE;
}

HRESULT WINAPI Proxy_DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    EnsureRealDinput8Loaded();
    return pDllGetClassObject ? pDllGetClassObject(rclsid, riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI Proxy_DllRegisterServer() {
    EnsureRealDinput8Loaded();
    return pDllRegisterServer ? pDllRegisterServer() : E_FAIL;
}

HRESULT WINAPI Proxy_DllUnregisterServer() {
    EnsureRealDinput8Loaded();
    return pDllUnregisterServer ? pDllUnregisterServer() : E_FAIL;
}

void* WINAPI Proxy_GetdfDIJoystick() {
    EnsureRealDinput8Loaded();
    return pGetdfDIJoystick ? pGetdfDIJoystick() : nullptr;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        g_selfMod = hinstDLL;
        // Pin: hooks/trampolines/worker thread point into this module, so it must never be unmapped
        // (an early FreeLibrary would otherwise run the not-yet-started worker in freed code).
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
        g_modRunning.store(true, std::memory_order_relaxed);
        g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        // Never call LoadLibrary or heavy init under the OS loader lock!
        g_workerThread = CreateThread(nullptr, 0, ModWorkerThread, nullptr, 0, nullptr);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        g_modRunning.store(false, std::memory_order_relaxed);
        if (g_stopEvent) SetEvent(g_stopEvent);

        // Only perform thread/module teardown on explicit FreeLibrary (lpvReserved == nullptr).
        // During process termination (lpvReserved != nullptr), OS tears down cleanly with zero deadlock risk.
        if (lpvReserved == nullptr) {
            if (g_workerThread) {
                WaitForSingleObject(g_workerThread, 150);
                CloseHandle(g_workerThread);
                g_workerThread = nullptr;
            }
            if (g_stopEvent) {
                CloseHandle(g_stopEvent);
                g_stopEvent = nullptr;
            }
            if (g_realDinput8) {
                FreeLibrary(g_realDinput8);
                g_realDinput8 = nullptr;
            }
        }
    }
    return TRUE;
}
