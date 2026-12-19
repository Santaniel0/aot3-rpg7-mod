#include "fx_launch.h"
#include "fx_director.h"
#include "decrypt_hook.h"
#include "ground_motion.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"

#include <atomic>
#include <cstdint>
#include <cstring>

// =====================================================================================
// RPG-7 rocket launch through the engine's own Thunder Spear fire actions (Agent C).
//
// Offline RE (AOT3.exe + decrypted data3.arc[75] M0000_SOLDIER_MALE_ActionData.bin):
//  * The TS rocket is NOT spawned by an action event. It is spawned by the ActionData
//    unit-spawn section (sec2, 48-B rows {actionKey, idx, unitId, f32 frame, u32 locator, ...}).
//    Parent rocket 0xD428911E (ActionUnitBullet) is spawned at frame 8.0 by these actions:
//      special 41 (BattleArts row 25 = what TryFireThunderSpear asks for):
//        10600 0x0FC3BBE1, 10601 0x3E663092, 10605 0xE606135F, 10606 0x0F99AC3F  (locator 0x17B)
//        10610 0x2B741B9B, 10611 0xDD118DFD, 10615 0x55929A7B, 10616 0xB8572396,
//        13647 0xC407FB3D                                                            (locator 0x17A)
//        34326 0x3C5B32C4 (spawns rocket 0x35D7BB9D, locator 0x17B)
//      no special id: 13646 0x6FDD921D, 14197 0xC6060A37 (0xD428911E), 10623 0x386AE6A8 (0x6A7B5420)
//    Aim/target of the spawned rocket is decided by the engine's bullet logic (lock-on target if
//    any, otherwise the actor/camera facing) - not controllable from here.
//  * WHY TryFireThunderSpear did nothing in test 1: CanFireThunderSpear 0x1433D7450 (the unlock hook
//    passes it through unchanged) returns false for the player ([actor+0x1F4]&2) unless the lock-on
//    component [actor+0x2C8] has a target ([+0x1F0]) within TS range (0x1433D7505..0x1433D75BE), plus
//    [g+0x3B5FA] / [g2+0x1AC5B] bit6 checks. No titan locked -> false -> nothing queued. We bypass it.
//  * Per-mode lists are built by 0x142AD3F90(ac, u16 unitId[3]): list[m] = EVERY ActionData sec0 record
//    of action unit unitId[m] (global unit table [0x1440D2428] + id*0xA8 + 8), unfiltered (no season /
//    loadout / item gate). Entries are made by 0x14299D120: +0 key <- rec+0, +4 group <- rec+0x7C,
//    +0xCC special <- rec+0x84. Mode 0 of the player = M0000_SOLDIER_MALE (d3[75]): Agent A's draw key
//    0xAC8CAFCE was found in mode 0 in test 1 and exists only in d3[75]. So all fire actions are in mode 0.
//  * Rocket spawn: ActionUnit controller update 0x142A9E7A0 walks every channel's current entry,
//    entry+0x100 = sec2 rows (row converter 0x14299AC90: +8 bullet def*, +0x10 frame, +0x14 locator,
//    +0x18 condition block); when the channel frame passes the row frame and the condition holds (TS
//    rows: type 0xFF = always true, 0x142B09E60 -> 0x142B0B2D8), it allocates from the battle bullet pool
//    (0x1429A37A0), inits 0x1429ADF10(obj, def, actor, owner, ...), binds the locator bone (+0x240) and
//    calls SetTransform 0x1429A8E10(obj, actor+0x170, 0). No lock-on is required at spawn time.
//  * TryFireThunderSpear 0x1433D7100 = CanFireTS(actor) -> BattleArts[25] (special 41, f32 100.0)
//    -> ExecuteSpecialAction 0x142AA5800(ac=[actor+0x2D0], 41, params). ExecuteSpecialAction only
//    looks in the CURRENT mode list [ac+0x14A8+mode*8] (mode = byte [ac+0x185C], modes 0..2) for an
//    entry with u16 [entry+0xCC] == 41; if none exists it silently does nothing.
//  * StartAction 0x142AA5C90(ac, params) only queues: slot = ac + ch*0x160; it is a no-op while
//    byte [slot+0x4F] != 0 (request already pending). The channel update (0x142ABB970) resolves the
//    key through the same current-mode hash list; an unknown key falls back to the channel's default
//    action ([ac+0xF40+ch*8]) - so we never queue a key that is not in the current mode list.
//  * Current entry of channel ch: [ac + 0x20 + ch*0x160]; entry+0 = action key.
//  * Status bytes: TestStatus 0x142B2F6D0 == byte [comp + 0xC2 + id] (id <= 0x18F), comp=[actor+0x2E8].
//
// Everything below is read-only except the single StartAction call; every pointer is checked with
// VirtualQuery (cached) before it is dereferenced. Any failure -> log + return false.
// =====================================================================================

namespace rpg7 {

namespace {

using StartActionFn = void(__fastcall*)(void* actionCtrl, void* params);

constexpr size_t   kOffActorActionCtrl = 0x2D0;
constexpr size_t   kOffActorStatusComp = 0x2E8;
constexpr size_t   kOffAcMode          = 0x185C;
constexpr size_t   kOffAcModeLists     = 0x14A8;
constexpr uint8_t  kNumModes           = 3;      // 0x14C0+ is the per-channel array (0x142ABBCB8)
constexpr uint8_t  kModeBlocked        = 2;      // CanFireThunderSpear refuses mode 2
constexpr size_t   kChannelStride      = 0x160;
constexpr size_t   kOffChanEntry       = 0x20;   // current ActionEntry*
constexpr size_t   kOffChanPending     = 0x4F;   // StartAction no-op while != 0
constexpr size_t   kOffChanQueued      = 0x50;
constexpr size_t   kOffChanQueuedKey   = 0x60;
constexpr size_t   kOffEntrySpecial    = 0xCC;
constexpr size_t   kOffEntryPreferred  = 0x0F;
constexpr uint16_t kSpecialTsFire      = 41;
constexpr size_t   kOffStatusBytes     = 0xC2;
constexpr uint32_t kStatusTsHeld       = 0xB2;   // set by action event 26 (attach TS)
constexpr uint32_t kStatusTsFired      = 0xB4;   // set by action event 0x3F param 5 (fire frame)
constexpr int      kFireChannel        = 0;      // TryFireThunderSpear uses channel 0
constexpr float    kFireWeight         = 100.0f; // BattleArts row 25 f32 (+4)
constexpr int      kMaxListWalk        = 8192;
constexpr ULONGLONG kLaunchTimeoutMs   = 2500;

struct TsFireAction {
    uint32_t key;
    uint16_t motion;
    uint16_t locator;
    uint32_t bullet;
};

// Priority order: special-41 actions first (what the native path would pick), then the others.
constexpr TsFireAction kTsFireActions[] = {
    {0x0FC3BBE1u, 10600, 0x17B, 0xD428911Eu}, {0x3E663092u, 10601, 0x17B, 0xD428911Eu},
    {0xE606135Fu, 10605, 0x17B, 0xD428911Eu}, {0x0F99AC3Fu, 10606, 0x17B, 0xD428911Eu},
    {0x2B741B9Bu, 10610, 0x17A, 0xD428911Eu}, {0xDD118DFDu, 10611, 0x17A, 0xD428911Eu},
    {0x55929A7Bu, 10615, 0x17A, 0xD428911Eu}, {0xB8572396u, 10616, 0x17A, 0xD428911Eu},
    {0xC407FB3Du, 13647, 0x17A, 0xD428911Eu}, {0x3C5B32C4u, 34326, 0x17B, 0x35D7BB9Du},
    {0x6FDD921Du, 13646, 0x17B, 0xD428911Eu}, {0xC6060A37u, 14197, 0x17B, 0xD428911Eu},
    {0x386AE6A8u, 10623, 0x17F, 0x6A7B5420u},
};
constexpr int kNumTsFireActions = static_cast<int>(sizeof(kTsFireActions) / sizeof(kTsFireActions[0]));
// Agent A's fire host: action 14010 (no events of its own; G1A re-skinned as a 0.80 s RPG shoulder fire,
// recoil peak at frame 3). Its rocket spawn row is added by the decrypt hook (ActionDataFireHostReady()).
constexpr uint32_t kFireHostKey = 0xAB7E0EC0u;

// StartAction 0x142AA5C90 (same signature Agent A verified, unique in .text)
constexpr uintptr_t kStartActionRva = 0x2AA5C90;
constexpr int kStartActionSig[] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x63, 0x02,
    0x48, 0x8B, 0xF9, 0x48, 0x69, 0xC8, 0x60, 0x01, 0x00, 0x00, 0x48, 0x8B, 0xDA,
    0x80, 0x7C, 0x39, 0x4F, 0x00, 0x0F, 0x85
};
// ExecuteSpecialAction 0x142AA5800 - only inspected to VALIDATE the layout constants above
// (mode byte +0x185C, list array +0x14A8, entry special id +0xCC) against this exe build.
constexpr uintptr_t kExecSpecialRva = 0x2AA5800;

// ---------------- state ----------------
bool          g_initDone    = false;
bool          g_layoutOk    = false;
StartActionFn g_startAction = nullptr;
uint32_t      g_shotNo      = 0;

std::atomic<ULONGLONG> g_pendingAt{0};     // tick of the last queued shot (0 = none)
std::atomic<uint32_t>  g_pendingKey{0};
std::atomic<uint32_t>  g_pendingShot{0};
std::atomic<bool>      g_lastShotBlocked{false}; // [test 5] last LaunchRpgRocket refused for the action mode
std::atomic<bool>      g_launchSeen{false};
std::atomic<bool>      g_warheadSeen{false};
std::atomic<bool>      g_loggedOffRefusal{false};
std::atomic<uint32_t>  g_strayLaunchLogs{0};
void*    g_pendingActor   = nullptr;       // main thread only
bool     g_reportedPlay   = false;         // main thread only

// ---------------- safe memory reads ----------------
struct ReadCache {
    uintptr_t lo = 0, hi = 0;
} g_rc;

bool Readable(const void* p, size_t len) {
    const auto a = reinterpret_cast<uintptr_t>(p);
    if (a < 0x10000 || a > 0x00007FFFFFFEFFFFull) return false;
    if (a >= g_rc.lo && a + len <= g_rc.hi) return true;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const DWORD okProt = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                         PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & okProt)) return false;
    const auto lo = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const auto hi = lo + mbi.RegionSize;
    if (a + len > hi) return false;
    g_rc.lo = lo;
    g_rc.hi = hi;
    return true;
}

template <typename T>
bool SafeRead(const void* base, size_t off, T& out) {
    const auto* p = static_cast<const uint8_t*>(base) + off;
    if (!base || !Readable(p, sizeof(T))) return false;
    std::memcpy(&out, p, sizeof(T));
    return true;
}

// ---------------- init ----------------
bool ValidateExecSpecial(HMODULE hExe) {
    // 0x142AA5800 must contain "movzx eax, byte ptr [rcx+0x185C]" (0F B6 81 5C 18 00 00) and the
    // list load "[rcx+rax*8+0x14A8]" (.. 8B .. C1 A8 14 00 00) and "cmp word [..+0xCC]" (66 .. CC 00 00 00)
    // within its first 0x100 bytes. If this build differs, refuse (layout unknown).
    auto* base = reinterpret_cast<uint8_t*>(hExe);
    if (!IsRvaInTextSection(hExe, kExecSpecialRva, 0x100)) return false;
    const uint8_t* f = base + kExecSpecialRva;
    bool mode = false, list = false, special = false;
    for (int i = 0; i + 7 <= 0x100; ++i) {
        if (f[i] == 0x0F && f[i + 1] == 0xB6 && f[i + 3] == 0x5C && f[i + 4] == 0x18 && f[i + 5] == 0 && f[i + 6] == 0) mode = true;
        if (f[i] == 0xA8 && f[i + 1] == 0x14 && f[i + 2] == 0 && f[i + 3] == 0) list = true;
        if (f[i] == 0x66 && f[i + 3] == 0xCC && f[i + 4] == 0 && f[i + 5] == 0 && f[i + 6] == 0) special = true;
        if (f[i] == 0x66 && f[i + 4] == 0xCC && f[i + 5] == 0 && f[i + 6] == 0) special = true;
    }
    Log("[FxLaunch] ExecuteSpecialAction layout check @%p: mode+0x185C=%d list+0x14A8=%d special+0xCC=%d",
        f, mode ? 1 : 0, list ? 1 : 0, special ? 1 : 0);
    return mode && list && special;
}

void InitOnce() {
    if (g_initDone) return;
    g_initDone = true;
    HMODULE hExe = GetModuleHandleW(nullptr);
    if (!hExe) {
        Log("[FxLaunch] init: no host module");
        return;
    }
    if (uint8_t* p = ResolveHookTarget(hExe, kStartActionRva, kStartActionSig,
                                       sizeof(kStartActionSig) / sizeof(kStartActionSig[0]), "FxLaunch.StartAction")) {
        g_startAction = reinterpret_cast<StartActionFn>(p);
    }
    g_layoutOk = ValidateExecSpecial(hExe);
    Log("[FxLaunch] init: StartAction=%p layoutOk=%d (base %p)",
        reinterpret_cast<void*>(g_startAction), g_layoutOk ? 1 : 0, static_cast<void*>(hExe));
}

// ---------------- action list scan ----------------
struct ListScan {
    bool     ok = false;
    int      nodes = 0;
    int      special41 = 0;
    uint8_t* specialEntry = nullptr;     // what ExecuteSpecialAction(41) would pick
    uint32_t specialKey = 0;
    uint32_t presentMask = 0;            // bit i = kTsFireActions[i] present
    uint8_t* tableEntry[kNumTsFireActions] = {};
    uint8_t* hostEntry = nullptr;        // action 14010 present in this mode list
};

const char* MotionOf(uint32_t key) {
    static char buf[16];
    if (key == kFireHostKey) return "14010";
    for (const auto& a : kTsFireActions) {
        if (a.key == key) {
            wsprintfA(buf, "%u", static_cast<unsigned>(a.motion));
            return buf;
        }
    }
    return "?";
}

ListScan ScanModeList(uint8_t* ac, uint8_t mode) {
    ListScan r;
    uint8_t* list = nullptr;
    if (!SafeRead(ac, kOffAcModeLists + static_cast<size_t>(mode) * 8, list) || !list) return r;
    uint8_t* head = nullptr;
    if (!SafeRead(list, 8, head) || !head) return r;
    uint8_t* node = nullptr;
    if (!SafeRead(head, 0, node)) return r;
    bool preferredFound = false;
    int n = 0;
    for (; node && node != head && n < kMaxListWalk; ++n) {
        uint8_t* entry = nullptr;
        if (!SafeRead(node, 0x18, entry)) return r;
        uint32_t key = 0;
        uint16_t special = 0xFFFF;
        if (entry && SafeRead(entry, 0, key) && SafeRead(entry, kOffEntrySpecial, special)) {
            if (special == kSpecialTsFire) {
                ++r.special41;
                uint8_t pref = 0;
                SafeRead(entry, kOffEntryPreferred, pref);
                if (!r.specialEntry || (!preferredFound && pref > 0)) {
                    r.specialEntry = entry;
                    r.specialKey = key;
                    preferredFound = pref > 0;
                }
            }
            if (key == kFireHostKey && !r.hostEntry) r.hostEntry = entry;
            for (int i = 0; i < kNumTsFireActions; ++i) {
                if (kTsFireActions[i].key == key && !r.tableEntry[i]) {
                    r.tableEntry[i] = entry;
                    r.presentMask |= (1u << i);
                }
            }
        }
        uint8_t* next = nullptr;
        if (!SafeRead(node, 0, next)) return r;
        node = next;
    }
    r.nodes = n;
    r.ok = (node == head);
    return r;
}

uint8_t StatusByte(void* actor, uint32_t id) {
    uint8_t* comp = nullptr;
    if (!SafeRead(actor, kOffActorStatusComp, comp) || !comp) return 0xEE;
    uint8_t v = 0xEE;
    SafeRead(comp, kOffStatusBytes + id, v);
    return v;
}

void* LockOnTarget(void* actor) {
    uint8_t* lock = nullptr;
    if (!SafeRead(actor, 0x2C8, lock) || !lock) return nullptr;
    void* tgt = nullptr;
    SafeRead(lock, 0x1F0, tgt);
    return tgt;
}

uint32_t ChannelEntryKey(uint8_t* ac, int ch) {
    uint8_t* entry = nullptr;
    if (!SafeRead(ac, kOffChanEntry + static_cast<size_t>(ch) * kChannelStride, entry) || !entry) return 0;
    uint32_t key = 0;
    SafeRead(entry, 0, key);
    return key;
}

void ReportUnresolvedPrevious(ULONGLONG now) {
    const ULONGLONG at = g_pendingAt.load(std::memory_order_acquire);
    if (at == 0) return;
    if (!g_launchSeen.load(std::memory_order_acquire) && !g_warheadSeen.load(std::memory_order_acquire)) {
        Log("[FxLaunch] shot #%u (key 0x%08X motion %s): %s engine launch observed (%llu ms since queue)",
            static_cast<unsigned>(g_pendingShot.load()), static_cast<unsigned>(g_pendingKey.load()),
            MotionOf(g_pendingKey.load()),
            (now - at) >= kLaunchTimeoutMs ? "NO" : "no (superseded by a new shot before timeout)",
            static_cast<unsigned long long>(now - at));
    }
    g_pendingAt.store(0, std::memory_order_release);
    g_pendingActor = nullptr;
}

} // namespace

bool FxLaunchLastShotBlocked() {
    return g_lastShotBlocked.load(std::memory_order_acquire);
}

bool FxLaunchIsTsFireKey(uint32_t key) {
    if (key == 0) return false;
    for (const auto& a : kTsFireActions) {
        if (a.key == key) return true;
    }
    return false;
}

void FxLaunchOnModStateChanged(bool on) {
    (void)on;
    g_pendingAt.store(0, std::memory_order_release);
    g_launchSeen.store(false, std::memory_order_release);
    g_warheadSeen.store(false, std::memory_order_release);
    g_loggedOffRefusal.store(false, std::memory_order_release);
}

void FxLaunchReportRefusedShot(const char* why) {
    g_pendingAt.store(0, std::memory_order_release);
    Log("[FxLaunch] shot refused (%s): no TryFireTS fallback, FX director told to close the request", why ? why : "?");
    FxDirector_OnShotRefused(why);
}

bool LaunchRpgRocket(void* playerActor) {
    if (!ModEnabled()) {
        g_lastShotBlocked.store(true, std::memory_order_release);
        g_pendingAt.store(0, std::memory_order_release);
        g_pendingActor = nullptr;
        if (!g_loggedOffRefusal.exchange(true, std::memory_order_acq_rel)) {
            Log("[FxLaunch] LaunchRpgRocket refused (mod OFF)");
        }
        return false;
    }
    g_loggedOffRefusal.store(false, std::memory_order_release);
    g_lastShotBlocked.store(false, std::memory_order_release);
    const ULONGLONG now = GetTickCount64();
    const uint32_t shot = ++g_shotNo;
    g_rc = ReadCache{}; // never trust a region cached in an earlier frame
    ReportUnresolvedPrevious(now);
    InitOnce();

    if (!playerActor) {
        Log("[FxLaunch] shot #%u: no player actor -> false", static_cast<unsigned>(shot));
        g_lastShotBlocked.store(true, std::memory_order_release);
        return false;
    }
    if (!g_startAction || !g_layoutOk) {
        Log("[FxLaunch] shot #%u: engine entry points/layout unresolved (StartAction=%p layoutOk=%d) -> false",
            static_cast<unsigned>(shot), reinterpret_cast<void*>(g_startAction), g_layoutOk ? 1 : 0);
        return false;
    }

    uint8_t* ac = nullptr;
    if (!SafeRead(playerActor, kOffActorActionCtrl, ac) || !ac) {
        Log("[FxLaunch] shot #%u: actor %p has no ActionCtrl -> false", static_cast<unsigned>(shot), playerActor);
        g_lastShotBlocked.store(true, std::memory_order_release);
        return false;
    }
    uint8_t mode = 0xFF;
    if (!SafeRead(ac, kOffAcMode, mode)) {
        Log("[FxLaunch] shot #%u: ActionCtrl %p unreadable -> false", static_cast<unsigned>(shot), static_cast<void*>(ac));
        g_lastShotBlocked.store(true, std::memory_order_release);
        return false;
    }

    const size_t chOff = static_cast<size_t>(kFireChannel) * kChannelStride;
    uint8_t pending = 0, queued = 0;
    uint32_t queuedKey = 0;
    SafeRead(ac, chOff + kOffChanPending, pending);
    SafeRead(ac, chOff + kOffChanQueued, queued);
    SafeRead(ac, chOff + kOffChanQueuedKey, queuedKey);
    const uint32_t curKey = ChannelEntryKey(ac, kFireChannel);

    Log("[FxLaunch] shot #%u: actor=%p ac=%p mode=%u ch%d{cur=0x%08X pending=%u queued=%u qkey=0x%08X} "
        "status0xB2=%u status0xB4=%u lockOnTarget=%p",
        shot, playerActor, static_cast<void*>(ac), mode, kFireChannel, curKey, pending, queued, queuedKey,
        StatusByte(playerActor, kStatusTsHeld), StatusByte(playerActor, kStatusTsFired), LockOnTarget(playerActor));

    // Diagnostics: which TS fire actions exist in which mode list (first 3 shots only - it is the
    // key evidence for why TryFireThunderSpear did nothing).
    ListScan cur;
    for (uint8_t m = 0; m < kNumModes; ++m) {
        if (shot > 3 && m != mode) continue;
        ListScan s = ScanModeList(ac, m);
        if (m == mode) cur = s;
        Log("[FxLaunch]   mode %u list: walk=%s nodes=%d special41=%d (pick 0x%08X motion %s) tsFireKeysMask=0x%04X",
            m, s.ok ? "ok" : "FAIL", s.nodes, s.special41, s.specialKey, MotionOf(s.specialKey), s.presentMask);
    }
    if (mode >= kNumModes) {
        Log("[FxLaunch] shot #%u: action mode %u out of range -> false", shot, mode);
        g_lastShotBlocked.store(true, std::memory_order_release);
        return false;
    }
    if (mode == kModeBlocked) {
        Log("[FxLaunch] shot #%u: action mode 2 (blocked: grabbed/dead/cutscene) -> false", shot);
        g_lastShotBlocked.store(true, std::memory_order_release);
        return false;
    }
    if (!cur.ok) {
        Log("[FxLaunch] shot #%u: current mode list walk failed -> false", static_cast<unsigned>(shot));
        g_lastShotBlocked.store(true, std::memory_order_release);
        return false;
    }

    // Same choice as ExecuteSpecialAction(41); else the first known TS fire action present.
    uint32_t key = cur.specialKey;
    const char* how = "special41";
    const bool hostReady = GetConfig().rpgFireHostAction && ActionDataFireHostReady();
    if (hostReady && cur.hostEntry) {
        key = kFireHostKey;
        how = "fireHost14010";
    } else if (shot <= 3) {
        Log("[FxLaunch] shot #%u: fire host 14010 not used (enabled=%d rocketRow=%d inModeList=%d) -> special-41 path",
            static_cast<unsigned>(shot), GetConfig().rpgFireHostAction ? 1 : 0, ActionDataFireHostReady() ? 1 : 0, cur.hostEntry ? 1 : 0);
    }
    if (key != kFireHostKey && !cur.specialEntry) {
        key = 0;
        for (int i = 0; i < kNumTsFireActions; ++i) {
            if (cur.presentMask & (1u << i)) {
                key = kTsFireActions[i].key;
                how = "tsFireTable";
                break;
            }
        }
    }
    if (key == 0) {
        Log("[FxLaunch] shot #%u: NO Thunder Spear fire action in mode-%u action list -> the engine has no "
            "projectile-spawning action for this character/mode; TryFireThunderSpear is a silent no-op here. -> false",
            static_cast<unsigned>(shot), static_cast<unsigned>(mode));
        g_lastShotBlocked.store(true, std::memory_order_release);
        return false;
    }
    if (pending) {
        Log("[FxLaunch] shot #%u: channel %d has a pending request (flags 0x%02X, key 0x%08X); StartAction would "
            "ignore us -> false", static_cast<unsigned>(shot), kFireChannel, static_cast<unsigned>(pending),
            static_cast<unsigned>(queuedKey));
        g_lastShotBlocked.store(true, std::memory_order_release);
        return false;
    }

    // Params block identical to TryFireThunderSpear's stack block (0x1433D717F..0x1433D719D).
    alignas(16) uint8_t params[0x40] = {};
    const int32_t channel = kFireChannel;
    const int32_t minusOne = -1;
    const float weight = kFireWeight;
    std::memcpy(params + 0x00, &channel, 4);
    std::memcpy(params + 0x08, &minusOne, 4);
    std::memcpy(params + 0x20, &key, 4);
    std::memcpy(params + 0x24, &weight, 4);
    g_startAction(ac, params);

    uint8_t queuedAfter = 0;
    uint32_t qkeyAfter = 0;
    SafeRead(ac, chOff + kOffChanQueued, queuedAfter);
    SafeRead(ac, chOff + kOffChanQueuedKey, qkeyAfter);
    const bool ok = queuedAfter != 0 && qkeyAfter == key;
    Log("[FxLaunch] shot #%u: StartAction(ac=%p, ch=%d, key=0x%08X motion %s via %s) -> queued=%u qkey=0x%08X => %s. "
        "Projectile = engine bullet 0xD428911E, spawned at action frame %s; the bullet hook logs the real spawn.",
        static_cast<unsigned>(shot), static_cast<void*>(ac), kFireChannel, static_cast<unsigned>(key), MotionOf(key),
        how, static_cast<unsigned>(queuedAfter), static_cast<unsigned>(qkeyAfter),
        ok ? "QUEUED" : "NOT QUEUED",
        key == kFireHostKey ? "3 (0.050 s, fire host 14010)"
                            : (GetConfig().rpgInstantFire ? "3 (0.050 s, RpgInstantFire)" : "8 after the 0.57 s vanilla aim hold"));
    if (!ok) {
        g_lastShotBlocked.store(true, std::memory_order_release);
        return false;
    }

    if (key == kFireHostKey && mode == 0) NoteGroundMotionRequest(playerActor, ac, key);
    g_launchSeen.store(false, std::memory_order_release);
    g_warheadSeen.store(false, std::memory_order_release);
    g_pendingKey.store(key, std::memory_order_relaxed);
    g_pendingShot.store(shot, std::memory_order_relaxed);
    g_pendingActor = playerActor;
    g_reportedPlay = false;
    g_pendingAt.store(now, std::memory_order_release);
    return true;
}

void FxLaunchPoll(void* playerActor) {
    const ULONGLONG at = g_pendingAt.load(std::memory_order_acquire);
    if (at == 0) return;
    if (!ModEnabled()) {
        g_pendingAt.store(0, std::memory_order_release);
        g_pendingActor = nullptr;
        return;
    }
    if (!playerActor || playerActor != g_pendingActor) return;
    const ULONGLONG now = GetTickCount64();
    g_rc = ReadCache{};
    if (!g_reportedPlay) {
        uint8_t* ac = nullptr;
        if (SafeRead(playerActor, kOffActorActionCtrl, ac) && ac) {
            const uint32_t cur = ChannelEntryKey(ac, kFireChannel);
            if (cur == g_pendingKey.load()) {
                g_reportedPlay = true;
                Log("[FxLaunch] shot #%u: channel %d is now playing the fire action 0x%08X (%llu ms after queue)",
                    static_cast<unsigned>(g_pendingShot.load()), kFireChannel, static_cast<unsigned>(cur),
                    static_cast<unsigned long long>(now - at));
            } else if (now - at > 400) {
                g_reportedPlay = true;
                Log("[FxLaunch] shot #%u: after %llu ms channel %d plays 0x%08X, not the fire action 0x%08X "
                    "(rejected/overridden by the engine)", static_cast<unsigned>(g_pendingShot.load()),
                    static_cast<unsigned long long>(now - at), kFireChannel, static_cast<unsigned>(cur),
                    static_cast<unsigned>(g_pendingKey.load()));
                if (!g_launchSeen.load(std::memory_order_acquire) &&
                    !g_warheadSeen.load(std::memory_order_acquire)) {
                    FxDirector_OnShotRefused("fire action rejected/overridden by engine");
                }
            }
        }
    }
    if (now - at > kLaunchTimeoutMs) {
        if (!g_launchSeen.load(std::memory_order_acquire) && !g_warheadSeen.load(std::memory_order_acquire)) {
            FxDirector_OnShotRefused("no rocket spawned before timeout");
        }
        ReportUnresolvedPrevious(now);
    }
}

void FxLaunchOnWarheadHidden(int warheadIdx, ULONGLONG nowMs) {
    if (!ModEnabled()) return;
    const ULONGLONG at = g_pendingAt.load(std::memory_order_acquire);
    if (at == 0 || nowMs < at || nowMs - at > kLaunchTimeoutMs) {
        if (g_strayLaunchLogs.fetch_add(1, std::memory_order_relaxed) < 8) {
            Log("[FxLaunch] engine warhead launch observed (part #%d) without a pending FxLaunch shot", warheadIdx);
        }
        return;
    }
    bool expected = false;
    if (g_warheadSeen.compare_exchange_strong(expected, true)) {
        Log("[FxLaunch] shot #%u: ENGINE LAUNCH OBSERVED - warhead part #%d (%s) hidden %llu ms after queue (key 0x%08X)",
            static_cast<unsigned>(g_pendingShot.load()), warheadIdx, warheadIdx < 4 ? "P_L_TS*" : "P_R_TS*",
            static_cast<unsigned long long>(nowMs - at), static_cast<unsigned>(g_pendingKey.load()));
    }
}

bool FxLaunchHasPendingShot() {
    return g_pendingAt.load(std::memory_order_acquire) != 0 &&
           !g_launchSeen.load(std::memory_order_acquire);
}

bool FxLaunchIsAwaitingRocket(ULONGLONG nowMs) {
    if (!ModEnabled()) return false;
    const ULONGLONG at = g_pendingAt.load(std::memory_order_acquire);
    if (at == 0 || nowMs < at || nowMs - at > kLaunchTimeoutMs) return false;
    return !g_launchSeen.load(std::memory_order_acquire);
}

unsigned FxLaunchOnRocketSpawned(unsigned bulletKey, const float* pos, ULONGLONG nowMs) {
    if (!ModEnabled()) return 0;
    const ULONGLONG at = g_pendingAt.load(std::memory_order_acquire);
    if (at == 0 || nowMs < at || nowMs - at > kLaunchTimeoutMs) return 0;
    bool expected = false;
    if (!g_launchSeen.compare_exchange_strong(expected, true)) return 0;
    const unsigned shot = g_pendingShot.load();
    Log("[FxLaunch] shot #%u: ENGINE LAUNCH OBSERVED - rocket 0x%08X spawned %llu ms after queue (key 0x%08X) "
        "at (%.1f, %.1f, %.1f)", shot, bulletKey, static_cast<unsigned long long>(nowMs - at),
        static_cast<unsigned>(g_pendingKey.load()),
        pos ? pos[0] : 0.0f, pos ? pos[1] : 0.0f, pos ? pos[2] : 0.0f);
    return shot;
}

} // namespace rpg7
