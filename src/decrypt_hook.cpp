#include "decrypt_hook.h"
#include "equip_data_patch.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace rpg7 {

namespace {

using DecryptFn = void(__fastcall*)(
    const void* keySched,
    const uint32_t* keyLenPtr,
    const uint8_t* iv16,
    uint8_t* buffer,
    uint32_t length
);

DecryptFn g_origDecrypt = nullptr;

// Verified AOT3.exe RVA and prologue bytes for Aot3Crypto_DecryptInPlace:
//   140110680: 4D 85 C9                test r9, r9
//   140110683: 0F 84 9E 01 00 00       je   0x140110827 (ret)
//   140110689: 53 55 57 41 54 41 55    push rbx..r13
//   140110690: 48 83 EC 60             sub  rsp, 0x60
// Stolen bytes: 16 bytes (0x00..0x0F), landing cleanly on 0x140110690 (`sub rsp, 0x60`).
// Uniqueness verified: 1 match across entire 55 MB .text section.
constexpr uintptr_t kDecryptRva = 0x110680;
constexpr int kDecryptSig[] = {
    0x4D, 0x85, 0xC9,
    0x0F, 0x84, -1, -1, 0x00, 0x00,
    0x53, 0x55, 0x57, 0x41, 0x54, 0x41, 0x55,
    0x48, 0x83, 0xEC, 0x60
};

inline bool IsInList(uint32_t v, const uint32_t* arr, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (arr[i] == v) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// data0[246] EffectDef table (hash 0xdc765b62eb9cc609, 78,000 B = 1500 rows * 52 B, no header).
// Row index = "effect ID" used by BulletSub Sec1 VFX rows, AttackData hitVfx (+0x40/+0x44),
// CommonHitVSFX and CommonEffectTransferData. Engine reads (research/explosion_fx.md):
//   +0x00 f32 intensity (1.0)   +0x04/+0x08/+0x0C f32 local scale XYZ (0x1433dffeb: m00/m11/m22)
//   +0x10..+0x1C f32 colour override (-1 = none)   +0x20 u16 data0[248] resource index (<= 0x7CF)
//   +0x22 u8 flags (0x20 = gore/directional, 0x142a6de74)   +0x24..+0x28 s16 offset
//   +0x2A..+0x2E s16 rotation (deg)   +0x30 u32 0xFF
// Every preload collector and spawn resolves effId -> row+0x20 at runtime (AddRef 0x1434dbc80,
// IsLoaded 0x1434dbd40 checked before spawn), so retargeting a row is preload-consistent and an
// unloaded target is skipped by the engine rather than spawned.
constexpr uint32_t kEffRowSize = 52;
constexpr uint32_t kEffRowCount = 1500;
constexpr uint32_t kEffTableLen = kEffRowSize * kEffRowCount; // 78,000
constexpr uint16_t kEffMaxResIdx = 0x7CF;

// Thunder Spear / RPG effect IDs (BulletSub Sec1 of M0000_SOLDIER_MALE + NPC TS users)
constexpr uint32_t kEffHitRaisou        = 0x193; // HIT_RAISOU (bullet 1394e115, every shot)
constexpr uint32_t kEffExplosionRaisou  = 0x2E0; // ACTION_EXPLOSION_RAISOU (bullet e8f2e9bc, every shot)
constexpr uint32_t kEffBulletExplosion  = 0x3A3; // BULLET_RAISOU_EXPLOSION (other TS variants)
constexpr uint32_t kEffTrail            = 0x36B; // BULLET_RAISOU (rocket trail, looping)
constexpr uint32_t kEffImpact           = 0x36C; // BULLET_RAISOU_IMPACT (a015836e / 032b8092)
constexpr uint32_t kEffImpactGround     = 0x36D; // BULLET_RAISOU_IMPACT_GROUND (72140aa3 / b0f2eeee / 3e957efd)
constexpr uint32_t kEffMuzzle           = 0x2DE; // ACTION_MUZZLE_RAISOU (bullet 8921e291)
constexpr uint32_t kEffBloodDestroy     = 0x157; // HIT_BLOOD_DESTROY   -> [248] 0x007
constexpr uint32_t kEffBloodKill        = 0x158; // HIT_BLOOD_KILL      -> [248] 0x008
constexpr uint32_t kEffBloodSteamL      = 0x1C7; // ACTION_BLOOD_STEAM_L -> [248] 0x044
constexpr uint32_t kEffImpactWaveL      = 0x169; // HIT_IMPACTWAVE_L    -> [248] 0x31D

// Free rows (idx 0xFFFF in vanilla; 0x4A2..0x577 is one contiguous unused block) for scaled copies
constexpr uint32_t kRowGoreDestroy = 0x4A2;
constexpr uint32_t kRowGoreKill    = 0x4A3;
constexpr uint32_t kRowBloodSteam  = 0x4A4;
constexpr uint32_t kRowHitWave     = 0x4A5;
constexpr uint32_t kFreeRowFirst   = kRowGoreDestroy;
constexpr uint32_t kFreeRowLast    = kRowHitWave;

volatile LONG g_effectTablePatched = 0; // 1 once data0[246] passed the fingerprint and was patched

inline uint16_t EffRowResIdx(const uint8_t* tbl, uint32_t effId) {
    uint16_t v = 0;
    std::memcpy(&v, tbl + effId * kEffRowSize + 0x20, 2);
    return v;
}

inline void EffRowSetScale(uint8_t* tbl, uint32_t effId, float s) {
    uint8_t* r = tbl + effId * kEffRowSize;
    std::memcpy(r + 0x04, &s, 4);
    std::memcpy(r + 0x08, &s, 4);
    std::memcpy(r + 0x0C, &s, 4);
}

// Retarget a row to another data0[248] resource; returns false (row untouched) when out of range.
inline bool EffRowRetarget(uint8_t* tbl, uint32_t effId, uint32_t resIdx) {
    if (resIdx == 0 || resIdx > kEffMaxResIdx) return false;
    const uint16_t v = static_cast<uint16_t>(resIdx);
    std::memcpy(tbl + effId * kEffRowSize + 0x20, &v, 2);
    return true;
}

// 0. Patch data0[246] EffectDef (78,000 B): bigger / layered RPG explosion + scaled gore rows
void PatchEffectDefTable(uint8_t* buf, uint32_t len) {
    const auto& cfg = GetConfig();
    if (!cfg.enableDataPatch || !cfg.fxEnableEffectTable || len != kEffTableLen) return;

    // 12-row fingerprint of the vanilla table (resource index of known rows + free block)
    struct RowFp { uint32_t effId; uint16_t resIdx; };
    static constexpr RowFp kFp[] = {
        {kEffHitRaisou, 0x1BD}, {kEffExplosionRaisou, 0x1C5}, {kEffBulletExplosion, 0x203},
        {kEffTrail, 0x1EF},     {kEffImpact, 0x1F0},          {kEffImpactGround, 0x1F1},
        {kEffMuzzle, 0x1C4},    {kEffBloodDestroy, 0x007},    {kEffBloodKill, 0x008},
        {kEffBloodSteamL, 0x044}, {kEffImpactWaveL, 0x31D},   {0x156, 0x006},
    };
    for (const auto& fp : kFp) {
        if (EffRowResIdx(buf, fp.effId) != fp.resIdx) return;
    }
    for (uint32_t r = kFreeRowFirst; r <= kFreeRowLast; ++r) {
        if (EffRowResIdx(buf, r) != 0xFFFFu) return;
    }
    // Sanity: rows to be scaled must still carry the vanilla unit scale & 0xFF terminator
    for (uint32_t id : {kEffExplosionRaisou, kEffHitRaisou, kEffTrail, kEffMuzzle}) {
        float s = 0.0f;
        uint32_t term = 0;
        std::memcpy(&s, buf + id * kEffRowSize + 0x04, 4);
        std::memcpy(&term, buf + id * kEffRowSize + 0x30, 4);
        if (s != 1.0f || term != 0xFFu) return;
    }

    // A. Explosion layers (shared by every Thunder Spear user = the RPG-7 replacement)
    EffRowSetScale(buf, kEffExplosionRaisou, cfg.fxFireballScale);
    EffRowSetScale(buf, kEffBulletExplosion, cfg.fxFireballScale);
    const bool layerOk = EffRowRetarget(buf, kEffHitRaisou, cfg.fxLayerEffect);
    EffRowSetScale(buf, kEffHitRaisou, cfg.fxLayerScale);
    const bool waveOk = EffRowRetarget(buf, kEffImpact, cfg.fxShockwaveEffect);
    EffRowSetScale(buf, kEffImpact, cfg.fxShockwaveScale);
    const bool groundOk = EffRowRetarget(buf, kEffImpactGround, cfg.fxGroundEffect);
    EffRowSetScale(buf, kEffImpactGround, cfg.fxGroundScale);
    EffRowSetScale(buf, kEffTrail, cfg.fxTrailScale);
    EffRowSetScale(buf, kEffMuzzle, cfg.fxMuzzleScale);

    // B. Scaled gore copies in free rows (flags at +0x22/+0x23 copied unchanged from the source row)
    struct CopySpec { uint32_t dst; uint32_t src; float scale; };
    const CopySpec copies[] = {
        {kRowGoreDestroy, kEffBloodDestroy, cfg.fxGoreScale},
        {kRowGoreKill,    kEffBloodKill,    cfg.fxGoreScale},
        {kRowBloodSteam,  kEffBloodSteamL,  cfg.fxSteamScale},
        {kRowHitWave,     kEffImpactWaveL,  cfg.fxShockwaveScale},
    };
    for (const auto& c : copies) {
        std::memcpy(buf + c.dst * kEffRowSize, buf + c.src * kEffRowSize, kEffRowSize);
        EffRowSetScale(buf, c.dst, c.scale);
    }

    InterlockedExchange(&g_effectTablePatched, 1);
    Log("[DecryptHook] Patched data0[246] EffectDef: fireball x%.2f, layer 0x193->[248]0x%X%s x%.2f, "
        "impact 0x36C->0x%X%s x%.2f, ground 0x36D->0x%X%s x%.2f, trail x%.2f, muzzle x%.2f, "
        "gore rows 0x4A2..0x4A5 (blood x%.2f, steam x%.2f)",
        cfg.fxFireballScale,
        layerOk ? cfg.fxLayerEffect : 0x1BDu, layerOk ? "" : "(vanilla)", cfg.fxLayerScale,
        waveOk ? cfg.fxShockwaveEffect : 0x1F0u, waveOk ? "" : "(vanilla)", cfg.fxShockwaveScale,
        groundOk ? cfg.fxGroundEffect : 0x1F1u, groundOk ? "" : "(vanilla)", cfg.fxGroundScale,
        cfg.fxTrailScale, cfg.fxMuzzleScale, cfg.fxGoreScale, cfg.fxSteamScale);
}

// 1. Patch M0000_SOLDIER_MALE_ActionUnitAttackData.bin (52,208 B, 233 records * 224 B)
void PatchSoldierAttackData(uint8_t* buf, uint32_t len) {
    const auto& cfg = GetConfig();
    if (!cfg.enableDataPatch || len != 52208) return;

    uint32_t count = 0;
    uint32_t firstId = 0;
    std::memcpy(&count, buf, 4);
    std::memcpy(&firstId, buf + 16, 4);
    if (count != 233 || firstId != 0x82581CE4u) return;

    // All 6 verified Thunder Spear detonation & shockwave AttackData IDs:
    //   a[148]=0x27ac9d58 (15m blast+brk), a[51]=0xd20aa334 (15m blast+kill flag),
    //   a[215]=0x6b800ece (5m/3m blast),   a[210]=0x679bd375 (5m/3m blast),
    //   a[156]=0x31a35f81 (variant blast), a[186]=0x4b8c5643 (15m universal shockwave)
    static constexpr uint32_t kTsBlastAttacks[] = {
        0x27AC9D58u, 0xD20AA334u, 0x6B800ECEu,
        0x679BD375u, 0x31A35F81u, 0x4B8C5643u
    };

    int patched = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t* rec = buf + 16 + i * 224;
        uint32_t id = 0;
        std::memcpy(&id, rec, 4);
        if (!IsInList(id, kTsBlastAttacks, sizeof(kTsBlastAttacks) / sizeof(kTsBlastAttacks[0])))
            continue;

        // +0x04 uint16 power, +0x08 uint32 breakPower
        uint16_t dmg = cfg.blastDamage;
        uint32_t brk = cfg.blastBreakDamage;
        std::memcpy(rec + 0x04, &dmg, 2);
        std::memcpy(rec + 0x08, &brk, 4);

        // +0x14 / +0x18 float hitstop/blow, +0x20 / +0x28 float launch/radial blowback
        std::memcpy(rec + 0x14, &cfg.blastBlowPower, 4);
        std::memcpy(rec + 0x18, &cfg.blastBlowPower, 4);
        std::memcpy(rec + 0x20, &cfg.blastLaunchPower, 4);
        std::memcpy(rec + 0x28, &cfg.blastLaunchPower, 4);

        // +0x70 / +0x74 combatFlags: unify verified kill/sever (0x00400000 from a[51]/a[130]/a[189]/M1900[24]),
        // armor/part-break (0x00000200 from a[148]), and fl1 sever bit (0x00400000 from a[215]) across all 6 blasts
        uint32_t fl0 = 0, fl1 = 0;
        std::memcpy(&fl0, rec + 0x70, 4);
        std::memcpy(&fl1, rec + 0x74, 4);
        fl0 |= 0x00400200u;
        fl1 |= 0x00400000u;
        std::memcpy(rec + 0x70, &fl0, 4);
        std::memcpy(rec + 0x74, &fl1, 4);

        // +0x40 / +0x44 hitVfx effect IDs (data0[246] rows), spawned at the hit point on the Titan.
        // (The old 0x156 + 0x230 pair was HIT_BLOOD + LCS_SWORD_STRAIGHT, a blade slash streak.)
        // With the EffectDef patch active: scaled copies in free rows 0x4A2..0x4A5; otherwise the
        // vanilla unscaled rows. Only written when the vanilla slots are unset (0xFFFFFFFF).
        if (cfg.enableGoreHitVfx) {
            uint32_t vfx0 = 0, vfx1 = 0;
            std::memcpy(&vfx0, rec + 0x40, 4);
            std::memcpy(&vfx1, rec + 0x44, 4);
            if (vfx0 == 0xFFFFFFFFu && vfx1 == 0xFFFFFFFFu) {
                const bool scaled = InterlockedCompareExchange(&g_effectTablePatched, 0, 0) != 0;
                const bool isShockwave = (id == 0x4B8C5643u); // a[186] universal shockwave, every shot
                uint32_t gore0, gore1;
                if (isShockwave) {
                    gore0 = scaled ? kRowGoreKill : kEffBloodKill;
                    gore1 = scaled ? kRowHitWave  : kEffImpactWaveL;
                } else {
                    gore0 = scaled ? kRowGoreDestroy : kEffBloodDestroy;
                    gore1 = scaled ? kRowBloodSteam  : kEffBloodSteamL;
                }
                std::memcpy(rec + 0x40, &gore0, 4);
                std::memcpy(rec + 0x44, &gore1, 4);
            }
        }

        // +0xB8 float part-destruction / weakspot multiplier (vanilla 1.5f -> 10.0f)
        std::memcpy(rec + 0xB8, &cfg.blastPartMult, 4);
        ++patched;
    }

    Log("[DecryptHook] Patched M0000_SOLDIER_MALE_ActionUnitAttackData.bin: %d blasts -> dmg=%u brk=%u mul=%.1f flags|=0x400200 goreVfx=%d (%s rows)",
        patched, cfg.blastDamage, cfg.blastBreakDamage, cfg.blastPartMult, cfg.enableGoreHitVfx ? 1 : 0,
        InterlockedCompareExchange(&g_effectTablePatched, 0, 0) ? "scaled 0x4A2..0x4A5" : "vanilla");
}

// 2. Patch M0000_SOLDIER_MALE_ActionUnitBullet.bin (239,056 B, 747 records * 320 B)
void PatchSoldierBulletData(uint8_t* buf, uint32_t len) {
    const auto& cfg = GetConfig();
    if (!cfg.enableDataPatch || len != 239056) return;

    uint32_t count = 0;
    uint32_t firstId = 0;
    std::memcpy(&count, buf, 4);
    std::memcpy(&firstId, buf + 16, 4);
    if (count != 747 || firstId != 0x800708C3u) return;

    static constexpr uint32_t kParentRockets[] = {
        0x35D7BB9Du, 0x4CCEAA93u, 0xD428911Eu, 0x6A7B5420u
    };
    static constexpr uint32_t kBlastVfxBullets[] = {
        0xA13BAB51u, 0xE0EC2632u, 0x72140AA3u, 0xA999635Du,
        0xCB948735u, 0x6A596434u, 0xA015836Eu, 0x02D6DB2Cu,
        0xE8F2E9BCu, 0x1394E115u, 0x72323EE6u
    };

    int patchedRockets = 0;
    int patchedBlasts = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t* rec = buf + 16 + i * 320;
        uint32_t id = 0;
        std::memcpy(&id, rec, 4);

        if (IsInList(id, kParentRockets, sizeof(kParentRockets) / sizeof(kParentRockets[0]))) {
            // Units (0x1429BB9F0, offline + test-4 log fit): velocity cm per 60-fps frame, integrated as
            // pos += v*dt*60; accel +0x64..+0x6C added to v every frame (v += a*dt*60) with NO speed cap.
            // +0xF0/+0xF4 -> def+0x16C/+0x170 = homing turn-rate lerp, +0xF8/+0xFC -> def+0x174/+0x178 = homing
            // window start / length (frames -> s). +0x30 -> def+0x7C = lifetime (frames -> s).
            std::memcpy(rec + 0x60, &cfg.rocketStartSpeed, 4);
            std::memcpy(rec + 0xF0, &cfg.rocketMaxSpeed, 4);
            std::memcpy(rec + 0xF4, &cfg.rocketMaxSpeed, 4);
            std::memcpy(rec + 0x6C, &cfg.rocketAccel, 4);
            const float lifeFrames = cfg.rocketLifetimeSec * 60.0f;
            std::memcpy(rec + 0x30, &lifeFrames, 4);
            if (!cfg.rocketHoming) {
                const float noHoming = 0.0f; // window [start, start+0]: r15b cleared after the spawn frame
                std::memcpy(rec + 0xFC, &noHoming, 4);
            }
            ++patchedRockets;
        } else if (IsInList(id, kBlastVfxBullets, sizeof(kBlastVfxBullets) / sizeof(kBlastVfxBullets[0]))) {
            std::memcpy(rec + 0x34, &cfg.explosionVfxScale, 4);
            std::memcpy(rec + 0x38, &cfg.explosionVfxScale, 4);
            std::memcpy(rec + 0x3C, &cfg.explosionVfxScale, 4);
            float life = 0.0f;
            std::memcpy(&life, rec + 0x30, 4);
            if (life >= 6.0f && life <= 14.0f) {
                float newLife = 18.0f;
                std::memcpy(rec + 0x30, &newLife, 4);
            }
            ++patchedBlasts;
        }
    }

    Log("[DecryptHook] Patched M0000_SOLDIER_MALE_ActionUnitBullet.bin: %d rockets (start %.2f cm/frame = %.1f m/s, "
        "accel %.4f cm/frame^2, life %.2f s, homing %s, turn %.0f), %d blast VFX (scale=%.2fx)",
        patchedRockets, cfg.rocketStartSpeed, cfg.rocketStartSpeed * 0.6f, cfg.rocketAccel, cfg.rocketLifetimeSec,
        cfg.rocketHoming ? "vanilla" : "OFF", cfg.rocketMaxSpeed, patchedBlasts, cfg.explosionVfxScale);
}

// 3. Patch M0000_SOLDIER_MALE_ActionUnitCollision.bin (3,376 B, 70 records * 48 B)
void PatchSoldierCollisionData(uint8_t* buf, uint32_t len) {
    const auto& cfg = GetConfig();
    if (!cfg.enableDataPatch || len != 3376) return;

    uint32_t count = 0;
    uint32_t firstId = 0;
    std::memcpy(&count, buf, 4);
    std::memcpy(&firstId, buf + 16, 4);
    if (count != 70 || firstId != 0x825C227Cu) return;

    int patched = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t* rec = buf + 16 + i * 48;
        uint32_t id = 0;
        std::memcpy(&id, rec, 4);

        float newRad = 0.0f;
        if (id == 0x62B4B5FEu) newRad = cfg.blastRadiusLarge;      // c[63] 15m -> 22m
        else if (id == 0x06AD501Cu) newRad = cfg.blastRadiusWave;  // c[41] 15m -> 24m
        else if (id == 0x83A972A5u) newRad = cfg.blastRadiusMed;   // c[1]   5m -> 12m
        else if (id == 0x56819D60u) newRad = cfg.blastRadiusSmall; // c[61]  3m -> 10m

        if (newRad > 0.0f) {
            std::memcpy(rec + 0x08, &newRad, 4);
            float f1 = 0.0f;
            std::memcpy(&f1, rec + 0x0C, 4);
            if (f1 > 1.0f) {
                std::memcpy(rec + 0x0C, &newRad, 4);
                std::memcpy(rec + 0x10, &newRad, 4);
            }
            ++patched;
        }
    }

    Log("[DecryptHook] Patched M0000_SOLDIER_MALE_ActionUnitCollision.bin: %d blast spheres expanded (max %.0f cm)",
        patched, cfg.blastRadiusWave);
}

// 4. Patch M0000_SOLDIER_MALE_ActionUnitBulletSub.bin (144,976 B) for instant crisp detonation
void PatchSoldierBulletSub(uint8_t* buf, uint32_t len) {
    const auto& cfg = GetConfig();
    if (!cfg.enableDataPatch || len != 144976) return;

    uint32_t secCount = 0, s0 = 0, s1 = 0, s2 = 0;
    std::memcpy(&secCount, buf + 0, 4);
    std::memcpy(&s0, buf + 4, 4);
    std::memcpy(&s1, buf + 8, 4);
    std::memcpy(&s2, buf + 12, 4);
    if (secCount != 3 || s0 != 0x10 || s1 != 0x20C30) return;

    uint32_t cnt0 = 0;
    std::memcpy(&cnt0, buf + s0, 4);
    if (cnt0 != 1677) return;

    static constexpr uint32_t kParentRockets[] = {
        0x35D7BB9Du, 0x4CCEAA93u, 0xD428911Eu, 0x6A7B5420u
    };

    int patched = 0;
    for (uint32_t i = 0; i < cnt0; ++i) {
        uint8_t* rec = buf + s0 + 16 + i * 80;
        uint32_t parentId = 0;
        std::memcpy(&parentId, rec, 4);
        if (!IsInList(parentId, kParentRockets, 4)) continue;

        float delay = 0.0f;
        std::memcpy(&delay, rec + 0x10, 4);
        if (delay >= 2.0f && delay <= 10.0f) {
            float snappyDelay = 1.0f; // Crisp 1-frame contact blast!
            std::memcpy(rec + 0x10, &snappyDelay, 4);
            ++patched;
        }
    }

    Log("[DecryptHook] Patched M0000_SOLDIER_MALE_ActionUnitBulletSub.bin: %d detonation delays tightened to 1.0f", patched);
}

// 5. Patch data0.arc[379] BattleItemDef (700 B, 50 rows * 14 B) for Season 1 RPG-7V stock capacity
// Verified row 5 ("The Thunder Spears" at offset +0x46):
//   vanilla: 02 00 02 00 05 00 0b 03 3e ff ff ff 12 00  (init=2, baseMax=2, minStart=0, feat=0x3E)
//   patched: 08 00 08 00 05 08 0b 03 3e ff ff ff 12 00  (init=8, baseMax=8, minStart=8, feat=0x3E)
void PatchBattleItemDef(uint8_t* buf, uint32_t len) {
    const auto& cfg = GetConfig();
    if (!cfg.enableDataPatch || len != 700) return;

    // 42-byte multi-row fingerprint across rows 0, 2, and 5 (zero false positives among size-700 tables)
    static constexpr uint8_t kRow0[14] = {
        0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x3A, 0xFF, 0xFF, 0xFF, 0x01, 0x00
    };
    static constexpr uint8_t kRow2[14] = {
        0x05, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x02, 0xFF, 0xFF, 0x1E, 0x00
    };
    static constexpr uint8_t kRow5[14] = {
        0x02, 0x00, 0x02, 0x00, 0x05, 0x00, 0x0B, 0x03, 0x3E, 0xFF, 0xFF, 0xFF, 0x12, 0x00
    };

    if (std::memcmp(buf + 0 * 14, kRow0, 14) != 0) return;
    if (std::memcmp(buf + 2 * 14, kRow2, 14) != 0) return;
    if (std::memcmp(buf + 5 * 14, kRow5, 14) != 0) return;

    if (!cfg.unlockVanillaThunderSpears) {
        static std::atomic<bool> s_loggedVanilla{false};
        if (!s_loggedVanilla.exchange(true, std::memory_order_relaxed)) {
            Log("[DecryptHook] BattleItemDef left vanilla (UnlockVanillaThunderSpears=0)");
        }
        return;
    }
    if (!cfg.alwaysUnlockRpg7) return;

    uint8_t* row5 = buf + 5 * 14;
    const uint16_t stockCap = 8;
    std::memcpy(row5 + 0x00, &stockCap, 2); // initial stock: 2 -> 8
    std::memcpy(row5 + 0x02, &stockCap, 2); // base max stock: 2 -> 8 (GetPlayerItemMaxStock clamps to 8)
    row5[0x05] = 8;                         // battle-init minimum floor: 0 -> 8

    Log("[DecryptHook] Patched data0[379] BattleItemDef[5] (RPG-7V): init=8, baseMax=8, minStart=8");
}

// Near pool for TextBin strings: committed strictly ABOVE `anchor` (within +1.75 GiB), because
// entry->rel is read zero-extended (unsigned) by the game. nullptr if no such region is free.
uint8_t* AllocNearAbove(const void* anchor, size_t size) {
    const uintptr_t base = (reinterpret_cast<uintptr_t>(anchor) + 0xFFFFu) & ~uintptr_t(0xFFFF);
    for (uintptr_t delta = 0x10000ULL; delta < 0x70000000ULL; delta += 0x100000ULL) {
        void* p = VirtualAlloc(reinterpret_cast<void*>(base + delta), size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (p && reinterpret_cast<uintptr_t>(p) > reinterpret_cast<uintptr_t>(anchor)) return static_cast<uint8_t*>(p);
        if (p) VirtualFree(p, 0, MEM_RELEASE);
    }
    return nullptr;
}

// 6. Runtime HUD TextBin Patcher ("Громовое копьё" / "Thunder Spear" -> "РПГ-7В «АРГУМЕНТ-01»")
// Exploits AOT3's verified TextBin lookup ((char*)(entry + 4) + entry->rel) with a near-+-1.75GB string pool.
void PatchHudTextBin(uint8_t* buf, uint32_t len) {
    const auto& cfg = GetConfig();
    if (!cfg.enableHudTextPatch || len < 36 || len > 4 * 1024 * 1024) return;

    int32_t count = 0, poolSize = 0;
    std::memcpy(&count, buf + 0, 4);
    std::memcpy(&poolSize, buf + 4, 4);
    if (count <= 0 || count > 20000 || poolSize <= 0) return;
    if (16LL + static_cast<int64_t>(count) * 20LL + static_cast<int64_t>(poolSize) != static_cast<int64_t>(len))
        return;

    // Exact UTF-8 byte literals:
    //   kRuLabel      = "РПГ-7В «АРГУМЕНТ-01»" (35 bytes + NUL)
    //   kRuLabelShort = "РПГ-7 Аргумент"       (25 bytes + NUL, in-place fallback)
    static const char kRuLabel[] =
        "\xD0\xA0\xD0\x9F\xD0\x93-7\xD0\x92 \xC2\xAB"
        "\xD0\x90\xD0\xA0\xD0\x93\xD0\xA3\xD0\x9C\xD0\x95\xD0\x9D\xD0\xA2-01\xC2\xBB";
    static const char kRuLabelShort[] =
        "\xD0\xA0\xD0\x9F\xD0\x93-7 \xD0\x90\xD1\x80\xD0\xB3\xD1\x83\xD0\xBC\xD0\xB5\xD0\xBD\xD1\x82";
    static const char kRuSpearSing[] =
        "\xD0\x93\xD1\x80\xD0\xBE\xD0\xBC\xD0\xBE\xD0\xB2\xD0\xBE\xD0\xB5 \xD0\xBA\xD0\xBE\xD0\xBF\xD1\x8C\xD1\x91";
    static const char kRuSpearPlur[] =
        "\xD0\x93\xD1\x80\xD0\xBE\xD0\xBC\xD0\xBE\xD0\xB2\xD1\x8B\xD0\xB5 \xD0\xBA\xD0\xBE\xD0\xBF\xD1\x8C\xD1\x8F";
    static const char kEnSpear1[] = "Thunder Spear";
    static const char kEnSpear2[] = "Thunder Spears";
    static const char kEnSpear3[] = "The Thunder Spears";

    uint8_t* nearPool = nullptr;
    size_t nearUsed = 0;
    constexpr size_t kNearPoolSize = 4096;

    const int32_t tableEnd = 16 + count * 20;
    int patched = 0;

    for (int32_t i = 0; i < count; ++i) {
        uint8_t* eo = buf + 16 + i * 20;
        int32_t rel = 0;
        std::memcpy(&rel, eo + 4, 4);
        int64_t strOff = (16LL + static_cast<int64_t>(i) * 20LL + 4LL) + static_cast<int64_t>(rel);
        if (strOff < tableEnd || strOff >= static_cast<int64_t>(len)) continue;

        char* s = reinterpret_cast<char*>(buf + strOff);
        size_t maxLen = static_cast<size_t>(len - strOff);
        size_t slen = strnlen(s, maxLen);
        if (slen == 0 || slen >= maxLen) continue;

        bool isExactMatch =
            (std::strcmp(s, kRuSpearSing) == 0) ||
            (std::strcmp(s, kRuSpearPlur) == 0) ||
            (std::strcmp(s, kEnSpear1) == 0) ||
            (std::strcmp(s, kEnSpear2) == 0) ||
            (std::strcmp(s, kEnSpear3) == 0);

        if (!isExactMatch) continue;

        const size_t repLen = sizeof(kRuLabel); // includes NUL
        if (!nearPool) {
            nearPool = AllocNearAbove(buf + len, kNearPoolSize);
        }

        if (nearPool && nearUsed + repLen <= kNearPoolSize) {
            char* dst = reinterpret_cast<char*>(nearPool + nearUsed);
            int64_t delta = reinterpret_cast<intptr_t>(dst) - reinterpret_cast<intptr_t>(eo + 4);
            // The game reads rel with a zero-extending 32-bit load (e.g. 0x142D68189: mov edx,[rax+4];
            // add rdx,4; add rdx,rax), so only a POSITIVE delta below 2 GiB is a valid pointer.
            if (delta > 0 && delta <= INT32_MAX) {
                std::memcpy(dst, kRuLabel, repLen);
                nearUsed += repLen;
                int32_t newRel = static_cast<int32_t>(delta);
                std::memcpy(eo + 4, &newRel, 4);
                ++patched;
                continue;
            }
        }

        if (slen >= sizeof(kRuLabelShort) - 1) {
            std::memcpy(s, kRuLabelShort, sizeof(kRuLabelShort));
            ++patched;
        }
    }

    if (patched > 0) {
        Log("[DecryptHook] Hot-patched %d HUD TextBin string(s) -> 'RPG-7V ARGUMENT-01' (len=%u, entries=%d)",
            patched, len, count);
    }
}

// 7. Patch M0000_SOLDIER_MALE ActionData (d3[75], 3,369,312 B) for an instant RPG launch.
//
// Why the rocket left ~0.65 s after the click (offline RE, verified against AOT3.exe):
//   * Sec2 bullet-spawn rows (48 B at sec 0x35230): +0 actionKey, +8 bullet, +0xC f32 frame. The row
//     converter 0x14299AC90 multiplies the frame by 1/60 (f32 at 0x143CEB324 = 0.0166667), and the
//     spawner 0x142A9E7A0 fires the row once (frame/60 - 0.0011920929) <= channel time
//     [ac + ch*0x48 + 0xFB0] (seconds of ACTION time). Parent rocket rows sit at frame 8.0 = 0.133 s.
//   * Event rows (96 B at sec 0x1B0F50): +0 key, +8 type, +0xC start, +0x10 end, +0x20 rate. The
//     channel-time integrator 0x142AD0B10 walks entry+0x120 and multiplies dt by the row rate inside
//     [start,end] (0x142AD10F8..0x142AD115E: `mulss xmm8, [row+0x18]`). Every TS fire action has two
//     slow-motion "aim hold" windows: frames 0-2 at x0.10 and 2-3 at x0.07, i.e.
//       2/60/0.10 + 1/60/0.07 + 5/60 = 0.333 + 0.238 + 0.083 = 0.655 s  (log: 0.65-0.68 s).
//   * Event type 0x3F (param 5) at frame 8 = ConsumePlayerItemStock(5) + status 0xB4 (this is the
//     "Engine-RPG7" log line), interpreter case 0x142AABE3F.
// Fix (data only, every TS fire action key incl. 10623):
//   * slow windows ending at or before frame 3 with rate < 1 -> rate 1.0
//   * parent-rocket spawn rows frame 8.0 -> kRpgSpawnFrame (3.0 = 0.050 s @60 fps, A's recoil peak)
//   * event 0x3F frame 8.0 -> kRpgSpawnFrame (stock consumption / status 0xB4 at launch)
//   The x2.0 window at frames 5-20 (fast follow-through) is left vanilla.
constexpr uint32_t kActionDataLen = 3369312;
constexpr float kRpgSpawnFrame = 3.0f; // 60-fps frames: 3/60 = 0.050 s after the action starts

std::atomic<bool> g_fireHostReady{false};

// Agent A's fire animation lives on action 14010 (0xAB7E0EC0), which has no ActionData rows. Give it the
// rocket: a copy of 10600's spawn row (bullet 0xD428911E, locator 0x17B) with owner 0xAB7E0EC0, track idx 0,
// frame kRpgSpawnFrame. Sec2 is fixed-size, sorted by SIGNED owner key and addressed only by key (no other
// section stores sec2 row indices - checked offline for all 16 sections), so the row is inserted at its
// sorted position by recycling the sentinel row of action 85000003 (0xA2533187: unit 0x69F7EEEB at frame
// 9999 = 166.65 s, never reached; that action's only row) and shifting the rows in between by one slot.
int AddFireHostSpawnRow(uint8_t* sec, uint32_t count, uint32_t rowSize) {
    constexpr uint32_t kHostKey = 0xAB7E0EC0u, kSrcKey = 0x0FC3BBE1u, kRocket = 0xD428911Eu;
    constexpr uint32_t kSentinelKey = 0xA2533187u, kSentinelUnit = 0x69F7EEEBu;
    auto row = [&](uint32_t i) { return sec + static_cast<size_t>(i) * rowSize; };
    auto key = [&](uint32_t i) { int32_t k; std::memcpy(&k, row(i), 4); return k; };
    auto u32 = [&](uint32_t i, size_t off) { uint32_t v; std::memcpy(&v, row(i) + off, 4); return v; };
    int src = -1, sentinel = -1;
    for (uint32_t i = 0; i < count; ++i) {
        if (i > 0 && key(i) < key(i - 1)) return -1;                       // not sorted -> unknown layout
        if (u32(i, 0) == kHostKey) return 0;                               // already present (re-decrypt)
        if (u32(i, 0) == kSrcKey && u32(i, 8) == kRocket) src = static_cast<int>(i);
        if (u32(i, 0) == kSentinelKey && u32(i, 8) == kSentinelUnit) {
            float fr = 0.0f;
            std::memcpy(&fr, row(i) + 0x0C, 4);
            const bool alone = (i == 0 || u32(i - 1, 0) != kSentinelKey) && (i + 1 == count || u32(i + 1, 0) != kSentinelKey);
            if (fr == 9999.0f && alone) sentinel = static_cast<int>(i);
        }
    }
    if (src < 0 || sentinel < 0) return -2;
    uint8_t nr[64];
    if (rowSize > sizeof(nr)) return -3;
    std::memcpy(nr, row(static_cast<uint32_t>(src)), rowSize);
    const uint32_t hostKey = kHostKey, idx0 = 0;
    std::memcpy(nr + 0x00, &hostKey, 4);
    std::memcpy(nr + 0x04, &idx0, 4);
    std::memcpy(nr + 0x0C, &kRpgSpawnFrame, 4);
    uint32_t ins = 0; // first row whose signed key is greater than the host key
    while (ins < count && key(ins) <= static_cast<int32_t>(kHostKey)) ++ins;
    const uint32_t s = static_cast<uint32_t>(sentinel);
    uint32_t dst;
    if (s < ins) {   // rows (s, ins) move one slot down
        std::memmove(row(s), row(s + 1), static_cast<size_t>(ins - 1 - s) * rowSize);
        dst = ins - 1;
    } else {         // rows [ins, s) move one slot up
        std::memmove(row(ins + 1), row(ins), static_cast<size_t>(s - ins) * rowSize);
        dst = ins;
    }
    std::memcpy(row(dst), nr, rowSize);
    return static_cast<int>(dst) + 1;
}

void PatchSoldierActionData(uint8_t* buf, uint32_t len) {
    const auto& cfg = GetConfig();
    if (!cfg.enableDataPatch || !cfg.rpgInstantFire || len != kActionDataLen) return;

    constexpr uint32_t kSecSpawn = 0x35230, kSpawnRow = 48, kSpawnCount = 2489;
    constexpr uint32_t kSecEvent = 0x1B0F50, kEventRow = 96, kEventCount = 15304;
    uint32_t secCount = 0, off0 = 0, off2 = 0, off12 = 0, cntSpawn = 0, cntEvent = 0;
    std::memcpy(&secCount, buf + 0, 4);
    std::memcpy(&off0, buf + 4, 4);
    std::memcpy(&off2, buf + 12, 4);
    std::memcpy(&off12, buf + 52, 4);
    std::memcpy(&cntSpawn, buf + kSecSpawn, 4);
    std::memcpy(&cntEvent, buf + kSecEvent, 4);
    if (secCount != 16 || off0 != 0x50 || off2 != kSecSpawn || off12 != kSecEvent ||
        cntSpawn != kSpawnCount || cntEvent != kEventCount ||
        kSecEvent + 16 + static_cast<uint64_t>(kEventRow) * kEventCount > len) {
        Log("[DecryptHook] ActionData-sized buffer failed the M0000 fingerprint (sec=%u off2=0x%X off12=0x%X "
            "n2=%u n12=%u) -> instant-fire patch skipped", secCount, off2, off12, cntSpawn, cntEvent);
        return;
    }

    static constexpr uint32_t kFireKeys[] = {
        0x0FC3BBE1u, 0x3E663092u, 0xE606135Fu, 0x0F99AC3Fu, 0x2B741B9Bu, 0xDD118DFDu, 0x55929A7Bu,
        0xB8572396u, 0xC407FB3Du, 0x3C5B32C4u, 0x6FDD921Du, 0xC6060A37u, 0x386AE6A8u
    };
    static constexpr uint32_t kParentRockets[] = {
        0x35D7BB9Du, 0x4CCEAA93u, 0xD428911Eu, 0x6A7B5420u
    };
    constexpr size_t nKeys = sizeof(kFireKeys) / sizeof(kFireKeys[0]);

    int spawnRows = 0, rateRows = 0, eventRows = 0;
    for (uint32_t i = 0; i < kSpawnCount; ++i) {
        uint8_t* r = buf + kSecSpawn + 16 + i * kSpawnRow;
        uint32_t key = 0, unit = 0;
        float frame = 0.0f;
        std::memcpy(&key, r + 0x00, 4);
        std::memcpy(&unit, r + 0x08, 4);
        std::memcpy(&frame, r + 0x0C, 4);
        if (!IsInList(key, kFireKeys, nKeys) || !IsInList(unit, kParentRockets, 4)) continue;
        if (frame > kRpgSpawnFrame && frame <= 30.0f) {
            std::memcpy(r + 0x0C, &kRpgSpawnFrame, 4);
            ++spawnRows;
        }
    }
    for (uint32_t i = 0; i < kEventCount; ++i) {
        uint8_t* r = buf + kSecEvent + 16 + i * kEventRow;
        uint32_t key = 0, type = 0;
        float start = 0.0f, end = 0.0f, rate = 0.0f;
        std::memcpy(&key, r + 0x00, 4);
        if (!IsInList(key, kFireKeys, nKeys)) continue;
        std::memcpy(&type, r + 0x08, 4);
        std::memcpy(&start, r + 0x0C, 4);
        std::memcpy(&end, r + 0x10, 4);
        std::memcpy(&rate, r + 0x20, 4);
        if (type == 0 && start >= 0.0f && end > 0.0f && end <= kRpgSpawnFrame && rate > 0.0f && rate < 1.0f) {
            const float one = 1.0f;
            std::memcpy(r + 0x20, &one, 4);
            ++rateRows;
        } else if (type == 0x3F && start > kRpgSpawnFrame && start <= 30.0f) {
            std::memcpy(r + 0x0C, &kRpgSpawnFrame, 4);
            ++eventRows;
        }
    }

    Log("[DecryptHook] Patched M0000_SOLDIER_MALE ActionData (instant RPG fire): %d rocket spawn rows -> frame "
        "%.1f (%.3f s), %d aim-hold slow-motion windows -> rate 1.0, %d stock/status events -> frame %.1f "
        "(expected 13/25/12)", spawnRows, kRpgSpawnFrame, kRpgSpawnFrame / 60.0f, rateRows, eventRows,
        kRpgSpawnFrame);

    if (cfg.rpgFireHostAction) {
        const int r = AddFireHostSpawnRow(buf + kSecSpawn + 16, kSpawnCount, kSpawnRow);
        if (r >= 0) g_fireHostReady.store(true, std::memory_order_release);
        if (r > 0) {
            Log("[DecryptHook] Fire host 14010 (0xAB7E0EC0): rocket spawn row added at sec2 row %d (bullet 0xD428911E, "
                "locator 0x17B, frame %.1f = %.3f s; recycled the never-reached frame-9999 row of action 85000003)",
                r - 1, kRpgSpawnFrame, kRpgSpawnFrame / 60.0f);
        } else if (r == 0) {
            Log("[DecryptHook] Fire host 14010: rocket spawn row already present");
        } else {
            Log("[DecryptHook] Fire host 14010: row NOT added (code %d: layout mismatch) -> FxLaunch keeps the "
                "special-41 fire action", r);
        }
    }
}

// One log line per patch target decrypted while the mod is OFF (TextBins: counted, logged once per 2 s).
void LogSkippedWhileOff(const uint8_t* buffer, uint32_t length) {
    const char* what = nullptr;
    switch (length) {
        case 52208:          what = "M0000 ActionUnitAttackData"; break;
        case 239056:         what = "M0000 ActionUnitBullet"; break;
        case 3376:           what = "M0000 ActionUnitCollision"; break;
        case 144976:         what = "M0000 ActionUnitBulletSub"; break;
        case 700:            what = "data0[379] BattleItemDef"; break;
        case kActionDataLen: what = "M0000 ActionData (instant fire, fire host 14010, draw 14030, aim 14000)"; break;
        case kEffTableLen:   what = "data0[246] EffectDef"; break;
        default: break;
    }
    if (what) {
        Log("[DecryptHook] mod OFF: %s decrypted (len=%u) -> left VANILLA (no patch)", what, length);
        return;
    }
    // Possible HUD TextBin (same header test as PatchHudTextBin, no string scan)
    if (length < 36 || length > 4 * 1024 * 1024) return;
    int32_t count = 0, poolSize = 0;
    std::memcpy(&count, buffer + 0, 4);
    std::memcpy(&poolSize, buffer + 4, 4);
    if (count <= 0 || count > 20000 || poolSize <= 0 ||
        16LL + static_cast<int64_t>(count) * 20LL + static_cast<int64_t>(poolSize) != static_cast<int64_t>(length)) {
        return;
    }
    static std::atomic<uint32_t> s_skipped{0};
    static std::atomic<ULONGLONG> s_lastLog{0};
    const uint32_t n = s_skipped.fetch_add(1, std::memory_order_relaxed) + 1;
    const ULONGLONG now = GetTickCount64();
    ULONGLONG last = s_lastLog.load(std::memory_order_relaxed);
    if (now - last >= 2000 && s_lastLog.compare_exchange_strong(last, now)) {
        Log("[DecryptHook] mod OFF: TextBin-layout buffers left vanilla (HUD label not renamed), %u so far", n);
    }
}

// [Round 10] Read-only discovery telemetry for non-M0000 ActionData / ActionUnit files.
// Aot3Crypto_DecryptInPlace receives only (buffer, length) with no path string, so each file is
// identified by its binary container layout (mirroring M0000 recognition) + size + counts + firstId
// + FNV-1a 64-bit hash, and logged AT MOST ONCE per unique file without modifying any bytes.
namespace other_action_log {

CRITICAL_SECTION& GetSeenLock() {
    static CRITICAL_SECTION cs;
    static LONG initState = 0;
    if (InterlockedCompareExchange(&initState, 1, 0) == 0) {
        InitializeCriticalSection(&cs);
        InterlockedExchange(&initState, 2);
    } else {
        while (InterlockedCompareExchange(&initState, 2, 2) != 2) {
            Sleep(0);
        }
    }
    return cs;
}

inline uint32_t ReadU32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

inline uint16_t ReadU16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}

inline float ReadF32(const uint8_t* p) {
    float v = 0.0f;
    std::memcpy(&v, p, 4);
    return v;
}

uint64_t FingerprintBuffer(uint8_t kind, const uint8_t* buf, uint32_t len) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint8_t b) {
        h ^= b;
        h *= 1099511628211ULL;
    };
    mix(kind);
    for (int i = 0; i < 4; ++i) mix(static_cast<uint8_t>((len >> (i * 8)) & 0xFFu));
    const uint32_t headLen = (len < 4096u) ? len : 4096u;
    for (uint32_t i = 0; i < headLen; ++i) mix(buf[i]);
    if (len > headLen) {
        const uint32_t tailStart = (len > 256u) ? (len - 256u) : 0u;
        for (uint32_t i = tailStart; i < len; ++i) mix(buf[i]);
    }
    return h;
}

// Returns true if `hash` was NOT seen before (and records it); false if duplicate or cap reached.
bool MarkSeenOnce(uint64_t hash) {
    constexpr size_t kCap = 256;
    static uint64_t s_seen[kCap] = {};
    static size_t   s_count = 0;
    static bool     s_capLogged = false;

    EnterCriticalSection(&GetSeenLock());
    for (size_t i = 0; i < s_count; ++i) {
        if (s_seen[i] == hash) {
            LeaveCriticalSection(&GetSeenLock());
            return false;
        }
    }
    if (s_count >= kCap) {
        const bool warn = !s_capLogged;
        s_capLogged = true;
        LeaveCriticalSection(&GetSeenLock());
        if (warn) {
            Log("[DecryptHook] Other action-file log cap (%u unique files) reached; further discoveries muted",
                static_cast<unsigned>(kCap));
        }
        return false;
    }
    s_seen[s_count++] = hash;
    LeaveCriticalSection(&GetSeenLock());
    return true;
}

bool LooksLikeTextBin(const uint8_t* buf, uint32_t len) {
    if (len < 36 || len > 4u * 1024u * 1024u) return false;
    int32_t count = 0, poolSize = 0;
    std::memcpy(&count, buf + 0, 4);
    std::memcpy(&poolSize, buf + 4, 4);
    if (count <= 0 || count > 20000 || poolSize <= 0) return false;
    return 16LL + static_cast<int64_t>(count) * 20LL + static_cast<int64_t>(poolSize) == static_cast<int64_t>(len);
}

bool SecRangeMatches(uint32_t off, uint32_t nextOff, uint32_t count, uint32_t rowSize) {
    if (nextOff < off || (nextOff - off) < 16u) return false;
    const uint64_t raw = static_cast<uint64_t>(off) + 16ULL + static_cast<uint64_t>(count) * rowSize;
    const uint64_t aligned = (raw + 15ULL) & ~15ULL;
    return raw == nextOff || aligned == nextOff;
}

void Observe(const uint8_t* buf, uint32_t len) {
    if (!buf || len < 0x40 || !GetConfig().logOtherActionFiles) return;
    if (len == 700 || len == kEffTableLen) return;
    if (LooksLikeTextBin(buf, len)) return;

    const uint32_t w0 = ReadU32(buf + 0);
    const uint32_t w1 = ReadU32(buf + 4);

    // 1. *_ActionData.bin (16-section table; sec0=144 B, sec2=48 B, sec3=32 B, sec4=80 B, sec12=96 B)
    if (len >= 0x60 && w0 == 16u && w1 == 0x50u) {
        uint32_t off[16] = {};
        for (int i = 0; i < 16; ++i) off[i] = ReadU32(buf + 4 + i * 4);
        bool mono = (off[0] == 0x50u);
        for (int i = 0; i < 16 && mono; ++i) {
            if ((off[i] & 0xFu) != 0u || off[i] > len || (len - off[i]) < 16u) mono = false;
            if (i > 0 && off[i] < off[i - 1]) mono = false;
        }
        if (mono) {
            const uint32_t cnt0  = ReadU32(buf + off[0]);
            const uint32_t cnt2  = ReadU32(buf + off[2]);
            const uint32_t cnt3  = ReadU32(buf + off[3]);
            const uint32_t cnt4  = ReadU32(buf + off[4]);
            const uint32_t cnt12 = ReadU32(buf + off[12]);
            if (SecRangeMatches(off[0], off[1], cnt0, 144u) &&
                SecRangeMatches(off[2], off[3], cnt2, 48u) &&
                SecRangeMatches(off[3], off[4], cnt3, 32u) &&
                SecRangeMatches(off[4], off[5], cnt4, 80u) &&
                SecRangeMatches(off[12], off[13], cnt12, 96u)) {
                // Skip M0000_SOLDIER_MALE (already handled/patched)
                if (len == kActionDataLen && cnt0 == 1432u) return;

                const uint64_t hash = FingerprintBuffer(1, buf, len);
                if (!MarkSeenOnce(hash)) return;

                static constexpr uint32_t kTsFireKeys[] = {
                    0x0FC3BBE1u, 0x86CAEA5Bu, 0x3E768D3Eu, 0xA4A60AE1u,
                    0x4E8E0B1Fu, 0xF32D6D13u, 0xAC4B8BB8u, 0xD35EA8A9u,
                    0x6AC8F9B3u, 0x99344E43u, 0x80F44AF3u, 0x733EC3EDu, 0x1DFD6A7Fu
                };
                uint32_t firstKey = 0;
                uint16_t firstMot = 0;
                bool has14030 = false, has14000 = false, has14010 = false;
                bool hasTsFire = false, hasHub186A0 = false;
                const uint8_t* recBase = buf + off[0] + 16u;
                for (uint32_t i = 0; i < cnt0; ++i) {
                    const uint8_t* r = recBase + static_cast<size_t>(i) * 144u;
                    const uint32_t k = ReadU32(r);
                    if (i == 0) {
                        firstKey = k;
                        firstMot = ReadU16(r + 0x88);
                    }
                    if (k == 0xAC8CAFCEu) has14030 = true;
                    if (k == 0x7C509706u) has14000 = true;
                    if (k == 0xAB7E0EC0u) has14010 = true;
                    if (k == 0x000186A0u) hasHub186A0 = true;
                    if (!hasTsFire && IsInList(k, kTsFireKeys, sizeof(kTsFireKeys) / sizeof(kTsFireKeys[0]))) {
                        hasTsFire = true;
                    }
                }
                const char* hint = "";
                if (len == 5504u) hint = " [size=M2600_Thunder_Spears]";
                else if (len == 656u) hint = " [size=M2610_Thunder_Spears_N]";

                Log("[DecryptHook] Other ActionData (unpatched%s): len=%u sec0=%u sec2=%u sec12=%u "
                    "firstKey=0x%08X(mot=%u) keys(14030/14000/14010/tsFire/186A0)=%d/%d/%d/%d/%d hash=0x%016llX",
                    hint, static_cast<unsigned>(len), static_cast<unsigned>(cnt0),
                    static_cast<unsigned>(cnt2), static_cast<unsigned>(cnt12),
                    static_cast<unsigned>(firstKey), static_cast<unsigned>(firstMot),
                    has14030 ? 1 : 0, has14000 ? 1 : 0, has14010 ? 1 : 0,
                    hasTsFire ? 1 : 0, hasHub186A0 ? 1 : 0,
                    static_cast<unsigned long long>(hash));
                return;
            }
        }
    }

    // 2. *_ActionUnitBulletSub.bin (3-section container: Sec0 80 B, Sec1 32 B, Sec2 32 B)
    if (w0 == 3u && w1 == 0x10u) {
        const uint32_t s0 = 0x10u;
        const uint32_t s1 = ReadU32(buf + 8);
        const uint32_t s2 = ReadU32(buf + 12);
        if (s1 <= len && s2 <= len && s1 >= s0 + 16u && s2 >= s1 && (s2 - s1) >= 16u && (len - s2) >= 16u) {
            const uint32_t cnt0 = ReadU32(buf + s0);
            const uint32_t cnt1 = ReadU32(buf + s1);
            const uint32_t cnt2 = ReadU32(buf + s2);
            if (static_cast<uint64_t>(s0) + 16ULL + static_cast<uint64_t>(cnt0) * 80ULL == s1 &&
                static_cast<uint64_t>(s1) + 16ULL + static_cast<uint64_t>(cnt1) * 32ULL == s2 &&
                static_cast<uint64_t>(s2) + 16ULL + static_cast<uint64_t>(cnt2) * 32ULL == len &&
                (cnt0 + cnt1 + cnt2) > 0u) {
                // Skip M0000_SOLDIER_MALE
                if (len == 144976u && s1 == 0x20C30u && cnt0 == 1677u) return;

                const uint64_t hash = FingerprintBuffer(2, buf, len);
                if (!MarkSeenOnce(hash)) return;

                static constexpr uint32_t kParentRockets[] = {
                    0x35D7BB9Du, 0x4CCEAA93u, 0xD428911Eu, 0x6A7B5420u
                };
                uint32_t firstId = 0;
                bool hasRocket = false;
                for (uint32_t i = 0; i < cnt0; ++i) {
                    const uint32_t pid = ReadU32(buf + s0 + 16u + static_cast<size_t>(i) * 80u);
                    if (i == 0) firstId = pid;
                    if (!hasRocket && IsInList(pid, kParentRockets, 4)) hasRocket = true;
                }
                Log("[DecryptHook] Other ActionUnitBulletSub (unpatched): len=%u sec0=%u sec1=%u sec2=%u "
                    "firstId=0x%08X hasRocket=%d hash=0x%016llX",
                    static_cast<unsigned>(len), static_cast<unsigned>(cnt0),
                    static_cast<unsigned>(cnt1), static_cast<unsigned>(cnt2),
                    static_cast<unsigned>(firstId), hasRocket ? 1 : 0,
                    static_cast<unsigned long long>(hash));
                return;
            }
        }
    }

    // 3..5. Single-table ActionUnit*.bin (16 B header + count * stride):
    //   Bullet = 320 B, AttackData = 224 B, Collision = 48 B.
    const uint32_t count = w0;
    if (count == 0u || count > 4096u) return;
    const uint64_t payload = static_cast<uint64_t>(len) - 16ULL;

    if (payload == static_cast<uint64_t>(count) * 320ULL) {
        const uint32_t firstId = ReadU32(buf + 16u);
        if (len == 239056u && count == 747u && firstId == 0x800708C3u) return; // M0000
        if (firstId == 0u) return;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* r = buf + 16u + static_cast<size_t>(i) * 320u;
            const float life = ReadF32(r + 0x30);
            const float sx = ReadF32(r + 0x34);
            const float sy = ReadF32(r + 0x38);
            const float sz = ReadF32(r + 0x3C);
            if (!std::isfinite(life) || life < -10.0f || life > 100000.0f ||
                !std::isfinite(sx) || sx < 0.0f || sx > 1000.0f ||
                !std::isfinite(sy) || sy < 0.0f || sy > 1000.0f ||
                !std::isfinite(sz) || sz < 0.0f || sz > 1000.0f) {
                return;
            }
        }
        const uint64_t hash = FingerprintBuffer(3, buf, len);
        if (!MarkSeenOnce(hash)) return;

        static constexpr uint32_t kParentRockets[] = {
            0x35D7BB9Du, 0x4CCEAA93u, 0xD428911Eu, 0x6A7B5420u
        };
        bool hasTsId = false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t id = ReadU32(buf + 16u + static_cast<size_t>(i) * 320u);
            if (IsInList(id, kParentRockets, 4)) { hasTsId = true; break; }
        }
        Log("[DecryptHook] Other ActionUnitBullet (unpatched): len=%u count=%u firstId=0x%08X hasTsId=%d hash=0x%016llX",
            static_cast<unsigned>(len), static_cast<unsigned>(count),
            static_cast<unsigned>(firstId), hasTsId ? 1 : 0,
            static_cast<unsigned long long>(hash));
        return;
    }

    if (payload == static_cast<uint64_t>(count) * 224ULL) {
        const uint32_t firstId = ReadU32(buf + 16u);
        if (len == 52208u && count == 233u && firstId == 0x82581CE4u) return; // M0000
        if (firstId == 0u) return;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* r = buf + 16u + static_cast<size_t>(i) * 224u;
            const uint32_t vfx0 = ReadU32(r + 0x40);
            const uint32_t vfx1 = ReadU32(r + 0x44);
            const float blow = ReadF32(r + 0x14);
            const float partMult = ReadF32(r + 0xB8);
            if ((vfx0 != 0xFFFFFFFFu && vfx0 > 0x5DBu) ||
                (vfx1 != 0xFFFFFFFFu && vfx1 > 0x5DBu) ||
                !std::isfinite(blow) || blow < -10000.0f || blow > 100000.0f ||
                !std::isfinite(partMult) || partMult < 0.0f || partMult > 1000.0f) {
                return;
            }
        }
        const uint64_t hash = FingerprintBuffer(4, buf, len);
        if (!MarkSeenOnce(hash)) return;

        static constexpr uint32_t kTsBlastAttacks[] = {
            0x27AC9D58u, 0xD20AA334u, 0x6B800ECEu,
            0x679BD375u, 0x31A35F81u, 0x4B8C5643u
        };
        bool hasTsId = false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t id = ReadU32(buf + 16u + static_cast<size_t>(i) * 224u);
            if (IsInList(id, kTsBlastAttacks, 6)) { hasTsId = true; break; }
        }
        Log("[DecryptHook] Other ActionUnitAttackData (unpatched): len=%u count=%u firstId=0x%08X hasTsId=%d hash=0x%016llX",
            static_cast<unsigned>(len), static_cast<unsigned>(count),
            static_cast<unsigned>(firstId), hasTsId ? 1 : 0,
            static_cast<unsigned long long>(hash));
        return;
    }

    if (payload == static_cast<uint64_t>(count) * 48ULL) {
        const uint32_t firstId = ReadU32(buf + 16u);
        if (len == 3376u && count == 70u && firstId == 0x825C227Cu) return; // M0000
        if (firstId == 0u) return;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* r = buf + 16u + static_cast<size_t>(i) * 48u;
            const uint32_t id = ReadU32(r);
            const float f0 = ReadF32(r + 0x08);
            const float f1 = ReadF32(r + 0x0C);
            const float f2 = ReadF32(r + 0x10);
            if (id == 0u ||
                !std::isfinite(f0) || f0 < 0.0f || f0 > 100000.0f ||
                !std::isfinite(f1) || f1 < 0.0f || f1 > 100000.0f ||
                !std::isfinite(f2) || f2 < 0.0f || f2 > 100000.0f) {
                return;
            }
        }
        const uint64_t hash = FingerprintBuffer(5, buf, len);
        if (!MarkSeenOnce(hash)) return;

        static constexpr uint32_t kTsCollisions[] = {
            0x62B4B5FEu, 0x06AD501Cu, 0x83A972A5u, 0x56819D60u
        };
        bool hasTsId = false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t id = ReadU32(buf + 16u + static_cast<size_t>(i) * 48u);
            if (IsInList(id, kTsCollisions, 4)) { hasTsId = true; break; }
        }
        Log("[DecryptHook] Other ActionUnitCollision (unpatched): len=%u count=%u firstId=0x%08X hasTsId=%d hash=0x%016llX",
            static_cast<unsigned>(len), static_cast<unsigned>(count),
            static_cast<unsigned>(firstId), hasTsId ? 1 : 0,
            static_cast<unsigned long long>(hash));
        return;
    }
}

} // namespace other_action_log

void __fastcall Hook_Aot3Crypto_DecryptInPlace(
    const void* keySched,
    const uint32_t* keyLenPtr,
    const uint8_t* iv16,
    uint8_t* buffer,
    uint32_t length
) {
    g_origDecrypt(keySched, keyLenPtr, iv16, buffer, length);

    if (!buffer || length < 16) return;

    // [OffSwitch] Patches are applied only while the mod is ON at decrypt time (ModEnabled() is the
    // runtime truth; cfg.enabled is the INI seed before InitModState). Anything decrypted while OFF stays
    // vanilla for as long as the engine keeps that buffer / its converted copy (research/off_switch_re.md).
    if (!ModEnabled() || !GetConfig().enabled) {
        LogSkippedWhileOff(buffer, length);
        return;
    }

    if (length == 52208) {
        PatchSoldierAttackData(buffer, length);
    } else if (length == 239056) {
        PatchSoldierBulletData(buffer, length);
    } else if (length == 3376) {
        PatchSoldierCollisionData(buffer, length);
    } else if (length == 144976) {
        PatchSoldierBulletSub(buffer, length);
    } else if (length == 700) {
        PatchBattleItemDef(buffer, length);
    } else if (length == kActionDataLen) {
        PatchSoldierActionData(buffer, length);
        PatchEquipActionData(buffer, length); // Agent A: makes draw action 14030 ground-safe (order-independent)
    } else if (length == kEffTableLen) {
        PatchEffectDefTable(buffer, length);
        PatchHudTextBin(buffer, length); // strict own layout check; keeps TextBin coverage for this length
    } else if (length >= 64 && length <= 512 * 1024) {
        PatchHudTextBin(buffer, length);
    }

    // [Round 10] Log once per unique non-M0000 ActionData / ActionUnit file decrypted, without patching it.
    other_action_log::Observe(buffer, length);
}

} // namespace

bool ActionDataFireHostReady() {
    return g_fireHostReady.load(std::memory_order_acquire);
}

bool InstallDecryptHook(HMODULE hExe) {
    uint8_t* target = ResolveHookTarget(
        hExe,
        kDecryptRva,
        kDecryptSig,
        sizeof(kDecryptSig) / sizeof(kDecryptSig[0]),
        "Aot3Crypto_DecryptInPlace"
    );
    if (!target) return false;

    // Relocate `0F 84 rel32` at target+3 (next RIP = target+9) -> target+9 + jeRel32 (0x140110827 `ret`)
    int32_t jeRel32 = 0;
    std::memcpy(&jeRel32, target + 5, 4);
    uint8_t* earlyRetTarget = (target + 9) + jeRel32;
    uint8_t* continueTarget = target + 16; // cleanly lands at `48 83 EC 60` (`sub rsp, 0x60`)

    // ASLR-proof 40-byte trampoline (0..39):
    //   0..2:   4D 85 C9                       test r9, r9
    //   3..4:   75 0E                          jne  +14 (to offset 19)
    //   5..18:  FF 25 00 00 00 00 <earlyRet>   jmp  earlyRetTarget
    //   19..25: 53 55 57 41 54 41 55           push rbx..r13
    //   26..39: FF 25 00 00 00 00 <continue>   jmp  continueTarget
    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    tramp[0] = 0x4D; tramp[1] = 0x85; tramp[2] = 0xC9;
    tramp[3] = 0x75; tramp[4] = 0x0E;
    WriteAbsJmp64(tramp + 5, earlyRetTarget);
    std::memcpy(tramp + 19, target + 9, 7);
    WriteAbsJmp64(tramp + 26, continueTarget);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);

    g_origDecrypt = reinterpret_cast<DecryptFn>(tramp);

    uint8_t patch[16];
    WriteAbsJmp64(patch, reinterpret_cast<const void*>(&Hook_Aot3Crypto_DecryptInPlace));
    patch[14] = 0x90;
    patch[15] = 0x90;
    if (!PatchCodeBytes(target, patch, sizeof(patch))) {
        Log("[DecryptHook] ERROR: VirtualProtect failed on Aot3Crypto_DecryptInPlace!");
        return false;
    }

    Log("[DecryptHook] Installed cleanly at %p (trampoline %p)", target, tramp);
    return true;
}

} // namespace rpg7
