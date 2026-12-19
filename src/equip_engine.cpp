#include "equip_engine.h"
#include "action_trace.h"
#include "equip_data_patch.h"
#include "equip_hook.h"
#include "fx_launch.h"
#include "ground_motion.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"
#include "unlock_hook.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

// =====================================================================================
// RPG-7V in-hand integration through AOT3's own Thunder Spear machinery.
// All RVAs / signatures / offsets: research/equip_hold_re.md (verified offline against
// the installed AOT3.exe; every signature is unique in .text, see that document).
//
// Everything is fail-closed: a missing/mismatched signature disables only that feature,
// is logged, and the rest keeps working (the timed state machine in equip_hook.cpp never
// depends on any engine call succeeding).
// =====================================================================================

namespace rpg7 {

namespace {

using ActorFn        = void(__fastcall*)(void* actor);
using StartActionFn  = void(__fastcall*)(void* actionCtrl, void* params);
using SetStatusFn    = void(__fastcall*)(void* statusComp, void* statusDesc);
using ClearStatusFn  = void(__fastcall*)(void* statusComp, uint32_t statusId, uint32_t arg);
using TestStatusFn   = uint8_t(__fastcall*)(void* statusComp, uint32_t statusId);

// ---- Actor / component offsets (validated against instruction bytes at install time) ----
constexpr size_t   kOffActorCharId       = 0x36;   // u16 character id (0x64 = custom avatar; ref/mp/game_api.cpp)
constexpr size_t   kOffActorCostume      = 0x38;   // u16 costume id   (ref/mp/game_api.cpp)
constexpr size_t   kOffActorActionCtrl   = 0x2D0;  // ActionCtrl*            (TryFireTS +0x12)
constexpr size_t   kOffActorStatusComp   = 0x2E8;  // status component       (0x1400FC5B0 getter)
constexpr size_t   kOffActorWeaponMgr    = 0x318;  // weapon-model manager   (AttachTS +0x23)
constexpr size_t   kOffWeaponMgrTsHeld   = 0x1B3B; // request flag, not proof of a spawned model
constexpr size_t   kOffActionCtrlMode    = 0x185C; // byte: action list mode (StartByGroup +0x04)
constexpr size_t   kOffActionCtrlLists   = 0x14A8; // ActionList*[3]         (StartByGroup +0x2E; +0x14C0 is channels)
constexpr uint8_t  kActionModeBlocked    = 2;      // CanFireThunderSpear refuses mode 2 (hub/downed/grabbed/cutscene)
constexpr uint8_t  kActionModeMax        = 2;      // [Round 10] Only 3 mode slots exist at +0x14A8 (0, 1, 2)
constexpr uint32_t kStatusTsHeld         = 0xB2;   // set by action event 26, cleared by event 27
constexpr uint32_t kDefaultDrawKey       = 0xAC8CAFCEu; // 14030
constexpr uint32_t kDefaultAimKey        = 0x7C509706u; // 14000
constexpr uint32_t kFireHostKey          = 0xAB7E0EC0u; // 14010 (fx_launch fire host)
constexpr int      kMaxActionListWalk    = 8192;
constexpr size_t   kMaxRepairWindowSlots = 20;

// ---- Signatures (-1 = wildcard) ----
// AttachTS_Primary 0x1433F1D80: test rcx,rcx / je / push rsi / sub rsp,20 / mov rsi,rcx / call special-char / ...
constexpr uintptr_t kAttachTsRva = 0x33F1D80;
constexpr int kAttachTsSig[] = {
    0x48, 0x85, 0xC9, 0x0F, 0x84, 0xE2, 0x00, 0x00, 0x00, 0x56, 0x48, 0x83, 0xEC, 0x20,
    0x48, 0x8B, 0xF1, 0xE8, -1, -1, -1, -1, 0x84, 0xC0, 0x0F, 0x85, 0xC8, 0x00, 0x00, 0x00
};
// RestoreBlades (DetachTS_Primary) 0x1433F0C50
constexpr uintptr_t kRestoreBladesRva = 0x33F0C50;
constexpr int kRestoreBladesSig[] = {
    0x48, 0x85, 0xC9, 0x0F, 0x84, 0x89, 0x01, 0x00, 0x00, 0x55, 0x48, 0x83, 0xEC, 0x30,
    0x48, 0x8B, 0xE9, 0xE8
};
// TryFireThunderSpear 0x1433D7100 (script-table entry; CanFireTS + BattleArts[0x19] + ExecuteSpecialAction)
constexpr uintptr_t kTryFireTsRva = 0x33D7100;
constexpr int kTryFireTsSig[] = {
    0x48, 0x83, 0xEC, 0x58, 0x48, 0x85, 0xC9, 0x0F, 0x84, 0xA2, 0x00, 0x00, 0x00,
    0x48, 0x89, 0x5C, 0x24, 0x50, 0x48, 0x8B, 0x99, 0xD0, 0x02, 0x00, 0x00,
    0x48, 0x85, 0xDB, 0x0F, 0x84, 0x88, 0x00, 0x00, 0x00, 0xE8
};
// StartAction 0x142AA5C90 (queues params->key on channel params->channel)
constexpr uintptr_t kStartActionRva = 0x2AA5C90;
constexpr int kStartActionSig[] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x63, 0x02,
    0x48, 0x8B, 0xF9, 0x48, 0x69, 0xC8, 0x60, 0x01, 0x00, 0x00, 0x48, 0x8B, 0xDA,
    0x80, 0x7C, 0x39, 0x4F, 0x00, 0x0F, 0x85
};
// StartActionByGroup 0x142AA5A30 - only used to validate the +0x185C / +0x14A8 list layout
constexpr uintptr_t kStartByGroupRva = 0x2AA5A30;
constexpr int kStartByGroupSig[] = {
    0x48, 0x83, 0xEC, 0x58, 0x44, 0x0F, 0xB6, 0x91, 0x5C, 0x18, 0x00, 0x00, 0x33, 0xC0,
    0x48, 0x89, 0x44, 0x24, 0x20, 0x4C, 0x8B, 0xC9, 0x48, 0x89, 0x44, 0x24, 0x2C,
    0x44, 0x8B, 0xDA, 0x48, 0x89, 0x44, 0x24, 0x34, 0x32, 0xD2, 0x66, 0x89, 0x44, 0x24, 0x3C,
    0x88, 0x44, 0x24, 0x3E, 0x4A, 0x8B, 0x84, 0xD1, 0xA8, 0x14, 0x00, 0x00
};
// Action event 26 tail (0x142AA9583): AttachTS(actor); InitStatusDesc; desc.id=0xB2; SetStatus(comp,&desc)
constexpr uintptr_t kAttachEvtRva = 0x2AA9583;
constexpr int kAttachEvtSig[] = {
    0x49, 0x8B, 0x4C, 0x24, 0x10, 0xE8, -1, -1, -1, -1, 0x48, 0x8D, 0x8D, -1, -1, -1, -1,
    0xE8, -1, -1, -1, -1, 0x66, 0x44, 0x89, 0xAD, -1, -1, -1, -1, 0x48, 0x8D, 0x95, -1, -1, -1, -1,
    0x48, 0x8B, 0xCB, 0xE8, -1, -1, -1, -1
};
// Action event 27 tail (0x142AA9617): RestoreBlades(actor); ClearStatus(comp, 0xB2, 0)
constexpr uintptr_t kDetachEvtRva = 0x2AA9617;
constexpr int kDetachEvtSig[] = {
    0x49, 0x8B, 0x4C, 0x24, 0x10, 0xE8, -1, -1, -1, -1, 0x41, 0x8B, 0xD5, 0x45, 0x33, 0xC0,
    0x48, 0x8B, 0xCB, 0xE8, -1, -1, -1, -1
};
// Action event 26 head (0x142AA9506): r13d=0xB2; TestStatus(comp, 0xB2); jne skip
constexpr uintptr_t kTestStatusEvtRva = 0x2AA9506;
constexpr int kTestStatusEvtSig[] = {
    0x41, 0xBD, 0xB2, 0x00, 0x00, 0x00, 0x41, 0x8B, 0xD5, 0x48, 0x8B, 0xC8, 0xE8, -1, -1, -1, -1,
    0x84, 0xC0, 0x0F, 0x85
};
// Per-frame HUD call sites of CanFireThunderSpear(player) (0x142BD8891 / 0x142C22901)
constexpr uintptr_t kHudSiteARva = 0x2BD888B;
constexpr int kHudSiteASig[] = {
    0x88, 0x87, 0x44, 0x30, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0x33, 0xC9, 0x88, 0x87, 0x45, 0x30, 0x00, 0x00
};
constexpr uintptr_t kHudSiteBRva = 0x2C228FB;
constexpr int kHudSiteBSig[] = {
    0x88, 0x83, 0x44, 0x30, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0x33, 0xC9, 0x88, 0x83, 0x45, 0x30, 0x00, 0x00
};

// ---- Resolved engine entry points ----
ActorFn       g_attachTs        = nullptr;
ActorFn       g_restoreBlades   = nullptr; // original entry (never called directly while hooked)
ActorFn       g_origRestore     = nullptr; // trampoline when the suppression hook is installed
ActorFn       g_tryFireTs       = nullptr;
StartActionFn g_startAction     = nullptr;
SetStatusFn   g_setStatus       = nullptr;
ClearStatusFn g_clearStatus     = nullptr;
TestStatusFn  g_testStatus      = nullptr;
bool          g_actionListOk    = false;
// TryFireTS internals, decoded from its own bytes (diagnostics only, never written):
//   +0x2B mov rax,[rip+X] (table root)  +0x32 mov ecx,[rip+Y] (row-set index)
//   +0x38 mov rdx,[rax+rcx*8+0xA40]     +0x49 cmp qword [rdx+0x10],0x19   +0x63 mov ecx,0x44B
const uint8_t* g_baRootPtr      = nullptr; // address of the qword global
const uint8_t* g_baIndexPtr     = nullptr; // address of the dword global
bool          g_weaponMgrOk     = false;
const uint8_t* g_weaponVisReturn = nullptr;
uint64_t g_nextSlotCheck = 0;
void* g_lastSlotModel = nullptr;
int g_lastSlotReady = -1; // -1 = not logged yet this request
// [Round 12 integration] A cold model load can take longer than one 400 ms check: re-request at most every
// kSlotRetryMs so a missing slot alone never exhausts AttachRepairMaxCount (3 per 2000 ms) and force-stows.
constexpr uint64_t kSlotRetryMs = 1200;
// Per draw: a model that never spawns (missing asset for this costume) must not be re-requested forever.
constexpr uint32_t kMaxSlotRepairs = 4;
uint32_t g_slotRepairs = 0;
std::atomic<const uint8_t*> g_hudRetA{nullptr};  // read by the game thread, written once at install
std::atomic<const uint8_t*> g_hudRetB{nullptr};

std::atomic<bool>  g_installed{false};
std::atomic<void*> g_attachedActor{nullptr};  // actor we attached the RPG to (main thread writes)

// Main-thread-only bookkeeping
void*    g_pendingAttachActor = nullptr;
uint64_t g_pendingAttachAt    = 0;
void*    g_pendingDetachActor = nullptr;
uint64_t g_pendingDetachAt    = 0;
uint64_t g_lastRepairMs       = 0;
uint32_t g_repairCount        = 0;
uint64_t g_repairTimes[kMaxRepairWindowSlots] = {}; // [Round 10] rolling timestamps of slot-drop repairs
size_t   g_repairTimeCount    = 0;
uint32_t g_suppressedDetaches = 0;
uint32_t g_missingKeyLogs     = 0;
bool     g_allowDetach        = false;
// [OffSwitch] Set from any thread when the mod is switched OFF: the next stow on the game thread
// detaches at once (no stow delay, no stow motion) and drops every pending attach / re-aim.
std::atomic<bool> g_immediateDetach{false};
// [Round 10] Raised when EquipEngine aborts a draw/attach or gives up after repeated weapon-slot
// drops (after restoring blades); polled once by equip_hook.cpp via EquipEngineTakeAttachFailure().
std::atomic<bool>     g_attachFailure{false};
std::atomic<uint64_t> g_lastDrawProbeLogMs{0};
std::atomic<void*>    g_lastDrawProbeLogActor{nullptr};

template <size_t N>
uint8_t* Resolve(HMODULE hExe, uintptr_t rva, const int (&sig)[N], const char* name) {
    return ResolveHookTarget(hExe, rva, sig, N, name);
}

// Decode an E8 rel32 call at `p` and return its target if it lies in .text.
uint8_t* CallTarget(HMODULE hExe, const uint8_t* p) {
    if (!p || p[0] != 0xE8) return nullptr;
    int32_t rel = 0;
    std::memcpy(&rel, p + 1, 4);
    uint8_t* tgt = const_cast<uint8_t*>(p) + 5 + rel;
    auto* base = reinterpret_cast<uint8_t*>(hExe);
    if (tgt < base) return nullptr;
    if (!IsRvaInTextSection(hExe, static_cast<uintptr_t>(tgt - base), 16)) return nullptr;
    return tgt;
}

template <typename T>
inline T ReadAt(const void* base, size_t off) {
    T v{};
    std::memcpy(&v, static_cast<const uint8_t*>(base) + off, sizeof(T));
    return v;
}

// Fault-tolerant read for diagnostics on pointers we did not validate (ReadProcessMemory on
// our own process fails cleanly instead of raising an access violation).
bool SafeRead(const void* src, void* dst, size_t len) {
    if (!src) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), src, dst, len, &got) && got == len;
}

void __fastcall Hook_RestoreBlades(void* actor) {
    if (!actor) return; // original: test rcx,rcx / je ret
    const auto& cfg = GetConfig();
    const BazookaState st = GetBazookaState();
    const bool holdActive = (st == BazookaState::Drawing || st == BazookaState::Equipped ||
                             st == BazookaState::Aiming || st == BazookaState::Firing);
    if (!g_allowDetach && ModEnabled() &&
        !g_immediateDetach.load(std::memory_order_acquire) &&
        !g_attachFailure.load(std::memory_order_acquire) &&
        cfg.enableEquipHook && cfg.engineEquip &&
        cfg.keepBazookaInHand && cfg.suppressNativeTsDetach &&
        holdActive &&
        actor == g_attachedActor.load(std::memory_order_acquire)) {
        // A native TS action ended (event 27) or was interrupted while the RPG-7V is drawn:
        // keep it in hands; blades stay hidden until the player stows.
        if (g_suppressedDetaches++ < 8) {
            Log("[EquipEngine] Suppressed native RestoreBlades while RPG-7V drawn (actor=%p, #%u)",
                actor, static_cast<unsigned>(g_suppressedDetaches));
        }
        return;
    }
    g_origRestore(actor);
}

bool InstallRestoreBladesHook(uint8_t* target) {
    // Patch 14 bytes [test rcx,rcx | je rel32 | push rbp | sub rsp,0x30]; the null check is
    // re-implemented in Hook_RestoreBlades, so the trampoline only needs push/sub + jmp back.
    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;
    std::memcpy(tramp, target + 9, 5);           // 55 48 83 EC 30
    WriteAbsJmp64(tramp + 5, target + 14);       // -> mov rbp, rcx ...
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    g_origRestore = reinterpret_cast<ActorFn>(tramp);

    uint8_t patch[14];
    WriteAbsJmp64(patch, reinterpret_cast<const void*>(&Hook_RestoreBlades));
    if (!PatchCodeBytes(target, patch, sizeof(patch))) {
        g_origRestore = nullptr;
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }
    return true;
}

void CallRestoreBlades(void* actor) {
    g_allowDetach = true;
    if (g_origRestore) {
        g_origRestore(actor);
    } else if (g_restoreBlades) {
        g_restoreBlades(actor);
    }
    g_allowDetach = false;
}

void* GetStatusComp(void* actor) {
    if (!actor || !g_testStatus) return nullptr;
    void* comp = nullptr;
    if (!SafeRead(static_cast<const uint8_t*>(actor) + kOffActorStatusComp, &comp, sizeof(comp))) return nullptr;
    return comp;
}

void SetTsHeldStatus(void* actor) {
    void* comp = GetStatusComp(actor);
    if (!comp || !g_setStatus) return;
    if (g_testStatus(comp, kStatusTsHeld)) return;
    // Exact replica of 0x1400FD160 (status descriptor init) + desc.id = 0xB2 (event 26)
    alignas(16) uint8_t desc[0x40] = {};
    const uint16_t id = static_cast<uint16_t>(kStatusTsHeld);
    std::memcpy(desc + 0x14, &id, 2);
    desc[0x16] = 0xFF;
    const float minusOne = -1.0f;
    std::memcpy(desc + 0x30, &minusOne, 4);
    g_setStatus(comp, desc);
}

void ClearTsHeldStatus(void* actor) {
    void* comp = GetStatusComp(actor);
    if (!comp || !g_clearStatus) return;
    if (!g_testStatus(comp, kStatusTsHeld)) return;
    g_clearStatus(comp, kStatusTsHeld, 0);
}

// [Round 10] Fault-tolerant read of actor->weaponMgr (+0x318) and its TS-held byte (+0x1B3B).
// Returns false if weapon-mgr layout wasn't verified, mgr is null, or either pointer is unreadable.
bool ReadWeaponMgrTsHeld(void* actor, uint8_t* outHeld) {
    if (outHeld) *outHeld = 0;
    if (!actor || !g_weaponMgrOk) return false;
    void* mgr = nullptr;
    if (!SafeRead(static_cast<const uint8_t*>(actor) + kOffActorWeaponMgr, &mgr, sizeof(mgr)) || !mgr) {
        return false;
    }
    uint8_t held = 0;
    if (!SafeRead(static_cast<const uint8_t*>(mgr) + kOffWeaponMgrTsHeld, &held, sizeof(held))) {
        return false;
    }
    if (outHeld) *outHeld = held;
    return true;
}

// RequestSlotModel stores the WMD immediately. The deferred manager update creates
// [mgr+20] later. The visibility loop dereferences that object's +28 for RCX.
struct WeaponSlot {
    const uint8_t* mgr = nullptr;
    uint16_t wmd = 0;
    void* model = nullptr;
    bool missing = false;
};

bool ReadRpgSlot(void* actor, WeaponSlot& slot) {
    const uint8_t* obj = nullptr;
    if (!actor || !g_weaponVisReturn ||
        !SafeRead(static_cast<const uint8_t*>(actor) + kOffActorWeaponMgr, &slot.mgr, sizeof(slot.mgr)) ||
        !slot.mgr || !SafeRead(slot.mgr + 0x21E, &slot.wmd, sizeof(slot.wmd)) ||
        !SafeRead(slot.mgr + 0x20, &obj, sizeof(obj))) return false;
    if (obj && !SafeRead(obj + 0x28, &slot.model, sizeof(slot.model))) return false;
    slot.missing = !slot.model || (slot.wmd != 0x667 && slot.wmd != 0x66D);
    return !slot.missing;
}

bool SlotNeedsRepair(void* actor, uint64_t now) {
    if (!g_weaponVisReturn || now < g_nextSlotCheck) return false;
    WeaponSlot slot{};
    const bool ready = ReadRpgSlot(actor, slot);
    g_nextSlotCheck = now + (ready ? 200 : kSlotRetryMs);
    if (!ready && !slot.missing) {
        static bool warned = false;
        if (!warned) Log("[EquipEngine] slot 0 unreadable, skipping repair");
        warned = true;
        return false;
    }
    if (static_cast<int>(ready) != g_lastSlotReady || slot.model != g_lastSlotModel) {
        g_lastSlotReady = ready ? 1 : 0;
        Log("[EquipEngine] slot 0 %s: wmd=0x%X model=%p (held=1)",
            ready ? "spawn confirmed" : "missing or replaced", static_cast<unsigned>(slot.wmd), slot.model);
        g_lastSlotModel = slot.model;
    }
    if (ready) return false;
    if (g_slotRepairs >= kMaxSlotRepairs) {
        if (g_slotRepairs++ == kMaxSlotRepairs) {
            Log("[EquipEngine] slot 0 still empty after %u re-requests: keeping RPG-7V equipped without a model",
                static_cast<unsigned>(kMaxSlotRepairs));
        }
        g_nextSlotCheck = now + 5000;
        return false;
    }
    ++g_slotRepairs;
    return true;
}

// [Round 10] Fault-tolerant snapshot of an actor's identity, weapon manager, action mode, ch0 key,
// and whether the RPG draw/aim/fire keys exist in the current mode's action list. Thread-safe (SafeRead only).
struct ActorDrawProbe {
    bool     charIdOk    = false;
    uint16_t charId      = 0;
    bool     costumeOk   = false;
    uint16_t costumeId   = 0;
    bool     weaponMgrOk = false;
    uint8_t  tsHeld      = 0;
    bool     acOk        = false;
    bool     modeOk      = false;
    uint8_t  mode        = 0;
    bool     ch0Ok       = false;
    uint32_t ch0Key      = 0;
    bool     listOk      = false;
    int      listNodes   = 0;
    bool     hasDraw     = false;
    bool     hasAim      = false;
    bool     hasFire     = false;
};

void ResetRepairWindow() {
    g_repairTimeCount = 0;
    g_lastRepairMs = 0;
}

bool ProbeActorForDraw(void* actor, ActorDrawProbe& p, const char** whyOut) {
    p = ActorDrawProbe{};
    auto setWhy = [&](const char* w) {
        if (whyOut) *whyOut = w;
    };
    if (!ModEnabled()) {
        setWhy("mod disabled");
        return false;
    }
    if (!actor) {
        setWhy("no player actor");
        return false;
    }
    const auto& cfg = GetConfig();
    const auto* base = static_cast<const uint8_t*>(actor);

    p.charIdOk  = SafeRead(base + kOffActorCharId, &p.charId, sizeof(p.charId));
    p.costumeOk = SafeRead(base + kOffActorCostume, &p.costumeId, sizeof(p.costumeId));

    if (g_weaponMgrOk) {
        p.weaponMgrOk = ReadWeaponMgrTsHeld(actor, &p.tsHeld);
    }

    const uint8_t* ac = nullptr;
    if (SafeRead(base + kOffActorActionCtrl, &ac, sizeof(ac)) && ac) {
        p.acOk = true;
        p.modeOk = SafeRead(ac + kOffActionCtrlMode, &p.mode, sizeof(p.mode));

        const uint8_t* ch0Entry = nullptr;
        uint32_t ch0Key = 0;
        if (SafeRead(ac + 0x20, &ch0Entry, sizeof(ch0Entry)) && ch0Entry &&
            SafeRead(ch0Entry, &ch0Key, sizeof(ch0Key))) {
            p.ch0Ok = true;
            p.ch0Key = ch0Key;
        }

        // Walk the current mode's action list (indices 0..kActionModeMax = 0..2 only; +0x14C0 is channels).
        // Also walk mode 2 for diagnostics (slot 2 exists at +0x14B8), even though mode 2 is refused below.
        if (g_actionListOk && p.modeOk && p.mode <= kActionModeMax) {
            const uint32_t drawCheck = (cfg.drawActionKey != 0) ? cfg.drawActionKey : kDefaultDrawKey;
            const uint32_t aimCheck  = (cfg.aimActionKey  != 0) ? cfg.aimActionKey  : kDefaultAimKey;
            const uint8_t* list = nullptr;
            const uint8_t* head = nullptr;
            const uint8_t* node = nullptr;
            if (SafeRead(ac + kOffActionCtrlLists + static_cast<size_t>(p.mode) * 8, &list, sizeof(list)) && list &&
                SafeRead(list + 8, &head, sizeof(head)) && head &&
                SafeRead(head, &node, sizeof(node))) {
                bool hasFireHost = false;
                bool hasTsFire   = false;
                int n = 0;
                bool readErr = false;
                bool foundAll = false;
                for (; node && node != head && n < kMaxActionListWalk; ++n) {
                    uint8_t nodeBuf[0x20] = {};
                    if (!SafeRead(node, nodeBuf, sizeof(nodeBuf))) {
                        readErr = true;
                        break;
                    }
                    const uint8_t* next  = nullptr;
                    const uint8_t* entry = nullptr;
                    std::memcpy(&next,  nodeBuf + 0x00, sizeof(next));
                    std::memcpy(&entry, nodeBuf + 0x18, sizeof(entry));
                    if (entry) {
                        uint32_t key = 0;
                        if (SafeRead(entry, &key, sizeof(key))) {
                            if (key == drawCheck)    p.hasDraw = true;
                            if (key == aimCheck)     p.hasAim  = true;
                            if (key == kFireHostKey) hasFireHost = true;
                            if (FxLaunchIsTsFireKey(key)) hasTsFire = true;
                        }
                    }
                    node = next;
                    // [Round 10 review] stop as soon as every key is found (~1400 nodes = ~2800 reads per walk)
                    if (p.hasDraw && p.hasAim && (cfg.rpgFireHostAction ? hasFireHost : (hasFireHost || hasTsFire))) {
                        foundAll = true;
                        ++n;
                        break;
                    }
                }
                p.listNodes = n;
                p.listOk = (!readErr && (foundAll || node == head));
                p.hasFire = cfg.rpgFireHostAction ? hasFireHost : (hasFireHost || hasTsFire);
            }
        }
    }

    if (!cfg.validateActorBeforeDraw) {
        setWhy("ok (validation disabled)");
        return true;
    }

    if (cfg.engineEquip && cfg.keepBazookaInHand) {
        if (!g_weaponMgrOk) {
            setWhy("weapon manager layout unverified");
            return false;
        }
        if (!p.weaponMgrOk) {
            setWhy("weapon manager unreadable");
            return false;
        }
        if (g_attachTs && !g_restoreBlades && !g_origRestore) {
            setWhy("RestoreBlades unresolved");
            return false;
        }
    }

    if (!g_actionListOk) {
        setWhy("action list layout unverified");
        return false;
    }
    if (!p.acOk) {
        setWhy("ActionCtrl unreadable");
        return false;
    }
    if (!p.modeOk) {
        setWhy("action mode unreadable");
        return false;
    }
    if (p.mode == kActionModeBlocked) {
        setWhy("action mode 2 (blocked)");
        return false;
    }
    if (p.mode > kActionModeMax) {
        setWhy("action mode unknown");
        return false;
    }
    if (!p.listOk) {
        setWhy("action list unreadable");
        return false;
    }
    if (!p.hasDraw || !p.hasAim || !p.hasFire) {
        if (!p.hasDraw && !p.hasAim && !p.hasFire) {
            setWhy("missing draw/aim/fire keys in mode list");
        } else if (!p.hasDraw) {
            setWhy("missing draw action key in mode list");
        } else if (!p.hasAim) {
            setWhy("missing aim action key in mode list");
        } else {
            setWhy("missing fire action key in mode list");
        }
        return false;
    }

    setWhy("ok");
    return true;
}

void LogDrawAttemptProbe(void* actor, const ActorDrawProbe& p, bool allowed, const char* why, const char* stage) {
    char charBuf[16];
    char costumeBuf[16];
    char modeBuf[16];
    char ch0Buf[16];
    char mgrBuf[24];
    char listBuf[24];
    char keysBuf[16];

    if (p.charIdOk)  std::snprintf(charBuf, sizeof(charBuf), "%u", static_cast<unsigned>(p.charId));
    else             std::snprintf(charBuf, sizeof(charBuf), "?");
    if (p.costumeOk) std::snprintf(costumeBuf, sizeof(costumeBuf), "%u", static_cast<unsigned>(p.costumeId));
    else             std::snprintf(costumeBuf, sizeof(costumeBuf), "?");
    if (p.modeOk)    std::snprintf(modeBuf, sizeof(modeBuf), "%u", static_cast<unsigned>(p.mode));
    else             std::snprintf(modeBuf, sizeof(modeBuf), "?");
    if (p.ch0Ok)     std::snprintf(ch0Buf, sizeof(ch0Buf), "0x%08X", static_cast<unsigned>(p.ch0Key));
    else             std::snprintf(ch0Buf, sizeof(ch0Buf), "?");

    if (!g_weaponMgrOk)     std::snprintf(mgrBuf, sizeof(mgrBuf), "unverified");
    else if (p.weaponMgrOk) std::snprintf(mgrBuf, sizeof(mgrBuf), "ok(held=%u)", static_cast<unsigned>(p.tsHeld));
    else                    std::snprintf(mgrBuf, sizeof(mgrBuf), "unreadable");

    if (!g_actionListOk) std::snprintf(listBuf, sizeof(listBuf), "unverified");
    else if (p.listOk)   std::snprintf(listBuf, sizeof(listBuf), "ok(n=%d)", p.listNodes);
    else                 std::snprintf(listBuf, sizeof(listBuf), "unreadable");

    if (p.listOk) {
        std::snprintf(keysBuf, sizeof(keysBuf), "%d/%d/%d",
                      p.hasDraw ? 1 : 0, p.hasAim ? 1 : 0, p.hasFire ? 1 : 0);
    } else {
        std::snprintf(keysBuf, sizeof(keysBuf), "?/?/?");
    }

    if (allowed) {
        Log("[EquipEngine] Draw attempt (%s): actor=%p char=%s costume=%s mode=%s ch0=%s weaponMgr=%s list=%s "
            "keys(draw/aim/fire)=%s -> ALLOWED",
            stage, actor, charBuf, costumeBuf, modeBuf, ch0Buf, mgrBuf, listBuf, keysBuf);
    } else {
        Log("[EquipEngine] Draw attempt (%s): actor=%p char=%s costume=%s mode=%s ch0=%s weaponMgr=%s list=%s "
            "keys(draw/aim/fire)=%s -> REFUSED (%s)",
            stage, actor, charBuf, costumeBuf, modeBuf, ch0Buf, mgrBuf, listBuf, keysBuf,
            why ? why : "unknown");
    }
}

// [Round 10] Main-thread clean give-up: cancels timers, clears g_attachedActor BEFORE calling
// RestoreBlades (so Hook_RestoreBlades never suppresses it), restores ODM blades, logs one
// explanatory line, and raises g_attachFailure for equip_hook.cpp to return to Stowed.
void AbortAttachAndRestoreBlades(void* actor, const char* reason, bool restoreBladesNow) {
    g_pendingAttachAt = 0;
    g_pendingAttachActor = nullptr;
    g_pendingDetachAt = 0;
    g_pendingDetachActor = nullptr;
    g_attachedActor.store(nullptr, std::memory_order_release);
    ResetRepairWindow();

    if (restoreBladesNow && actor) {
        CallRestoreBlades(actor);
        ClearTsHeldStatus(actor);
    }

    char charBuf[16] = "?";
    char costumeBuf[16] = "?";
    char modeBuf[16] = "?";
    if (actor) {
        const auto* base = static_cast<const uint8_t*>(actor);
        uint16_t charId = 0, costumeId = 0;
        if (SafeRead(base + kOffActorCharId, &charId, sizeof(charId))) {
            std::snprintf(charBuf, sizeof(charBuf), "%u", static_cast<unsigned>(charId));
        }
        if (SafeRead(base + kOffActorCostume, &costumeId, sizeof(costumeId))) {
            std::snprintf(costumeBuf, sizeof(costumeBuf), "%u", static_cast<unsigned>(costumeId));
        }
        const uint8_t* ac = nullptr;
        uint8_t mode = 0;
        if (SafeRead(base + kOffActorActionCtrl, &ac, sizeof(ac)) && ac &&
            SafeRead(ac + kOffActionCtrlMode, &mode, sizeof(mode))) {
            std::snprintf(modeBuf, sizeof(modeBuf), "%u", static_cast<unsigned>(mode));
        }
    }

    Log("[EquipEngine] Attach aborted (%s; actor=%p char=%s costume=%s mode=%s) -> %s, signalling Stowed",
        reason ? reason : "unknown", actor, charBuf, costumeBuf, modeBuf,
        restoreBladesNow ? "detached & ODM blades restored" : "blades untouched");
    g_attachFailure.store(true, std::memory_order_release);
}

// Queue an ActionData record (by its key) on the player's action controller, only if that key
// exists in the action list of the controller's current mode (same walk as 0x142AA5A30).
bool PlayActionKey(void* actor, uint32_t key, const char* tag) {
    if (!ModEnabled() || !actor || key == 0 || !g_startAction || !g_actionListOk) return false;
    const auto& cfg = GetConfig();
    uint8_t* ac = nullptr;
    if (!SafeRead(static_cast<const uint8_t*>(actor) + kOffActorActionCtrl, &ac, sizeof(ac)) || !ac) return false;
    uint8_t mode = 0;
    if (!SafeRead(ac + kOffActionCtrlMode, &mode, sizeof(mode))) return false;
    if (mode == kActionModeBlocked || mode > kActionModeMax) {
        Log("[EquipEngine] %s action 0x%08X skipped (action mode %u)",
            tag, static_cast<unsigned>(key), static_cast<unsigned>(mode));
        return false;
    }
    const uint8_t* list = nullptr;
    const uint8_t* head = nullptr;
    const uint8_t* node = nullptr;
    if (!SafeRead(ac + kOffActionCtrlLists + static_cast<size_t>(mode) * 8, &list, sizeof(list)) || !list) return false;
    if (!SafeRead(list + 8, &head, sizeof(head)) || !head) return false;
    if (!SafeRead(head, &node, sizeof(node))) return false;

    bool found = false;
    for (int n = 0; node && node != head && n < kMaxActionListWalk; ++n) {
        uint8_t nodeBuf[0x20] = {};
        if (!SafeRead(node, nodeBuf, sizeof(nodeBuf))) break;
        const uint8_t* next = nullptr;
        const uint8_t* entry = nullptr;
        std::memcpy(&next, nodeBuf + 0x00, sizeof(next));
        std::memcpy(&entry, nodeBuf + 0x18, sizeof(entry));
        uint32_t entryKey = 0;
        if (entry && SafeRead(entry, &entryKey, sizeof(entryKey)) && entryKey == key) {
            found = true;
            break;
        }
        node = next;
    }
    if (!found) {
        if (g_missingKeyLogs++ < 16) {
            Log("[EquipEngine] %s action 0x%08X not in action list (mode %u); skipped",
                tag, static_cast<unsigned>(key), static_cast<unsigned>(mode));
        }
        return false;
    }

    // Params layout = ExecuteSpecialAction / TryFireTS stack block (see equip_hold_re.md §4)
    alignas(16) uint8_t params[0x40] = {};
    const int32_t channel = cfg.actionChannel;
    const int32_t minusOne = -1;
    const float blend = cfg.actionBlend;
    const float weight = 100.0f;
    std::memcpy(params + 0x00, &channel, 4);
    std::memcpy(params + 0x08, &minusOne, 4);
    std::memcpy(params + 0x0C, &blend, 4);
    std::memcpy(params + 0x20, &key, 4);
    std::memcpy(params + 0x24, &weight, 4);
    // StartAction ignores a request while +0x4F is set. Do not claim a pre-existing queue.
    uint8_t pending = 0;
    const bool groundHost = key == kDefaultAimKey && channel == 0 && mode == 0 &&
                            SafeRead(ac + 0x4F, &pending, sizeof(pending)) && !pending;
    g_startAction(ac, params);
    if (groundHost) NoteGroundMotionRequest(actor, ac, key);
    Log("[EquipEngine] %s action 0x%08X queued (mode %u, channel %d)",
        tag, static_cast<unsigned>(key), static_cast<unsigned>(mode), channel);
    return true;
}

void DoAttach(void* actor) {
    if (!actor || !g_attachTs || !ModEnabled()) return;
    const auto& cfg = GetConfig();
    uint8_t heldBefore = 0;
    const bool readableBefore = ReadWeaponMgrTsHeld(actor, &heldBefore);
    if (cfg.validateActorBeforeDraw && g_weaponMgrOk && !readableBefore) {
        AbortAttachAndRestoreBlades(actor, "weapon manager unreadable at attach time", false);
        return;
    }

    g_attachTs(actor);

    uint8_t heldAfter = 0;
    if (g_weaponMgrOk) {
        const bool readableAfter = ReadWeaponMgrTsHeld(actor, &heldAfter);
        if (!readableAfter || heldAfter == 0) {
            // AttachTS_Primary returned early (e.g. 0x1433EAFC0 special-char predicate) or failed to mark slot 0.
            AbortAttachAndRestoreBlades(actor, "AttachTS_Primary did not set weapon-mgr +0x1B3B", true);
            return;
        }
    }

    if (cfg.setTsStatusFlag) SetTsHeldStatus(actor);
    g_attachedActor.store(actor, std::memory_order_release);
    ResetRepairWindow();
    g_nextSlotCheck = GetTickCount64() + kSlotRetryMs;
    g_lastSlotModel = nullptr;
    g_lastSlotReady = -1;
    g_slotRepairs = 0;
    Log("[EquipEngine] RPG-7V requested (AttachTS_Primary, actor=%p, status0xB2=%d, held=%u->%u)",
        actor, (cfg.setTsStatusFlag && g_setStatus) ? 1 : 0,
        static_cast<unsigned>(heldBefore), static_cast<unsigned>(heldAfter));
}

void DoDetach(void* actor) {
    void* attached = g_attachedActor.load(std::memory_order_acquire);
    if (!attached) return;
    g_attachedActor.store(nullptr, std::memory_order_release);
    ResetRepairWindow();
    if (attached == actor && actor) {
        CallRestoreBlades(actor);
        ClearTsHeldStatus(actor);
        Log("[EquipEngine] RPG-7V detached, ODM blades restored (actor=%p)", actor);
    } else {
        Log("[EquipEngine] Attached actor %p is stale (current %p); bookkeeping cleared only", attached, actor);
    }
}

// ---------------- EquipEngineHooks callbacks (main game thread) ----------------

bool GroundStanceForAction(void* actor, const char* tag); // [Round 9] below

void Cb_OnDraw(void* actor, bool keepInHand, bool hideBlades) {
    (void)hideBlades; // AttachTS_Primary always despawns blade slots 0..2 (engine behaviour)
    if (!ModEnabled()) return;
    const auto& cfg = GetConfig();
    const uint64_t now = GetTickCount64();
    g_pendingDetachAt = 0;
    g_pendingDetachActor = nullptr;

    // [Round 10] Main-thread validation before queueing any draw action or scheduling AttachTS_Primary
    // (defense in depth for a 1-frame race after EquipEngineCanDraw, or when equip_hook is not wired yet).
    ActorDrawProbe probe{};
    const char* why = nullptr;
    const bool allowed = ProbeActorForDraw(actor, probe, &why);
    const uint64_t lastLogMs = g_lastDrawProbeLogMs.load(std::memory_order_acquire);
    void* lastLogActor = g_lastDrawProbeLogActor.load(std::memory_order_acquire);
    const bool recentlyLogged = (lastLogActor == actor && now >= lastLogMs && (now - lastLogMs) <= 500);
    if (!allowed) {
        if (!recentlyLogged) {
            LogDrawAttemptProbe(actor, probe, false, why, "game");
            g_lastDrawProbeLogActor.store(actor, std::memory_order_release);
            g_lastDrawProbeLogMs.store(now, std::memory_order_release);
        }
        const bool wasAttached = (g_attachedActor.load(std::memory_order_acquire) == actor && actor != nullptr);
        AbortAttachAndRestoreBlades(actor, why ? why : "draw validation failed", wasAttached);
        return;
    }
    if (!recentlyLogged) {
        LogDrawAttemptProbe(actor, probe, true, why, "game");
        g_lastDrawProbeLogActor.store(actor, std::memory_order_release);
        g_lastDrawProbeLogMs.store(now, std::memory_order_release);
    }
    g_attachFailure.store(false, std::memory_order_release);
    ResetRepairWindow();

    // 14030 (0xAC8CAFCE) is an ODM-anchor action in vanilla data: it drops the player into the fall on the
    // ground unless equip_data_patch converted it. Unpatched -> play the aim action (upright hold) instead.
    uint32_t drawKey = cfg.drawActionKey;
    if (drawKey == 0xAC8CAFCEu && !EquipDrawActionPatched()) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            Log("[EquipEngine] Draw 0xAC8CAFCE needs the equip ActionData patch (not applied) -> using aim action "
                "0x%08X as the draw (fail-safe)", static_cast<unsigned>(cfg.aimActionKey));
        }
        drawKey = cfg.aimActionKey;
    }
    // [Round 9] Draw pressed during ODM flight / jump / fall: attach the RPG only (no full-body draw motion over
    // the flight action; the attach alone keeps flying, test 7 20:30:45 14000 -> 12300 with the RPG attached).
    if (GroundStanceForAction(actor, "Draw") && PlayActionKey(actor, drawKey, "Draw")) {
        char mark[64];
        std::snprintf(mark, sizeof(mark), "draw queued 0x%08X", static_cast<unsigned>(drawKey));
        ActionTrace_Mark(mark, GetTickCount64());
    }

    if (ModEnabled() && cfg.engineEquip && keepInHand && g_attachTs) {
        if (g_attachedActor.load(std::memory_order_acquire) == actor) {
            g_pendingAttachAt = 0; // already in hands (stow interrupted before detach)
        } else {
            const int delay = std::min(cfg.drawAttachDelayMs, cfg.drawAnimDurationMs);
            g_pendingAttachActor = actor;
            g_pendingAttachAt = now + static_cast<uint64_t>(std::max(0, delay));
        }
    }
}

void Cb_OnStow(void* actor, bool restoreBlades) {
    (void)restoreBlades;
    const auto& cfg = GetConfig();
    const uint64_t now = GetTickCount64();
    g_pendingAttachAt = 0;
    g_pendingAttachActor = nullptr;
    ResetRepairWindow();

    // [OffSwitch] Mod switched OFF: no stow motion, detach + restore the blades in this very frame.
    if (g_immediateDetach.exchange(false, std::memory_order_acq_rel) || !ModEnabled()) {
        g_pendingDetachAt = 0;
        g_pendingDetachActor = nullptr;
        if (g_attachedActor.load(std::memory_order_acquire)) DoDetach(actor);
        return;
    }

    if (cfg.stowActionKey != 0 && GroundStanceForAction(actor, "Stow") &&
        PlayActionKey(actor, cfg.stowActionKey, "Stow")) {
        char mark[64];
        std::snprintf(mark, sizeof(mark), "stow queued 0x%08X", static_cast<unsigned>(cfg.stowActionKey));
        ActionTrace_Mark(mark, GetTickCount64());
    }

    if (g_attachedActor.load(std::memory_order_acquire)) {
        const int delay = std::min(cfg.stowDetachDelayMs, cfg.stowAnimDurationMs);
        g_pendingDetachActor = actor;
        g_pendingDetachAt = now + static_cast<uint64_t>(std::max(0, delay));
        if (g_pendingDetachAt == 0) g_pendingDetachAt = 1;
    }
}

// Key of the action currently playing on `ch` (= *(*(ac + 0x20 + ch*0x160)), as action_trace reads it); 0 if
// unreadable. Fault-tolerant reads only.
uint32_t CurrentChannelKey(void* actor, int ch) {
    if (!actor || ch < 0 || ch > 3) return 0;
    const uint8_t* ac = nullptr;
    const uint8_t* entry = nullptr;
    uint32_t key = 0;
    if (!SafeRead(static_cast<const uint8_t*>(actor) + kOffActorActionCtrl, &ac, 8) || !ac) return 0;
    if (!SafeRead(ac + 0x20 + static_cast<size_t>(ch) * 0x160, &entry, 8) || !entry) return 0;
    if (!SafeRead(entry, &key, 4)) return 0;
    return key;
}

// [Round 9] The RPG's ground actions (aim 14000, fire 14010, draw 14030) are full-body channel-0 stances.
// Queued over an ODM / jump / fall action they replace it (test 7, 20:30:46: 12315 -> 14010 -> 10125 fall ->
// 12330; round-7 user report "on 5 floats in the air"). Returns false (and logs, bounded) when channel 0 is
// not a ground stance; unknown stance (-1: table not built, gating not armed for this actor) keeps the
// round-8 behaviour. The stance is the one equip_hook computed for `actor` at the start of this game frame.
bool GroundStanceForAction(void* actor, const char* tag) {
    const auto& cfg = GetConfig();
    if (!cfg.groundOnlyRpgActions) return true;
    uint32_t cur = 0;
    if (GetPlayerStance(actor, &cur) != 0) return true;
    static uint32_t s_logs = 0;
    if (s_logs++ < 24) {
        Log("[EquipEngine] %s action not queued: channel %d plays 0x%08X (not a ground stance: ODM / jump / fall)",
            tag, cfg.actionChannel, static_cast<unsigned>(cur));
    }
    return false;
}

void Cb_OnAimChanged(void* actor, bool aiming) {
    const auto& cfg = GetConfig();
    if (!ModEnabled()) return; // [OffSwitch] never start a mod action while OFF
    if (aiming) {
        if (!GroundStanceForAction(actor, "AimEnter")) return;
        if (PlayActionKey(actor, cfg.aimActionKey, "AimEnter")) {
            char mark[64];
            std::snprintf(mark, sizeof(mark), "aim queued 0x%08X", static_cast<unsigned>(cfg.aimActionKey));
            ActionTrace_Mark(mark, GetTickCount64());
        }
    } else {
        // [Round 8] Return to a neutral ground pose (default idle 0x3E8) only while channel 0 still shows one of
        // our hosts (aim / draw / fire): if locomotion or anything else already replaced it, leave it alone.
        if (cfg.aimExitActionKey == 0) return;
        const uint32_t cur = CurrentChannelKey(actor, cfg.actionChannel);
        if (cur != cfg.aimActionKey && cur != cfg.drawActionKey && cur != kFireHostKey) {
            static uint32_t s_skipLogs = 0;
            if (s_skipLogs++ < 16) {
                Log("[EquipEngine] AimExit 0x%08X not queued: channel %d plays 0x%08X (not an RPG host)",
                    static_cast<unsigned>(cfg.aimExitActionKey), cfg.actionChannel, static_cast<unsigned>(cur));
            }
            return;
        }
        if (PlayActionKey(actor, cfg.aimExitActionKey, "AimExit")) {
            char mark[64];
            std::snprintf(mark, sizeof(mark), "aimExit queued 0x%08X", static_cast<unsigned>(cfg.aimExitActionKey));
            ActionTrace_Mark(mark, GetTickCount64());
        }
    }
}

void Cb_OnHipRaise(void* actor) {
    const auto& cfg = GetConfig();
    if (!ModEnabled()) return;
    if (!GroundStanceForAction(actor, "HipRaise")) return;
    if (PlayActionKey(actor, cfg.aimActionKey, "HipRaise")) {
        char mark[64];
        std::snprintf(mark, sizeof(mark), "hipRaise queued 0x%08X", static_cast<unsigned>(cfg.aimActionKey));
        ActionTrace_Mark(mark, GetTickCount64());
    }
}

void Cb_OnReaim(void* actor) {
    const auto& cfg = GetConfig();
    if (!ModEnabled() || cfg.reaimAfterFireMs <= 0) return;
    if (!GroundStanceForAction(actor, "Reaim")) return;
    if (PlayActionKey(actor, cfg.aimActionKey, "Reaim")) {
        char mark[64];
        std::snprintf(mark, sizeof(mark), "reaim queued 0x%08X", static_cast<unsigned>(cfg.aimActionKey));
        ActionTrace_Mark(mark, GetTickCount64());
    }
}

// Read-only prediction of what TryFireThunderSpear will do, logged before calling it:
//   1. CanFireThunderSpear (original, unhooked) result
//   2. BattleArts row 0x19 -> special-action id (TryFireTS refuses ids > 0x44B)
//   3. whether the controller's CURRENT mode list holds an entry with +0xCC == id
//      (ExecuteSpecialAction 0x142AA5800 queues exactly that entry's key, or nothing)
void LogTryFireDiagnostics(void* actor) {
    const int canFire = CallOriginalCanFireThunderSpear(actor);
    uint8_t* ac = ReadAt<uint8_t*>(actor, kOffActorActionCtrl);
    uint8_t mode = 0xFF;
    if (ac) SafeRead(ac + kOffActionCtrlMode, &mode, 1);

    int specialId = -1;
    float rowParam = 0.0f;
    if (g_baRootPtr && g_baIndexPtr) {
        const uint8_t* root = nullptr;
        uint32_t idx = 0;
        const uint8_t* set = nullptr;
        const uint8_t* rows = nullptr;
        uint64_t rowCount = 0;
        if (SafeRead(g_baRootPtr, &root, 8) && root && SafeRead(g_baIndexPtr, &idx, 4) && idx < 64 &&
            SafeRead(root + 0xA40 + static_cast<size_t>(idx) * 8, &set, 8) && set &&
            SafeRead(set + 0x20, &rows, 8) && rows && SafeRead(set + 0x10, &rowCount, 8) && rowCount > 0x19) {
            uint16_t id = 0;
            if (SafeRead(rows + 0x19 * 0x20 + 8, &id, 2)) specialId = id;
            SafeRead(rows + 0x19 * 0x20 + 4, &rowParam, 4);
        }
    }

    uint32_t entryKey = 0;
    int entries = 0;
    if (ac && specialId >= 0 && mode <= kActionModeMax) {
        const uint8_t* list = nullptr;
        const uint8_t* head = nullptr;
        const uint8_t* node = nullptr;
        if (SafeRead(ac + kOffActionCtrlLists + static_cast<size_t>(mode) * 8, &list, 8) && list &&
            SafeRead(list + 8, &head, 8) && head && SafeRead(head, &node, 8)) {
            for (int n = 0; node && node != head && n < kMaxActionListWalk; ++n) {
                const uint8_t* entry = nullptr;
                uint16_t sid = 0;
                if (SafeRead(node + 0x18, &entry, 8) && entry && SafeRead(entry + 0xCC, &sid, 2) &&
                    sid == static_cast<uint16_t>(specialId)) {
                    if (entries++ == 0) SafeRead(entry, &entryKey, 4);
                }
                if (!SafeRead(node, &node, 8)) break;
            }
        }
    }
    const bool willQueue = canFire == 1 && specialId >= 0 && specialId <= 0x44B && entries > 0;
    Log("[EquipEngine] TryFireTS diag: CanFire=%d mode=%u specialId=%d (row param %.2f) "
        "listEntries=%d firstKey=0x%08X -> special action %s",
        canFire, mode, specialId, rowParam, entries, entryKey,
        willQueue ? "WILL be queued" : "will NOT start");
}

bool Cb_OnFire(void* actor) {
    const auto& cfg = GetConfig();
    if (!cfg.directEngineFire || !actor) return false;
    if (!ModEnabled()) { // [OffSwitch] a fire command that raced the OFF switch is dropped
        FxLaunchReportRefusedShot("mod OFF");
        return true;
    }

    // [Round 9] The fire host is a full-body ground stance: never queued over ODM flight / jump / fall
    // (test 7 20:30:46.037: 12315 -> 14010 -> 10125 fall). equip_hook refuses such presses up front; this is
    // the game-thread re-check for a press accepted a frame before the player left the ground.
    if (!GroundStanceForAction(actor, "Fire")) {
        FxLaunchReportRefusedShot("not on the ground");
        return true;
    }

    // 1. Agent C's native rocket launch (queues a TS fire action from the current mode list).
    const bool launched = LaunchRpgRocket(actor);
    Log("[EquipEngine] Fire -> LaunchRpgRocket(actor=%p) = %d", actor, launched ? 1 : 0);
    if (launched) {
        char mark[64];
        std::snprintf(mark, sizeof(mark), "fire queued (LaunchRpgRocket)");
        ActionTrace_Mark(mark, GetTickCount64());
    }

    // [test 5] Refused because of the action mode (2 = grabbed/dead/cutscene/falling, or out of range):
    // TryFireThunderSpear refuses the same states, and no FX may play for a shot that never left.
    if (!launched && FxLaunchLastShotBlocked()) {
        FxLaunchReportRefusedShot("action mode blocked");
        return true;
    }

    // 2. Fallback: the game's own TryFireThunderSpear, with a logged prediction of its outcome.
    if (!launched) {
        if (!ModEnabled()) {
            FxLaunchReportRefusedShot("mod OFF");
            return true;
        }
        if (!g_tryFireTs) return false;
        LogTryFireDiagnostics(actor);
        g_tryFireTs(actor);
        {
            char mark[64];
            std::snprintf(mark, sizeof(mark), "fire queued (TryFireTS)");
            ActionTrace_Mark(mark, GetTickCount64());
        }
        Log("[EquipEngine] Fire -> TryFireThunderSpear(actor=%p) called", actor);
    }
    return true;
}

void Cb_OnMaintain(void* actor, BazookaState st, bool keepInHand, bool hideBlades) {
    (void)hideBlades;
    if (!ModEnabled() || g_immediateDetach.load(std::memory_order_acquire)) {
        EquipEngineFlushImmediateDetach(actor, !ModEnabled());
        return;
    }
    const auto& cfg = GetConfig();
    const uint64_t now = GetTickCount64();

    if (g_pendingAttachAt != 0 && now >= g_pendingAttachAt) {
        g_pendingAttachAt = 0;
        void* pendingActor = g_pendingAttachActor;
        g_pendingAttachActor = nullptr;
        if (ModEnabled() && pendingActor == actor &&
            (st == BazookaState::Drawing || st == BazookaState::Equipped ||
             st == BazookaState::Aiming || st == BazookaState::Firing)) {
            // [Round 10] Re-check actor eligibility right before calling AttachTS_Primary (which
            // despawns blades 0..2), in case mode/state changed during DrawAttachDelayMs (250 ms).
            ActorDrawProbe probe{};
            const char* why = nullptr;
            if (cfg.validateActorBeforeDraw && !ProbeActorForDraw(actor, probe, &why)) {
                AbortAttachAndRestoreBlades(actor, why ? why : "actor became invalid before attach", false);
            } else {
                DoAttach(actor);
            }
        }
    }

    if (g_pendingDetachAt != 0 && now >= g_pendingDetachAt) {
        g_pendingDetachAt = 0;
        DoDetach(actor);
        g_pendingDetachActor = nullptr;
    }

    void* attached = g_attachedActor.load(std::memory_order_acquire);
    const bool drawn = (st == BazookaState::Equipped || st == BazookaState::Aiming || st == BazookaState::Firing);

    if (ModEnabled() && attached && attached == actor && drawn && keepInHand && cfg.engineEquip && g_attachTs) {
        // Repair: something (native action end without our hook, item pickup, ...) took it away.
        // [Round 10] If the weapon slot keeps dropping the RPG (e.g. 3 drops within 2 s), give up
        // cleanly: detach, restore blades, log one reason line, and signal EquipEngineTakeAttachFailure().
        if (g_weaponMgrOk) {
            uint8_t held = 0;
            if (!ReadWeaponMgrTsHeld(actor, &held)) {
                AbortAttachAndRestoreBlades(actor, "weapon manager became unreadable while equipped", true);
                attached = nullptr;
            } else if ((g_lastRepairMs == 0 || (now >= g_lastRepairMs && now - g_lastRepairMs >= 400)) &&
                       (held == 0 || SlotNeedsRepair(actor, now))) {
                g_lastRepairMs = now;
                const uint64_t windowMs = static_cast<uint64_t>(std::max(200, cfg.attachRepairWindowMs));
                size_t kept = 0;
                for (size_t i = 0; i < g_repairTimeCount; ++i) {
                    if (now >= g_repairTimes[i] && (now - g_repairTimes[i]) <= windowMs) {
                        g_repairTimes[kept++] = g_repairTimes[i];
                    }
                }
                if (kept < kMaxRepairWindowSlots) {
                    g_repairTimes[kept++] = now;
                } else {
                    for (size_t i = 1; i < kMaxRepairWindowSlots; ++i) {
                        g_repairTimes[i - 1] = g_repairTimes[i];
                    }
                    g_repairTimes[kMaxRepairWindowSlots - 1] = now;
                }
                g_repairTimeCount = kept;

                if (cfg.attachRepairMaxCount > 0 &&
                    static_cast<int>(g_repairTimeCount) >= cfg.attachRepairMaxCount) {
                    char reasonBuf[96];
                    std::snprintf(reasonBuf, sizeof(reasonBuf),
                                  "weapon slot dropped RPG-7V %u times within %u ms",
                                  static_cast<unsigned>(g_repairTimeCount),
                                  static_cast<unsigned>(windowMs));
                    AbortAttachAndRestoreBlades(actor, reasonBuf, true);
                    attached = nullptr;
                } else if (ModEnabled() && !g_immediateDetach.load(std::memory_order_acquire)) {
                    ActorDrawProbe probe{};
                    const char* why = nullptr;
                    if (cfg.validateActorBeforeDraw && !ProbeActorForDraw(actor, probe, &why)) {
                        AbortAttachAndRestoreBlades(actor, why ? why : "invalid actor at repair", true);
                        return;
                    }
                    g_nextSlotCheck = now + kSlotRetryMs;
                    g_lastSlotModel = nullptr;
                    g_attachTs(actor);
                    uint8_t heldAfter = 0;
                    (void)ReadWeaponMgrTsHeld(actor, &heldAfter);
                    if (g_repairCount++ < 8) {
                        Log("[EquipEngine] Re-requested RPG-7V (weapon slot lost it), #%u (window=%u/%d, heldAfter=%u)",
                            static_cast<unsigned>(g_repairCount),
                            static_cast<unsigned>(g_repairTimeCount),
                            cfg.attachRepairMaxCount,
                            static_cast<unsigned>(heldAfter));
                    }
                }
            }
        }
        if (attached && cfg.setTsStatusFlag && g_setStatus && (now - g_lastRepairMs) >= 100) {
            void* comp = GetStatusComp(actor);
            if (comp && !g_testStatus(comp, kStatusTsHeld)) {
                SetTsHeldStatus(actor);
            }
        }
    }

    // Safety: state says stowed but the RPG is still ours and no detach is scheduled
    if (attached && st == BazookaState::Stowed && g_pendingDetachAt == 0) {
        DoDetach(actor);
    }

    if (cfg.directEngineFire) {
        FxLaunchPoll(actor);  // Agent C: logs whether the last queued shot really launched
    }
}

} // namespace

bool EquipEngineOwnsPart(void* model, const uint32_t* part, const void* caller) {
    if (!g_weaponVisReturn || caller != g_weaponVisReturn || !ModEnabled() ||
        g_immediateDetach.load(std::memory_order_acquire)) return false;
    void* actor = g_attachedActor.load(std::memory_order_acquire);
    WeaponSlot slot{};
    if (!actor || actor != GetLastKnownPlayerActor() || !ReadRpgSlot(actor, slot) || slot.model != model)
        return false;
    const uintptr_t offset = reinterpret_cast<uintptr_t>(part) - reinterpret_cast<uintptr_t>(slot.mgr + 0x38);
    return offset < 40 * 12 && offset % 12 == 0;
}

void EquipEngineRequestImmediateDetach() {
    g_immediateDetach.store(true, std::memory_order_release);
}

void EquipEngineFlushImmediateDetach(void* playerActor, bool forceCleanup) {
    const bool immediate = g_immediateDetach.exchange(false, std::memory_order_acq_rel);
    if (!immediate && !forceCleanup) return;
    g_pendingAttachAt = 0;
    g_pendingAttachActor = nullptr;
    g_pendingDetachAt = 0;
    g_pendingDetachActor = nullptr;
    ResetRepairWindow();
    if (forceCleanup) {
        g_attachFailure.store(false, std::memory_order_release);
    }
    if (g_attachedActor.load(std::memory_order_acquire)) {
        DoDetach(playerActor);
    }
}

bool EquipEngineCanDraw(void* actor, const char** whyOut) {
    if (whyOut) *whyOut = "mod disabled";
    if (!ModEnabled()) return false;
    ActorDrawProbe probe{};
    const char* why = nullptr;
    const bool allowed = ProbeActorForDraw(actor, probe, &why);
    if (whyOut) *whyOut = why;
    LogDrawAttemptProbe(actor, probe, allowed, why, "input");
    g_lastDrawProbeLogActor.store(actor, std::memory_order_release);
    g_lastDrawProbeLogMs.store(GetTickCount64(), std::memory_order_release);
    return allowed;
}

bool EquipEngineTakeAttachFailure() {
    if (!ModEnabled()) {
        g_attachFailure.store(false, std::memory_order_release);
        return false;
    }
    return g_attachFailure.exchange(false, std::memory_order_acq_rel);
}

void EquipEngineNotifyDroppedFire(const char* why) {
    FxLaunchReportRefusedShot(why);
}

uint32_t EquipEngineChannelKey(void* actor, int ch) {
    return CurrentChannelKey(actor, ch);
}

bool EquipEngineIsAimOrFireHost(uint32_t key) {
    const auto& cfg = GetConfig();
    return key != 0 && (key == cfg.aimActionKey || key == kFireHostKey);
}

int EquipEngineStanceOfKey(uint32_t key) {
    if (key == 0) return -1;
    const auto& cfg = GetConfig();
    if (key == cfg.aimActionKey || key == cfg.drawActionKey || key == kFireHostKey) return 1; // RPG hosts
    if (FxLaunchIsTsFireKey(key)) return -1; // fallback fire path (vanilla TS fire): our own shot, class unknown
    return EquipGroundStanceKey(key);
}

bool IsEquipEngineModelPathReady() { return g_attachTs != nullptr; }
bool IsEquipEngineActionPathReady() { return g_startAction != nullptr && g_actionListOk; }

bool IsPlayerHudTickCaller(const void* retAddr, bool fallback) {
    const uint8_t* a = g_hudRetA.load(std::memory_order_acquire);
    const uint8_t* b = g_hudRetB.load(std::memory_order_acquire);
    if (!a && !b) return fallback;
    return retAddr != nullptr && (retAddr == a || retAddr == b);
}

void ResetEquipEngineState(const char* reason) {
    const bool had = g_attachedActor.exchange(nullptr, std::memory_order_acq_rel) != nullptr;
    g_immediateDetach.store(false, std::memory_order_release);
    g_attachFailure.store(false, std::memory_order_release);
    g_lastDrawProbeLogActor.store(nullptr, std::memory_order_release);
    g_lastDrawProbeLogMs.store(0, std::memory_order_release);
    g_pendingAttachAt = 0;
    g_pendingAttachActor = nullptr;
    g_pendingDetachAt = 0;
    g_pendingDetachActor = nullptr;
    ResetRepairWindow();
    if (had) {
        Log("[EquipEngine] Bookkeeping reset (%s)", reason ? reason : "unspecified");
    }
}

bool InstallEquipEngine(HMODULE hExe) {
    if (g_installed.exchange(true)) {
        return g_attachTs != nullptr;
    }
    const auto& cfg = GetConfig();
    auto* base = reinterpret_cast<uint8_t*>(hExe);

    // 1. AttachTS_Primary + layout of the weapon-model manager flag
    if (uint8_t* p = Resolve(hExe, kAttachTsRva, kAttachTsSig, "AttachTS_Primary")) {
        g_attachTs = reinterpret_cast<ActorFn>(p);
        static const uint8_t kMgrLoad[] = {0x48, 0x8B, 0xBE, 0x18, 0x03, 0x00, 0x00}; // mov rdi,[rsi+318h]
        static const uint8_t kHeldSet[] = {0xC6, 0x87, 0x3B, 0x1B, 0x00, 0x00, 0x01}; // mov byte [rdi+1B3Bh],1
        g_weaponMgrOk = IsRvaInTextSection(hExe, static_cast<uintptr_t>(p - base), 0xCE) &&
                        std::memcmp(p + 0x23, kMgrLoad, sizeof(kMgrLoad)) == 0 &&
                        std::memcmp(p + 0xC7, kHeldSet, sizeof(kHeldSet)) == 0;
        // Check both sides of the slot layout and the single-group call site.
        constexpr int request[] = {0x0F,0xB6,0xC2,0x48,0x69,0xD0,0x20,0x02,0,0,
                                   0x66,0x44,0x89,0x84,0x0A,0x1E,0x02,0,0};
        constexpr int model[] = {0x49,0x0F,0xBE,0xC4,0x48,0x69,0xC8,0x20,0x02,0,0,
                                 0x4A,0x8B,0x44,0x29,0x20,0x48,0x85,0xC0,0x0F,0x84,-1,-1,-1,-1,
                                 0x48,0x8B,0x40,0x28};
        constexpr int vis[] = {0x4E,0x8D,0x04,0x81,0x49,0x8B,0xCE,0xE8,-1,-1,-1,-1,
                               0x41,0xFE,0xC7,0x41,0x80,0xFF,0x28,0x7C,0xBB};
        if (g_weaponMgrOk && IsRvaInTextSection(hExe, 0x29CA780, 0x2000) &&
            CallTarget(hExe, p + 0xC2) == base + 0x29CC6C0 &&
            MatchSignatureAt(base + 0x29CC6D7, request, sizeof(request) / sizeof(int)) &&
            MatchSignatureAt(base + 0x29CA780, model, sizeof(model) / sizeof(int)) &&
            MatchSignatureAt(base + 0x29CAF00, vis, sizeof(vis) / sizeof(int)) &&
            CallTarget(hExe, base + 0x29CAF07) == base + 0xF75D10) {
            g_weaponVisReturn = base + 0x29CAF0C;
        }
        Log("[EquipEngine] deferred slot + visibility layout=%d", g_weaponVisReturn ? 1 : 0);
    }

    // 2. Event-26 tail: cross-check AttachTS, get SetStatus
    if (uint8_t* p = Resolve(hExe, kAttachEvtRva, kAttachEvtSig, "ActionEvent26_AttachTS")) {
        uint8_t* attach = CallTarget(hExe, p + 5);
        uint8_t* init   = CallTarget(hExe, p + 17);
        uint8_t* set    = CallTarget(hExe, p + 40);
        static const uint8_t kInitHead[] = {0x33, 0xD2, 0x48, 0x8B, 0xC1, 0x48, 0x89, 0x11}; // status desc init
        if (attach && g_attachTs && attach != reinterpret_cast<uint8_t*>(g_attachTs)) {
            Log("[EquipEngine] Event-26 AttachTS target %p != resolved %p; status path disabled", attach, g_attachTs);
        } else if (set && init && std::memcmp(init, kInitHead, sizeof(kInitHead)) == 0) {
            g_setStatus = reinterpret_cast<SetStatusFn>(set);
        }
    }

    // 3. Event-27 tail: RestoreBlades + ClearStatus
    uint8_t* restoreFromEvt = nullptr;
    if (uint8_t* p = Resolve(hExe, kDetachEvtRva, kDetachEvtSig, "ActionEvent27_RestoreBlades")) {
        restoreFromEvt = CallTarget(hExe, p + 5);
        if (uint8_t* clr = CallTarget(hExe, p + 19)) g_clearStatus = reinterpret_cast<ClearStatusFn>(clr);
    }
    if (uint8_t* p = Resolve(hExe, kTestStatusEvtRva, kTestStatusEvtSig, "ActionEvent26_TestStatus")) {
        if (uint8_t* tst = CallTarget(hExe, p + 12)) g_testStatus = reinterpret_cast<TestStatusFn>(tst);
    }
    // Status component getter must be `mov rax,[rcx+2E8h]; ret` (0x1400FC5B0)
    if (uint8_t* p = Resolve(hExe, kTestStatusEvtRva, kTestStatusEvtSig, "ActionEvent26_TestStatus(getter)")) {
        uint8_t* getter = CallTarget(hExe, p - 0x11);
        static const uint8_t kGetter[] = {0x48, 0x8B, 0x81, 0xE8, 0x02, 0x00, 0x00, 0xC3};
        if (!getter || std::memcmp(getter, kGetter, sizeof(kGetter)) != 0) {
            Log("[EquipEngine] Status component getter mismatch; status 0xB2 path disabled");
            g_testStatus = nullptr;
        }
    }
    if (!g_testStatus || !g_clearStatus) g_setStatus = nullptr;
    if (!g_testStatus) g_clearStatus = nullptr;

    // 4. RestoreBlades (+ suppression hook)
    if (uint8_t* p = Resolve(hExe, kRestoreBladesRva, kRestoreBladesSig, "RestoreBlades")) {
        if (restoreFromEvt && restoreFromEvt != p) {
            Log("[EquipEngine] Event-27 RestoreBlades target %p != resolved %p; not hooking", restoreFromEvt, p);
        } else if (p[0x192] == 0xC3) { // je target of the null check must be a bare ret (0x1433F0DE2)
            g_restoreBlades = reinterpret_cast<ActorFn>(p);
            if (cfg.suppressNativeTsDetach && !InstallRestoreBladesHook(p)) {
                Log("[EquipEngine] RestoreBlades hook patch failed; falling back to re-attach repair");
            }
        } else {
            Log("[EquipEngine] RestoreBlades null-branch layout mismatch; not used");
        }
    }

    // 5. TryFireThunderSpear
    if (uint8_t* p = Resolve(hExe, kTryFireTsRva, kTryFireTsSig, "TryFireThunderSpear")) {
        g_tryFireTs = reinterpret_cast<ActorFn>(p);
        static const uint8_t kRowSet[] = {0x48, 0x8B, 0x94, 0xC8, 0x40, 0x0A, 0x00, 0x00};
        static const uint8_t kRowCnt[] = {0x48, 0x83, 0x7A, 0x10, 0x19};
        static const uint8_t kIdMax[]  = {0xB9, 0x4B, 0x04, 0x00, 0x00};
        if (p[0x2B] == 0x48 && p[0x2C] == 0x8B && p[0x2D] == 0x05 && p[0x32] == 0x8B && p[0x33] == 0x0D &&
            std::memcmp(p + 0x38, kRowSet, sizeof(kRowSet)) == 0 &&
            std::memcmp(p + 0x49, kRowCnt, sizeof(kRowCnt)) == 0 &&
            std::memcmp(p + 0x63, kIdMax, sizeof(kIdMax)) == 0) {
            g_baRootPtr  = p + 0x32 + ReadAt<int32_t>(p, 0x2E);
            g_baIndexPtr = p + 0x38 + ReadAt<int32_t>(p, 0x34);
        } else {
            Log("[EquipEngine] TryFireTS BattleArts layout mismatch; fire diagnostics limited");
        }
    }

    // 6. StartAction + action-list layout
    if (uint8_t* p = Resolve(hExe, kStartActionRva, kStartActionSig, "StartAction")) {
        g_startAction = reinterpret_cast<StartActionFn>(p);
    }
    g_actionListOk = Resolve(hExe, kStartByGroupRva, kStartByGroupSig, "StartActionByGroup(layout)") != nullptr;
    const bool motionOk = g_startAction && g_actionListOk && InstallGroundMotion(hExe);
    Log("[GroundMotion] queued activation verified=%d (local ground ch0)", motionOk ? 1 : 0);

    // 7. Per-frame HUD call sites (player-only tick filter)
    uint8_t* tgtA = nullptr;
    uint8_t* tgtB = nullptr;
    const uint8_t* retA = nullptr;
    const uint8_t* retB = nullptr;
    if (uint8_t* p = Resolve(hExe, kHudSiteARva, kHudSiteASig, "HudCanFireSiteA")) {
        tgtA = CallTarget(hExe, p + 6);
        if (tgtA) retA = p + 11;
    }
    if (uint8_t* p = Resolve(hExe, kHudSiteBRva, kHudSiteBSig, "HudCanFireSiteB")) {
        tgtB = CallTarget(hExe, p + 6);
        if (tgtB) retB = p + 11;
    }
    if (tgtA && tgtB && tgtA != tgtB) {
        Log("[EquipEngine] HUD call sites target different functions (%p / %p); player filter disabled", tgtA, tgtB);
        retA = retB = nullptr;
    }
    g_hudRetA.store(retA, std::memory_order_release);
    g_hudRetB.store(retB, std::memory_order_release);

    EquipEngineHooks hooks;
    if (g_attachTs || g_startAction) {
        hooks.onDraw = &Cb_OnDraw;
        hooks.onStow = &Cb_OnStow;
        hooks.onMaintainEquipped = &Cb_OnMaintain;
        hooks.onAimChanged = &Cb_OnAimChanged;
        hooks.onHipRaise = &Cb_OnHipRaise;
        hooks.onReaim = &Cb_OnReaim;
    }
    if (cfg.directEngineFire) {  // LaunchRpgRocket (fx_launch.cpp) first, TryFireTS fallback
        hooks.onFire = &Cb_OnFire;
    }
    RegisterEquipEngineHooks(hooks);

    Log("[EquipEngine] attach=%d restore=%d restoreHook=%d status=%d/%d/%d fire=%d startAction=%d listLayout=%d mgrLayout=%d hudSites=%d/%d (base %p)",
        g_attachTs ? 1 : 0, g_restoreBlades ? 1 : 0, g_origRestore ? 1 : 0,
        g_setStatus ? 1 : 0, g_clearStatus ? 1 : 0, g_testStatus ? 1 : 0,
        g_tryFireTs ? 1 : 0, g_startAction ? 1 : 0, g_actionListOk ? 1 : 0, g_weaponMgrOk ? 1 : 0,
        retA ? 1 : 0, retB ? 1 : 0, base);
    Log("[EquipEngine] Actions: draw=0x%08X aim=0x%08X aimExit=0x%08X stow=0x%08X channel=%d attachDelay=%dms detachDelay=%dms",
        cfg.drawActionKey, cfg.aimActionKey, cfg.aimExitActionKey, cfg.stowActionKey,
        cfg.actionChannel, cfg.drawAttachDelayMs, cfg.stowDetachDelayMs);
    return g_attachTs != nullptr;
}

} // namespace rpg7
