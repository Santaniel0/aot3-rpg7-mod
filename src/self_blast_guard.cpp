#include "self_blast_guard.h"
#include "equip_hook.h"  // GetLastKnownPlayerActor
#include "fx_bullet_hook.h"  // FxOwnRocketBlastLive
#include "hook_util.h"
#include "mod_state.h"

#include <atomic>
#include <cstdint>
#include <cstring>

namespace rpg7 {

namespace {

// ---------------------------------------------------------------------------------------------
// Self-blast guard (offline RE, AOT3.exe image base 0x140000000; details: research_self_blast.md).
//
// Per-actor hit processing (game thread, once per actor per frame):
//   0x14299A150(actor, scene)                       builds ctx {+0 dt, +8 actor, ..., +0x60 scene}
//     -> 0x142A76A90(comp = [actor+0x2E0], ctx)     hit-receiver update
//          pushes the deferred slots comp+0x670 / comp+0x760 into the queue, sorts it (0x142A7A0C0),
//          -> 0x142A79510(queue = comp+0x20, -, [ctx+8] = actor)   <-- HOOKED (only caller 0x142A77089)
//          then the apply loop 0x142A77150..0x142A7753F over every entry:
//             attacker = entry+0x30 if [attacker+0x54C] == entry+0x28, else NULL -> entry skipped
//             (0x142A771A9..0x142A771F4 -> 0x142A78A13). Damage / reaction / hit FX all come later
//             in that same iteration (titans: 0x142A729F0 at 0x142A78127).
//   The queue is cleared afterwards by 0x142A78C90 -> 0x14010BAF0, so a neutralised entry never lingers.
//
// Queue (comp+0x20): s32 count, s32 spinlock (0/1, lock cmpxchg), entries at +0x10, 20 x 0x50 bytes.
// Entry: +0x26 u8 "use scene attacker" ([scene+0x3E50]+0x98), +0x27 u8, +0x28 u32 attacker uid,
//        +0x30 attacker object (bullet), +0x38 12-byte collision handle.
// Attacker (bullet): +0x400 def (u32 key at +0), +0x408 runtime AttackData, +0x434 owner handle (shooter,
//        resolver 0x1429B7A90/0x1429B7B10), +0x43C second owner handle (resolver 0x1429B7A10),
//        +0x54C own uid. Handles are u64 {uid, index}; an actor's own handle is *(u64*)[actor+0x10]
//        (written that way by the bullet init 0x1429ADF10 and the action spawner 0x142A9EAB6).
// BulletSub children inherit both owner handles from the parent rocket (0x1429B44F6/0x1429B4501 ->
//        0x1429ADF10), so the TS blast containers spawned by our rocket are owned by the player.
//
// Rule (local player only, ModEnabled()): an entry whose attacker is a bullet of the RPG/TS chain
// (key list below) or carries the TS-blast AttackData flag (runtime +0x90 bit 0x4000), AND whose owner
// handle (+0x434 or +0x43C) is the player's own handle, gets its attacker uid zeroed under the queue
// lock. The engine then treats the attacker as gone and skips the entry: no damage, no knockback, no
// reaction. Every other entry, every other actor and every titan keeps the vanilla path.
// ---------------------------------------------------------------------------------------------

using HitQueuePrepassFn = void(__fastcall*)(uint8_t* queue, void* rdx, uint8_t* actor, void* r9);
void* volatile g_origPrepass = nullptr;

constexpr uintptr_t kHitQueuePrepassRva = 0x2A79510;
constexpr int kHitQueuePrepassSig[] = {
    0x4C, 0x89, 0x44, 0x24, 0x18,        // mov [rsp+18h], r8
    0x53, 0x56, 0x57, 0x41, 0x54,        // push rbx / rsi / rdi / r12
    0x48, 0x83, 0xEC, 0x68,              // sub rsp, 68h
    0x4D, 0x8B, 0xD0,                    // mov r10, r8
    0x4C, 0x8B, 0xE1,                    // mov r12, rcx
    0xBF, 0x01, 0x00, 0x00, 0x00,        // mov edi, 1
    0x33, 0xC0,                          // xor eax, eax
    0xF0, 0x0F, 0xB1, 0x79, 0x04,        // lock cmpxchg [rcx+4], edi   (queue spinlock)
    0x74, 0x2F, 0x8B, 0xDF               // je +2Fh ; mov ebx, edi
};
constexpr size_t kHitQueuePrepassStolen = 14;  // mov [rsp+18h],r8 + 4 pushes + sub rsp: no RIP-relative

// Actor / hit-receiver component / queue layout.
constexpr size_t kActorHandleRec = 0x10;   // ptr -> record, first u64 = own handle {uid, index}
constexpr size_t kActorHitComp   = 0x2E0;  // hit-receiver component
constexpr size_t kCompQueue      = 0x20;
constexpr size_t kQueueCount     = 0x00;   // s32
constexpr size_t kQueueLock      = 0x04;   // s32 spinlock
constexpr size_t kQueueEntries   = 0x10;
constexpr size_t kEntryStride    = 0x50;
constexpr int    kQueueCapacity  = 20;     // 0x142A7A03D: cmp ecx, 14h
constexpr size_t kQueueBytes     = kQueueEntries + kQueueCapacity * kEntryStride;  // 0x650

constexpr size_t kEntrySceneAttacker = 0x26;  // u8
constexpr size_t kEntryAttackerUid   = 0x28;  // u32
constexpr size_t kEntryAttackerObj   = 0x30;  // ptr

constexpr size_t kAtkDef        = 0x400;
constexpr size_t kAtkAttackData = 0x408;
constexpr size_t kAtkOwner      = 0x434;
constexpr size_t kAtkOwner2     = 0x43C;
constexpr size_t kAtkUid        = 0x54C;
constexpr size_t kAtkSpan       = kAtkUid + 4 - kAtkDef;

constexpr size_t   kAdFlags90    = 0x90;       // runtime AttackData qword (raw +0x80)
constexpr uint64_t kTsBlastFlag  = 0x4000ull;  // set only on the 6 TS blast AttackData

// Bullet keys of the four parent rockets and every BulletSub descendant (d3[78] closure, offline;
// same list as decap_hook.cpp kRpgChainBullets).
constexpr uint32_t kRpgChainBullets[] = {
    0x000005F0u, 0x02D6DB2Cu, 0x032B8092u, 0x1394E115u, 0x35D7BB9Du, 0x3E957EFDu, 0x4CCEAA93u, 0x531990D4u,
    0x6A596434u, 0x6A7B5420u, 0x72140AA3u, 0x72323EE6u, 0x73424109u, 0x8921E291u, 0xA015836Eu, 0xA13BAB51u,
    0xB0F2EEEEu, 0xBEEE4148u, 0xC1763FBBu, 0xCB948735u, 0xD428911Eu, 0xE0EC2632u, 0xE3C824D2u, 0xE8F2E9BCu,
    0xEB6F9DBEu
};

std::atomic<uint32_t>  g_skipTotal{0};
std::atomic<uint32_t>  g_keptTotal{0};
std::atomic<uint32_t>  g_lockBusy{0};
std::atomic<ULONGLONG> g_lastSkipLogMs{0};
std::atomic<ULONGLONG> g_lastKeptLogMs{0};
std::atomic<uint32_t>  g_keptLogs{0};

bool SbgMemOk(const void* p, size_t len, bool write) {
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const DWORD rw = PAGE_READWRITE | PAGE_EXECUTE_READWRITE;
    const DWORD ro = rw | PAGE_READONLY | PAGE_EXECUTE_READ | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & (write ? rw : ro))) return false;
    return reinterpret_cast<uintptr_t>(p) + len <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

bool IsRpgChainKey(uint32_t key) {
    for (uint32_t k : kRpgChainBullets) {
        if (k == key) return true;
    }
    return false;
}

// Same protocol as the engine (0x142A79529 / 0x142A79A54): 0 -> 1 to take, 1 -> 0 to release.
// Bounded: if the queue stays busy, the guard skips this frame (vanilla behaviour).
bool TryLockQueue(volatile LONG* lock) {
    for (int spin = 0; spin < 4096; ++spin) {
        if (InterlockedCompareExchange(lock, 1, 0) == 0) return true;
        if ((spin & 63) == 63) {
            SwitchToThread();
        } else {
            YieldProcessor();
        }
    }
    return false;
}

bool RateGate(std::atomic<ULONGLONG>& last, ULONGLONG now, ULONGLONG periodMs) {
    ULONGLONG prev = last.load(std::memory_order_relaxed);
    if (prev != 0 && now - prev < periodMs) return false;
    return last.compare_exchange_strong(prev, now, std::memory_order_relaxed);
}

void GuardPlayerQueue(uint8_t* queue, uint8_t* actor) {
    // The queue must be this actor's own hit queue ([actor+0x2E0]+0x20), otherwise do nothing.
    uint8_t* comp = nullptr;
    if (!SbgMemOk(actor + kActorHitComp, 8, false)) return;
    std::memcpy(&comp, actor + kActorHitComp, 8);
    if (!comp || comp + kCompQueue != queue || !SbgMemOk(queue, kQueueBytes, true)) return;

    // Cheap unlocked peek (benign race; re-read under the lock): nothing queued -> nothing to do.
    auto* count = reinterpret_cast<volatile LONG*>(queue + kQueueCount);
    if (*count <= 0) return;

    uint8_t* rec = nullptr;
    uint64_t self = 0;
    if (!SbgMemOk(actor + kActorHandleRec, 8, false)) return;
    std::memcpy(&rec, actor + kActorHandleRec, 8);
    if (!rec || !SbgMemOk(rec, 8, false)) return;
    std::memcpy(&self, rec, 8);
    if (static_cast<uint32_t>(self) == 0) return;

    auto* lock = reinterpret_cast<volatile LONG*>(queue + kQueueLock);
    if (!TryLockQueue(lock)) {
        g_lockBusy.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    int n = static_cast<int>(*count);
    if (n > kQueueCapacity) n = kQueueCapacity;
    uint32_t skipped = 0, lastKey = 0;
    uint64_t lastFlags = 0;
    uint32_t keptKey = 0;
    uint64_t keptOwner = 0, keptOwner2 = 0;
    bool kept = false;
    for (int i = 0; i < n; ++i) {
        uint8_t* e = queue + kQueueEntries + static_cast<size_t>(i) * kEntryStride;
        if (e[kEntrySceneAttacker] != 0) continue;  // engine substitutes the scene attacker: not a bullet of ours
        uint32_t uid = 0;
        uint8_t* atk = nullptr;
        std::memcpy(&uid, e + kEntryAttackerUid, 4);
        std::memcpy(&atk, e + kEntryAttackerObj, 8);
        if (uid == 0 || !atk || !SbgMemOk(atk + kAtkDef, kAtkSpan, false)) continue;
        uint32_t atkUid = 0;
        std::memcpy(&atkUid, atk + kAtkUid, 4);
        if (atkUid != uid) continue;  // stale: the engine skips it anyway

        uint8_t* def = nullptr;
        uint8_t* ad = nullptr;
        uint32_t key = 0;
        uint64_t adFlags = 0;
        std::memcpy(&def, atk + kAtkDef, 8);
        std::memcpy(&ad, atk + kAtkAttackData, 8);
        if (def && SbgMemOk(def, 4, false)) std::memcpy(&key, def, 4);
        if (ad && SbgMemOk(ad + kAdFlags90, 8, false)) std::memcpy(&adFlags, ad + kAdFlags90, 8);
        if (!IsRpgChainKey(key) && (adFlags & kTsBlastFlag) == 0) continue;  // not an RPG/TS blast

        uint64_t owner = 0, owner2 = 0;
        std::memcpy(&owner, atk + kAtkOwner, 8);
        std::memcpy(&owner2, atk + kAtkOwner2, 8);
        if (owner != self && owner2 != self) {
            // Someone else's Thunder Spear: keep the vanilla hit (diagnostic only).
            kept = true;
            keptKey = key;
            keptOwner = owner;
            keptOwner2 = owner2;
            continue;
        }

        const uint32_t zero = 0;
        std::memcpy(e + kEntryAttackerUid, &zero, 4);  // -> attacker "gone" -> entry skipped by the engine
        ++skipped;
        lastKey = key;
        lastFlags = adFlags;
    }
    InterlockedCompareExchange(lock, 0, 1);

    const ULONGLONG now = GetTickCount64();
    if (skipped != 0) {
        const uint32_t total = g_skipTotal.fetch_add(skipped, std::memory_order_relaxed) + skipped;
        if (RateGate(g_lastSkipLogMs, now, 1000)) {
            Log("[SelfBlast] skipped own RPG blast hit on player (%u this frame, %u total; bullet 0x%08X, "
                "AttackData+0x90=0x%llX, lock busy %u)",
                skipped, total, lastKey, static_cast<unsigned long long>(lastFlags),
                g_lockBusy.load(std::memory_order_relaxed));
        }
    }
    if (kept) {
        const uint32_t total = g_keptTotal.fetch_add(1, std::memory_order_relaxed) + 1;
        if (g_keptLogs.load(std::memory_order_relaxed) < 16 && RateGate(g_lastKeptLogMs, now, 1000)) {
            g_keptLogs.fetch_add(1, std::memory_order_relaxed);
            Log("[SelfBlast] kept RPG/TS hit on player: bullet 0x%08X owner 0x%016llX/0x%016llX != player 0x%016llX "
                "(%u total)",
                keptKey, static_cast<unsigned long long>(keptOwner), static_cast<unsigned long long>(keptOwner2),
                static_cast<unsigned long long>(self), total);
        }
    }
}

void __fastcall Hook_HitQueuePrepass(uint8_t* queue, void* rdx, uint8_t* actor, void* r9) {
    // Round 8: the RPG reuses the Thunder Spear bullets, so "own TS-chain blast" alone would also make the
    // player immune to their own VANILLA Thunder Spears. The guard now runs only while one of OUR rockets
    // (LaunchRpgRocket -> tracked by fx_bullet_hook) is in flight or detonated < 3 s ago. NPC-owned
    // blasts are never touched (owner check below), with or without a rocket of ours.
    if (actor && queue && actor == static_cast<uint8_t*>(GetLastKnownPlayerActor()) &&
        ModEnabled() && FxHasLiveRocketOrRecentBlast() && FxOwnRocketBlastLive(GetTickCount64())) {
        GuardPlayerQueue(queue, actor);
    }
    reinterpret_cast<HitQueuePrepassFn>(g_origPrepass)(queue, rdx, actor, r9);
}

} // namespace

bool InstallSelfBlastGuard(HMODULE hExe) {
    static bool installed = false;
    if (installed) return true;
    uint8_t* target = ResolveHookTarget(hExe, kHitQueuePrepassRva, kHitQueuePrepassSig,
                                        sizeof(kHitQueuePrepassSig) / sizeof(kHitQueuePrepassSig[0]),
                                        "HitQueuePrepass");
    if (!target) {
        Log("[SelfBlast] hit-queue pre-pass not found; self-blast guard disabled (vanilla self-knockdown)");
        return false;
    }
    if (!InstallStolenBytesDetourPublished(target, kHitQueuePrepassStolen,
                                           reinterpret_cast<const void*>(&Hook_HitQueuePrepass),
                                           &g_origPrepass, "HitQueuePrepass")) {
        Log("[SelfBlast] detour failed; self-blast guard disabled (vanilla self-knockdown)");
        return false;
    }
    installed = true;
    Log("[SelfBlast] guard active at %p (RVA 0x%llX): player ignores own RPG/TS blast hits", target,
        static_cast<unsigned long long>(target - reinterpret_cast<uint8_t*>(hExe)));
    return true;
}

} // namespace rpg7
