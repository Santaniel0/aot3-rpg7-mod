#include "decap_hook.h"
#include "equip_engine.h"
#include "equip_hook.h"
#include "fx_bullet_hook.h"
#include "fx_events.h"
#include "fx_launch.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace rpg7 {

namespace {

using SetPartsVisFn = void(__fastcall*)(
    void* modelHandle,
    void* scene,
    const uint32_t* partKtids,
    uint32_t count,
    uint8_t visible
);

SetPartsVisFn g_origSetPartsVis = nullptr;

// Verified AOT3.exe RVA & unique 37-byte AOB for SetPartsModelGroupVisibility:
//   140f75d10: 40 53                push rbx
//   140f75d12: 57                   push rdi
//   140f75d13: 41 54                push r12
//   140f75d15: 41 55                push r13
//   140f75d17: 41 56                push r14
//   140f75d19: 48 81 EC 80 00 00 00 sub  rsp, 0x80      (exact 16B stolen, 0 RIP-rel, 0 branches!)
//   140f75d20: 48 8B 05 xx xx xx xx mov  rax, [__security_cookie]
//   140f75d27: 48 33 C4             xor  rax, rsp
//   140f75d2a: 48 89 44 24 60       mov  [rsp+0x60], rax
//   140f75d2f: 45 8B E9             mov  r13d, r9d
//   140f75d32: 4D 8B F0             mov  r14, r8
constexpr uintptr_t kSetPartsVisRva = 0xF75D10;
constexpr int kSetPartsVisSig[] = {
    0x40, 0x53, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
    0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x05, -1, -1, -1, -1,
    0x48, 0x33, 0xC4,
    0x48, 0x89, 0x44, 0x24, 0x60,
    0x45, 0x8B, 0xE9,
    0x4D, 0x8B, 0xF0
};

// Verified Katana Engine PartsModelGroup KTIDs (from root.rdb R_GRP & data0[461]):
constexpr uint32_t kKtidPHead   = 0x5526A88Fu; // P_Head (entire head on M1100..M1110, M1000, M1011, M1023)
constexpr uint32_t kKtidPFace   = 0x8D3D4E4Cu; // P_Face (Armored/Shifter Titans)
constexpr uint32_t kKtidPHair00 = 0x6E55F9D2u; // P_Hair_00
constexpr uint32_t kKtidPHair01 = 0x629F6AF1u; // P_Hair_01

constexpr uint32_t kKtidPNape00 = 0xCA999E18u; // P_Nape_00 (intact nape -> visible=1 when alive, 0 when destroyed)
constexpr uint32_t kKtidPNape01 = 0xBEE30F37u; // P_Nape_01 (nape stage-1 cut -> visible=1 on hit)
constexpr uint32_t kKtidPNape02 = 0xB32C8056u; // P_Nape_02 (nape stage-2 destroyed -> visible=1 on lethal kill)

constexpr uint32_t kTitanHeadKtids[4] = {
    kKtidPHead, kKtidPFace, kKtidPHair00, kKtidPHair01
};

// Verified M2600_Thunder_Spears launcher warhead PartsModelGroup KTIDs (data0[461] rows 755..762):
constexpr uint32_t kTsWarheadKtids[8] = {
    0xBB5AFDA1u, // P_L_TS
    0xD6CE1B81u, // P_L_TS_01
    0xCB178CA0u, // P_L_TS_02
    0xBF60FDBFu, // P_L_TS_03
    0xBB5DB7DBu, // P_R_TS
    0xD6D0D5BBu, // P_R_TS_01
    0xCB1A46DAu, // P_R_TS_02
    0xBF63B7F9u  // P_R_TS_03
};

inline bool IsHeadPartKtid(uint32_t k) {
    return k == kKtidPHead || k == kKtidPFace || k == kKtidPHair00 || k == kKtidPHair01;
}

inline int FindTsWarheadIndex(uint32_t k) {
    for (int i = 0; i < 8; ++i) {
        if (kTsWarheadKtids[i] == k) return i;
    }
    return -1;
}

// Fixed-size, zero-allocation ring tracking decapitated Titan model handles
constexpr size_t kMaxDecapModels = 128;
SRWLOCK g_decapLock = SRWLOCK_INIT;
void* g_decapModels[kMaxDecapModels]{};
ULONGLONG g_decapTimes[kMaxDecapModels]{};
size_t g_decapNextSlot = 0;
std::atomic<uint32_t> g_decapCount{0};

// Atomic event latches consumed by coordinator thread
std::atomic<uint32_t> g_decapSeq{0};
std::atomic<uint32_t> g_decapConsumed{0};
std::atomic<ULONGLONG> g_lastDecapMs{0};

std::atomic<uint32_t> g_launchSeq{0};
std::atomic<uint32_t> g_launchConsumed{0};
std::atomic<ULONGLONG> g_lastLaunchMs{0};

// Last mod fire request / our rocket launch (NotifyRpgLaunch). Diagnostics only since round 8: the decap
// gate no longer uses launch windows at all (test 7: with no launch ever seen the old gate failed OPEN and
// decapitated + kill-cammed two vanilla blade/TS kills).
std::atomic<ULONGLONG> g_lastAnyLaunchMs{0};
std::atomic<uint32_t> g_decapGateSkips{0};

// Launcher warhead visibility state (diagnostics for OUR pending shot only; never a launch source)
SRWLOCK g_tsLock = SRWLOCK_INIT;
uint8_t g_tsVisibleMask = 0;
ULONGLONG g_tsLastHideMs = 0;
int g_tsBurstHideCount = 0;
ULONGLONG g_hookInstallMs = 0;

bool IsModelDecapitated(void* modelHandle) {
    if (!modelHandle || g_decapCount.load(std::memory_order_acquire) == 0) return false;
    AcquireSRWLockShared(&g_decapLock);
    bool found = false;
    for (size_t i = 0; i < kMaxDecapModels; ++i) {
        if (g_decapModels[i] == modelHandle) {
            found = true;
            break;
        }
    }
    ReleaseSRWLockShared(&g_decapLock);
    return found;
}

// Returns true if this handle was newly marked decapitated (or re-decapitated after >1.5s)
bool MarkModelDecapitated(void* modelHandle, ULONGLONG now) {
    if (!modelHandle) return false;
    AcquireSRWLockExclusive(&g_decapLock);
    if (!ModEnabled()) {
        ReleaseSRWLockExclusive(&g_decapLock);
        return false;
    }
    for (size_t i = 0; i < kMaxDecapModels; ++i) {
        if (g_decapModels[i] == modelHandle) {
            bool fresh = (now - g_decapTimes[i]) > 1500;
            g_decapTimes[i] = now;
            ReleaseSRWLockExclusive(&g_decapLock);
            return fresh;
        }
    }
    const bool wasEmpty = (g_decapModels[g_decapNextSlot] == nullptr);
    g_decapModels[g_decapNextSlot] = modelHandle;
    g_decapTimes[g_decapNextSlot] = now;
    g_decapNextSlot = (g_decapNextSlot + 1) % kMaxDecapModels;
    if (wasEmpty) g_decapCount.fetch_add(1, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_decapLock);
    return true;
}

void ClearModelDecapitated(void* modelHandle) {
    if (!modelHandle || g_decapCount.load(std::memory_order_acquire) == 0) return;
    AcquireSRWLockExclusive(&g_decapLock);
    uint32_t cleared = 0;
    for (size_t i = 0; i < kMaxDecapModels; ++i) {
        if (g_decapModels[i] == modelHandle) {
            g_decapModels[i] = nullptr;
            g_decapTimes[i] = 0;
            ++cleared;
        }
    }
    if (cleared > 0) {
        const uint32_t cur = g_decapCount.load(std::memory_order_relaxed);
        g_decapCount.store(cur > cleared ? cur - cleared : 0u, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_decapLock);
}

// ---------------------------------------------------------------------------------------------
// Titan tracking (Agent C). The per-actor update 0x142997ED0 calls the parts-visual updater
//   0x142A3A3D0(ctrl = [actor+0x308], args = {actor, [actor+0x2F8], ...})     (0x142998EE4..F2B)
// and that updater issues the per-frame SetPartsModelGroupVisibility calls (incl. P_Nape_00/01/02,
// loop 0x142A3B4B4). Hooking it gives the actor behind every nape KTID call. Actor world matrix =
// actor+0x170 (the bullet spawner copies it as the rocket's start transform), row 3 (+0x1A0) =
// position, row 1 (+0x180) = up.
// Prologue 0x142A3A3D0: 40 55 | 57 | 41 55 | 48 8D 6C 24 D0 | 48 81 EC 30 01 00 00  (17 bytes,
// no RIP-relative; the next instruction is the RIP-relative security-cookie load, not stolen).
using PartsVisUpdateFn = uint64_t(__fastcall*)(void* ctrl, void** args, void* r8, void* r9);
PartsVisUpdateFn g_origPartsVisUpdate = nullptr;
constexpr uintptr_t kPartsVisUpdateRva = 0x2A3A3D0;
constexpr int kPartsVisUpdateSig[] = {
    0x40, 0x55, 0x57, 0x41, 0x55, 0x48, 0x8D, 0x6C, 0x24, 0xD0, 0x48, 0x81, 0xEC, 0x30, 0x01, 0x00, 0x00,
    0x48, 0x8B, 0x05, -1, -1, -1, -1, 0x48, 0x33, 0xC4
};
constexpr size_t kPartsVisUpdateStolen = 17;

thread_local void* t_curActor = nullptr;

struct TitanEntry {
    void* actor;
    void* model;
    float pos[3];
    float up[3];
    ULONGLONG seenMs;
};
constexpr int kMaxTitans = 48;
TitanEntry g_titans[kMaxTitans] = {};
SRWLOCK g_titanLock = SRWLOCK_INIT;

// Decap target chosen at the last real detonation (fx_bullet_hook -> DecapOnDetonation).
std::atomic<ULONGLONG> g_detMs{0};          // 0 = no real detonation seen this session
std::atomic<bool> g_realDetEverSeen{false};
std::atomic<void*> g_detTarget{nullptr};     // nearest titan actor at that detonation (may be null)
std::atomic<bool> g_detDecapUsed{false};     // one head per rocket
std::atomic<bool> g_detTooFar{false};        // nearest titan beyond kDecapMaxHoriz -> no head, no kill
float g_detPos[3] = {};                      // guarded by g_titanLock
constexpr ULONGLONG kDecapAfterDetMs = 1500; // nape break must follow the detonation within this

// [Round 10 review] For the per-frame fast paths: a detonation older than the decap window is over (the gates
// refuse it anyway). Clears it here too, so a missed shot (tooFar) cannot keep the slow path on until the next
// nape break.
bool DetonationWindowLive() {
    ULONGLONG det = g_detMs.load(std::memory_order_acquire);
    if (det == 0) return false;
    const ULONGLONG now = GetTickCount64();
    if (now >= det && now - det > kDecapAfterDetMs) {
        g_detMs.compare_exchange_strong(det, 0, std::memory_order_acq_rel);
        return false;
    }
    return true;
}
constexpr float kHitTitanRadius = 900.0f;    // horizontal, engine units (cm assumed; logged for check)
constexpr float kDecapMaxHoriz = 1500.0f;    // nearest titan farther than this keeps its head

void UpsertTitan(void* actor, void* model, ULONGLONG now) {
    if (!actor || !ModEnabled()) return;
    const auto* a = static_cast<const uint8_t*>(actor);
    float pos[3], up[3];
    std::memcpy(pos, a + 0x1A0, 12);
    std::memcpy(up, a + 0x180, 12);
    if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) return;
    AcquireSRWLockExclusive(&g_titanLock);
    if (!ModEnabled()) {
        ReleaseSRWLockExclusive(&g_titanLock);
        return;
    }
    int slot = -1, oldest = 0;
    for (int i = 0; i < kMaxTitans; ++i) {
        if (g_titans[i].actor == actor) { slot = i; break; }
        if (g_titans[i].seenMs < g_titans[oldest].seenMs) oldest = i;
    }
    if (slot < 0) slot = oldest;
    TitanEntry& e = g_titans[slot];
    e.actor = actor;
    e.model = model;
    std::memcpy(e.pos, pos, 12);
    std::memcpy(e.up, up, 12);
    e.seenMs = now;
    ReleaseSRWLockExclusive(&g_titanLock);
}

uint64_t __fastcall Hook_PartsVisUpdate(void* ctrl, void** args, void* r8, void* r9) {
    if (!ModEnabled() || (GetBazookaState() == BazookaState::Stowed &&
                          !FxHasLiveRocketOrRecentBlast() &&
                          !DetonationWindowLive())) {
        return g_origPartsVisUpdate(ctrl, args, r8, r9);
    }
    void* const prev = t_curActor;
    t_curActor = args ? args[0] : nullptr; // [rdx] = actor (caller stack block 0x142998EEE)
    const uint64_t ret = g_origPartsVisUpdate(ctrl, args, r8, r9);
    t_curActor = prev;
    return ret;
}

// Horizontal distance from p to the titan's vertical axis (+ height along its up vector).
void TitanAxisDistance(const TitanEntry& e, const float* p, float& horiz, float& along) {
    float d[3] = {p[0] - e.pos[0], p[1] - e.pos[1], p[2] - e.pos[2]};
    float up[3] = {e.up[0], e.up[1], e.up[2]};
    const float l = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    if (!(l > 0.5f) || !std::isfinite(l)) {
        along = 0.0f;
        horiz = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        return;
    }
    up[0] /= l; up[1] /= l; up[2] /= l;
    along = d[0] * up[0] + d[1] * up[1] + d[2] * up[2];
    const float h[3] = {d[0] - along * up[0], d[1] - along * up[1], d[2] - along * up[2]};
    horiz = std::sqrt(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
}

// One decapitation per rocket, for the nearest tracked titan only. Fails closed: g_detMs is written only
// by DecapOnDetonation, which fx_bullet_hook calls for OUR tracked rockets (launched by LaunchRpgRocket).
// No detonation of ours, no known target titan, or an unknown actor -> the head stays on (vanilla kill).
bool RealDetonationGate(void* actor, ULONGLONG now, const char** why) {
    ULONGLONG det = g_detMs.load(std::memory_order_acquire);
    if (det == 0 || now < det || now - det > kDecapAfterDetMs) {
        if (det != 0 && now >= det && now - det > kDecapAfterDetMs) {
            g_detMs.compare_exchange_strong(det, 0, std::memory_order_acq_rel);
        }
        *why = "no RPG rocket of ours detonated in the last 1.5 s (vanilla kill)";
        return false;
    }
    void* target = g_detTarget.load(std::memory_order_acquire);
    if (!target) { *why = "no titan near our blast"; return false; }
    if (!actor) { *why = "titan actor unknown"; return false; }
    if (actor != target) { *why = "not the titan nearest to the blast"; return false; }
    if (g_detDecapUsed.load(std::memory_order_acquire)) { *why = "this rocket already took a head"; return false; }
    *why = "";
    return true;
}

// ---------------------------------------------------------------------------------------------
// RPG kill (Agent C, round 4). Titan part damage is applied by 0x142A703F0, called (2 sites) from the
// titan hit resolver 0x142A729F0:
//   float PartDamage(ctx, hitCtx, attacker, r9, a5*, u8, u8, u8, a9*, float* damage, u8 preview)
//   [hitCtx+8] = titan actor, [attacker+0x408] = runtime AttackData (converter 0x14299D3F0 copies raw
//   AttackData +0x70 qword -> runtime +0x80). Raw fl0 bit 0x200000 (runtime [+0x80] bit 21):
//     * without it, damage on the nape slot (part 0) is ZEROED while 0x1433E75B0(titan) holds
//       (0x142A70A5C..0x142A70A78) - why the blast only changes the nape model and the titan lives;
//     * with it, the damage becomes the nape's full endurance and is applied to slot 0 (0x142A70A7A..
//       0x142A70B3D) - the nape-kill path. Both vanilla instant-kill executions (a[130] fl0 0x650000,
//       a[189] 0x610000) carry it; the Thunder Spear blasts do not.
// The hook sets that bit for one call only, only for the titan nearest to the last real RPG detonation,
// only for bullets of the RPG chain, then restores it (shared runtime AttackData).
using PartDamageFn = float(__fastcall*)(void*, uint8_t*, uint8_t*, void*, void*, uint64_t, uint64_t, uint64_t,
                                        void*, float*, uint64_t);
PartDamageFn g_origPartDamage = nullptr;
constexpr uintptr_t kPartDamageRva = 0x2A703F0;
constexpr int kPartDamageSig[] = {
    0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8D, 0xA8, 0x18, 0xFF, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0xA8, 0x01, 0x00, 0x00
};
constexpr size_t kPartDamageStolen = 15;   // mov rax,rsp + 8 pushes (no RIP-relative)
constexpr uint64_t kNapeAttackBit = 0x200000ull;
// Bullet keys of the four parent rockets and every BulletSub descendant (d3[78] closure, offline).
constexpr uint32_t kRpgChainBullets[] = {
    0x000005F0u, 0x02D6DB2Cu, 0x032B8092u, 0x1394E115u, 0x35D7BB9Du, 0x3E957EFDu, 0x4CCEAA93u, 0x531990D4u,
    0x6A596434u, 0x6A7B5420u, 0x72140AA3u, 0x72323EE6u, 0x73424109u, 0x8921E291u, 0xA015836Eu, 0xA13BAB51u,
    0xB0F2EEEEu, 0xBEEE4148u, 0xC1763FBBu, 0xCB948735u, 0xD428911Eu, 0xE0EC2632u, 0xE3C824D2u, 0xE8F2E9BCu,
    0xEB6F9DBEu
};
std::atomic<uint32_t> g_killLogs{0};
std::atomic<uint32_t> g_killApplied{0};

bool MemOk(const void* p, size_t len, bool write) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const DWORD rw = PAGE_READWRITE | PAGE_EXECUTE_READWRITE;
    const DWORD ro = rw | PAGE_READONLY | PAGE_EXECUTE_READ | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & (write ? rw : ro))) return false;
    return reinterpret_cast<uintptr_t>(p) + len <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

// Nape (part slot 0) endurance: parts comp [titan+0x360], 10 records x 0x2C at +0x1CC0
// (+0x00 current, +0x04 max, +0x28 slot id) - layout from 0x142A87F10 / 0x142A71694.
bool NapeEndurance(const uint8_t* titan, float* cur, float* max) {
    const uint8_t* comp = nullptr;
    if (!MemOk(titan + 0x360, 8, false)) return false;
    std::memcpy(&comp, titan + 0x360, 8);
    if (!comp || !MemOk(comp + 0x1CC0, 10 * 0x2C, false)) return false;
    for (int i = 0; i < 10; ++i) {
        const uint8_t* r = comp + 0x1CC0 + i * 0x2C;
        if (r[0x28] == 0) {
            std::memcpy(cur, r, 4);
            std::memcpy(max, r + 4, 4);
            return true;
        }
    }
    return false;
}

float __fastcall Hook_PartDamage(void* a1, uint8_t* hitCtx, uint8_t* attacker, void* a4, void* a5, uint64_t a6,
                                 uint64_t a7, uint64_t a8, void* a9, float* dmg, uint64_t preview) {
    ULONGLONG det = g_detMs.load(std::memory_order_acquire);
    if (det == 0 || g_detTooFar.load(std::memory_order_acquire) || !hitCtx || !attacker || (preview & 0xFF) != 0 ||
        !ModEnabled()) {
        return g_origPartDamage(a1, hitCtx, attacker, a4, a5, a6, a7, a8, a9, dmg, preview);
    }
    const ULONGLONG now = GetTickCount64();
    if (now < det || now - det > kDecapAfterDetMs) {
        if (now >= det && now - det > kDecapAfterDetMs) {
            g_detMs.compare_exchange_strong(det, 0, std::memory_order_acq_rel);
        }
        return g_origPartDamage(a1, hitCtx, attacker, a4, a5, a6, a7, a8, a9, dmg, preview);
    }
    void* const target = g_detTarget.load(std::memory_order_acquire);
    if (!target || !GetConfig().rpgKillOnDecap) {
        return g_origPartDamage(a1, hitCtx, attacker, a4, a5, a6, a7, a8, a9, dmg, preview);
    }
    const uint32_t startGen = ModStateGeneration();
    uint8_t* hitDef = nullptr;
    uint8_t* titan = nullptr;
    uint32_t key = 0;
    bool apply = false;
    if (MemOk(hitCtx + 8, 8, false)) {
        std::memcpy(&titan, hitCtx + 8, 8);
        if (titan == target && MemOk(attacker + 0x400, 0x10, false)) {
            const uint8_t* def = nullptr;
            std::memcpy(&def, attacker + 0x400, 8);
            std::memcpy(&hitDef, attacker + 0x408, 8);
            if (def && hitDef && MemOk(def, 4, false) && MemOk(hitDef + 0x80, 8, true)) {
                std::memcpy(&key, def, 4);
                for (uint32_t k : kRpgChainBullets) {
                    if (k == key) { apply = true; break; }
                }
            }
        }
    }
    if (!apply || !ModEnabled() || ModStateGeneration() != startGen) {
        return g_origPartDamage(a1, hitCtx, attacker, a4, a5, a6, a7, a8, a9, dmg, preview);
    }

    uint64_t flags = 0;
    std::memcpy(&flags, hitDef + 0x80, 8);
    const bool had = (flags & kNapeAttackBit) != 0;
    float c0 = -1.0f, m0 = -1.0f, c1 = -1.0f, m1 = -1.0f;
    const bool haveNape = NapeEndurance(titan, &c0, &m0);
    uint64_t st0 = 0, st1 = 0;
    if (MemOk(titan + 0xC0, 8, false)) std::memcpy(&st0, titan + 0xC0, 8);
    const float dIn = (dmg && MemOk(dmg, 4, false)) ? *dmg : -1.0f;
    if (!had) {
        const uint64_t nf = flags | kNapeAttackBit;
        std::memcpy(hitDef + 0x80, &nf, 8);
    }
    const float ret = g_origPartDamage(a1, hitCtx, attacker, a4, a5, a6, a7, a8, a9, dmg, preview);
    if (!had) std::memcpy(hitDef + 0x80, &flags, 8);   // restore the shared AttackData
    NapeEndurance(titan, &c1, &m1);
    if (MemOk(titan + 0xC0, 8, false)) std::memcpy(&st1, titan + 0xC0, 8);
    const uint32_t n = g_killApplied.fetch_add(1, std::memory_order_relaxed);
    if (g_killLogs.fetch_add(1, std::memory_order_relaxed) < 24) {
        Log("[RpgKill] #%u titan=%p bullet 0x%08X def=%p: nape-attack flag %s -> damage in %.1f out %.1f, "
            "nape endurance %s %.1f/%.1f -> %.1f/%.1f, titan state 0x%016llX -> 0x%016llX%s",
            n + 1, static_cast<void*>(titan), key, static_cast<void*>(hitDef), had ? "already set" : "applied",
            dIn, (dmg && MemOk(dmg, 4, false)) ? *dmg : -1.0f, haveNape ? "" : "(unread)", c0, m0, c1, m1,
            static_cast<unsigned long long>(st0), static_cast<unsigned long long>(st1),
            (haveNape && c1 <= 0.0f) ? " => NAPE DESTROYED (vanilla death path)" : "");
    }
    return ret;
}

void TrackThunderSpearVisibility(int tsIdx, bool visible, ULONGLONG now) {
    if (!ModEnabled()) return;
    AcquireSRWLockExclusive(&g_tsLock);
    if (!ModEnabled()) {
        ReleaseSRWLockExclusive(&g_tsLock);
        return;
    }
    const uint8_t bit = static_cast<uint8_t>(1u << tsIdx);
    const bool wasVis = (g_tsVisibleMask & bit) != 0;
    bool triggerLaunch = false;

    if (visible) {
        g_tsVisibleMask |= bit;
    } else {
        g_tsVisibleMask &= static_cast<uint8_t>(~bit);
        if (wasVis && (now - g_hookInstallMs > 2500)) {
            if (now - g_tsLastHideMs < 40) {
                ++g_tsBurstHideCount;
            } else {
                g_tsBurstHideCount = 1;
            }
            g_tsLastHideMs = now;
            // Single warhead hidden (not a bulk holster/despawn hiding 3+ spears at once)
            if (g_tsBurstHideCount <= 2) {
                triggerLaunch = true;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_tsLock);

    // The M2600 launcher model (and bullet 0xD428911E) is shared with the vanilla Thunder Spears, so a
    // hidden warhead is NOT evidence of an RPG shot. Round 8: no launch event, no decap window, no FX from
    // here; it only feeds fx_launch diagnostics while one of OUR shots is pending.
    if (triggerLaunch && ModEnabled() && FxLaunchIsAwaitingRocket(now)) {
        FxLaunchOnWarheadHidden(tsIdx, now);
    }
}

void OnDecapModStateChanged(bool on) {
    if (!on) {
        const bool hadTarget = g_detMs.load(std::memory_order_acquire) != 0;
        AcquireSRWLockExclusive(&g_titanLock);
        g_detMs.store(0, std::memory_order_release);
        g_detTarget.store(nullptr, std::memory_order_release);
        g_detDecapUsed.store(true, std::memory_order_release);
        g_detTooFar.store(true, std::memory_order_release);
        g_lastAnyLaunchMs.store(0, std::memory_order_release);
        g_detPos[0] = g_detPos[1] = g_detPos[2] = 0.0f;
        for (int i = 0; i < kMaxTitans; ++i) g_titans[i] = TitanEntry{};
        ReleaseSRWLockExclusive(&g_titanLock);

        AcquireSRWLockExclusive(&g_decapLock);
        for (size_t i = 0; i < kMaxDecapModels; ++i) {
            g_decapModels[i] = nullptr;
            g_decapTimes[i] = 0;
        }
        g_decapNextSlot = 0;
        g_decapCount.store(0, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_decapLock);

        AcquireSRWLockExclusive(&g_tsLock);
        g_tsVisibleMask = 0;
        g_tsLastHideMs = 0;
        g_tsBurstHideCount = 0;
        ReleaseSRWLockExclusive(&g_tsLock);

        g_decapConsumed.store(g_decapSeq.load(std::memory_order_acquire), std::memory_order_release);
        g_launchConsumed.store(g_launchSeq.load(std::memory_order_acquire), std::memory_order_release);

        Log("[DecapHook] mod OFF -> RPG target %s, decap/kill hooks passthrough",
            hadTarget ? "cleared" : "none");
    } else {
        Log("[DecapHook] mod ON");
    }
}

void __fastcall Hook_SetPartsModelGroupVisibility(
    void* modelHandle,
    void* scene,
    const uint32_t* partKtids,
    uint32_t count,
    uint8_t visible
) {
    if (!partKtids || count == 0 || !modelHandle || !ModEnabled()) {
        g_origSetPartsVis(modelHandle, scene, partKtids, count, visible);
        return;
    }
    const bool bazDrawn = (GetBazookaState() != BazookaState::Stowed);
    const bool detLive = DetonationWindowLive();
    const bool hasDecaps = (g_decapCount.load(std::memory_order_acquire) != 0);
    const bool rocketLive = FxHasLiveRocketOrRecentBlast();
    if (!bazDrawn && !detLive && !hasDecaps && !rocketLive) {
        g_origSetPartsVis(modelHandle, scene, partKtids, count, visible);
        return;
    }
    const uint32_t startGen = ModStateGeneration();
    const auto& cfg = GetConfig();

    ULONGLONG now = 0;
    auto getNow = [&]() -> ULONGLONG {
        if (now == 0) now = GetTickCount64();
        return now;
    };
    const bool checkTs = bazDrawn || FxLaunchHasPendingShot();
    bool triggerDecap = false;
    bool clearDecap = false;
    bool hasHeadShow = false;
    bool sawNape = false;
    const uint32_t scanCount = (count > 64u) ? 64u : count;

    for (uint32_t i = 0; i < scanCount; ++i) {
        const uint32_t k = partKtids[i];

        if (k == kKtidPNape00) {
            sawNape = true;
            if (visible != 0) clearDecap = true;
            else triggerDecap = true;
        } else if (k == kKtidPNape01 || k == kKtidPNape02) {
            sawNape = true;
            if (visible != 0) triggerDecap = true;
        } else if (visible != 0 && hasDecaps && IsHeadPartKtid(k)) {
            hasHeadShow = true;
        } else if (checkTs) {
            int tsIdx = FindTsWarheadIndex(k);
            if (tsIdx >= 0 && ModEnabled() && ModStateGeneration() == startGen) {
                TrackThunderSpearVisibility(tsIdx, visible != 0, getNow());
            }
        }
    }

    void* const actor = t_curActor;
    if (sawNape && actor && (bazDrawn || rocketLive) && ModEnabled() && ModStateGeneration() == startGen) {
        UpsertTitan(actor, modelHandle, getNow());
    }

    // 1. Pooled/respawning Titan with intact nape -> clear decapitated state
    if (clearDecap && !triggerDecap && hasDecaps) {
        ClearModelDecapitated(modelHandle);
    }

    // 2. If engine tries to re-show P_Head/P_Face/P_Hair on an already-decapitated Titan
    //    (e.g. data0[455] col 10/11), override visible=0 so head stays cleanly blown off!
    const bool modActive = ModEnabled() && ModStateGeneration() == startGen;
    const bool alreadyDecap = modActive && hasDecaps && cfg.forceHeadDecapitation && hasHeadShow && IsModelDecapitated(modelHandle);
    uint8_t effectiveVis = (alreadyDecap && count == 1) ? 0 : visible;

    // The vanilla spear stock/pose table can hide even a successfully spawned
    // launcher. M2600 sm[10]/[11] use P_R_Grip and P_R_TS. Keep the tube
    // visible and let the engine hide the round during recoil. Never change
    // bulk hides, other slots, NPCs, or the visibility telemetry above.
    constexpr uint32_t kRightGrip = 0x865BDC8Eu; // KTID("P_R_Grip")
    const bool grip = partKtids[0] == kRightGrip;
    if (modActive && count == 1 && (grip || partKtids[0] == kTsWarheadKtids[4]) &&
        (IsBazookaDrawn() || GetBazookaState() == BazookaState::Drawing) &&
        EquipEngineOwnsPart(modelHandle, partKtids, __builtin_return_address(0))) {
        if (grip || GetBazookaState() != BazookaState::Firing) effectiveVis = 1;
        static std::atomic<unsigned> seen{0};
        const unsigned bit = (grip ? 1u : 2u) << (visible ? 0 : 2);
        if (!(seen.fetch_or(bit, std::memory_order_relaxed) & bit)) {
            Log("[EquipEngine] local slot 0 %s model=%p visible=%u->%u",
                grip ? "P_R_Grip" : "P_R_TS", modelHandle, unsigned(visible), unsigned(effectiveVis));
        }
    }

    // 3. Call original engine visibility update (verified x64 calling convention: rcx=modelHandle, rdx=scene)
    g_origSetPartsVis(modelHandle, scene, partKtids, count, effectiveVis);

    if (!ModEnabled() || ModStateGeneration() != startGen) return;

    // 3b. If a multi-KTID call attempted to re-show a head part on a decapitated Titan, re-hide head parts cleanly
    if (alreadyDecap && count > 1) {
        g_origSetPartsVis(modelHandle, scene, kTitanHeadKtids, 4, 0);
    }

    // 4. Titan Nape broken/destroyed by an RPG blast -> INSTANT HEAD DECAPITATION!
    //    The nape-break visibility call is issued on the blast-hit frame (not the fire frame).
    // Gate: with the real detonation hook active, only the titan nearest to the blast of the last
    // rocket loses its head (one per rocket, within 1.5 s); otherwise the legacy launch window.
    // Round 8: ALWAYS requires a real detonation of OUR rocket (DecapRequiresRpgShot=0 and the old
    // launch-window fallback are ignored: both decapitated vanilla blade / Thunder Spear kills).
    bool gateOk = false;
    const char* why = "";
    const bool wantDecap = cfg.forceHeadDecapitation && triggerDecap && !IsModelDecapitated(modelHandle);
    if (wantDecap) {
        gateOk = RealDetonationGate(actor, getNow(), &why);
        if (gateOk) {
            bool expected = false;
            if (!g_detDecapUsed.compare_exchange_strong(expected, true)) {
                gateOk = false;
                why = "this rocket already took a head";
            }
        }
    }

    if (wantDecap && !gateOk) {
        const uint32_t n = g_decapGateSkips.fetch_add(1, std::memory_order_relaxed);
        if (n < 12) {
            Log("[DecapHook] Nape break on model=%p actor=%p -> head kept (%s)", modelHandle, actor, why);
        }
    } else if (wantDecap) {
        if (!ModEnabled() || ModStateGeneration() != startGen) return;
        const ULONGLONG decapNow = getNow();
        bool newlyDecap = MarkModelDecapitated(modelHandle, decapNow);
        // Hide P_Head (0x5526a88f) + P_Face + P_Hair_00 + P_Hair_01 in one engine call.
        // SetPartsModelGroupVisibility safely ignores any KTID not present on this model.
        g_origSetPartsVis(modelHandle, scene, kTitanHeadKtids, 4, 0);

        if (newlyDecap) {
            g_lastDecapMs.store(decapNow, std::memory_order_relaxed);
            g_decapSeq.fetch_add(1, std::memory_order_release);
            Log("[DecapHook] TITAN DECAPITATED! model=%p actor=%p -> hid P_Head(0x5526a88f) + P_Face + P_Hair",
                modelHandle, actor);
            // Kill event for Agent B's FX (head burst / kill-cam). Head position = blast point when the
            // real detonation hook chose this titan, else unknown.
            float headPos[3];
            bool havePos = false;
            if (g_detMs.load(std::memory_order_acquire) != 0 && actor &&
                actor == g_detTarget.load(std::memory_order_acquire)) {
                AcquireSRWLockShared(&g_titanLock);
                std::memcpy(headPos, g_detPos, 12);
                ReleaseSRWLockShared(&g_titanLock);
                havePos = true;
            }
            if (ModEnabled() && ModStateGeneration() == startGen) {
                FxEvents_EmitTitanKill(havePos ? headPos : nullptr, true);
            }
        }
    }
}

} // namespace

bool InstallDecapHook(HMODULE hExe) {
    // Real launch/detonation events (fx_bullet_hook.cpp) do not depend on the decap feature.
    InstallFxBulletHooks(hExe);
    if (!GetConfig().enableDecapHook) return true;

    uint8_t* target = ResolveHookTarget(
        hExe,
        kSetPartsVisRva,
        kSetPartsVisSig,
        sizeof(kSetPartsVisSig) / sizeof(kSetPartsVisSig[0]),
        "SetPartsModelGroupVisibility"
    );
    if (!target) return false;

    // Prologue is 16 exact linear bytes (zero RIP-relative instructions, zero branches).
    // Trampoline (30 bytes): 16 original bytes + 14-byte abs JMP to target+16.
    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    std::memcpy(tramp, target, 16);
    WriteAbsJmp64(tramp + 16, target + 16);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);

    g_origSetPartsVis = reinterpret_cast<SetPartsVisFn>(tramp);
    g_hookInstallMs = GetTickCount64();

    uint8_t patch[16];
    WriteAbsJmp64(patch, reinterpret_cast<const void*>(&Hook_SetPartsModelGroupVisibility));
    patch[14] = 0x90;
    patch[15] = 0x90;
    if (!PatchCodeBytes(target, patch, sizeof(patch))) {
        Log("[DecapHook] ERROR: VirtualProtect failed on SetPartsModelGroupVisibility!");
        return false;
    }

    Log("[DecapHook] Installed SetPartsModelGroupVisibility hook at %p (trampoline %p)", target, tramp);

    // RPG kill: nape-attack flag for the decap target (fails closed: no hook -> titan keeps living).
    if (GetConfig().rpgKillOnDecap) {
        if (uint8_t* pd = ResolveHookTarget(hExe, kPartDamageRva, kPartDamageSig,
                                            sizeof(kPartDamageSig) / sizeof(kPartDamageSig[0]), "TitanPartDamage")) {
            if (void* t = InstallStolenBytesDetour(pd, kPartDamageStolen, reinterpret_cast<const void*>(&Hook_PartDamage),
                                                   "TitanPartDamage")) {
                g_origPartDamage = reinterpret_cast<PartDamageFn>(t);
            }
        }
    }

    // Optional: actor context for nape calls (nearest-titan decap gate). Fails closed: without it
    // the gate still limits decaps to one per rocket.
    if (uint8_t* upd = ResolveHookTarget(hExe, kPartsVisUpdateRva, kPartsVisUpdateSig,
                                         sizeof(kPartsVisUpdateSig) / sizeof(kPartsVisUpdateSig[0]),
                                         "TitanPartsVisualUpdate")) {
        if (void* t = InstallStolenBytesDetour(upd, kPartsVisUpdateStolen,
                                               reinterpret_cast<const void*>(&Hook_PartsVisUpdate),
                                               "TitanPartsVisualUpdate")) {
            g_origPartsVisUpdate = reinterpret_cast<PartsVisUpdateFn>(t);
        }
    }
    static bool listenerAdded = false;
    if (!listenerAdded) {
        listenerAdded = true;
        AddModStateListener(&OnDecapModStateChanged);
    }
    return true;
}

bool DecapRayTitanDepth(const float* eye, const float* dir, float maxPerp, float minT, float maxT,
                        float* tOut, float* perpOut) {
    if (!ModEnabled() || !eye || !dir || !tOut) return false;
    constexpr float kTitanAxisLen = 2000.0f; // root .. ~20 m up its axis (covers 3..15 m class napes)
    const ULONGLONG now = GetTickCount64();
    bool found = false;
    float bestT = maxT, bestPerp = maxPerp;
    AcquireSRWLockShared(&g_titanLock);
    for (int i = 0; i < kMaxTitans; ++i) {
        const TitanEntry& e = g_titans[i];
        if (!e.actor || now < e.seenMs || now - e.seenMs > 1000) continue;
        float u[3] = {e.up[0], e.up[1], e.up[2]};
        float ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
        if (!(ul > 0.5f) || !std::isfinite(ul)) { u[0] = 0.0f; u[1] = 1.0f; u[2] = 0.0f; ul = 1.0f; }
        u[0] /= ul; u[1] /= ul; u[2] /= ul;
        // Closest approach ray E + t*D (|D| = 1) <-> segment A + s*U, s in [0, L]
        const float w0[3] = {eye[0] - e.pos[0], eye[1] - e.pos[1], eye[2] - e.pos[2]};
        const float b = dir[0] * u[0] + dir[1] * u[1] + dir[2] * u[2];
        const float d = dir[0] * w0[0] + dir[1] * w0[1] + dir[2] * w0[2];
        const float ee = u[0] * w0[0] + u[1] * w0[1] + u[2] * w0[2];
        const float den = 1.0f - b * b;
        float s = den > 1e-5f ? (ee - b * d) / den : ee;
        s = std::clamp(s, 0.0f, kTitanAxisLen);
        float t = s * b - d;
        if (t < minT || t > maxT) continue;
        const float p[3] = {eye[0] + dir[0] * t - (e.pos[0] + u[0] * s),
                            eye[1] + dir[1] * t - (e.pos[1] + u[1] * s),
                            eye[2] + dir[2] * t - (e.pos[2] + u[2] * s)};
        const float perp = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        if (perp <= maxPerp && (!found || t < bestT)) {
            found = true;
            bestT = t;
            bestPerp = perp;
        }
    }
    ReleaseSRWLockShared(&g_titanLock);
    if (found) {
        *tOut = bestT;
        if (perpOut) *perpOut = bestPerp;
    }
    return found;
}

bool DecapOnDetonation(const float* pos, ULONGLONG nowMs) {
    if (!ModEnabled() || !pos) return false;
    const uint32_t startGen = ModStateGeneration();
    void* best = nullptr;
    float bestH = 1e30f, bestAlong = 0.0f;
    int tracked = 0;
    bool tooFar = false;
    AcquireSRWLockExclusive(&g_titanLock);
    if (!ModEnabled() || ModStateGeneration() != startGen) {
        ReleaseSRWLockExclusive(&g_titanLock);
        return false;
    }
    std::memcpy(g_detPos, pos, 12);
    for (int i = 0; i < kMaxTitans; ++i) {
        const TitanEntry& e = g_titans[i];
        if (!e.actor || nowMs < e.seenMs || nowMs - e.seenMs > 1000) continue;
        ++tracked;
        float h = 0.0f, along = 0.0f;
        TitanAxisDistance(e, pos, h, along);
        if (h < bestH) { bestH = h; bestAlong = along; best = e.actor; }
    }
    tooFar = best && bestH > kDecapMaxHoriz;
    g_realDetEverSeen.store(true, std::memory_order_release);
    g_detTarget.store(best, std::memory_order_release);
    g_detDecapUsed.store(tooFar, std::memory_order_release); // too far: no head for this rocket
    g_detTooFar.store(tooFar, std::memory_order_release);
    g_detMs.store(nowMs ? nowMs : 1, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_titanLock);

    const bool hitTitan = best && bestH <= kHitTitanRadius && bestAlong > -300.0f;
    Log("[DecapHook] detonation at (%.1f, %.1f, %.1f): %d titan(s) tracked, nearest actor=%p horiz=%.1f "
        "height=%.1f -> decap target=%s, hitTitan=%d", pos[0], pos[1], pos[2], tracked, best,
        best ? bestH : -1.0f, best ? bestAlong : 0.0f,
        tooFar ? "none (nearest titan too far)" : (best ? "nearest titan only" : "first nape break"), hitTitan ? 1 : 0);
    return hitTitan;
}

bool ConsumeDecapEvent(ULONGLONG* outTickMs) {
    uint32_t seq = g_decapSeq.load(std::memory_order_acquire);
    uint32_t prev = g_decapConsumed.load(std::memory_order_relaxed);
    if (seq != prev) {
        g_decapConsumed.store(seq, std::memory_order_relaxed);
        if (!ModEnabled()) return false;
        if (outTickMs) *outTickMs = g_lastDecapMs.load(std::memory_order_relaxed);
        return true;
    }
    return false;
}

void NotifyRpgLaunch() {
    if (!ModEnabled()) return;
    const ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_titanLock);
    if (ModEnabled()) {
        g_lastAnyLaunchMs.store(now, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_titanLock);
}

// Legacy poll signal. Since round 8 nothing bumps g_launchSeq (the shared TS warhead model is not an RPG
// launch), so this always returns false; kept for the coordinator's call site.
bool ConsumeEngineLaunchEvent(ULONGLONG* outTickMs) {
    uint32_t seq = g_launchSeq.load(std::memory_order_acquire);
    uint32_t prev = g_launchConsumed.load(std::memory_order_relaxed);
    if (seq != prev) {
        g_launchConsumed.store(seq, std::memory_order_relaxed);
        if (!ModEnabled()) return false;
        if (outTickMs) *outTickMs = g_lastLaunchMs.load(std::memory_order_relaxed);
        return true;
    }
    return false;
}

} // namespace rpg7
