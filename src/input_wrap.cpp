// DirectInput8 forwarding wrappers: LMB masking while the RPG-7V scope is active +
// layout-independent observation of the game's own keyboard/mouse reads.
// See input_wrap.h and research/controls_and_ads.md for the evidence and design.

#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif

#include "input_wrap.h"
#include "equip_hook.h"
#include "mod_config.h"
#include "pause_menu.h"
#include "mod_state.h"

#include <windows.h>
#include <objbase.h>
#include <dinput.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <new>

namespace rpg7 {

namespace {

// Local GUID copies (avoids a link dependency on dxguid / dinput8.lib).
constexpr GUID kIID_IUnknown            = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIID_IDirectInput8A      = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
constexpr GUID kIID_IDirectInputDevice8A = {0x54D41080, 0xDC15, 0x4833, {0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79}};

inline bool SameGuid(const GUID& a, const GUID& b) {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

constexpr int kMaxMouseSlots = 8;

std::atomic<uint32_t> g_mouseBits[kMaxMouseSlots];
std::atomic<uint64_t> g_mouseTick[kMaxMouseSlots];
std::atomic<int>      g_mouseSlotCount{0};

std::atomic<uint8_t>  g_keys[256];
std::atomic<uint64_t> g_keyboardTick{0};

std::atomic<uint32_t> g_scopedLmbPresses{0};
std::atomic<uint32_t> g_statWrappedInterfaces{0};
std::atomic<uint32_t> g_statWrappedDevices{0};
std::atomic<uint32_t> g_statMouse{0};
std::atomic<uint32_t> g_statKeyboard{0};

// LMB click counts as an RPG-7V fire click (and is hidden from the game) only while the
// PGO-7V scope is active. Lock-free reads only: this runs on AOT3's input thread every frame.
inline bool ScopeClickWanted() {
    const auto& cfg = GetConfig();
    return cfg.enabled && cfg.lmbFiresWhenAiming && IsBazookaScopeActive();
}
inline bool MaskLmbEnabled() {
    return GetConfig().maskLmbWhileAiming;
}

// [Round 8] Game-side masking of [Input] MaskWhileDrawnVKs while the RPG-7V is in hand (Drawing .. Stowing).
// Lock-free (atomic state read); inert while the mod is OFF (GetBazookaState() == Stowed then).
inline bool DrawnMaskActive() {
    const auto& cfg = GetConfig();
    return cfg.enabled && cfg.maskWhileDrawnCount > 0 && GetBazookaState() != BazookaState::Stowed;
}
// VK 1/2/4/5/6 -> DirectInput mouse button 0/1/2/3/4
inline int VkToMouseButton(int vk) {
    switch (vk) {
        case VK_LBUTTON:  return 0;
        case VK_RBUTTON:  return 1;
        case VK_MBUTTON:  return 2;
        case VK_XBUTTON1: return 3;
        case VK_XBUTTON2: return 4;
        default:          return -1;
    }
}
inline uint32_t ConfiguredMouseMaskBits() {
    const auto& cfg = GetConfig();
    uint32_t bits = 0;
    const int n = std::clamp(cfg.maskWhileDrawnCount, 0, 8);
    for (int i = 0; i < n; ++i) {
        const int b = VkToMouseButton(cfg.maskWhileDrawnVks[i]);
        if (b >= 0) bits |= 1u << b;
    }
    return bits;
}
inline int VkToDikCode(int vk) {
    if (vk <= 0 || vk > 0xFE || VkToMouseButton(vk) >= 0) return 0;
    const UINT sc = MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_VSC_EX);
    if (sc == 0) return 0;
    int dik = static_cast<int>(sc & 0x7F);
    if ((sc & 0xFF00) == 0xE000 || (sc & 0xFF00) == 0xE100) dik |= 0x80;
    return dik;
}
inline UINT DikToVkCode(int dik) {
    if (dik <= 0 || dik > 255) return 0;
    const UINT sc = (dik & 0x80) ? (0xE000u | static_cast<UINT>(dik & 0x7F))
                                 : static_cast<UINT>(dik & 0x7F);
    return MapVirtualKeyW(sc, MAPVK_VSC_TO_VK_EX);
}
// Fills `out` with the DIK codes to mask (max 8); returns the count.
inline int ConfiguredMaskDiks(int (&out)[8]) {
    const auto& cfg = GetConfig();
    int n = 0;
    const int cnt = std::clamp(cfg.maskWhileDrawnCount, 0, 8);
    for (int i = 0; i < cnt; ++i) {
        const int dik = VkToDikCode(cfg.maskWhileDrawnVks[i]);
        if (dik > 0) out[n++] = dik;
    }
    return n;
}

std::atomic<uint32_t> g_drawnMaskedPresses{0};

// [Round 9] FreezeMoveWhileAiming: movement keys held back from the game while aiming / firing on the ground.
// Aim stance 14000 is a vanilla locomotion-class action (sec0 +0x30 bit 18, shared only with the walk/run
// records), so a held W keeps translating the player in place without any walk action (test 10: ~6.4 m in
// 2.6 s of aim, no locomotion action on any channel, root bone of the 14000 G1A static).
std::atomic<uint32_t> g_moveSynthReleases{0};
std::atomic<uint32_t> g_moveSynthPresses{0};
std::atomic<uint32_t> g_moveHiddenEvents{0};

inline bool MoveLockActive() {
    return ModEnabled() && GetConfig().freezeMoveWhileAiming && IsMoveLockWanted() && !PauseMenuOpen();
}
// Fills `out` with the DIK codes of [Input] MoveKeyVKs (max 8); returns the count.
inline int ConfiguredMoveDiks(int (&out)[8]) {
    const auto& cfg = GetConfig();
    int n = 0;
    const int cnt = std::clamp(cfg.moveKeyCount, 0, 8);
    for (int i = 0; i < cnt; ++i) {
        const int dik = VkToDikCode(cfg.moveKeyVks[i]);
        if (dik > 0) out[n++] = dik;
    }
    return n;
}

enum class DevKind : int { Unknown = 0, Mouse = 1, Keyboard = 2 };

class DevWrapA final : public IDirectInputDevice8A {
public:
    DevWrapA(IDirectInputDevice8A* real, DevKind kind) : real_(real), kind_(kind) {
        if (kind_ == DevKind::Mouse) AssignMouseSlot();
    }

    // ---- IUnknown ----
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (SameGuid(riid, kIID_IDirectInputDevice8A) || SameGuid(riid, kIID_IUnknown)) {
            real_->AddRef();
            *ppv = static_cast<IDirectInputDevice8A*>(this);
            return S_OK;
        }
        return real_->QueryInterface(riid, ppv); // other interfaces: unwrapped real object
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return real_->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = real_->Release();
        if (r == 0) delete this;
        return r;
    }

    // ---- IDirectInputDeviceA ----
    HRESULT STDMETHODCALLTYPE GetCapabilities(LPDIDEVCAPS p) override { return real_->GetCapabilities(p); }
    HRESULT STDMETHODCALLTYPE EnumObjects(LPDIENUMDEVICEOBJECTSCALLBACKA cb, LPVOID ref, DWORD fl) override {
        return real_->EnumObjects(cb, ref, fl);
    }
    HRESULT STDMETHODCALLTYPE GetProperty(REFGUID g, LPDIPROPHEADER p) override { return real_->GetProperty(g, p); }
    HRESULT STDMETHODCALLTYPE SetProperty(REFGUID g, LPCDIPROPHEADER p) override { return real_->SetProperty(g, p); }
    // [Round 10 review] Device-local tracking is reset whenever DirectInput's own buffer restarts: explicit
    // Unacquire, a fresh Acquire (DI_OK, not S_FALSE / DI_NOEFFECT) and DIERR_INPUTLOST / DIERR_NOTACQUIRED (an
    // Alt-Tab under DISCL_FOREGROUND unacquires without the game calling Unacquire). Otherwise a move key held when
    // focus was lost and released outside the game would stay "physically down" here and get a phantom re-press.
    void ResetDeviceTracking() {
        if (kind_ == DevKind::Keyboard) {
            ClearKeys();
            std::memset(keyLatch_, 0, sizeof(keyLatch_));
            std::memset(physDown_, 0, sizeof(physDown_));
            std::memset(gameDown_, 0, sizeof(gameDown_));
            std::memset(moveSuppressed_, 0, sizeof(moveSuppressed_));
            moveSuppressedCount_ = 0;
        }
        if (kind_ == DevKind::Mouse) {
            prevLmb_ = false; maskedPress_ = false; bufMasked_ = false;
            std::memset(btnLatch_, 0, sizeof(btnLatch_));
            std::memset(bufBtnLatch_, 0, sizeof(bufBtnLatch_));
        }
    }
    HRESULT STDMETHODCALLTYPE Acquire() override {
        const HRESULT hr = real_->Acquire();
        if (hr == DI_OK) ResetDeviceTracking(); // newly acquired: the device buffer starts empty
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Unacquire() override {
        ResetDeviceTracking();
        return real_->Unacquire();
    }

    HRESULT STDMETHODCALLTYPE GetDeviceState(DWORD cbData, LPVOID data) override {
        const HRESULT hr = real_->GetDeviceState(cbData, data);
        if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) ResetDeviceTracking();
        if (FAILED(hr) || !data) return hr;
        if (kind_ == DevKind::Mouse) {
            if (cbData == sizeof(DIMOUSESTATE2)) {
                ProcessMouseState(reinterpret_cast<DIMOUSESTATE2*>(data)->rgbButtons, 8);
            } else if (cbData == sizeof(DIMOUSESTATE)) {
                ProcessMouseState(reinterpret_cast<DIMOUSESTATE*>(data)->rgbButtons, 4);
            }
        } else if (kind_ == DevKind::Keyboard && cbData == 256) {
            auto* keys = reinterpret_cast<uint8_t*>(data);
            for (int i = 0; i < 256; ++i) {
                g_keys[i].store((keys[i] & 0x80) ? 1 : 0, std::memory_order_relaxed);
            }
            g_keyboardTick.store(GetTickCount64(), std::memory_order_release);
            MaskKeyboardState(keys); // after observing: the mod still sees the true state
            if (MoveLockActive()) {
                int mdiks[8];
                const int nm = ConfiguredMoveDiks(mdiks);
                for (int k = 0; k < nm; ++k) keys[mdiks[k]] = 0; // level state: nothing to re-press later
            }
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE GetDeviceData(DWORD cbObj, LPDIDEVICEOBJECTDATA rg, LPDWORD inOut, DWORD fl) override {
        const DWORD cap = inOut ? *inOut : 0; // [Round 9] buffer capacity (room for synthetic move-key events)
        const HRESULT hr = real_->GetDeviceData(cbObj, rg, inOut, fl);
        if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) ResetDeviceTracking();
        if (FAILED(hr) || !inOut) return hr;
        if (!rg || cbObj < 2 * sizeof(DWORD)) {
            if (kind_ == DevKind::Keyboard) g_keyboardTick.store(GetTickCount64(), std::memory_order_release);
            return hr;
        }
        auto* base = reinterpret_cast<uint8_t*>(rg);
        const DWORD n = *inOut;

        if (kind_ == DevKind::Keyboard) {
            int diks[8];
            // [Round 10 review] resolve the mask list only while the RPG is in hand (MapVirtualKeyW per poll otherwise)
            const bool drawn = DrawnMaskActive();
            const int nd = drawn ? ConfiguredMaskDiks(diks) : 0;
            const bool active = nd > 0;
            int mdiks[8];
            int nm = 0;
            bool moveLock = false;
            if (MoveLockActive()) {
                nm = ConfiguredMoveDiks(mdiks);
                moveLock = nm > 0;
            }
            const bool peek = (fl & DIGDD_PEEK) != 0;
            const auto isMoveDik = [&](int dik) {
                for (int k = 0; k < nm; ++k) {
                    if (mdiks[k] == dik) return true;
                }
                return false;
            };
            DWORD w = 0;
            for (DWORD i = 0; i < n; ++i) {
                uint8_t* src = base + static_cast<size_t>(i) * cbObj;
                const auto* ev = reinterpret_cast<const DIDEVICEOBJECTDATA*>(src);
                const int dik = static_cast<int>(ev->dwOfs & 0xFF);
                const bool down = (ev->dwData & 0x80) != 0;
                g_keys[dik].store(down ? 1 : 0, std::memory_order_relaxed);
                if (!peek) physDown_[dik] = down;
                bool drop = false;
                bool listed = false;
                for (int k = 0; k < nd; ++k) listed = listed || diks[k] == dik;
                if (listed || keyLatch_[dik]) {
                    if (down) {
                        // a press that starts while the RPG is in hand is hidden until its release
                        if (active && !keyLatch_[dik]) {
                            keyLatch_[dik] = true;
                            g_drawnMaskedPresses.fetch_add(1, std::memory_order_relaxed);
                        }
                        drop = keyLatch_[dik];
                    } else {
                        drop = keyLatch_[dik];
                        keyLatch_[dik] = false;
                    }
                }
                // [Round 9/10] movement keys: hide presses while moveLock is on; let a real release pass through
                // if the game still thinks the key is down, otherwise drop redundant releases and clear suppression.
                if (!drop && moveLock && isMoveDik(dik)) {
                    if (down) {
                        drop = true;
                        g_moveHiddenEvents.fetch_add(1, std::memory_order_relaxed);
                        if (!peek && !moveSuppressed_[dik]) {
                            moveSuppressed_[dik] = true;
                            ++moveSuppressedCount_;
                        }
                    } else if (!gameDown_[dik]) {
                        drop = true;
                        g_moveHiddenEvents.fetch_add(1, std::memory_order_relaxed);
                        if (!peek && moveSuppressed_[dik]) {
                            moveSuppressed_[dik] = false;
                            --moveSuppressedCount_;
                        }
                    }
                }
                if (!drop) {
                    if (w != i) std::memmove(base + static_cast<size_t>(w) * cbObj, src, cbObj);
                    ++w;
                    if (!peek) {
                        gameDown_[dik] = down;
                        if (moveSuppressed_[dik] && gameDown_[dik] == physDown_[dik]) {
                            moveSuppressed_[dik] = false;
                            --moveSuppressedCount_;
                        }
                    }
                }
                lastSeq_ = ev->dwSequence;
                if (cbObj >= sizeof(DIDEVICEOBJECTDATA)) {
                    lastAppData_ = ev->uAppData;
                    haveAppData_ = true;
                }
            }
            // [Round 10] If DirectInput dropped events (DI_BUFFEROVERFLOW), cross-check any suppressed key
            // against GetAsyncKeyState so a missed physical release can never synthesize a stuck press later.
#ifdef DI_BUFFEROVERFLOW
            const bool overflowed = (hr == DI_BUFFEROVERFLOW);
#else
            const bool overflowed = (hr == S_FALSE);
#endif
            if (!peek && overflowed && moveSuppressedCount_ > 0) {
                for (int dik = 0; dik < 256; ++dik) {
                    if (!moveSuppressed_[dik] || !physDown_[dik]) continue;
                    const UINT vk = DikToVkCode(dik);
                    if (vk != 0 && (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) == 0) {
                        physDown_[dik] = false;
                    }
                }
            }
            // [Round 9/10] Re-sync only keys affected by FreezeMoveWhileAiming using device-local physDown_
            // (immune to DiResetObservedState on mod OFF / focus loss, and handles F10 MoveKeyVKs changes):
            // lock on -> any held move key gets a synthetic release; lock off (or key removed from MoveKeyVKs,
            // pause menu opened, mod turned OFF) -> any suppressed key still physically held gets a re-press.
            if (!peek && cbObj >= sizeof(DIDEVICEOBJECTDATA) && (moveLock || moveSuppressedCount_ > 0)) {
                auto emitSynth = [&](int dik, bool want) {
                    uint8_t* dst = base + static_cast<size_t>(w) * cbObj;
                    std::memset(dst, 0, cbObj);
                    auto* ev = reinterpret_cast<DIDEVICEOBJECTDATA*>(dst);
                    ev->dwOfs = static_cast<DWORD>(dik);
                    ev->dwData = want ? 0x80u : 0u;
                    ev->dwTimeStamp = GetTickCount();
                    ev->dwSequence = lastSeq_;
                    ev->uAppData = haveAppData_ ? lastAppData_ : static_cast<UINT_PTR>(-1);
                    gameDown_[dik] = want;
                    ++w;
                    (want ? g_moveSynthPresses : g_moveSynthReleases).fetch_add(1, std::memory_order_relaxed);
                };
                if (moveLock) {
                    for (int k = 0; k < nm && w < cap; ++k) {
                        const int dik = mdiks[k];
                        if (!gameDown_[dik]) continue;
                        emitSynth(dik, false);
                        if (!moveSuppressed_[dik]) {
                            moveSuppressed_[dik] = true;
                            ++moveSuppressedCount_;
                        }
                    }
                }
                if (moveSuppressedCount_ > 0) {
                    for (int dik = 0; dik < 256 && w < cap && moveSuppressedCount_ > 0; ++dik) {
                        if (!moveSuppressed_[dik]) continue;
                        if (moveLock && isMoveDik(dik)) continue;
                        bool want = physDown_[dik] && !keyLatch_[dik];
                        if (want) {
                            // [Round 10 review] never re-press a key that is not really held right now
                            const UINT vk = DikToVkCode(dik);
                            if (vk != 0 && (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) == 0) {
                                physDown_[dik] = false;
                                want = false;
                            }
                        }
                        if (gameDown_[dik] != want) emitSynth(dik, want);
                        moveSuppressed_[dik] = false;
                        --moveSuppressedCount_;
                    }
                }
            }
            *inOut = w;
            g_keyboardTick.store(GetTickCount64(), std::memory_order_release);
            return hr;
        }

        if (kind_ == DevKind::Mouse && n > 0) {
            // AOT3 polls the mouse with GetDeviceState; this buffered path exists only for safety.
            DWORD w = 0;
            const uint32_t maskBits = ConfiguredMouseMaskBits();
            const bool drawnMask = maskBits != 0 && DrawnMaskActive();
            for (DWORD i = 0; i < n; ++i) {
                uint8_t* src = base + static_cast<size_t>(i) * cbObj;
                const auto* ev = reinterpret_cast<const DIDEVICEOBJECTDATA*>(src);
                bool drop = false;
                bool drawnDrop = false;
                // [Round 8] buttons listed in MaskWhileDrawnVKs (per-press latch, see ProcessMouseState)
                if (ev->dwOfs >= DIMOFS_BUTTON0 && ev->dwOfs <= DIMOFS_BUTTON7) {
                    const int b = static_cast<int>(ev->dwOfs - DIMOFS_BUTTON0);
                    const bool down = (ev->dwData & 0x80) != 0;
                    if (((maskBits >> b) & 1u) != 0 || bufBtnLatch_[b]) {
                        if (down) {
                            if (drawnMask && !bufBtnLatch_[b]) {
                                bufBtnLatch_[b] = true;
                                g_drawnMaskedPresses.fetch_add(1, std::memory_order_relaxed);
                            }
                            drawnDrop = bufBtnLatch_[b];
                        } else {
                            drawnDrop = bufBtnLatch_[b];
                            bufBtnLatch_[b] = false;
                        }
                    }
                }
                if (ev->dwOfs == DIMOFS_BUTTON0) {
                    const bool down = (ev->dwData & 0x80) != 0;
                    if (down) {
                        // [PauseMenu] a press on the fallback toggle panel is eaten until its release
                        bufPanel_ = usesState_ ? panelPress_ : PausePanelTryClick();
                        bufMasked_ = !bufPanel_ && ScopeClickWanted();
                        if (bufMasked_ && !usesState_) g_scopedLmbPresses.fetch_add(1, std::memory_order_acq_rel);
                        drop = bufPanel_ || (bufMasked_ && MaskLmbEnabled());
                    } else {
                        drop = bufPanel_ || (bufMasked_ && MaskLmbEnabled());
                        bufMasked_ = false;
                        bufPanel_ = false;
                    }
                }
                if (!drop && !drawnDrop) {
                    if (w != i) std::memmove(base + static_cast<size_t>(w) * cbObj, src, cbObj);
                    ++w;
                }
            }
            *inOut = w;
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE SetDataFormat(LPCDIDATAFORMAT df) override {
        const HRESULT hr = real_->SetDataFormat(df);
        if (SUCCEEDED(hr) && df) {
            if (df->dwDataSize == sizeof(DIMOUSESTATE2) || df->dwDataSize == sizeof(DIMOUSESTATE)) {
                if (kind_ != DevKind::Mouse) { kind_ = DevKind::Mouse; AssignMouseSlot(); }
            } else if (df->dwDataSize == 256 && kind_ != DevKind::Keyboard) {
                kind_ = DevKind::Keyboard;
            }
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetEventNotification(HANDLE h) override { return real_->SetEventNotification(h); }
    HRESULT STDMETHODCALLTYPE SetCooperativeLevel(HWND hwnd, DWORD fl) override { return real_->SetCooperativeLevel(hwnd, fl); }
    HRESULT STDMETHODCALLTYPE GetObjectInfo(LPDIDEVICEOBJECTINSTANCEA p, DWORD obj, DWORD how) override {
        return real_->GetObjectInfo(p, obj, how);
    }
    HRESULT STDMETHODCALLTYPE GetDeviceInfo(LPDIDEVICEINSTANCEA p) override { return real_->GetDeviceInfo(p); }
    HRESULT STDMETHODCALLTYPE RunControlPanel(HWND owner, DWORD fl) override { return real_->RunControlPanel(owner, fl); }
    HRESULT STDMETHODCALLTYPE Initialize(HINSTANCE hi, DWORD ver, REFGUID g) override { return real_->Initialize(hi, ver, g); }

    // ---- IDirectInputDevice2A ----
    HRESULT STDMETHODCALLTYPE CreateEffect(REFGUID g, LPCDIEFFECT eff, LPDIRECTINPUTEFFECT* out, LPUNKNOWN outer) override {
        return real_->CreateEffect(g, eff, out, outer);
    }
    HRESULT STDMETHODCALLTYPE EnumEffects(LPDIENUMEFFECTSCALLBACKA cb, LPVOID ref, DWORD type) override {
        return real_->EnumEffects(cb, ref, type);
    }
    HRESULT STDMETHODCALLTYPE GetEffectInfo(LPDIEFFECTINFOA p, REFGUID g) override { return real_->GetEffectInfo(p, g); }
    HRESULT STDMETHODCALLTYPE GetForceFeedbackState(LPDWORD p) override { return real_->GetForceFeedbackState(p); }
    HRESULT STDMETHODCALLTYPE SendForceFeedbackCommand(DWORD fl) override { return real_->SendForceFeedbackCommand(fl); }
    HRESULT STDMETHODCALLTYPE EnumCreatedEffectObjects(LPDIENUMCREATEDEFFECTOBJECTSCALLBACK cb, LPVOID ref, DWORD fl) override {
        return real_->EnumCreatedEffectObjects(cb, ref, fl);
    }
    HRESULT STDMETHODCALLTYPE Escape(LPDIEFFESCAPE p) override { return real_->Escape(p); }
    HRESULT STDMETHODCALLTYPE Poll() override { return real_->Poll(); }
    HRESULT STDMETHODCALLTYPE SendDeviceData(DWORD cb, LPCDIDEVICEOBJECTDATA rg, LPDWORD inOut, DWORD fl) override {
        return real_->SendDeviceData(cb, rg, inOut, fl);
    }

    // ---- IDirectInputDevice7A ----
    HRESULT STDMETHODCALLTYPE EnumEffectsInFile(LPCSTR file, LPDIENUMEFFECTSINFILECALLBACK cb, LPVOID ref, DWORD fl) override {
        return real_->EnumEffectsInFile(file, cb, ref, fl);
    }
    HRESULT STDMETHODCALLTYPE WriteEffectToFile(LPCSTR file, DWORD n, LPDIFILEEFFECT eff, DWORD fl) override {
        return real_->WriteEffectToFile(file, n, eff, fl);
    }

    // ---- IDirectInputDevice8A ----
    HRESULT STDMETHODCALLTYPE BuildActionMap(LPDIACTIONFORMATA af, LPCSTR user, DWORD fl) override {
        return real_->BuildActionMap(af, user, fl);
    }
    HRESULT STDMETHODCALLTYPE SetActionMap(LPDIACTIONFORMATA af, LPCSTR user, DWORD fl) override {
        return real_->SetActionMap(af, user, fl);
    }
    HRESULT STDMETHODCALLTYPE GetImageInfo(LPDIDEVICEIMAGEINFOHEADERA p) override { return real_->GetImageInfo(p); }

private:
    void AssignMouseSlot() {
        if (slot_ >= 0) return;
        const int s = g_mouseSlotCount.fetch_add(1, std::memory_order_acq_rel);
        slot_ = (s < kMaxMouseSlots) ? s : (kMaxMouseSlots - 1);
        g_statMouse.fetch_add(1, std::memory_order_relaxed);
    }

    void ProcessMouseState(BYTE* buttons, int count) {
        usesState_ = true;
        uint32_t bits = 0;
        for (int i = 0; i < count; ++i) {
            if (buttons[i] & 0x80) bits |= (1u << i);
        }
        if (slot_ >= 0) {
            g_mouseBits[slot_].store(bits, std::memory_order_relaxed);
            g_mouseTick[slot_].store(GetTickCount64(), std::memory_order_release);
        }

        // Per-physical-press latch: a press that STARTS while the scope is active is an RPG-7V
        // fire click and stays hidden from the game until it is released, even if the scope
        // closes meanwhile (so the game never sees a phantom press at the scope edge).
        const bool lmb = (bits & 1u) != 0;
        const bool scope = ScopeClickWanted();
        if (lmb && !prevLmb_) {
            // [PauseMenu] a press on the fallback toggle panel toggles the mod and is hidden from the game
            panelPress_ = PausePanelTryClick();
            maskedPress_ = scope && !panelPress_;
            if (maskedPress_) g_scopedLmbPresses.fetch_add(1, std::memory_order_acq_rel);
        } else if (lmb && scope && !maskedPress_ && !panelPress_) {
            // Scope engaged while LMB was already held: hide the rest of that press (game sees a release).
            maskedPress_ = true;
        } else if (!lmb) {
            maskedPress_ = false;
            panelPress_ = false;
        }
        prevLmb_ = lmb;

        if ((maskedPress_ && MaskLmbEnabled()) || panelPress_) {
            buttons[0] = 0;
        }

        // [Round 8] MaskWhileDrawnVKs mouse buttons: a press that starts (or is held) while the RPG-7V is in hand
        // is hidden from the game until it is released, even if the RPG is stowed meanwhile (no phantom press).
        const uint32_t maskBits = ConfiguredMouseMaskBits();
        const bool drawnMask = maskBits != 0 && DrawnMaskActive();
        for (int b = 0; b < count && b < 8; ++b) {
            const bool down = (bits >> b) & 1u;
            if (!down) {
                btnLatch_[b] = false;
                continue;
            }
            if (!btnLatch_[b] && drawnMask && ((maskBits >> b) & 1u) != 0) {
                btnLatch_[b] = true;
                g_drawnMaskedPresses.fetch_add(1, std::memory_order_relaxed);
            }
            if (btnLatch_[b]) buttons[b] = 0;
        }
    }

    // [Round 8] keyboard: same per-press latch for the DIK codes of MaskWhileDrawnVKs (state path).
    void MaskKeyboardState(uint8_t* keys) {
        // 1. presses already hidden stay hidden until released (also if the key left the list on F10)
        for (int i = 0; i < 256; ++i) {
            if (!keyLatch_[i]) continue;
            if ((keys[i] & 0x80) == 0) keyLatch_[i] = false;
            else keys[i] = 0;
        }
        // 2. listed keys held while the RPG is in hand start a hidden press
        int diks[8];
        const int nd = ConfiguredMaskDiks(diks);
        if (nd == 0 || !DrawnMaskActive()) return;
        for (int k = 0; k < nd; ++k) {
            const int dik = diks[k];
            if ((keys[dik] & 0x80) == 0 || keyLatch_[dik]) continue;
            keyLatch_[dik] = true;
            keys[dik] = 0;
            g_drawnMaskedPresses.fetch_add(1, std::memory_order_relaxed);
        }
    }

    static void ClearKeys() {
        for (auto& k : g_keys) k.store(0, std::memory_order_relaxed);
    }

    IDirectInputDevice8A* real_;
    DevKind kind_;
    int slot_ = -1;
    bool prevLmb_ = false;
    bool maskedPress_ = false;
    bool panelPress_ = false; // [PauseMenu] current press started on the fallback panel
    bool bufMasked_ = false;
    bool bufPanel_ = false;   // [PauseMenu] same for the buffered path
    bool usesState_ = false;
    bool keyLatch_[256] = {};       // [Round 8] keyboard press hidden from the game until released
    bool physDown_[256] = {};       // [Round 10] physical key state from real GetDeviceData (not wiped by DiResetObservedState)
    bool gameDown_[256] = {};       // [Round 9/10] key state as the game last saw it (buffered path)
    bool moveSuppressed_[256] = {}; // [Round 10] keys currently held back by FreezeMoveWhileAiming
    int  moveSuppressedCount_ = 0;  // [Round 10] count of active moveSuppressed_ entries (0 -> fast path)
    DWORD lastSeq_ = 0;         // [Round 9] last real event sequence / app data (copied into synthetic events)
    UINT_PTR lastAppData_ = 0;
    bool haveAppData_ = false;
    bool btnLatch_[8] = {};     // [Round 8] mouse button press hidden from the game until released (state path)
    bool bufBtnLatch_[8] = {};  // [Round 8] same for the buffered path
};

class DI8WrapA final : public IDirectInput8A {
public:
    explicit DI8WrapA(IDirectInput8A* real) : real_(real) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (SameGuid(riid, kIID_IDirectInput8A) || SameGuid(riid, kIID_IUnknown)) {
            real_->AddRef();
            *ppv = static_cast<IDirectInput8A*>(this);
            return S_OK;
        }
        return real_->QueryInterface(riid, ppv);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return real_->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = real_->Release();
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE CreateDevice(REFGUID g, LPDIRECTINPUTDEVICE8A* out, LPUNKNOWN outer) override {
        const HRESULT hr = real_->CreateDevice(g, out, outer);
        if (FAILED(hr) || !out || !*out || outer) return hr;

        IDirectInputDevice8A* dev = *out;
        DIDEVICEINSTANCEA info{};
        info.dwSize = sizeof(info);
        DevKind kind = DevKind::Unknown;
        if (SUCCEEDED(dev->GetDeviceInfo(&info))) {
            const BYTE type = static_cast<BYTE>(info.dwDevType & 0xFF);
            if (type == DI8DEVTYPE_MOUSE) kind = DevKind::Mouse;
            else if (type == DI8DEVTYPE_KEYBOARD) kind = DevKind::Keyboard;
        }
        // Joysticks/gamepads are left completely unwrapped (zero risk for controller paths).
        if (kind == DevKind::Unknown) return hr;

        auto* wrap = new (std::nothrow) DevWrapA(dev, kind);
        if (!wrap) return hr; // fail closed: hand back the real device
        if (kind == DevKind::Keyboard) g_statKeyboard.fetch_add(1, std::memory_order_relaxed);
        g_statWrappedDevices.fetch_add(1, std::memory_order_relaxed);
        *out = wrap;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE EnumDevices(DWORD type, LPDIENUMDEVICESCALLBACKA cb, LPVOID ref, DWORD fl) override {
        return real_->EnumDevices(type, cb, ref, fl);
    }
    HRESULT STDMETHODCALLTYPE GetDeviceStatus(REFGUID g) override { return real_->GetDeviceStatus(g); }
    HRESULT STDMETHODCALLTYPE RunControlPanel(HWND owner, DWORD fl) override { return real_->RunControlPanel(owner, fl); }
    HRESULT STDMETHODCALLTYPE Initialize(HINSTANCE hi, DWORD ver) override { return real_->Initialize(hi, ver); }
    HRESULT STDMETHODCALLTYPE FindDevice(REFGUID g, LPCSTR name, LPGUID inst) override { return real_->FindDevice(g, name, inst); }
    HRESULT STDMETHODCALLTYPE EnumDevicesBySemantics(LPCSTR user, LPDIACTIONFORMATA af, LPDIENUMDEVICESBYSEMANTICSCBA cb,
                                                     LPVOID ref, DWORD fl) override {
        return real_->EnumDevicesBySemantics(user, af, cb, ref, fl);
    }
    HRESULT STDMETHODCALLTYPE ConfigureDevices(LPDICONFIGUREDEVICESCALLBACK cb, LPDICONFIGUREDEVICESPARAMSA p, DWORD fl,
                                               LPVOID ref) override {
        return real_->ConfigureDevices(cb, p, fl, ref);
    }

private:
    IDirectInput8A* real_;
};

inline bool SlotFresh(int i, uint64_t now, uint32_t maxAgeMs) {
    const uint64_t t = g_mouseTick[i].load(std::memory_order_acquire);
    return t != 0 && now >= t && (now - t) <= maxAgeMs;
}

} // namespace

void* WrapDirectInput8(void* realDirectInput8, REFIID riid) {
    if (!realDirectInput8 || !SameGuid(riid, kIID_IDirectInput8A)) return realDirectInput8;
    auto* wrap = new (std::nothrow) DI8WrapA(static_cast<IDirectInput8A*>(realDirectInput8));
    if (!wrap) return realDirectInput8;
    g_statWrappedInterfaces.fetch_add(1, std::memory_order_relaxed);
    return static_cast<IDirectInput8A*>(wrap);
}

bool DiMouseButtonDown(int index, uint32_t maxAgeMs) {
    if (index < 0 || index >= 8) return false;
    const uint64_t now = GetTickCount64();
    const int n = std::min(g_mouseSlotCount.load(std::memory_order_acquire), kMaxMouseSlots);
    for (int i = 0; i < n; ++i) {
        if (SlotFresh(i, now, maxAgeMs) && (g_mouseBits[i].load(std::memory_order_relaxed) & (1u << index))) {
            return true;
        }
    }
    return false;
}

bool DiMouseFresh(uint32_t maxAgeMs) {
    const uint64_t now = GetTickCount64();
    const int n = std::min(g_mouseSlotCount.load(std::memory_order_acquire), kMaxMouseSlots);
    for (int i = 0; i < n; ++i) {
        if (SlotFresh(i, now, maxAgeMs)) return true;
    }
    return false;
}

bool DiKeyboardFresh(uint32_t maxAgeMs) {
    const uint64_t t = g_keyboardTick.load(std::memory_order_acquire);
    const uint64_t now = GetTickCount64();
    return t != 0 && now >= t && (now - t) <= maxAgeMs;
}

bool DiKeyDown(int dik, uint32_t maxAgeMs) {
    if (dik <= 0 || dik > 255) return false;
    return DiKeyboardFresh(maxAgeMs) && g_keys[dik].load(std::memory_order_relaxed) != 0;
}

void DiResetObservedState() {
    for (auto& k : g_keys) k.store(0, std::memory_order_relaxed);
    for (auto& b : g_mouseBits) b.store(0, std::memory_order_relaxed);
}

void DiMoveLockCounts(uint32_t& releases, uint32_t& presses, uint32_t& hidden) {
    releases = g_moveSynthReleases.load(std::memory_order_relaxed);
    presses = g_moveSynthPresses.load(std::memory_order_relaxed);
    hidden = g_moveHiddenEvents.load(std::memory_order_relaxed);
}

uint32_t DiDrawnMaskedPressCount() {
    return g_drawnMaskedPresses.load(std::memory_order_relaxed);
}

uint32_t DiScopedLmbPressCount() {
    return g_scopedLmbPresses.load(std::memory_order_acquire);
}

DiWrapStats GetDiWrapStats() {
    DiWrapStats s;
    s.wrappedInterfaces = g_statWrappedInterfaces.load(std::memory_order_relaxed);
    s.wrappedDevices    = g_statWrappedDevices.load(std::memory_order_relaxed);
    s.mouseDevices      = g_statMouse.load(std::memory_order_relaxed);
    s.keyboardDevices   = g_statKeyboard.load(std::memory_order_relaxed);
    s.maskedLmbPresses  = g_scopedLmbPresses.load(std::memory_order_relaxed);
    return s;
}

} // namespace rpg7
