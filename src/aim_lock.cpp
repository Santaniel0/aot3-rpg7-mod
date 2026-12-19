#include "aim_lock.h"
#include "equip_engine.h"
#include "equip_hook.h"
#include "fx_aim.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"
#include "pause_menu.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace rpg7 {

namespace {

// ---- Layout proof AOB signatures (AOT3.exe, ImageBase 0x140000000; verified in ref/mp/game_api.cpp) ----
// Npc_ApplyMoveCommand(const cmd*, actor) @ RVA 0x29370B0 (never called here; layout proof only):
//   +0x07 mov rcx, [rdx+0x370]             -> actor + 0x370 = input component I
//   +0x0E call InputComp_Reset             -> target must equal kInputResetSig
//   +0x74 mov [rcx+0xD0], eax              -> I + 0xD0 = locomotion magnitude (float)
//   +0x83 mov byte ptr [rcx+0x182], 1      -> I + 0x182 = locomotion active flag (uint8_t)
constexpr uintptr_t kRvaApplyNpcCommand = 0x29370B0;
constexpr int kApplyNpcCommandSig[] = {
    0x48, 0x83, 0xEC, 0x28, 0x4C, 0x8B, 0xC1, 0x48, 0x8B, 0x8A, 0x70, 0x03, 0x00, 0x00,
    0xE8, -1, -1, -1, -1,
    0x49, 0x8B, 0x40, 0x30, 0x48, 0x89, 0x81, 0xC0, 0x00, 0x00, 0x00,
    0x49, 0x8B, 0x40, 0x38, 0x48, 0x89, 0x81, 0xC8, 0x00, 0x00, 0x00,
    0x49, 0x8B, 0x40, 0x30, 0x48, 0x89, 0x81, 0x90, 0x00, 0x00, 0x00,
    0x49, 0x8B, 0x40, 0x38, 0x48, 0x89, 0x81, 0x98, 0x00, 0x00, 0x00,
    0x49, 0x8B, 0x40, 0x30, 0x48, 0x89, 0x81, 0x80, 0x00, 0x00, 0x00,
    0x49, 0x8B, 0x40, 0x38, 0x48, 0x89, 0x81, 0x88, 0x00, 0x00, 0x00,
    0x49, 0x8B, 0x40, 0x40, 0x48, 0x89, 0x81, 0xA0, 0x00, 0x00, 0x00,
    0x49, 0x8B, 0x40, 0x40, 0x48, 0x89, 0x81, 0xA8, 0x00, 0x00, 0x00,
    0x41, 0x80, 0x78, 0x28, 0x00, 0x74, 0x26,
    0x41, 0x8B, 0x40, 0x20, 0x89, 0x81, 0xD0, 0x00, 0x00, 0x00,
    0x41, 0x0F, 0x28, 0x00, 0x0F, 0x11, 0x41, 0x30,
    0xC6, 0x81, 0x82, 0x01, 0x00, 0x00, 0x01,
    0x41, 0x0F, 0x10, 0x00, 0x0F, 0x11, 0x41, 0x70,
    0x48, 0x83, 0xC4, 0x28, 0xC3,
    0xC7, 0x81, 0xD0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x83, 0xC4, 0x28, 0xC3
};

// InputComp_Reset(I) @ RVA 0x2B331F0 (never called here; layout proof only; target of applyCmd+0x0E).
constexpr uintptr_t kRvaInputReset = 0x2B331F0;
constexpr int kInputResetSig[] = {
    0x33, 0xC0,
    0x48, 0x89, 0x41, 0x30, 0x48, 0x89, 0x41, 0x38,
    0x89, 0x81, 0x80, 0x01, 0x00, 0x00,
    0x48, 0x89, 0x41, 0x20, 0x48, 0x89, 0x41, 0x28,
    0x48, 0x89, 0x41, 0x70, 0x48, 0x89, 0x41, 0x78,
    0x48, 0x89, 0x81, 0x80, 0x00, 0x00, 0x00,
    0x48, 0x89, 0x81, 0x88, 0x00, 0x00, 0x00,
    0x48, 0x89, 0x81, 0x90, 0x00, 0x00, 0x00,
    0x48, 0x89, 0x81, 0x98, 0x00, 0x00, 0x00,
    0x48, 0x89, 0x81, 0x10, 0x01, 0x00, 0x00,
    0x48, 0x89, 0x81, 0x18, 0x01, 0x00, 0x00,
    0x48, 0x89, 0x81, 0xC0, 0x00, 0x00, 0x00,
    0x48, 0x89, 0x81, 0xC8, 0x00, 0x00, 0x00,
    0x89, 0x81, 0xD0, 0x00, 0x00, 0x00
};

// MoveCtrl_UpdateVelocity(M, dt) @ RVA 0x29F4F60 (never called here; layout proof only):
//   +0x38 mulss xmm1, [rip+k60]  (60.0f), +0x40 movss xmm0, [rip+k1] (1.0f)
//   +0x50 pos (+0x20) - prev (+0x30) -> delta (+0x190)
//   +0xAA M+0x170 = vel.x, +0xB6 M+0x174 = vel.y (vertical), +0xBE M+0x178 = vel.z, +0xC6 M+0x17C = 0
constexpr uintptr_t kRvaMoveVelocity = 0x29F4F60;
constexpr int kMoveVelocitySig[] = {
    0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x8B, 0x15, -1, -1, -1, -1,
    0x4C, 0x8B, 0x84, 0xD0, 0x40, 0x0A, 0x00, 0x00,
    0x49, 0x8B, 0x40, 0x20, 0x48, 0x85, 0xC0, 0x74, 0x0F,
    0x49, 0x83, 0x78, 0x10, 0x6B, 0x76, 0x08, 0x48, 0x05, 0xAC, 0x01, 0x00, 0x00, 0xEB, 0x07,
    0x48, 0x8D, 0x05, -1, -1, -1, -1,
    0xF3, 0x0F, 0x10, 0x20,
    0xF3, 0x0F, 0x59, 0x0D, -1, -1, -1, -1,
    0xF3, 0x0F, 0x10, 0x05, -1, -1, -1, -1,
    0xF3, 0x0F, 0x5E, 0xC1, 0xF3, 0x0F, 0x5D, 0xE0,
    0xF3, 0x0F, 0x10, 0x41, 0x20, 0xF3, 0x0F, 0x5C, 0x41, 0x30, 0x0F, 0x28, 0xCC,
    0xF3, 0x0F, 0x11, 0x81, 0x90, 0x01, 0x00, 0x00,
    0xF3, 0x0F, 0x10, 0x59, 0x24, 0xF3, 0x0F, 0x5C, 0x59, 0x34,
    0xF3, 0x0F, 0x11, 0x99, 0x94, 0x01, 0x00, 0x00,
    0xF3, 0x0F, 0x10, 0x51, 0x28, 0xF3, 0x0F, 0x5C, 0x51, 0x38,
    0xF3, 0x0F, 0x11, 0x91, 0x98, 0x01, 0x00, 0x00,
    0xF3, 0x0F, 0x10, 0x41, 0x2C, 0xF3, 0x0F, 0x5C, 0x41, 0x3C,
    0xF3, 0x0F, 0x11, 0x81, 0x9C, 0x01, 0x00, 0x00,
    0x0F, 0x28, 0xC4, 0xF3, 0x0F, 0x59, 0x89, 0x90, 0x01, 0x00, 0x00,
    0xF3, 0x0F, 0x59, 0xC3, 0xF3, 0x0F, 0x11, 0x89, 0x70, 0x01, 0x00, 0x00,
    0xF3, 0x0F, 0x59, 0xE2, 0xF3, 0x0F, 0x11, 0x81, 0x74, 0x01, 0x00, 0x00,
    0xF3, 0x0F, 0x11, 0xA1, 0x78, 0x01, 0x00, 0x00,
    0xC7, 0x81, 0x7C, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC3
};

// [Round 11] SetTransformNow-style mover @ RVA 0x2AF0AB0 (never called here; layout proof for AimHoldPosition only):
//   +0x12 mov rcx, [rcx+0x2F8]   -> actor + 0x2F8 = MoveCtrl
//   +0x1E movaps xmm3, [rcx+0x70] -> MoveCtrl + 0x70 = locomotion reference the move delta is taken against
constexpr uintptr_t kRvaMoveImmediate = 0x2AF0AB0;
constexpr int kMoveImmediateSig[] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8B, 0xD9, 0x49, 0x8B, 0xF8,
    0x48, 0x8B, 0x89, 0xF8, 0x02, 0x00, 0x00, 0x48, 0x85, 0xC9, 0x74, -1,
    0x0F, 0x28, 0x59, 0x70, 0x4C, 0x8D, 0x40, 0xE8, 0xF3, 0x0F, 0x10, 0x02, 0x41, 0xB9, 0x03, 0x00, 0x00, 0x00
};

// Verified actor / component offsets (cm, 60 Hz frame displacement)
constexpr size_t kOffActorPos        = 0x100; // Vec4 fallback position when MoveCtrl is absent
constexpr size_t kOffActorMoveCtrl   = 0x2F8; // MoveCtrl* M
constexpr size_t kOffActorInput      = 0x370; // InputComp* I
constexpr size_t kOffInputOwner      = 0x08;  // [I + 0x08] == actor
constexpr size_t kOffInputMagnitude  = 0xD0;  // float (0..1)
constexpr size_t kOffInputActive     = 0x182; // uint8_t (0/1)
constexpr size_t kOffCtrlPos         = 0x20;  // Vec4 live world position (cm; engine uses ctrl+0x20 when M != null)
constexpr size_t kOffCtrlPrevPos     = 0x30;  // Vec4 previous position (kMoveVelocitySig: delta = +0x20 - +0x30)
constexpr size_t kOffCtrlVelocity    = 0x170; // Vec4 displacement per 60 Hz frame: x=+0x170, y=+0x174, z=+0x178
// [Round 11] Vec4 locomotion reference/target (0x142AF0ACE, ref/mp/game_api.cpp SetTransformNow: MoveImmediate takes
// its delta against ctrl+0x70 and adds it to both +0x20 and +0x70; normally +0x70 == +0x20). In test 12 it ran away
// 8 -> 16 m from +0x20 during a 9 s ground aim (input still reached locomotion) and the engine camera followed it
// (rawDrift 24 m), which is the "camera flies away" on aim release.
constexpr size_t kOffCtrlTarget      = 0x70;
// [Round 11] A one-frame jump of the held position beyond speed * dt is an outside move (knockback, push, teleport):
// follow it instead of fighting the engine. At high frame rates a single
// animation step can still be a whole 60 Hz tick (21.7 cm observed on re-aim).
constexpr float  kHoldReanchorSpeedCmS = 1500.0f;
constexpr float  kHoldReanchorMinCm    = 25.0f;
constexpr float  kHoldReanchorMaxCm    = 60.0f;

struct Vec4 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 0.0f;
};

// The second call in MoveImmediate takes the forward vector (aligned movaps)
// and mode 3. It normalizes planar facing at +E0 and syncs +F0/+100/+120.
using SetFacingFn = void(__fastcall*)(void*, const Vec4*, int);
SetFacingFn g_setFacing = nullptr;
constexpr int kFacingCall[] = {
    0x48,0x8B,0x8B,0xF8,0x02,0,0, 0x41,0xB8,3,0,0,0, 0x48,0x8B,0xD7, 0xE8,-1,-1,-1,-1
};
constexpr int kFacingStart[] = {
    0x48,0x89,0x5C,0x24,8,0x48,0x89,0x74,0x24,0x18,0x57,0x48,0x83,0xEC,0x30,
    0xF3,0x0F,0x10,0x42,4,0x41,0x8B,0xF0,0x0F,0x54,5,-1,-1,-1,-1,0x48,0x8B,0xFA,
    0x0F,0x2F,5,-1,-1,-1,-1,0x48,0x8B,0xD9,0x0F,0x87,0xC9,0,0,0,
    0x0F,0x28,2,0x0F,0x11,0x81,0xE0,0,0,0
};
constexpr int kFacingSync[] = {
    0x83,0xFE,3,0x75,0x14,0x0F,0x28,7,0x0F,0x11,0x83,0xF0,0,0,0,
    0x0F,0x28,7,0x0F,0x11,0x83,0,1,0,0,0x0F,0x28,7,0x0F,0x11,0x83,0x20,1,0,0
};

bool ValidUserRange(uintptr_t addr, size_t n) {
    return addr >= 0x10000 && addr <= 0x00007FFFFFFFFFFFull - n;
}

bool SafeReadMem(uintptr_t addr, void* out, size_t n) {
    if (!ValidUserRange(addr, n)) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), out, n, &got) && got == n;
}

template <typename T>
bool Rd(uintptr_t addr, T& out) {
    return SafeReadMem(addr, &out, sizeof(T));
}

bool SafeWriteMem(uintptr_t addr, const void* in, size_t n) {
    if (!ValidUserRange(addr, n)) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) {
        return false;
    }
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    if ((mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) == 0) return false;
    const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (regionEnd < addr + n) return false;
    std::memcpy(reinterpret_cast<void*>(addr), in, n);
    return true;
}

template <typename T>
bool Wr(uintptr_t addr, const T& val) {
    return SafeWriteMem(addr, &val, sizeof(T));
}

bool Finite4(const Vec4& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
}

uintptr_t RipTarget(const uint8_t* insn, size_t dispOff, size_t insnLen) {
    int32_t disp = 0;
    std::memcpy(&disp, insn + dispOff, sizeof(disp));
    return reinterpret_cast<uintptr_t>(insn + insnLen) + static_cast<intptr_t>(disp);
}

// Verify AOB at expected RVA first, falling back to a unique .text scan (silent on miss so InstallAimLock logs once).
template <size_t N>
uint8_t* VerifyLayoutSig(HMODULE hExe, uintptr_t expectedRva, const int (&sig)[N]) {
    auto* base = reinterpret_cast<uint8_t*>(hExe);
    if (IsRvaInTextSection(hExe, expectedRva, N) && MatchSignatureAt(base + expectedRva, sig, N)) {
        return base + expectedRva;
    }
    uint8_t* textStart = nullptr;
    size_t textSize = 0;
    if (!GetTextSectionRange(hExe, textStart, textSize)) return nullptr;
    uint8_t* found = FindPattern(textStart, textSize, sig, N);
    if (!found) return nullptr;
    const size_t remOff = static_cast<size_t>(found - textStart) + 1;
    if (remOff < textSize && FindPattern(textStart + remOff, textSize - remOff, sig, N) != nullptr) {
        return nullptr; // ambiguous match -> fail closed
    }
    return found;
}

// Live position in cm: engine reads MoveCtrl+0x20 when MoveCtrl exists (actor+0x100 is only a fallback and stays
// static on actors with a MoveCtrl; see ref/mp/game_api.cpp ReadXform).
bool ReadPlayerPos(uintptr_t actorAddr, Vec4& out, const char** srcOut) {
    uintptr_t ctrl = 0;
    if (Rd(actorAddr + kOffActorMoveCtrl, ctrl) && ctrl != 0) {
        Vec4 p{};
        if (Rd(ctrl + kOffCtrlPos, p) && Finite4(p)) {
            out = p;
            if (srcOut) *srcOut = "ctrl+0x20";
            return true;
        }
    }
    Vec4 p{};
    if (Rd(actorAddr + kOffActorPos, p) && Finite4(p)) {
        out = p;
        if (srcOut) *srcOut = "actor+0x100";
        return true;
    }
    if (srcOut) *srcOut = "unreadable";
    return false;
}

// Minimal write set rationale:
//   1) Input component I = [actor + 0x370] (owner-checked [I + 0x08] == actor):
//      Write ONLY I+0xD0 (magnitude = 0.0f) and I+0x182 (active = 0).
//      - Stops locomotion from both keyboard and gamepad stick regardless of DirectInput/XInput path.
//      - Leaves I+0x80..0x9F (button/action banks) untouched so ODM anchor (LShift), jump, and fire work.
//      - Leaves I+0x186 (engine-computed suppress mask) and camera/mouse turn untouched.
//   2) MoveCtrl M = [actor + 0x2F8]:
//      Write ONLY M+0x170 (vel.x = 0.0f) and M+0x178 (vel.z = 0.0f).
//      - Kills carried-over planar run momentum/deceleration immediately on aim entry and every aim frame.
//      - Leaves M+0x174 (vel.y) untouched so gravity and ground contact keep working normally.
//      - Leaves M+0x20/0x30 (position / previous position) untouched (no physics/collision warp).
//   No persistent flag is set in game memory; stopping writes immediately restores vanilla locomotion.

std::atomic<int>  g_initState{0}; // 0 = uninitialized, 1 = ready, 2 = failed
std::atomic<bool> g_ready{false};
std::atomic<bool> g_holdReady{false}; // [Round 11] MoveCtrl +0x70 layout proven (AimHoldPosition fails closed alone)

struct Episode {
    bool      active = false;
    void*     actor = nullptr;
    uint64_t  startMs = 0;
    bool      haveStartPos = false;
    Vec4      startPos{};
    bool      haveLastPos = false;
    Vec4      lastPos{};
    uint32_t  frames = 0;
    uint32_t  inputWrites = 0;
    uint32_t  velWrites = 0;
    uint32_t  nonzeroActiveFrames = 0;
    float     peakMag = 0.0f;
    float     peakVelXz = 0.0f;
    // [Round 11] AimHoldPosition
    bool      haveAnchor = false;
    Vec4      anchor{};
    uint32_t  holdWrites = 0;
    uint32_t  holdSkips = 0;      // frames not held (channel 0 not a known ground stance)
    uint32_t  reanchors = 0;
    uint32_t  turns = 0;
    float     peakLeak = 0.0f;    // largest per-frame xz drift of +0x20 we pulled back (cm)
    float     peakTargetGap = 0.0f; // largest xz gap +0x70 vs +0x20 seen before our write (cm)
    uintptr_t anchorCtrl = 0;     // MoveCtrl the anchor belongs to (a new MoveCtrl drops the anchor)
    LONGLONG  lastHoldQpc = 0;    // QPC of the last held frame (re-anchor threshold scales with frame time)
};

// Game-thread-only state (only touched from frame_tick_hook.cpp OnFrame).
Episode g_ep{};
bool    g_warnedInputOwner = false;
bool    g_warnedMoveCtrl = false;
bool    g_warnedHold = false;

bool IsAimLockWanted(void* playerActor, const ModConfig& cfg, BazookaState& stOut, const char*& endReason) {
    (void)playerActor; // [Round 10 review] the ground rule now comes from IsGroundAimLockEligible()
    stOut = BazookaState::Stowed;
    if (!ModEnabled()) {
        endReason = "mod OFF";
        return false;
    }
    if (!cfg.enableEquipHook) {
        endReason = "equip hook off";
        return false;
    }
    if (!cfg.aimZeroMoveInput && !cfg.aimZeroVelocity && !cfg.aimHoldPosition) {
        endReason = "ini disabled";
        return false;
    }
    stOut = GetBazookaState();
    if (stOut != BazookaState::Aiming && stOut != BazookaState::Firing) {
        endReason = BazookaStateToString(stOut);
        return false;
    }
    if (PauseMenuOpen()) {
        endReason = "pause menu";
        return false;
    }
    // Use IsMoveLockWanted() when FreezeMoveWhileAiming is on; when FreezeMoveWhileAiming=0, check the same
    // ground-stance condition directly so AimZeroMoveInput / AimZeroVelocity remain independently toggleable.
    // [Round 10 review] the same ground rule as FreezeMoveWhileAiming (never for an aim/shot begun in the air),
    // whatever FreezeMoveWhileAiming is set to.
    const bool groundOk = IsGroundAimLockEligible();
    if (!groundOk) {
        endReason = "airborne";
        return false;
    }
    endReason = "";
    return true;
}

// FxAimRocket can turn a rocket, but not the soldier. Face the same fresh,
// validated perspective camera while the ground RPG action owns channel 0.
void FaceSight(uintptr_t ctrl, const Vec4& pos, uint32_t key) {
    if (!g_setFacing || !GetConfig().rocketAimToCrosshair || !EquipEngineIsAimOrFireHost(key) ||
        !IsEquipEngineActionPathReady() || g_ep.actor != GetLastKnownPlayerActor()) return;
    uintptr_t ac = 0;
    uint8_t mode = 0;
    if (!Rd(reinterpret_cast<uintptr_t>(g_ep.actor) + 0x2D0, ac) || !ac ||
        !Rd(ac + 0x185C, mode) || mode != 0) return;
    FxCamPinDiag cam{};
    if (!FxAimGetPinDiag(&cam, GetTickCount64(), 100)) return;
    const float dx = cam.shownEye[0] - pos.x, dy = cam.shownEye[1] - pos.y, dz = cam.shownEye[2] - pos.z;
    if (!(dx * dx + dy * dy + dz * dz < 1500.0f * 1500.0f)) return;
    const float x = cam.shownAt[0] - cam.shownEye[0], z = cam.shownAt[2] - cam.shownEye[2];
    const float len = std::sqrt(x * x + z * z);
    if (!(len > 0.01f) || !std::isfinite(len)) return;
    alignas(16) const Vec4 dir{x / len, 0.0f, z / len, 0.0f};
    Vec4 old{};
    if (!Rd(ctrl + 0xE0, old) || !Finite4(old)) return;
    const float n = old.x * old.x + old.z * old.z;
    if (n < 0.95f || n > 1.05f || std::fabs(old.y) > 0.01f) return;
    const float dot = old.x * dir.x + old.z * dir.z;
    if (dot > 0.99995f || !ModEnabled() || !IsGroundAimLockEligible()) return;
    g_setFacing(reinterpret_cast<void*>(ctrl), &dir, 3);
    if (++g_ep.turns == 1) Log("[AimLock] facing sight: old planar dot=%.3f", dot);
}

// [Round 11] AimHoldPosition: pin MoveCtrl +0x20 (position) and +0x70 (locomotion target) to the X/Z where the ground
// aim began. +0x20.Y is never written (gravity, slopes and ground snap stay the engine's; +0x70.Y follows it). Only while channel 0 plays a known
// ground stance (the RPG aim / fire hosts or a ground table action): a hit, grab, jump or ODM action ends the hold.
void HoldGroundPosition(void* playerActor) {
    if (!g_holdReady.load(std::memory_order_acquire)) return;
    const uintptr_t actorAddr = reinterpret_cast<uintptr_t>(playerActor);
    const uint32_t ch0 = EquipEngineChannelKey(playerActor, 0);
    if (ch0 == 0 || EquipEngineStanceOfKey(ch0) != 1) {
        ++g_ep.holdSkips;
        g_ep.haveAnchor = false; // re-anchor at the next held frame (never pull back across an outside action)
        return;
    }
    uintptr_t ctrl = 0;
    Vec4 pos{}, tgt{};
    if (!Rd(actorAddr + kOffActorMoveCtrl, ctrl) || ctrl == 0 ||
        !Rd(ctrl + kOffCtrlPos, pos) || !Finite4(pos) ||
        !Rd(ctrl + kOffCtrlTarget, tgt) || !std::isfinite(tgt.x) || !std::isfinite(tgt.y) || !std::isfinite(tgt.z)) {
        g_ep.haveAnchor = false; // never snap back to an anchor older than an unreadable stretch
        if (!g_warnedHold) {
            g_warnedHold = true;
            Log("[AimLock] hold: MoveCtrl unreadable (actor=%p ctrl=%p) -> no position hold",
                playerActor, reinterpret_cast<void*>(ctrl));
        }
        return;
    }
    const float gx = tgt.x - pos.x, gz = tgt.z - pos.z;
    const float gap = std::sqrt(gx * gx + gz * gz);
    if (gap > g_ep.peakTargetGap) g_ep.peakTargetGap = gap;

    LARGE_INTEGER qpc{}, freq{};
    QueryPerformanceCounter(&qpc);
    QueryPerformanceFrequency(&freq);
    float limit = kHoldReanchorMaxCm;
    if (g_ep.haveAnchor && g_ep.anchorCtrl == ctrl && g_ep.lastHoldQpc != 0 && freq.QuadPart > 0) {
        const float dt = static_cast<float>(qpc.QuadPart - g_ep.lastHoldQpc) / static_cast<float>(freq.QuadPart);
        limit = std::clamp(dt * kHoldReanchorSpeedCmS, kHoldReanchorMinCm, kHoldReanchorMaxCm);
    }
    g_ep.lastHoldQpc = qpc.QuadPart;

    if (!g_ep.haveAnchor || g_ep.anchorCtrl != ctrl) {
        g_ep.anchor = pos;
        g_ep.anchorCtrl = ctrl;
        g_ep.haveAnchor = true;
    }
    const float dx = pos.x - g_ep.anchor.x, dz = pos.z - g_ep.anchor.z;
    const float leak = std::sqrt(dx * dx + dz * dz);
    if (leak > limit) {
        if (g_ep.reanchors++ == 0) {
            Log("[AimLock] hold: outside move of %.0f cm in one frame (limit %.0f) -> following it (re-anchored)",
                static_cast<double>(leak), static_cast<double>(limit));
        }
        g_ep.anchor = pos;
    } else if (leak > g_ep.peakLeak) {
        g_ep.peakLeak = leak;
    }
    bool ok = true;
    if (pos.x != g_ep.anchor.x || pos.z != g_ep.anchor.z) {
        // Position and previous position together: no phantom pos - prev delta on the next velocity update.
        ok = Wr(ctrl + kOffCtrlPos, g_ep.anchor.x) && Wr(ctrl + kOffCtrlPos + 8, g_ep.anchor.z) &&
             Wr(ctrl + kOffCtrlPrevPos, g_ep.anchor.x) && Wr(ctrl + kOffCtrlPrevPos + 8, g_ep.anchor.z);
    }
    // The reference follows the body on all three axes (Y = the engine's own live height, never ours).
    if (ok && (tgt.x != g_ep.anchor.x || tgt.y != pos.y || tgt.z != g_ep.anchor.z)) {
        ok = Wr(ctrl + kOffCtrlTarget, g_ep.anchor.x) && Wr(ctrl + kOffCtrlTarget + 4, pos.y) &&
             Wr(ctrl + kOffCtrlTarget + 8, g_ep.anchor.z);
    }
    if (ok) {
        ++g_ep.holdWrites;
        FaceSight(ctrl, pos, ch0);
    }
}

void CloseEpisode(void* liveActor, const char* reason) {
    if (!g_ep.active) return;

    const uint64_t now = GetTickCount64();
    const double durSec = (now >= g_ep.startMs) ? static_cast<double>(now - g_ep.startMs) * 0.001 : 0.0;

    Vec4 endPos = g_ep.lastPos;
    bool haveEnd = g_ep.haveLastPos;
    if (liveActor != nullptr && liveActor == g_ep.actor) {
        Vec4 cur{};
        if (ReadPlayerPos(reinterpret_cast<uintptr_t>(liveActor), cur, nullptr)) {
            endPos = cur;
            haveEnd = true;
        }
        // One last engine step may have run since the previous frame. Only
        // settle ordinary release, never an interruption or an outside move.
        // Leave the locomotion reference on the body so walking resumes from where we stand - only while
        // channel 0 is still a ground stance (a jump / ODM / hit / grab that ended the episode owns +0x70 now).
        if (g_ep.haveAnchor && ModEnabled() && g_holdReady.load(std::memory_order_acquire)) {
            const uint32_t ch0 = EquipEngineChannelKey(liveActor, 0);
            uintptr_t ctrl = 0;
            Vec4 pos{}, tgt{};
            const uintptr_t a = reinterpret_cast<uintptr_t>(liveActor);
            if (ch0 != 0 && EquipEngineStanceOfKey(ch0) == 1 &&
                Rd(a + kOffActorMoveCtrl, ctrl) && ctrl != 0 && ctrl == g_ep.anchorCtrl &&
                Rd(ctrl + kOffCtrlPos, pos) && Finite4(pos) && Rd(ctrl + kOffCtrlTarget, tgt) &&
                std::isfinite(tgt.x) && std::isfinite(tgt.y) && std::isfinite(tgt.z)) {
                const float dx = pos.x - g_ep.anchor.x, dz = pos.z - g_ep.anchor.z;
                if (GetBazookaState() == BazookaState::Equipped && !PauseMenuOpen() &&
                    GetConfig().aimHoldPosition && dx * dx + dz * dz <= kHoldReanchorMinCm * kHoldReanchorMinCm &&
                    Wr(ctrl + kOffCtrlPrevPos, g_ep.anchor.x) && Wr(ctrl + kOffCtrlPrevPos + 8, g_ep.anchor.z) &&
                    Wr(ctrl + kOffCtrlPos, g_ep.anchor.x) && Wr(ctrl + kOffCtrlPos + 8, g_ep.anchor.z)) {
                    pos.x = g_ep.anchor.x;
                    pos.z = g_ep.anchor.z;
                    haveEnd = ReadPlayerPos(a, endPos, nullptr);
                }
                Wr(ctrl + kOffCtrlTarget, pos.x);
                Wr(ctrl + kOffCtrlTarget + 4, pos.y);
                Wr(ctrl + kOffCtrlTarget + 8, pos.z);
            }
        }
    }
    if (g_ep.holdWrites || g_ep.holdSkips || g_ep.haveAnchor) {
        Log("[AimLock] hold: %u frame(s) held, %u skipped (not a ground stance), %u re-anchor(s); "
            "peak pull-back %.1f cm/frame, peak target gap %.1f cm",
            static_cast<unsigned>(g_ep.holdWrites), static_cast<unsigned>(g_ep.holdSkips),
            static_cast<unsigned>(g_ep.reanchors), static_cast<double>(g_ep.peakLeak),
            static_cast<double>(g_ep.peakTargetGap));
    }

    if (g_ep.haveStartPos && haveEnd) {
        const double dx = static_cast<double>(endPos.x) - static_cast<double>(g_ep.startPos.x);
        const double dy = static_cast<double>(endPos.y) - static_cast<double>(g_ep.startPos.y);
        const double dz = static_cast<double>(endPos.z) - static_cast<double>(g_ep.startPos.z);
        const double distXz = std::sqrt(dx * dx + dz * dz);
        const double dist3d = std::sqrt(dx * dx + dy * dy + dz * dz);
        Log("[AimLock] episode end: moved %.1f cm (xz %.1f, y %+.1f) in %.2f s "
            "(writes: input %u, vel %u; frames %u; peak mag=%.2f active=%u velXz=%.1f; "
            "pos=(%.1f, %.1f, %.1f) cm; end=%s)",
            dist3d, distXz, dy, durSec,
            static_cast<unsigned>(g_ep.inputWrites), static_cast<unsigned>(g_ep.velWrites),
            static_cast<unsigned>(g_ep.frames),
            static_cast<double>(g_ep.peakMag), static_cast<unsigned>(g_ep.nonzeroActiveFrames),
            static_cast<double>(g_ep.peakVelXz),
            static_cast<double>(endPos.x), static_cast<double>(endPos.y), static_cast<double>(endPos.z),
            reason ? reason : "ended");
    } else {
        Log("[AimLock] episode end: moved n/a in %.2f s (writes: input %u, vel %u; frames %u; end=%s)",
            durSec, static_cast<unsigned>(g_ep.inputWrites), static_cast<unsigned>(g_ep.velWrites),
            static_cast<unsigned>(g_ep.frames), reason ? reason : "ended");
    }

    g_ep = Episode{};
}

} // namespace

bool InstallAimLock(HMODULE hExe) {
    const int prev = g_initState.load(std::memory_order_acquire);
    if (prev != 0) return prev == 1;
    if (!hExe) {
        g_initState.store(2, std::memory_order_release);
        Log("[AimLock] NOT installed (null host module) -> fail-closed");
        return false;
    }

    uint8_t* applyCmd   = VerifyLayoutSig(hExe, kRvaApplyNpcCommand, kApplyNpcCommandSig);
    uint8_t* inputReset = VerifyLayoutSig(hExe, kRvaInputReset, kInputResetSig);
    uint8_t* moveVel    = VerifyLayoutSig(hExe, kRvaMoveVelocity, kMoveVelocitySig);
    uint8_t* moveImm    = VerifyLayoutSig(hExe, kRvaMoveImmediate, kMoveImmediateSig);

    const bool callMatch = applyCmd != nullptr && inputReset != nullptr &&
                           RipTarget(applyCmd + 0x0E, 1, 5) == reinterpret_cast<uintptr_t>(inputReset);

    float k60 = 0.0f;
    float k1 = 0.0f;
    const bool constsOk = moveVel != nullptr &&
                          Rd(RipTarget(moveVel + 0x38, 4, 8), k60) && k60 == 60.0f &&
                          Rd(RipTarget(moveVel + 0x40, 4, 8), k1) && k1 == 1.0f;

    if (!applyCmd || !inputReset || !callMatch || !moveVel || !constsOk) {
        g_ready.store(false, std::memory_order_release);
        g_initState.store(2, std::memory_order_release);
        Log("[AimLock] NOT installed (layout verification failed: applyCmd=%d inputReset=%d callMatch=%d "
            "moveVel=%d consts=%d) -> fail-closed",
            applyCmd ? 1 : 0, inputReset ? 1 : 0, callMatch ? 1 : 0, moveVel ? 1 : 0, constsOk ? 1 : 0);
        return false;
    }

    auto* facing = VerifyLayoutSig(hExe, 0x2B31290, kFacingStart);
    auto* call = VerifyLayoutSig(hExe, 0x2AF0B35, kFacingCall);
    if (moveImm && call && facing && call == moveImm + 0x85 &&
        RipTarget(call + 16, 1, 5) == reinterpret_cast<uintptr_t>(facing) &&
        VerifyLayoutSig(hExe, 0x2B31359, kFacingSync) == facing + 0xC9) {
        g_setFacing = reinterpret_cast<SetFacingFn>(facing);
    }
    Log("[AimLock] ground facing verified=%d", g_setFacing ? 1 : 0);
    g_holdReady.store(moveImm != nullptr, std::memory_order_release);
    if (!moveImm) Log("[AimLock] AimHoldPosition OFF: MoveCtrl +0x70 layout proof failed (moveImmediate sig)");
    g_ready.store(true, std::memory_order_release);
    g_initState.store(1, std::memory_order_release);
    const auto& cfg = GetConfig();
    Log("[AimLock] Ready: layout verified (applyCmd=%p inputReset=%p moveVel=%p; "
        "AimZeroMoveInput=%d AimZeroVelocity=%d AimHoldPosition=%d%s)",
        applyCmd, inputReset, moveVel,
        cfg.aimZeroMoveInput ? 1 : 0, cfg.aimZeroVelocity ? 1 : 0, cfg.aimHoldPosition ? 1 : 0,
        moveImm ? "" : " (layout unproven -> off)");
    return true;
}

void OnAimLockFrameTick(void* playerActor) {
    if (!g_ready.load(std::memory_order_acquire)) return;

    const auto& cfg = GetConfig();
    BazookaState st = BazookaState::Stowed;
    const char* endReason = "";
    if (!playerActor || !IsAimLockWanted(playerActor, cfg, st, endReason)) {
        if (g_ep.active) CloseEpisode(playerActor, playerActor ? endReason : "no player actor");
        return;
    }

    if (g_ep.active && g_ep.actor != playerActor) {
        CloseEpisode(nullptr, "actor changed");
    }

    const uintptr_t actorAddr = reinterpret_cast<uintptr_t>(playerActor);
    const char* posSrc = "unreadable";
    Vec4 curPos{};
    const bool havePos = ReadPlayerPos(actorAddr, curPos, &posSrc);

    if (!g_ep.active) {
        g_ep = Episode{};
        g_ep.active = true;
        g_ep.actor = playerActor;
        g_ep.startMs = GetTickCount64();
        g_ep.haveStartPos = havePos;
        g_ep.startPos = curPos;
        g_ep.haveLastPos = havePos;
        g_ep.lastPos = curPos;
        if (havePos) {
            Log("[AimLock] episode start: state=%s pos=(%.1f, %.1f, %.1f) cm (%s) zeroInput=%d zeroVel=%d hold=%d",
                BazookaStateToString(st),
                static_cast<double>(curPos.x), static_cast<double>(curPos.y), static_cast<double>(curPos.z),
                posSrc, cfg.aimZeroMoveInput ? 1 : 0, cfg.aimZeroVelocity ? 1 : 0, cfg.aimHoldPosition ? 1 : 0);
        } else {
            Log("[AimLock] episode start: state=%s pos=unreadable zeroInput=%d zeroVel=%d hold=%d",
                BazookaStateToString(st), cfg.aimZeroMoveInput ? 1 : 0, cfg.aimZeroVelocity ? 1 : 0,
                cfg.aimHoldPosition ? 1 : 0);
        }
    } else if (havePos) {
        g_ep.haveLastPos = true;
        g_ep.lastPos = curPos;
    }

    ++g_ep.frames;

    if (cfg.aimZeroMoveInput) {
        uintptr_t input = 0;
        uintptr_t owner = 0;
        float mag = 0.0f;
        uint8_t act = 0;
        if (Rd(actorAddr + kOffActorInput, input) && input != 0 &&
            Rd(input + kOffInputOwner, owner) && owner == actorAddr &&
            Rd(input + kOffInputMagnitude, mag) && std::isfinite(mag) &&
            Rd(input + kOffInputActive, act)) {
            const float absMag = std::fabs(mag);
            if (absMag > g_ep.peakMag) g_ep.peakMag = absMag;
            if (act != 0) ++g_ep.nonzeroActiveFrames;

            const float zeroF = 0.0f;
            const uint8_t zeroU8 = 0;
            const bool okMag = Wr(input + kOffInputMagnitude, zeroF);
            const bool okAct = Wr(input + kOffInputActive, zeroU8);
            if (okMag && okAct) ++g_ep.inputWrites;
        } else if (!g_warnedInputOwner) {
            g_warnedInputOwner = true;
            Log("[AimLock] input component check failed (actor=%p input=%p owner=%p) -> skipping input writes",
                playerActor, reinterpret_cast<void*>(input), reinterpret_cast<void*>(owner));
        }
    }

    if (cfg.aimZeroVelocity) {
        uintptr_t ctrl = 0;
        Vec4 ctrlPos{};
        Vec4 vel{};
        if (Rd(actorAddr + kOffActorMoveCtrl, ctrl) && ctrl != 0 &&
            Rd(ctrl + kOffCtrlPos, ctrlPos) && Finite4(ctrlPos) &&
            Rd(ctrl + kOffCtrlVelocity, vel) && Finite4(vel)) {
            const float vxz = std::sqrt(vel.x * vel.x + vel.z * vel.z);
            if (vxz > g_ep.peakVelXz) g_ep.peakVelXz = vxz;

            // Zero only planar X (+0x170) and Z (+0x178); keep vertical Y (+0x174) intact.
            const float zeroF = 0.0f;
            const bool okX = Wr(ctrl + kOffCtrlVelocity, zeroF);
            const bool okZ = Wr(ctrl + kOffCtrlVelocity + 8, zeroF);
            if (okX && okZ) ++g_ep.velWrites;
        } else if (!g_warnedMoveCtrl) {
            g_warnedMoveCtrl = true;
            Log("[AimLock] MoveCtrl check failed (actor=%p ctrl=%p) -> skipping velocity writes",
                playerActor, reinterpret_cast<void*>(ctrl));
        }
    }

    if (cfg.aimHoldPosition) HoldGroundPosition(playerActor);
}

void OnAimLockEnd(const char* reason) {
    if (!g_ep.active) return;
    CloseEpisode(nullptr, reason);
}

} // namespace rpg7
