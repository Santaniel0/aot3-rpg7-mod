#include "frame_tick_hook.h"
#include "aim_lock.h"
#include "equip_hook.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"
#include "unlock_hook.h"

#include <atomic>
#include <cstdint>
#include <cstring>

namespace rpg7 {

namespace {

// ---- Disassembly facts (AOT3.exe, ImageBase 0x140000000) -------------------------------------------
// HudMgr_Update 0x14307ADC0 (rcx = HUD manager, xmm1 = dt):
//   +0x00 48 83 EC 48        sub rsp,48h
//   +0x04 0F 29 74 24 20     movaps [rsp+20h],xmm6
//   +0x09 0F 28 F1           movaps xmm6,xmm1
//   +0x0C 48 89 5C 24 50     mov [rsp+50h],rbx          <- 17 stolen bytes, no RIP-relative operand,
//   +0x11 48 89 7C 24 68     mov [rsp+68h],rdi             no branch in the function targets +1..+16
//   ...
//   +0x181 mov rcx,[r13+70h] / test / flags 2|4 / call 0x142BD8060   (TS HUD widget update; it calls
//          CanFireThunderSpear(player) at 0x142BD8891 = the old RPG tick site)
// Callers: direct call 0x143372201 in DataManager_Update 0x143371C80 (rcx = [0x143F675D8] = g_DataManager
//   at its own call site 0x1434C0EA6); tail jumps 0x1430AA35A / 0x14336C1FA (other owners). We tick only
//   for the DataManager_Update call (return address 0x143372206), once per frame.
constexpr uintptr_t kHudMgrUpdateRva = 0x307ADC0;
constexpr int kHudMgrUpdateSig[] = {
    0x48, 0x83, 0xEC, 0x48, 0x0F, 0x29, 0x74, 0x24, 0x20, 0x0F, 0x28, 0xF1,
    0x48, 0x89, 0x5C, 0x24, 0x50, 0x48, 0x89, 0x7C, 0x24, 0x68,
    0x48, 0x8D, 0xB9, 0x23, 0x03, 0x00, 0x00, 0x4C, 0x89, 0x6C, 0x24, 0x40, 0x4C, 0x8B, 0xE9,
    0xE8, -1, -1, -1, -1, 0x84, 0xC0, 0x0F, 0x84, 0xFB, 0x00, 0x00, 0x00
};
constexpr size_t kHudMgrStolen = 17;

// DataManager_Update tail (0x1433721E0): WaitForSingleObject(job, INFINITE) join, then
//   mov rcx,[rip+X] (HUD manager) / test rcx,rcx / je +8 / movaps xmm1,xmm6 / call HudMgr_Update
constexpr uintptr_t kDmHudCallRva = 0x33721E0;
constexpr int kDmHudCallSig[] = {
    0xBA, 0xFF, 0xFF, 0xFF, 0xFF, 0x48, 0x8B, 0x8D, 0x80, 0x7F, 0x19, 0x00, 0xFF, 0x15, -1, -1, -1, -1,
    0x48, 0x8B, 0x0D, -1, -1, -1, -1, 0x48, 0x85, 0xC9, 0x74, 0x08, 0x0F, 0x28, 0xCE,
    0xE8, -1, -1, -1, -1, 0x0F, 0x28, 0xCE
};
constexpr size_t kDmHudCallOff = 0x21;  // E8 rel32; return address = +0x26

// GetPlayerActor 0x1434024F0 (same bytes the co-op mod verifies). Only READ, never called:
//   +0x00 mov rax,[rip+X] (g_DataManager)  +0x07 mov rcx,[rax+16628h] (scene count)
//   +0x13 mov rax,[rax+16638h] (scene array, 16-byte entries)  cmp byte [rax+rcx*16-7],0 (top.active)
//   mov rax,[top] / [+10h] / [rax] / mov rcx,[rax+50h] (world) / mov rax,[rcx+3E80h]
//   test byte [rax+1F4h],2 / jne ret / mov rax,[rcx+3E88h]
constexpr uintptr_t kGetPlayerActorRva = 0x34024F0;
constexpr int kGetPlayerActorSig[] = {
    0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x8B, 0x88, 0x28, 0x66, 0x01, 0x00, 0x48, 0x85, 0xC9, 0x74, 0x4D,
    0x48, 0x8B, 0x80, 0x38, 0x66, 0x01, 0x00, 0x48, 0x03, 0xC9, 0x80, 0x7C, 0xC8, 0xF9, 0x00, 0x74, 0x3C,
    0x48, 0x8B, 0x44, 0xC8, 0xF0, 0x48, 0x85, 0xC0, 0x74, 0x32, 0x48, 0x8B, 0x40, 0x10, 0x48, 0x85, 0xC0,
    0x74, 0x29, 0x48, 0x8B, 0x00, 0x48, 0x8B, 0x48, 0x50, 0x48, 0x85, 0xC9, 0x74, 0x1D, 0x48, 0x8B, 0x81,
    0x80, 0x3E, 0x00, 0x00, 0x48, 0x85, 0xC0, 0x74, 0x11, 0xF6, 0x80, 0xF4, 0x01, 0x00, 0x00, 0x02, 0x75,
    0x0A, 0x48, 0x8B, 0x81, 0x88, 0x3E, 0x00, 0x00, 0xC3, 0x33, 0xC0, 0xC3
};

// CheckFeatureUnlocked 0x1432EF3A0 (same AOB as unlock_hook.cpp; only READ here for g_BattleManager,
// so battle detection works even with [General] EnableUnlockHook=0): +0x04 mov r10,[rip+X]
constexpr uintptr_t kFtBattleMgrRefRva = 0x32EF3A0;
constexpr int kFtBattleMgrRefSig[] = {
    0x48, 0x83, 0xEC, 0x28, 0x4C, 0x8B, 0x15, -1, -1, -1, -1, 0x44, 0x0F, 0xB6, 0xC1,
    0x41, 0x8B, 0xD0, 0x4D, 0x85, 0xD2, 0x75, 0x14, 0x8B, 0xCA
};

constexpr size_t   kOffDmSceneCount   = 0x16628;
constexpr size_t   kOffDmSceneArray   = 0x16638;
constexpr size_t   kOffWorldPlayer    = 0x3E80;
constexpr size_t   kOffWorldPlayerAlt = 0x3E88;
constexpr size_t   kOffActorKind      = 0x1F4;
constexpr size_t   kOffActorActionCtl = 0x2D0;
constexpr uint32_t kKindPlayerCtl     = 0x2;
constexpr uint32_t kKindHuman         = 0x40;
constexpr uint32_t kKindSpecialEvent  = 0x80000;
constexpr uint64_t kOwnWindowMs       = 250;   // HUD path stays silent while the frame tick is this fresh
constexpr uint64_t kOffGraceMs        = 3000;  // keep ticking this long after mod OFF (stow/detach cleanup)

using HudMgrUpdateFn = void(__fastcall*)(void* mgr, float dt, uintptr_t a3, uintptr_t a4);

void* volatile             g_origHudMgrUpdate = nullptr;
std::atomic<const void*>   g_dmCallRet{nullptr};
uintptr_t                  g_dmVar = 0;   // &g_DataManager
uintptr_t                  g_bmVar = 0;   // &g_BattleManager
std::atomic<uint64_t>      g_lastFrameTickMs{0};
std::atomic<void*>         g_lastFrameActor{nullptr};

// Game-thread-only bookkeeping
uint64_t g_lastOnMs        = 0;
uint64_t g_lastNoActorLog  = 0;
uint64_t g_lastMismatchLog = 0;
uint32_t g_noActorLogs     = 0;

bool SafeReadMem(uintptr_t src, void* dst, size_t len) {
    if (!src) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(src), dst, len, &got) &&
           got == len;
}
template <typename T>
bool Rd(uintptr_t a, T& v) { return SafeReadMem(a, &v, sizeof(T)); }

uintptr_t RipTarget(const uint8_t* insn, size_t dispOff, size_t insnLen) {
    int32_t disp = 0;
    std::memcpy(&disp, insn + dispOff, 4);
    return reinterpret_cast<uintptr_t>(insn + insnLen) + static_cast<intptr_t>(disp);
}

// Human, not an event/special actor, has an ActionCtrl.
bool IsUsableHuman(uintptr_t actor, uint32_t* kindOut) {
    uint32_t kind = 0;
    uintptr_t ac = 0;
    if (!actor || !Rd(actor + kOffActorKind, kind) || !Rd(actor + kOffActorActionCtl, ac)) return false;
    if (kindOut) *kindOut = kind;
    return (kind & kKindHuman) && !(kind & kKindSpecialEvent) && ac != 0;
}

// GetPlayerActor semantics, read-only. Returns nullptr (and a reason) when there is no valid player.
void* LookupPlayerActor(const char** why) {
    uintptr_t dm = 0, arr = 0, top = 0, p1 = 0, p2 = 0, world = 0, a = 0;
    uint64_t n = 0;
    uint8_t active = 0;
    *why = "g_DataManager";
    if (!Rd(g_dmVar, dm) || !dm) return nullptr;
    *why = "scene stack";
    if (!Rd(dm + kOffDmSceneCount, n) || n == 0 || n > 4096) return nullptr;
    if (!Rd(dm + kOffDmSceneArray, arr) || !arr) return nullptr;
    const uintptr_t entry = arr + static_cast<uintptr_t>(n) * 16 - 16;
    if (!Rd(entry + 9, active) || !active) return nullptr;
    *why = "world";
    if (!Rd(entry, top) || !top || !Rd(top + 0x10, p1) || !p1 || !Rd(p1, p2) || !p2 ||
        !Rd(p2 + 0x50, world) || !world) {
        return nullptr;
    }
    *why = "world player slot empty";
    if (!Rd(world + kOffWorldPlayer, a) || !a) return nullptr;
    uint32_t kindA = 0;
    if (!Rd(a + kOffActorKind, kindA)) return nullptr;
    uintptr_t primary = a, other = 0;
    if (!(kindA & kKindPlayerCtl)) {
        primary = 0;
        Rd(world + kOffWorldPlayerAlt, primary);
        other = a;
    } else {
        Rd(world + kOffWorldPlayerAlt, other);
    }
    *why = "player actor not a human with ActionCtrl";
    if (IsUsableHuman(primary, nullptr)) return reinterpret_cast<void*>(primary);
    // Engine slot holds a non-human (e.g. a mount): use the other slot only if it is our controlled human.
    uint32_t kindO = 0;
    if (IsUsableHuman(other, &kindO) && (kindO & kKindPlayerCtl)) return reinterpret_cast<void*>(other);
    return nullptr;
}

void OnFrame() {
    const uint64_t now = GetTickCount64();
    if (ModEnabled()) {
        g_lastOnMs = now;
    } else if (g_lastOnMs == 0 || now - g_lastOnMs > kOffGraceMs) {
        OnAimLockEnd("mod OFF");
        return;  // inert while the mod is OFF (after the short stow/detach cleanup grace)
    }
    // Battle bookkeeping (battle generation, transient unlock state) that used to run only in the
    // CanFireThunderSpear hook, i.e. only in missions with Thunder Spears.
    UnlockHookFrameSync();
    uintptr_t bm = 0;
    if (!Rd(g_bmVar, bm) || !bm) {
        OnAimLockEnd("not in battle");
        return;  // not in battle: TS-HUD path keeps its old behaviour
    }

    const char* why = "";
    void* actor = LookupPlayerActor(&why);
    if (!actor) {
        OnAimLockEnd("no player actor");
        if ((g_lastNoActorLog == 0 || now - g_lastNoActorLog >= 10000) && g_noActorLogs < 32) {
            g_lastNoActorLog = now;
            ++g_noActorLogs;
            Log("[FrameTick] battle active but no valid player actor (%s) -> no tick this frame", why);
        }
        return;
    }
    g_lastFrameActor.store(actor, std::memory_order_relaxed);
    g_lastFrameTickMs.store(now, std::memory_order_release);
    NoteEquipTickSource("frame(HudMgr_Update<-DataManager_Update)", actor);
    OnEquipMainThreadTick(actor);
    OnAimLockFrameTick(actor);
}

void __fastcall Hook_HudMgrUpdate(void* mgr, float dt, uintptr_t a3, uintptr_t a4) {
    if (__builtin_return_address(0) == g_dmCallRet.load(std::memory_order_acquire)) {
        OnFrame();
    }
    reinterpret_cast<HudMgrUpdateFn>(g_origHudMgrUpdate)(mgr, dt, a3, a4);
}

template <size_t N>
uint8_t* Resolve(HMODULE hExe, uintptr_t rva, const int (&sig)[N], const char* name) {
    return ResolveHookTarget(hExe, rva, sig, N, name);
}

} // namespace

void NoteEquipTickSource(const char* source, void* actor) {
    static const char* s_last = nullptr;
    static uint64_t s_lastLog = 0;
    static uint32_t s_count = 0;
    ++s_count;
    const uint64_t now = GetTickCount64();
    if (source != s_last || now - s_lastLog >= 30000) {
        Log("[EquipEngine] tick source=%s actor=%p (ticks since last line: %u)", source, actor,
            static_cast<unsigned>(s_count));
        s_last = source;
        s_lastLog = now;
        s_count = 0;
    }
}

bool FrameTickOwnsEquipTick(void* hudActor) {
    const uint64_t last = g_lastFrameTickMs.load(std::memory_order_acquire);
    if (last == 0) return false;
    const uint64_t now = GetTickCount64();
    if (now - last >= kOwnWindowMs) return false;
    void* frameActor = g_lastFrameActor.load(std::memory_order_relaxed);
    if (hudActor && frameActor && hudActor != frameActor &&
        (g_lastMismatchLog == 0 || now - g_lastMismatchLog >= 10000)) {
        g_lastMismatchLog = now;
        Log("[FrameTick] TS-HUD actor %p != frame-tick actor %p (frame tick keeps ownership)", hudActor, frameActor);
    }
    return true;
}

bool InstallFrameTickHook(HMODULE hExe) {
    if (!GetConfig().frameTickHook) {
        Log("[FrameTick] disabled ([Equip] FrameTickHook=0) -> TS-HUD tick path only");
        return false;
    }
    if (g_origHudMgrUpdate) return true;

    uint8_t* fn   = Resolve(hExe, kHudMgrUpdateRva, kHudMgrUpdateSig, "HudMgr_Update");
    uint8_t* site = Resolve(hExe, kDmHudCallRva, kDmHudCallSig, "DataManager_Update HUD call");
    uint8_t* gpa  = Resolve(hExe, kGetPlayerActorRva, kGetPlayerActorSig, "GetPlayerActor");
    // InstallUnlockHook runs first and detours CheckFeatureUnlocked (its first bytes no longer match the AOB),
    // so take g_BattleManager from the unlock hook when it already resolved it; scan only as a fallback.
    const uintptr_t bmFromUnlock = BattleManagerGlobalAddr();
    uint8_t* cfu  = bmFromUnlock ? nullptr
                                 : Resolve(hExe, kFtBattleMgrRefRva, kFtBattleMgrRefSig, "CheckFeatureUnlocked (g_BattleManager ref)");
    if (!fn || !site || !gpa || (!cfu && !bmFromUnlock)) {
        Log("[FrameTick] NOT installed (signature mismatch: fn=%d site=%d getPlayer=%d bmRef=%d) -> TS-HUD tick path only",
            fn ? 1 : 0, site ? 1 : 0, gpa ? 1 : 0, (cfu || bmFromUnlock) ? 1 : 0);
        return false;
    }
    // The call site must call exactly the function we detour.
    const uint8_t* call = site + kDmHudCallOff;
    const uintptr_t callTarget = RipTarget(call, 1, 5);
    if (call[0] != 0xE8 || callTarget != reinterpret_cast<uintptr_t>(fn)) {
        Log("[FrameTick] NOT installed (DataManager_Update call at %p targets %p, expected %p) -> TS-HUD tick path only",
            call, reinterpret_cast<void*>(callTarget), fn);
        return false;
    }
    g_dmVar = RipTarget(gpa, 3, 7);
    g_bmVar = bmFromUnlock ? bmFromUnlock : RipTarget(cfu + 4, 3, 7);
    auto* base = reinterpret_cast<uint8_t*>(hExe);
    const auto inImage = [&](uintptr_t v) {
        return v > reinterpret_cast<uintptr_t>(base) && v < reinterpret_cast<uintptr_t>(base) + 0x8000000;
    };
    if (!inImage(g_dmVar) || !inImage(g_bmVar)) {
        Log("[FrameTick] NOT installed (globals outside image: dm=%p bm=%p) -> TS-HUD tick path only",
            reinterpret_cast<void*>(g_dmVar), reinterpret_cast<void*>(g_bmVar));
        return false;
    }
    InstallAimLock(hExe);
    g_dmCallRet.store(call + 5, std::memory_order_release);
    if (!InstallStolenBytesDetourPublished(fn, kHudMgrStolen, reinterpret_cast<const void*>(&Hook_HudMgrUpdate),
                                           &g_origHudMgrUpdate, "HudMgr_Update")) {
        g_dmCallRet.store(nullptr, std::memory_order_release);
        Log("[FrameTick] NOT installed (patch failed) -> TS-HUD tick path only");
        return false;
    }
    Log("[FrameTick] Installed: HudMgr_Update %p ticks from DataManager_Update (ret %p); player via GetPlayerActor "
        "layout (g_DataManager @%p), battle via g_BattleManager @%p; TS-HUD path = fallback",
        fn, call + 5, reinterpret_cast<void*>(g_dmVar), reinterpret_cast<void*>(g_bmVar));
    return true;
}

} // namespace rpg7
