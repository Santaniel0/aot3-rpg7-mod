#include "unlock_hook.h"
#include "equip_engine.h"
#include "equip_hook.h"
#include "frame_tick_hook.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"

#include <atomic>
#include <cstdint>
#include <cstring>

namespace rpg7 {

namespace {

// Verified AOT3.exe engine feature/item constants & struct offsets:
//   - Feature ID 0x3E (62) = Thunder Spears / RPG-7V «АРГУМЕНТ-01»
//   - Item ID 5            = BattleItemDef[5] ("The Thunder Spears")
//   - g_BattleManager + 0x7C2C0  (uint64_t): transient in-battle feature force-disable bits
//   - g_BattleManager + 0x7C2D0  (uint64_t): transient in-battle feature force-enable bits
//   - g_BattleManager + 0x18C960 (uint64_t): transient in-battle flags (bit 50 = infinite TS)
//   - g_DataManager   + 0x32976  (uint8_t):  transient battle TS disable flag #1
//   - g_DataManager   + 0x32977  (uint8_t):  transient battle TS disable flag #2
//   - g_DataManager   + 0x3B5FA  (uint16_t): live battle Item 5 stock (inv +0x39770 +0x1E80 +5*2)
// Note: Persistent save-file bitfields (g_DataManager +0x947B8, +0x947A8, +0x3BA30) are NEVER written!
constexpr uint8_t  kFeatureThunderSpear   = 0x3E;
constexpr uint8_t  kItemThunderSpear      = 5;
constexpr uint16_t kDefaultRpg7Stock      = 8;
constexpr uint64_t kBitFeature62          = (1ULL << 62);
constexpr uint64_t kBitInfiniteTs         = (1ULL << 50);

constexpr size_t kOffBmForceDisable       = 0x7C2C0;
constexpr size_t kOffBmForceEnable        = 0x7C2D0;
constexpr size_t kOffBmBattleFlags        = 0x18C960;

constexpr size_t kOffDmTsDisable1         = 0x32976;
constexpr size_t kOffDmTsDisable2         = 0x32977;
constexpr size_t kOffDmItem5Stock         = 0x3B5FA;

using CheckFeatureUnlockedFn   = uint8_t(__fastcall*)(uint8_t featureId);
using IsItemUnlockedFn         = uint8_t(__fastcall*)(uint8_t itemId);
using CanFireThunderSpearFn    = uint8_t(__fastcall*)(void* actor);
using ConsumePlayerItemStockFn = void(__fastcall*)(uint8_t itemId, int16_t amount);
using SetForceDisableBitFn     = void(__fastcall*)(uint8_t featureId);

CheckFeatureUnlockedFn   g_origCheckFeatureUnlocked   = nullptr;
IsItemUnlockedFn         g_origIsItemUnlocked         = nullptr;
CanFireThunderSpearFn    g_origCanFireThunderSpear    = nullptr;
ConsumePlayerItemStockFn g_origConsumePlayerItemStock = nullptr;
SetForceDisableBitFn     g_origSetForceDisableBit     = nullptr;

// Resolved dynamically from verified RIP-relative instruction operands inside AOT3.exe:
//   - g_ppBattleManager -> 0x143F675A0 (extracted from CheckFeatureUnlocked+0x04 / ConsumePlayerItemStock+0x0A)
//   - g_ppDataManager   -> 0x143F675D8 (extracted from IsItemUnlocked+0x14)
void** g_ppBattleManager = nullptr;
void** g_ppDataManager   = nullptr;

// Track current battle instance (accessed strictly on the main game thread inside CanFireThunderSpear)
void* g_lastBattleMgr = nullptr;
void* g_lastUnlockedBattleMgr = nullptr;
std::atomic<bool>     g_battleActive{false};
std::atomic<uint32_t> g_battleGen{0};
std::atomic<bool>     g_unlockListenerAdded{false};

void OnUnlockModStateChanged(bool on) {
    if (on) {
        Log("[UnlockHook] mod ON (UnlockVanillaThunderSpears=%d)",
            GetConfig().unlockVanillaThunderSpears ? 1 : 0);
    } else {
        Log("[UnlockHook] mod OFF -> stopped forcing unlock/ammo");
    }
}

// Lock-free engine fire telemetry consumed by dinput8_proxy.cpp worker thread
std::atomic<uint32_t>  g_unlockFireSeq{0};
std::atomic<ULONGLONG> g_unlockFireTickMs{0};
uint32_t               g_lastConsumedUnlockFireSeq = 0;

// ============================================================================
// Verified AOT3.exe RVAs and 100%-unique .text AOB signatures (1 match / 55 MB)
// ============================================================================

// 1. CheckFeatureUnlocked (RVA 0x32EF3A0):
//    +0x00 (4B): 48 83 EC 28          sub rsp, 0x28
//    +0x04 (7B): 4C 8B 15 [disp32]    mov r10, [rip+disp32]  (g_BattleManager)
//    +0x0B (4B): 44 0F B6 C1          movzx r8d, cl
//    +0x0F (3B): 41 8B D0             mov edx, r8d
//    +0x12 (3B): 4D 85 D2             test r10, r10          (clean continuation at +18)
constexpr uintptr_t kCheckFeatureRva = 0x32EF3A0;
constexpr int kCheckFeatureSig[] = {
    0x48, 0x83, 0xEC, 0x28,
    0x4C, 0x8B, 0x15, -1, -1, -1, -1,
    0x44, 0x0F, 0xB6, 0xC1,
    0x41, 0x8B, 0xD0,
    0x4D, 0x85, 0xD2,
    0x75, 0x14,
    0x8B, 0xCA
};

// 2. IsItemUnlocked (RVA 0x33A33F0):
//    +0x00 (2B): 40 53                push rbx
//    +0x02 (4B): 48 83 EC 20          sub rsp, 0x20
//    +0x06 (3B): 0F B6 D9             movzx ebx, cl
//    +0x09 (3B): 80 FB 31             cmp bl, 0x31
//    +0x0C (2B): 77 73                ja +0x73 (return 0)
//    +0x0E (6B): 8B 15 [disp32]       mov edx, [rip+disp32]  (BattleItemDef slot)
//    +0x14 (7B): 48 8B 05 [disp32]    mov rax, [rip+disp32]  (g_DataManager)
constexpr uintptr_t kIsItemUnlockedRva = 0x33A33F0;
constexpr int kIsItemUnlockedSig[] = {
    0x40, 0x53,
    0x48, 0x83, 0xEC, 0x20,
    0x0F, 0xB6, 0xD9,
    0x80, 0xFB, 0x31,
    0x77, 0x73,
    0x8B, 0x15, -1, -1, -1, -1,
    0x48, 0x8B, 0x05, -1, -1, -1, -1
};

// 3. CanFireThunderSpear (RVA 0x33D7450):
//    +0x00 (5B): 48 89 5C 24 08       mov [rsp+0x08], rbx
//    +0x05 (5B): 48 89 74 24 10       mov [rsp+0x10], rsi
//    +0x0A (1B): 57                   push rdi
//    +0x0B (4B): 48 83 EC 30          sub rsp, 0x30
//    +0x0F (3B): 48 8B D9             mov rbx, rcx
//    +0x12 (3B): 48 85 C9             test rcx, rcx          (clean continuation at +18, 0 RIP-rel)
constexpr uintptr_t kCanFireTsRva = 0x33D7450;
constexpr int kCanFireTsSig[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08,
    0x48, 0x89, 0x74, 0x24, 0x10,
    0x57,
    0x48, 0x83, 0xEC, 0x30,
    0x48, 0x8B, 0xD9,
    0x48, 0x85, 0xC9,
    0x0F, 0x84, 0x10, 0x02, 0x00, 0x00,
    0xE8, -1, -1, -1, -1
};

// 4. ConsumePlayerItemStock (RVA 0x33D9B30):
//    +0x00 (5B): 48 89 5C 24 10       mov [rsp+0x10], rbx
//    +0x05 (1B): 56                   push rsi
//    +0x06 (4B): 48 83 EC 20          sub rsp, 0x20
//    +0x0A (7B): 48 8B 05 [disp32]    mov rax, [rip+disp32]  (g_BattleManager)
//    +0x11 (3B): 0F BF F2             movsx esi, dx          (clean continuation at +17)
constexpr uintptr_t kConsumeItemStockRva = 0x33D9B30;
constexpr int kConsumeItemStockSig[] = {
    0x48, 0x89, 0x5C, 0x24, 0x10,
    0x56,
    0x48, 0x83, 0xEC, 0x20,
    0x48, 0x8B, 0x05, -1, -1, -1, -1,
    0x0F, 0xBF, 0xF2,
    0x0F, 0xB6, 0xD9,
    0x48, 0x85, 0xC0,
    0x74, 0x18
};

// 5. BattleMgr_SetForceDisableBit (RVA 0x337BCB0):
//    +0x00 (4B): 48 83 EC 28          sub rsp, 0x28
//    +0x04 (7B): 4C 8B 0D [disp32]    mov r9, [rip+disp32]   (g_BattleManager)
//    +0x0B (3B): 4D 85 C9             test r9, r9
//    +0x0E (2B): 74 2B                je +0x2B (ret)
//    +0x10 (3B): 0F B6 C9             movzx ecx, cl          (clean continuation at +16)
//    Full 48-byte signature includes `+0x28: or [r9+r8*8+0x7c2c0], rdx` to distinguish
//    uniquely from twin function BattleMgr_SetForceEnableBit (0x14337B070).
constexpr uintptr_t kSetForceDisableRva = 0x337BCB0;
constexpr int kSetForceDisableSig[] = {
    0x48, 0x83, 0xEC, 0x28,
    0x4C, 0x8B, 0x0D, -1, -1, -1, -1,
    0x4D, 0x85, 0xC9,
    0x74, 0x2B,
    0x0F, 0xB6, 0xC9,
    0x48, 0x83, 0xF9, 0x55,
    0x73, 0x27,
    0x44, 0x8B, 0xC1,
    0xBA, 0x01, 0x00, 0x00, 0x00,
    0x48, 0xD3, 0xE2,
    0x49, 0xC1, 0xE8, 0x06,
    0x4B, 0x09, 0x94, 0xC1, 0xC0, 0xC2, 0x07, 0x00
};

inline void* ReadGlobalPtr(void** pp) {
    return pp ? *pp : nullptr;
}

// Synchronizes transient in-battle RAM flags ONLY (strictly called on main game thread).
// Never mutates save-file persistent bitfields (+0x947B8, +0x947A8, +0x3BA30).
void SyncTransientBattleUnlockState() {
    auto* bm = reinterpret_cast<uint8_t*>(ReadGlobalPtr(g_ppBattleManager));
    if (!bm) {
        if (g_lastBattleMgr != nullptr || g_lastUnlockedBattleMgr != nullptr ||
            g_battleActive.load(std::memory_order_relaxed)) {
            g_lastBattleMgr = nullptr;
            g_lastUnlockedBattleMgr = nullptr;
            g_battleActive.store(false, std::memory_order_relaxed);
        }
        return;
    }

    if (!g_battleActive.load(std::memory_order_relaxed)) {
        g_battleActive.store(true, std::memory_order_relaxed);
    }
    if (bm != g_lastBattleMgr) {
        g_lastBattleMgr = bm;
        g_battleGen.fetch_add(1, std::memory_order_release);
    }

    if (!ModEnabled()) return;
    const auto& cfg = GetConfig();
    if (!cfg.unlockVanillaThunderSpears || !cfg.alwaysUnlockRpg7) return;

    auto* dm = reinterpret_cast<uint8_t*>(ReadGlobalPtr(g_ppDataManager));

    const bool newUnlockBattle = (bm != g_lastUnlockedBattleMgr);
    if (newUnlockBattle) {
        g_lastUnlockedBattleMgr = bm;
        Log("[UnlockHook] Battle active (g_BattleManager=%p, g_DataManager=%p): forcing RPG-7V Season 1 unlock (InfiniteRpgAmmo=%d)",
            static_cast<void*>(bm), static_cast<void*>(dm), cfg.infiniteRpgAmmo ? 1 : 0);
    }

    // 1. Force-enable feature 62 (0x3E) in transient g_BattleManager overrides ->
    //    satisfies CheckFeatureUnlocked(0x3E) AND all 9 inlined HUD/Shortcut/Input checks!
    auto* pForceDisable = reinterpret_cast<uint64_t*>(bm + kOffBmForceDisable);
    auto* pForceEnable  = reinterpret_cast<uint64_t*>(bm + kOffBmForceEnable);
    *pForceDisable &= ~kBitFeature62;
    *pForceEnable  |=  kBitFeature62;

    // 2. Official engine Infinite Thunder Spears flag (g_BattleManager + 0x18C960 bit 50)
    auto* pBattleFlags = reinterpret_cast<uint64_t*>(bm + kOffBmBattleFlags);
    if (cfg.infiniteRpgAmmo) {
        *pBattleFlags |= kBitInfiniteTs;
    } else {
        *pBattleFlags &= ~kBitInfiniteTs;
    }

    // 3. Clear transient per-battle TS disable bytes and maintain live Item 5 rocket stock
    if (dm) {
        *(dm + kOffDmTsDisable1) = 0;
        *(dm + kOffDmTsDisable2) = 0;

        auto* pStock5 = reinterpret_cast<uint16_t*>(dm + kOffDmItem5Stock);
        if (cfg.infiniteRpgAmmo) {
            if (*pStock5 < kDefaultRpg7Stock) {
                *pStock5 = kDefaultRpg7Stock;
            }
        } else if (newUnlockBattle && *pStock5 < kDefaultRpg7Stock) {
            *pStock5 = kDefaultRpg7Stock;
        }
    }
}

uint8_t __fastcall Hook_CheckFeatureUnlocked(uint8_t featureId) {
    if (featureId == kFeatureThunderSpear && ModEnabled()) {
        const auto& cfg = GetConfig();
        if (cfg.unlockVanillaThunderSpears && cfg.alwaysUnlockRpg7 &&
            ReadGlobalPtr(g_ppBattleManager) != nullptr) {
            // Strictly in-battle so camp/story save progression stays 100% clean
            return 1;
        }
    }
    return g_origCheckFeatureUnlocked(featureId);
}

uint8_t __fastcall Hook_IsItemUnlocked(uint8_t itemId) {
    if (itemId == kItemThunderSpear && ModEnabled()) {
        const auto& cfg = GetConfig();
        if (cfg.unlockVanillaThunderSpears && cfg.alwaysUnlockRpg7) {
            // All 3 callers of IsItemUnlocked are battle-start stock initializers
            return 1;
        }
    }
    return g_origIsItemUnlocked(itemId);
}

uint8_t __fastcall Hook_CanFireThunderSpear(void* actor) {
    SyncTransientBattleUnlockState();
    // Only the two per-frame HUD call sites (0x142BD8891 / 0x142C22901) are guaranteed to pass the
    // local player; script/AI callers (e.g. TryFireThunderSpear from NPC logic) must not drive the
    // player's RPG state. Falls back to "any caller" if those sites could not be verified.
    // [Round 8b] These sites only run while the Thunder-Spear HUD widget exists; the TS-independent
    // frame tick (frame_tick_hook.cpp) owns the tick whenever it is live, this path is the fallback.
    if (IsPlayerHudTickCaller(__builtin_return_address(0), true) && !FrameTickOwnsEquipTick(actor)) {
        NoteEquipTickSource("ts-hud(CanFireThunderSpear)", actor);
        OnEquipMainThreadTick(actor);
    }
    return g_origCanFireThunderSpear(actor);
}

void __fastcall Hook_ConsumePlayerItemStock(uint8_t itemId, int16_t amount) {
    if (itemId == kItemThunderSpear && amount > 0 && ModEnabled()) {
        const auto& cfg = GetConfig();
        if (cfg.unlockVanillaThunderSpears) {
            // Record exact in-engine RPG-7V launch event (works even with InfiniteRpgAmmo=1!)
            g_unlockFireTickMs.store(GetTickCount64(), std::memory_order_relaxed);
            g_unlockFireSeq.fetch_add(1, std::memory_order_release);

            if (cfg.alwaysUnlockRpg7 && cfg.infiniteRpgAmmo) {
                // Keep stock full without touching anything else
                return;
            }
        }
    }
    g_origConsumePlayerItemStock(itemId, amount);
}

void __fastcall Hook_BattleMgr_SetForceDisableBit(uint8_t featureId) {
    if (featureId == kFeatureThunderSpear && ModEnabled()) {
        const auto& cfg = GetConfig();
        if (cfg.unlockVanillaThunderSpears && cfg.alwaysUnlockRpg7) {
            // Block Season 1 story/tutorial scripts from disabling RPG-7V mid-battle
            return;
        }
    }
    g_origSetForceDisableBit(featureId);
}

// Helper: emit `movabs reg, imm64; mov reg, [reg]` (13 bytes, zero flags touched)
// Supports rax (rexB=0x48, op=0xB8, modrm=0x00), r9 (rexB=0x49, op=0xB9, modrm=0x09),
// r10 (rexB=0x49, op=0xBA, modrm=0x12).
size_t EmitLoadGlobalPtr64(uint8_t* dst, uint8_t rexMovAbs, uint8_t opMovAbs,
                           uint8_t rexDeref, uint8_t modrmDeref, uint64_t globalAddr) {
    dst[0] = rexMovAbs;
    dst[1] = opMovAbs;
    std::memcpy(dst + 2, &globalAddr, 8);
    dst[10] = rexDeref;
    dst[11] = 0x8B;
    dst[12] = modrmDeref;
    return 13;
}

bool InstallCheckFeatureHook(HMODULE hExe) {
    uint8_t* target = ResolveHookTarget(
        hExe, kCheckFeatureRva, kCheckFeatureSig,
        sizeof(kCheckFeatureSig) / sizeof(kCheckFeatureSig[0]),
        "CheckFeatureUnlocked"
    );
    if (!target) return false;

    // Extract g_BattleManager** from `+0x04: 4C 8B 15 [disp32]` (next RIP = target + 11)
    int32_t disp32 = 0;
    std::memcpy(&disp32, target + 7, 4);
    const uint64_t bmGlobalAddr = reinterpret_cast<uintptr_t>(target + 11) + static_cast<int64_t>(disp32);
    g_ppBattleManager = reinterpret_cast<void**>(bmGlobalAddr);

    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    // Relocate 18-byte prologue (0..17):
    //   0..3:   48 83 EC 28                 sub rsp, 0x28
    //   4..16:  movabs r10, bmGlobalAddr; mov r10, [r10]  (replaces RIP-rel mov r10, [rip+disp32])
    //   17..23: 44 0F B6 C1 41 8B D0        movzx r8d, cl; mov edx, r8d
    //   24..37: FF 25 00 00 00 00 <target+18>
    size_t pos = 0;
    std::memcpy(tramp + pos, target, 4); pos += 4;
    pos += EmitLoadGlobalPtr64(tramp + pos, 0x49, 0xBA, 0x4D, 0x12, bmGlobalAddr);
    std::memcpy(tramp + pos, target + 11, 7); pos += 7;
    WriteAbsJmp64(tramp + pos, target + 18);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    g_origCheckFeatureUnlocked = reinterpret_cast<CheckFeatureUnlockedFn>(tramp);

    uint8_t patch[18];
    WriteAbsJmp64(patch, reinterpret_cast<const void*>(&Hook_CheckFeatureUnlocked));
    patch[14] = 0x90; patch[15] = 0x90; patch[16] = 0x90; patch[17] = 0x90;
    if (!PatchCodeBytes(target, patch, sizeof(patch))) return false;

    Log("[UnlockHook] Installed CheckFeatureUnlocked at %p (g_BattleManager** = %p)",
        target, g_ppBattleManager);
    return true;
}

bool InstallIsItemUnlockedHook(HMODULE hExe) {
    uint8_t* target = ResolveHookTarget(
        hExe, kIsItemUnlockedRva, kIsItemUnlockedSig,
        sizeof(kIsItemUnlockedSig) / sizeof(kIsItemUnlockedSig[0]),
        "IsItemUnlocked"
    );
    if (!target) return false;

    // Extract g_DataManager** from `+0x14: 48 8B 05 [disp32]` (next RIP = target + 0x1B)
    int32_t disp32 = 0;
    std::memcpy(&disp32, target + 0x17, 4);
    const uint64_t dmGlobalAddr = reinterpret_cast<uintptr_t>(target + 0x1B) + static_cast<int64_t>(disp32);
    g_ppDataManager = reinterpret_cast<void**>(dmGlobalAddr);

    // Relocate 14-byte prologue: 12 linear bytes + `77 73` (`ja +0x73`)
    const int8_t jaRel8 = static_cast<int8_t>(target[13]);
    uint8_t* jaTarget   = (target + 14) + jaRel8;
    uint8_t* contTarget = target + 14;

    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    std::memcpy(tramp, target, 12);
    tramp[12] = 0x76; tramp[13] = 0x0E; // jbe +14 -> jump to contTarget abs jmp at offset 28
    WriteAbsJmp64(tramp + 14, jaTarget);
    WriteAbsJmp64(tramp + 28, contTarget);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    g_origIsItemUnlocked = reinterpret_cast<IsItemUnlockedFn>(tramp);

    uint8_t patch[14];
    WriteAbsJmp64(patch, reinterpret_cast<const void*>(&Hook_IsItemUnlocked));
    if (!PatchCodeBytes(target, patch, sizeof(patch))) return false;

    Log("[UnlockHook] Installed IsItemUnlocked at %p (g_DataManager** = %p)",
        target, g_ppDataManager);
    return true;
}

bool InstallCanFireTsHook(HMODULE hExe) {
    uint8_t* target = ResolveHookTarget(
        hExe, kCanFireTsRva, kCanFireTsSig,
        sizeof(kCanFireTsSig) / sizeof(kCanFireTsSig[0]),
        "CanFireThunderSpear"
    );
    if (!target) return false;

    // 18 linear bytes (0 RIP-relative instructions, 0 branches)
    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    std::memcpy(tramp, target, 18);
    WriteAbsJmp64(tramp + 18, target + 18);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    g_origCanFireThunderSpear = reinterpret_cast<CanFireThunderSpearFn>(tramp);

    uint8_t patch[18];
    WriteAbsJmp64(patch, reinterpret_cast<const void*>(&Hook_CanFireThunderSpear));
    patch[14] = 0x90; patch[15] = 0x90; patch[16] = 0x90; patch[17] = 0x90;
    if (!PatchCodeBytes(target, patch, sizeof(patch))) return false;

    Log("[UnlockHook] Installed CanFireThunderSpear at %p (trampoline %p)", target, tramp);
    return true;
}

bool InstallConsumeItemStockHook(HMODULE hExe) {
    uint8_t* target = ResolveHookTarget(
        hExe, kConsumeItemStockRva, kConsumeItemStockSig,
        sizeof(kConsumeItemStockSig) / sizeof(kConsumeItemStockSig[0]),
        "ConsumePlayerItemStock"
    );
    if (!target) return false;

    // Extract g_BattleManager** from `+0x0A: 48 8B 05 [disp32]` (next RIP = target + 17)
    int32_t disp32 = 0;
    std::memcpy(&disp32, target + 13, 4);
    const uint64_t bmGlobalAddr = reinterpret_cast<uintptr_t>(target + 17) + static_cast<int64_t>(disp32);
    if (!g_ppBattleManager) {
        g_ppBattleManager = reinterpret_cast<void**>(bmGlobalAddr);
    }

    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    // Relocate 17-byte prologue:
    //   0..9:   48 89 5C 24 10 56 48 83 EC 20   (10 linear bytes)
    //   10..22: movabs rax, bmGlobalAddr; mov rax, [rax]
    //   23..36: FF 25 00 00 00 00 <target+17>
    size_t pos = 0;
    std::memcpy(tramp + pos, target, 10); pos += 10;
    pos += EmitLoadGlobalPtr64(tramp + pos, 0x48, 0xB8, 0x48, 0x00, bmGlobalAddr);
    WriteAbsJmp64(tramp + pos, target + 17);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    g_origConsumePlayerItemStock = reinterpret_cast<ConsumePlayerItemStockFn>(tramp);

    uint8_t patch[17];
    WriteAbsJmp64(patch, reinterpret_cast<const void*>(&Hook_ConsumePlayerItemStock));
    patch[14] = 0x90; patch[15] = 0x90; patch[16] = 0x90;
    if (!PatchCodeBytes(target, patch, sizeof(patch))) return false;

    Log("[UnlockHook] Installed ConsumePlayerItemStock at %p (trampoline %p)", target, tramp);
    return true;
}

bool InstallSetForceDisableHook(HMODULE hExe) {
    uint8_t* target = ResolveHookTarget(
        hExe, kSetForceDisableRva, kSetForceDisableSig,
        sizeof(kSetForceDisableSig) / sizeof(kSetForceDisableSig[0]),
        "BattleMgr_SetForceDisableBit"
    );
    if (!target) return false;

    // Extract g_BattleManager** from `+0x04: 4C 8B 0D [disp32]` (next RIP = target + 11)
    int32_t disp32 = 0;
    std::memcpy(&disp32, target + 7, 4);
    const uint64_t bmGlobalAddr = reinterpret_cast<uintptr_t>(target + 11) + static_cast<int64_t>(disp32);
    const int8_t jeRel8 = static_cast<int8_t>(target[15]);
    uint8_t* jeTarget   = (target + 16) + jeRel8;
    uint8_t* contTarget = target + 16;

    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    // Relocate 16-byte prologue:
    //   0..3:   48 83 EC 28                       sub rsp, 0x28
    //   4..16:  movabs r9, bmGlobalAddr; mov r9, [r9]
    //   17..19: 4D 85 C9                          test r9, r9
    //   20..21: 75 0E                             jne +14 -> contTarget at offset 36
    //   22..35: FF 25 00 00 00 00 <jeTarget>
    //   36..49: FF 25 00 00 00 00 <contTarget>
    size_t pos = 0;
    std::memcpy(tramp + pos, target, 4); pos += 4;
    pos += EmitLoadGlobalPtr64(tramp + pos, 0x49, 0xB9, 0x4D, 0x09, bmGlobalAddr);
    std::memcpy(tramp + pos, target + 11, 3); pos += 3;
    tramp[pos++] = 0x75;
    tramp[pos++] = 0x0E;
    WriteAbsJmp64(tramp + pos, jeTarget); pos += 14;
    WriteAbsJmp64(tramp + pos, contTarget);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    g_origSetForceDisableBit = reinterpret_cast<SetForceDisableBitFn>(tramp);

    uint8_t patch[16];
    WriteAbsJmp64(patch, reinterpret_cast<const void*>(&Hook_BattleMgr_SetForceDisableBit));
    patch[14] = 0x90; patch[15] = 0x90;
    if (!PatchCodeBytes(target, patch, sizeof(patch))) return false;

    Log("[UnlockHook] Installed BattleMgr_SetForceDisableBit at %p (trampoline %p)", target, tramp);
    return true;
}

} // namespace

bool InstallUnlockHook(HMODULE hExe) {
    if (!GetConfig().enableUnlockHook) return true;

    const bool okFeature = InstallCheckFeatureHook(hExe);
    const bool okItem    = InstallIsItemUnlockedHook(hExe);
    const bool okCanFire = InstallCanFireTsHook(hExe);
    const bool okConsume = InstallConsumeItemStockHook(hExe);
    const bool okNoDis   = InstallSetForceDisableHook(hExe);

    const bool anyOk = okFeature || okItem || okCanFire || okConsume || okNoDis;
    if (anyOk) {
        if (!g_unlockListenerAdded.exchange(true, std::memory_order_acq_rel)) {
            AddModStateListener(&OnUnlockModStateChanged);
        }
        const auto& cfg = GetConfig();
        Log("[UnlockHook] Hooks installed: feature=%d item=%d canFire=%d consume=%d blockDisable=%d",
            okFeature ? 1 : 0, okItem ? 1 : 0, okCanFire ? 1 : 0,
            okConsume ? 1 : 0, okNoDis ? 1 : 0);
        if (!cfg.unlockVanillaThunderSpears) {
            Log("[UnlockHook] vanilla Thunder Spears untouched (UnlockVanillaThunderSpears=0); RPG fires via its own path");
        } else {
            Log("[UnlockHook] Season 1 RPG-7V unlock enabled (UnlockVanillaThunderSpears=1 AlwaysUnlockRpg7=%d InfiniteRpgAmmo=%d)",
                cfg.alwaysUnlockRpg7 ? 1 : 0,
                cfg.infiniteRpgAmmo ? 1 : 0);
        }
    }
    return okFeature && okItem && okCanFire && okConsume && okNoDis;
}

bool ConsumeUnlockFireEvent(ULONGLONG* outTickMs) {
    const uint32_t seq = g_unlockFireSeq.load(std::memory_order_acquire);
    if (seq == g_lastConsumedUnlockFireSeq) return false;
    g_lastConsumedUnlockFireSeq = seq;
    if (!ModEnabled() || !GetConfig().unlockVanillaThunderSpears) return false;
    if (outTickMs) {
        *outTickMs = g_unlockFireTickMs.load(std::memory_order_relaxed);
    }
    return true;
}

bool IsBattleActive() {
    if (g_ppBattleManager) {
        return (*g_ppBattleManager) != nullptr;
    }
    return g_battleActive.load(std::memory_order_relaxed);
}

uint32_t GetBattleGeneration() {
    return g_battleGen.load(std::memory_order_acquire);
}

uintptr_t BattleManagerGlobalAddr() {
    return reinterpret_cast<uintptr_t>(g_ppBattleManager);
}

void UnlockHookFrameSync() {
    SyncTransientBattleUnlockState();
}

int CallOriginalCanFireThunderSpear(void* actor) {
    if (!g_origCanFireThunderSpear || !actor) return -1;
    return g_origCanFireThunderSpear(actor) ? 1 : 0;
}

} // namespace rpg7
