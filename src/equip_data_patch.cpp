#include "equip_data_patch.h"
#include "hook_util.h"
#include "mod_config.h"

#include <atomic>
#include <cstring>

// Offline evidence (research/equip_hold_re.md section 10): in test 4 the staged draw G1A was structurally
// identical to the working aim/fire G1As (same encoder, same track layout, root 77 -> 84 cm, no drift),
// yet the player fell on every draw. The difference is the ActionData of 14030, which is the ODM-anchor
// class; 14000 / 14010 play fine ~25 times. Rounds 5-7 gave 14030 14010's data; round 8 (user: "flies in the air"
// on draw) replaces that class by the ground template (14000's stance class, see kGroundTmpl) and neutralises
// 14030's sec4 row. The sec0 number is not the G1A selector: sec4 +8 indexes the
// motion table. See ground_motion.cpp for the local aim/fire playback override.

namespace rpg7 {

namespace {

std::atomic<bool> g_drawPatched{false};
std::atomic<bool> g_aimPatched{false};
std::atomic<bool> g_aimNoMoveStance{EquipDataPatchOptions{}.aimNoMoveStance};
std::atomic<bool> g_fireHostGround{EquipDataPatchOptions{}.fireHostGroundClass};
std::atomic<bool> g_aimDropFocus{EquipDataPatchOptions{}.aimDropFocusStatus};

constexpr uint32_t kLen = 3369312;
constexpr uint32_t kDrawKey = 0xAC8CAFCEu;   // 14030
constexpr uint32_t kTmplKey = 0xAB7E0EC0u;   // 14010 (ground-proven)

struct Sec { uint32_t off, count, row; };
constexpr Sec kSec0  {0x50,     1432,  144};
constexpr Sec kSec2  {0x35230,  2489,  48};
constexpr Sec kSec3  {0x524F0,  3578,  32};
constexpr Sec kSec5  {0x89E30,  10561, 32};
constexpr Sec kSec8  {0x183F40, 782,   192};
constexpr Sec kSec12 {0x1B0F50, 15304, 96};

// sec0 words 3..33 (+0x0C..+0x87)
constexpr int kW0 = 3, kW1 = 34;
constexpr uint32_t kDrawVanilla[kW1 - kW0] = {
    0xBF800000, 0xBF800000, 0x00000000, 0x00000000, 0x00000000, 0x0000FFFF, 0x3F800000, 0x3F666666,
    0xBF800000, 0x60000000, 0x00000000, 0x00000000, 0x00000000, 0x00040000, 0x00000000, 0x00000000,
    0x00000000, 0x02040008, 0x00008000, 0x04000040, 0x00040000, 0x00000000, 0x00004000, 0x00400008,
    0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x1686E5ED, 0x0008FFFF, 0x00000035};
constexpr uint32_t kTmplVanilla[kW1 - kW0] = {
    0xBF800000, 0xBF800000, 0x00000000, 0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0x3F800000, 0x3F800000,
    0xBF800000, 0x64000041, 0x00000400, 0x00000040, 0x00000000, 0x00000001, 0x00000000, 0x00000000,
    0x00000000, 0x0200100A, 0x00000000, 0x00000040, 0x00000000, 0x00000000, 0x00001000, 0x00400000,
    0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x0001C168, 0xFFFFFFFF, 0xFFFFFFFF};
// Aim action 14000 (0x7C509706), vanilla sec0 words 3..33. Never written by any patch (read-only reference).
constexpr uint32_t kAimRecVanilla[kW1 - kW0] = {
    0xBF800000, 0xBF800000, 0x00000000, 0x40C00000, 0xFFFF0000, 0xFFFFFFFF, 0x3F800000, 0x3F800000,
    0xBF800000, 0x64040041, 0x00000400, 0x00000041, 0x00000000, 0x00008001, 0x00000000, 0x00000000,
    0x00000000, 0x0200010A, 0x00000004, 0x00000040, 0x00000000, 0x00004000, 0x00001000, 0x00000000,
    0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x00000151, 0xFFFFFFFF, 0x000003EB};
// Round 8: the GROUND template written to the hosts 14030 (draw) and, optionally, 14010 (fire).
// Words 3..30 (+0x0C..+0x7B: blend, turn rate 6 deg, move/turn window, flag qwords +0x30..+0x6F) = 14000's,
// the stance that stayed planted in every test-6 aim (it is left only by locomotion: 0x7C509706 -> 0x15EC).
// It carries the three "ground idle" bits that idle 10000, 14000/14001 and every locomotion record share and
// that the whole TS-fire class 14002..14015 lacks: +0x38 bit 0, +0x40 bit 15, +0x54 bit 2.
// Words 31..33 (+0x7C group 0x1C168, +0x80, +0x84) = 14010's, i.e. exactly what 14030 carried in round 7
// (14000's own group 0x151 is not shared, so no StartActionByGroup(0x151) can ever pick a host instead of 14000).
// Evidence that 14010's own class is NOT a ground class: test 6, every un-interrupted standing 14010 was
// followed ~280 ms later by ODM-wire family actions 10202 / 10208 (0x0D049B06 / 0x85832BB5, class 0x60000001,
// +0x40 bit 18 = the ODM bit); round 7 gave 14030 that class and the user reports "flies in the air" on draw.
constexpr uint32_t kGroundTmpl[kW1 - kW0] = {
    0xBF800000, 0xBF800000, 0x00000000, 0x40C00000, 0xFFFF0000, 0xFFFFFFFF, 0x3F800000, 0x3F800000,
    0xBF800000, 0x64040041, 0x00000400, 0x00000041, 0x00000000, 0x00008001, 0x00000000, 0x00000000,
    0x00000000, 0x0200010A, 0x00000004, 0x00000040, 0x00000000, 0x00004000, 0x00001000, 0x00000000,
    0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x0001C168, 0xFFFFFFFF, 0xFFFFFFFF};
constexpr uint32_t kFireKey = 0xAB7E0EC0u;   // 14010 (fire host)

// sec4 (0x6E440, 1414 x 80 B, one row per action, word 0 = key). 14030's row carries the ODM-anchor family
// value 0x65 (only 10200/10201/10210/10211/10365/10370/10375/10376/10425/14020/14025/14030 have it) with the
// frame window 0..40 (the anchor pairs split their windows: 10200 0..24 -> 10201 24..end). Round 8 writes
// idle 10000's values (word 2 = 0, words 4/5 = -1/-1: no window), the only change to that row.
constexpr Sec kSec4 {0x6E440, 1414, 80};
constexpr uint32_t kDrawSec4Vanilla[20] = {
    kDrawKey, 0, 0x65, 0xFFFFFFFF, 0x00000000, 0x42200000, 0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000,
    0, 0, 0, 0xFFFFFFFF, 0x3F800000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFF, 0, 0};
constexpr uint32_t kDrawSec4Ground[20] = {   // = idle 10000's row with the key of 14030
    kDrawKey, 0, 0, 0xFFFFFFFF, 0xBF800000, 0xBF800000, 0x3F800000, 0x3F800000, 0x3F800000, 0x3F800000,
    0, 0, 0, 0xFFFFFFFF, 0x3F800000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFF, 0, 0};

constexpr uint32_t kDrawUnit = 0x081A94D1u;
constexpr float kNever = 9999.0f;

// vanilla 14030 event rows: (track idx, type) in file order
constexpr uint32_t kEvIdx[5]  = {0, 0, 1, 1, 2};
constexpr uint32_t kEvType[5] = {0x39, 0x3C, 0x3C, 0x3C, 0x1B};

inline uint32_t U32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline float F32(const uint8_t* p) { float v; std::memcpy(&v, p, 4); return v; }
inline void W32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }
inline void WF(uint8_t* p, float v) { std::memcpy(p, &v, 4); }
inline uint8_t* Row(uint8_t* buf, const Sec& s, uint32_t i) { return buf + s.off + 16 + static_cast<size_t>(i) * s.row; }

bool WordsEq(const uint8_t* rec, const uint32_t* w) {
    for (int i = kW0; i < kW1; ++i) if (U32(rec + i * 4) != w[i - kW0]) return false;
    return true;
}

// Canonical no-op event: type 0 = channel time-scale window, rate 1.0 (dt * 1.0), same filler as vanilla
// type-0 rows (541 of them in this file).
void WriteNoopEvent(uint8_t* r) {
    W32(r + 0x08, 0);
    WF(r + 0x0C, 0.0f);
    WF(r + 0x10, 1.0f);
    for (int o = 0x14; o <= 0x1C; o += 4) W32(r + o, 0xFFFFFFFFu);
    WF(r + 0x20, 1.0f);
    for (int o = 0x24; o <= 0x3C; o += 4) W32(r + o, 0);
    for (int o = 0x40; o <= 0x4C; o += 4) W32(r + o, 0xFFFFFFFFu);
    WF(r + 0x50, -1.0f);
    WF(r + 0x54, -1.0f);
    W32(r + 0x58, 0);
    W32(r + 0x5C, 0);
}

bool IsNoopEvent(const uint8_t* r) {
    uint8_t tmp[96];
    std::memcpy(tmp, r, 96);
    WriteNoopEvent(tmp);
    return std::memcmp(tmp, r, 96) == 0;
}

} // namespace

bool EquipDrawActionPatched() {
    return g_drawPatched.load(std::memory_order_acquire);
}

bool EquipAimModeSwitchPatched() {
    return g_aimPatched.load(std::memory_order_acquire);
}

// ---- [Round 9] ground-stance table -------------------------------------------------------------------------
// sec0 record word +0x30 (copied to the action-list entry at +0xA0 by the entry builder 0x14299D120:
// "mov rax,[rdi+30h]; mov [rbx+0A0h],rax") carries bits 18/19 (0xC0000) on exactly the ground idle / walk /
// run / turn / stop / landing records of M0000 (88 of 1432: 10000-10105, 10150-10175, 10391-10393, 10460,
// 11675, 11705, 14000/14001, ...) and on none of the ODM (12xxx, 10200-10425), jump (11010-11020), fall
// (10110-10125, 10185), swing-exit (10455) or TS-fire (14002-14015) records. Read-only; built once from the
// decrypted buffer the decrypt hook hands to PatchEquipActionData.
namespace {
constexpr uint32_t kGroundBits = 0x000C0000u;
constexpr int kMaxGroundKeys = 256;
uint32_t g_groundKeys[kMaxGroundKeys] = {};
std::atomic<int> g_groundCount{-1};   // -1 = not built

void BuildGroundStanceTable(const uint8_t* buf) {
    if (g_groundCount.load(std::memory_order_acquire) >= 0) return;
    int n = 0;
    bool overflow = false;
    for (uint32_t i = 0; i < kSec0.count; ++i) {
        const uint8_t* r = buf + kSec0.off + 16 + static_cast<size_t>(i) * kSec0.row;
        if ((U32(r + 0x30) & kGroundBits) == 0) continue;
        if (n >= kMaxGroundKeys) { overflow = true; break; }
        g_groundKeys[n++] = U32(r);
    }
    if (overflow || n == 0) {
        Log("[EquipData] ground-stance table not built (%d keys%s) -> ground checks stay off", n,
            overflow ? ", overflow" : "");
        return;
    }
    g_groundCount.store(n, std::memory_order_release);
    Log("[EquipData] ground-stance table: %d action keys (sec0 +0x30 bits 18|19) -> RPG aim/fire/draw motion only "
        "from these (or the RPG hosts)", n);
}
} // namespace

int EquipGroundStanceKey(uint32_t key) {
    const int n = g_groundCount.load(std::memory_order_acquire);
    if (n < 0) return -1;
    for (int i = 0; i < n; ++i) {
        if (g_groundKeys[i] == key) return 1;
    }
    return 0;
}

namespace {

// Aim action 14000 (0x7C509706) carries event 0x64 at frame 90 (1.5 s after the action starts), param 2,
// group 0x1C23E. Event switch case 0x64 (0x142AB1D9B) calls 0x142AA53C0 = SetActionMode, which writes
// byte [ac+0x185C]: the player is moved into action mode 2 (unit d3[85], group 0x1C23E -> actions
// 0x186CB/0xD2943EF0, motions 100043/100057, then 0x186CC = 100044, 103700 ...). Mode 2 refuses every
// mode-0 action (draw, fire, reaim) and plays the vanilla TS motions the user sees as "falling". The aim
// action keeps running after aim exit / stow (no exit action), so any 14000 older than 1.5 s triggers it.
// Fix: turn that single row into a rate-1.0 no-op (same canonical row as the 14030 events).
constexpr uint32_t kAimKey = 0x7C509706u;
constexpr uint32_t kAimModeEvent[24] = {
    kAimKey, 0, 0x64, 0x42B40000, 0xBF800000, 2, 0x1C23E, 0xFFFFFFFF, 0, 0, 0, 0, 0, 0, 0, 0,
    0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xBF800000, 0xBF800000, 0, 0};

// The two sec12 rows of 14000, by their track index (+4): idx 0 = event 0x64 (mode switch), idx 1 = event 0x3B
// (status 0x114). Returns false unless there are exactly two rows with indices 0 and 1.
bool FindAimEvents(uint8_t* buf, uint8_t*& ev0, uint8_t*& ev1, int& nAim) {
    ev0 = ev1 = nullptr;
    nAim = 0;
    for (uint32_t i = 0; i < kSec12.count; ++i) {
        uint8_t* r = Row(buf, kSec12, i);
        if (U32(r) != kAimKey) continue;
        ++nAim;
        if (U32(r + 4) == 0 && !ev0) ev0 = r;
        else if (U32(r + 4) == 1 && !ev1) ev1 = r;
    }
    return nAim == 2 && ev0 && ev1;
}

bool PatchAimModeSwitch(uint8_t* buf) {
    uint8_t* hit = nullptr;
    uint8_t* other = nullptr;
    int nAim = 0;
    if (!FindAimEvents(buf, hit, other, nAim)) {
        Log("[EquipData] aim 14000 events unexpected (%d rows) -> aim patch skipped", nAim);
        return false;
    }
    if (IsNoopEvent(hit)) {
        Log("[EquipData] Aim action 14000 mode-2 switch already removed");
        return true;
    }
    for (int i = 0; i < 24; ++i) {
        if (U32(hit + i * 4) != kAimModeEvent[i]) {
            Log("[EquipData] aim 14000 mode-switch event word %d = 0x%08X (expected 0x%08X) -> aim patch skipped",
                i, U32(hit + i * 4), kAimModeEvent[i]);
            return false;
        }
    }
    WriteNoopEvent(hit);
    Log("[EquipData] Aim action 14000 (0x7C509706): event 0x64 'set action mode 2' at frame 90 -> rate-1.0 no-op");
    return true;
}

// Aim stance window (option aimNoMoveStance). sec3 rows are typed per-action time windows: the builder
// 0x14299CF60 copies type (+0) and key (+4) and converts the three floats +8/+0xC/+0x10 from frames to
// seconds (x 1/60; a negative value becomes -1 = unset); at runtime they hang off the action entry at +0xF0
// (helpers 0x14299CFD0 / 0x14299D020 search them by type and test the time against [+8, +0xC]). 14000 is
// the only action with a type-6 window that opens at frame 130 (2.17 s) and never closes (14004: frame
// 160; 1245 of 1276 type-6 rows are unset; 14010's is unset). Unsetting it makes 14000's sec3 rows equal
// 14010's. Its turn rate (sec0 +0x18 = 6 deg) and its move/turn window (sec0 +0x1C) are not touched.
constexpr float kAimType6Vanilla = 130.0f;

bool PatchAimStanceWindow(uint8_t* buf) {
    uint8_t* rows[2] = {};
    int n = 0;
    for (uint32_t i = 0; i < kSec3.count; ++i) {
        uint8_t* r = Row(buf, kSec3, i);
        if (U32(r + 4) != kAimKey) continue;
        if (n < 2) rows[n] = r;
        ++n;
    }
    // vanilla: {type 0: -1,-1,-1,0,0,0} {type 6: 130,-1,-1,0,0,0}; patched: type 6 first float -1
    auto tail = [](const uint8_t* r) {
        return F32(r + 0x0C) == -1.0f && F32(r + 0x10) == -1.0f && U32(r + 0x14) == 0 && U32(r + 0x18) == 0 &&
               U32(r + 0x1C) == 0;
    };
    if (n != 2 || U32(rows[0]) != 0 || F32(rows[0] + 8) != -1.0f || !tail(rows[0]) || U32(rows[1]) != 6 ||
        !tail(rows[1]) || !(F32(rows[1] + 8) == kAimType6Vanilla || F32(rows[1] + 8) == -1.0f)) {
        Log("[EquipData] sec3 rows of aim 14000 unexpected (%d rows) -> aim stance patch skipped", n);
        return false;
    }
    if (F32(rows[1] + 8) == -1.0f) {
        Log("[EquipData] Aim action 14000 sec3 type-6 window already unset");
        return true;
    }
    WF(rows[1] + 8, -1.0f);
    Log("[EquipData] Aim action 14000: sec3 type-6 window (opens at frame 130 = 2.17 s, open-ended) -> unset "
        "(-1, as 14010); turn rate kept");
    return true;
}

// Part 6 (option aimDropFocusStatus, round 8): 14000's second event (idx 1) is type 0x3B with status id 0x114 from
// frame 0 to the end of the action. Exactly four 0x3B rows in this file set 0x114, all in the vanilla Thunder Spear
// aim/focus family: 14000, 14001, 14002, 14003 (the 0x3B statuses of other families are shared by hundreds of
// rows: 0x18C x397, 0xB3 x286, ...). sec6 command rows gated by 0x114: 14000's row 158 (group 0x9AF3B1E0), 14001's
// row 2091 and the channel-1 rows 1026..1032 (group 0x114, from 0xB54). Neither 14010 nor 14030 has any event
// like it. The row becomes the canonical rate-1.0 no-op (same as parts 1/2); 14001..14003 are not touched.
constexpr uint32_t kAimFocusEvent[24] = {
    kAimKey, 1, 0x3B, 0, 0xBF800000, 0x114, 0xFFFFFFFF, 0xFFFFFFFF, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 0x114, 0xFFFFFFFF, 0xBF800000, 0xBF800000, 0, 0};

bool PatchAimFocusStatus(uint8_t* buf) {
    uint8_t* ev0 = nullptr;
    uint8_t* ev1 = nullptr;
    int nAim = 0;
    if (!FindAimEvents(buf, ev0, ev1, nAim)) {
        Log("[EquipData] aim 14000 events unexpected (%d rows) -> focus-status patch skipped", nAim);
        return false;
    }
    if (IsNoopEvent(ev1)) {
        Log("[EquipData] Aim action 14000 focus status 0x114 already removed");
        return true;
    }
    for (int i = 0; i < 24; ++i) {
        if (U32(ev1 + i * 4) != kAimFocusEvent[i]) {
            Log("[EquipData] aim 14000 status event word %d = 0x%08X (expected 0x%08X) -> focus-status patch skipped",
                i, U32(ev1 + i * 4), kAimFocusEvent[i]);
            return false;
        }
    }
    WriteNoopEvent(ev1);
    Log("[EquipData] Aim action 14000: event 0x3B 'status 0x114' (vanilla TS focus) -> rate-1.0 no-op");
    return true;
}

// Locates the sec0 record of `key`; nullptr if absent or present twice.
uint8_t* FindRec(uint8_t* buf, uint32_t key) {
    uint8_t* hit = nullptr;
    for (uint32_t i = 0; i < kSec0.count; ++i) {
        uint8_t* r = Row(buf, kSec0, i);
        if (U32(r) != key) continue;
        if (hit) return nullptr;
        hit = r;
    }
    return hit;
}

// Part 5 (option fireHostGroundClass, round 8): the fire host 14010 gets the same ground template as the draw
// (its key, motion, sec2 rocket row (decrypt_hook AddFireHostSpawnRow), sec3/4/5/8/15 rows stay untouched).
bool PatchFireHostClass(uint8_t* buf) {
    uint8_t* rec = FindRec(buf, kFireKey);
    if (!rec || U32(rec + 4) != 0xFFFFFFFFu || (U32(rec + 0x88) & 0xFFFFu) != 14010u) {
        Log("[EquipData] sec0 record 14010 not found / unexpected -> fire-host class patch skipped");
        return false;
    }
    if (WordsEq(rec, kGroundTmpl)) {
        Log("[EquipData] Fire host 14010 already has the ground class");
        return true;
    }
    if (!WordsEq(rec, kTmplVanilla)) {
        Log("[EquipData] sec0 record 14010 has unexpected bytes -> fire-host class patch skipped");
        return false;
    }
    for (int i = kW0; i < kW1; ++i) W32(rec + i * 4, kGroundTmpl[i - kW0]);
    Log("[EquipData] Fire host 14010 (0xAB7E0EC0): sec0 class/flags -> ground template (14000 stance class, group "
        "0x1C168 kept); rocket spawn row and motion untouched");
    return true;
}

// Part 1b (round 8): 14030's sec4 row -> idle 10000's values (no ODM-anchor window).
bool PatchDrawSec4(uint8_t* buf) {
    uint8_t* hit = nullptr;
    int n = 0;
    for (uint32_t i = 0; i < kSec4.count; ++i) {
        uint8_t* r = Row(buf, kSec4, i);
        if (U32(r) != kDrawKey) continue;
        hit = r;
        ++n;
    }
    auto eq = [](const uint8_t* r, const uint32_t* w) {
        for (int i = 0; i < 20; ++i) if (U32(r + i * 4) != w[i]) return false;
        return true;
    };
    if (n != 1 || !hit) {
        Log("[EquipData] sec4 rows of 14030 unexpected (%d) -> draw sec4 patch skipped", n);
        return false;
    }
    if (eq(hit, kDrawSec4Ground)) {
        Log("[EquipData] Draw 14030 sec4 row already neutral");
        return true;
    }
    if (!eq(hit, kDrawSec4Vanilla)) {
        Log("[EquipData] sec4 row of 14030 has unexpected bytes -> draw sec4 patch skipped");
        return false;
    }
    for (int i = 0; i < 20; ++i) W32(hit + i * 4, kDrawSec4Ground[i]);
    Log("[EquipData] Draw 14030: sec4 row (ODM-anchor value 0x65, window frames 0..40) -> idle 10000's (0, no window)");
    return true;
}

// Test 6: 15-31 ms after the draw 14030 started, channel 0 switched to 14060 (0x8AE6D7B9, ODM/TS landing
// family, next = 14075) and stayed there until the stow: the player fell. Cause: sec8 transition row 546
// (file 0x19D8D0; group 0x2F1AE1AF, +0x10 to = 14060, +0x14 from = 14030, condition slot +0x40..: type 0,
// id 3). Direction +0x14 -> +0x10 is confirmed by the trace (14030 -> 14060, 10202 -> 10203). Its condition
// is true on the ground, so the TS-in-air "landing" transition fires at once.
// Engine (0x142ABFC00): channel 0's current action entry holds its transitions in a vector at
// entry+0xD8; each one is taken only if its from-key copy [tr+0xE0] == the current action key, then
// 0x142ACBD20 / 0x142ACB880 evaluate its condition slots. sec0 is not involved (14030's sec0 words already
// equal 14010's, yet the transition still fired), so the binding is by from-key.
// Fix: the row's from-key 14030 -> 14045 (0x83A9423A). The row becomes byte-identical to its sibling row
// 544 (14045 -> 14060, same group, same condition), so the set of distinct transitions is a strict subset of
// vanilla: 14030 loses its only sec8 row, 14045 gets an exact duplicate (vanilla already has duplicate rows,
// e.g. group 0x10936B31 x3). No row is added, removed or moved. A buffer bound the old way still sees the
// from-key mismatch at [tr+0xE0], so 14030 cannot take this row either way.
constexpr uint32_t kFrom14045 = 0x83A9423Au;
constexpr uint32_t kLandRow[48] = {   // vanilla row 546 with word 5 (from) = 0 placeholder
    0x00000000, 0x2F1AE1AF, 0x00000000, 0x00000000, 0x8AE6D7B9, 0x00000000, 0xFFFFFFFF, 0xBF800000,
    0xBF800000, 0xBF800000, 0x00000000, 0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF,
    0x00000000, 0xFFFFFFFF, 0x00000003, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xBF800000, 0xBF800000,
    0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xBF800000, 0xBF800000, 0xFFFFFFFF, 0xFFFFFFFF,
    0xFFFFFFFF, 0xFFFFFFFF, 0xBF800000, 0xBF800000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF,
    0xBF800000, 0xBF800000, 0x42C80000, 0x42C80000, 0x00000000, 0x00000000, 0x00000000, 0x00000000};

bool IsLandRow(const uint8_t* r, uint32_t from) {
    for (int i = 0; i < 48; ++i) {
        if (U32(r + i * 4) != (i == 5 ? from : kLandRow[i])) return false;
    }
    return true;
}

bool PatchDrawTransition(uint8_t* buf) {
    uint8_t* r30 = nullptr;
    uint8_t* r45[2] = {};
    int n30 = 0, n45 = 0;
    for (uint32_t i = 0; i < kSec8.count; ++i) {
        uint8_t* r = Row(buf, kSec8, i);
        const uint32_t from = U32(r + 0x14);
        if (from == kDrawKey) {
            r30 = r;
            ++n30;
        } else if (from == kFrom14045) {
            if (n45 < 2) r45[n45] = r;
            ++n45;
        }
    }
    if (n30 == 0 && n45 == 2 && IsLandRow(r45[0], kFrom14045) && IsLandRow(r45[1], kFrom14045)) {
        Log("[EquipData] Draw 14030 -> 14060 landing transition already removed");
        return true;
    }
    if (n30 != 1 || n45 != 1 || !IsLandRow(r30, kDrawKey) || !IsLandRow(r45[0], kFrom14045)) {
        Log("[EquipData] sec8 transitions of 14030/14045 unexpected (%d/%d rows) -> transition patch skipped",
            n30, n45);
        return false;
    }
    W32(r30 + 0x14, kFrom14045);
    Log("[EquipData] Draw 14030: sec8 row %u (grp 0x2F1AE1AF, 14030 -> 14060 'landing', cond id 3) -> duplicate of "
        "row %u (14045 -> 14060); 14030 has no sec8 transition now",
        static_cast<unsigned>((r30 - Row(buf, kSec8, 0)) / kSec8.row),
        static_cast<unsigned>((r45[0] - Row(buf, kSec8, 0)) / kSec8.row));
    return true;
}

bool PatchDrawAction(uint8_t* buf);

} // namespace

bool PatchEquipActionData(uint8_t* buf, uint32_t len) {
    const auto& cfg = GetConfig();
    if (!buf || len != kLen) return false;

    // ---- fingerprint (same layout C's PatchSoldierActionData checks, plus the sections used here)
    if (U32(buf) != 16 || U32(buf + 4) != kSec0.off || U32(buf + 12) != kSec2.off || U32(buf + 16) != kSec3.off ||
        U32(buf + 24) != kSec5.off || U32(buf + 36) != kSec8.off || U32(buf + 52) != kSec12.off) {
        Log("[EquipData] ActionData-sized buffer: section table mismatch -> draw patch skipped");
        return false;
    }
    if (U32(buf + 20) != kSec4.off) {
        Log("[EquipData] ActionData-sized buffer: sec4 offset mismatch -> draw patch skipped");
        return false;
    }
    for (const Sec* s : {&kSec0, &kSec2, &kSec3, &kSec4, &kSec5, &kSec8, &kSec12}) {
        if (U32(buf + s->off) != s->count || s->off + 16 + static_cast<uint64_t>(s->count) * s->row > len) {
            Log("[EquipData] ActionData section @0x%X count %u != %u -> draw patch skipped", s->off,
                U32(buf + s->off), s->count);
            return false;
        }
    }

    BuildGroundStanceTable(buf);            // [Round 9] read-only, independent of the patch switches below
    if (!cfg.enableDataPatch) return false;
    if (!cfg.drawDataPatch) return false;   // [Equip] DrawDataPatch gates all parts
    // Independent parts: one failing its byte check does not block the others. 14030 is only used as the
    // draw action (EquipDrawActionPatched) when both of its parts hold; otherwise EquipEngine falls back to 14000.
    const bool d = PatchDrawAction(buf);
    const bool d4 = PatchDrawSec4(buf);
    const bool t = PatchDrawTransition(buf);
    const bool a = PatchAimModeSwitch(buf);
    const bool s = !g_aimNoMoveStance.load(std::memory_order_acquire) || PatchAimStanceWindow(buf);
    const bool f = !g_fireHostGround.load(std::memory_order_acquire) || PatchFireHostClass(buf);
    const bool fo = !g_aimDropFocus.load(std::memory_order_acquire) || PatchAimFocusStatus(buf);
    if (d && d4 && t) g_drawPatched.store(true, std::memory_order_release);
    if (a) g_aimPatched.store(true, std::memory_order_release);
    return d && d4 && t && a && s && f && fo;
}

void SetEquipDataPatchOptions(const EquipDataPatchOptions& opt) {
    g_aimNoMoveStance.store(opt.aimNoMoveStance, std::memory_order_release);
    g_fireHostGround.store(opt.fireHostGroundClass, std::memory_order_release);
    g_aimDropFocus.store(opt.aimDropFocusStatus, std::memory_order_release);
}

namespace {

bool PatchDrawAction(uint8_t* buf) {
    // ---- locate + verify (no writes yet)
    // Round 8: the template is the ground template (14000's stance class), no longer 14010's class. 14000's
    // record is the read-only witness that the build's template matches this file.
    uint8_t* recDraw = FindRec(buf, kDrawKey);
    uint8_t* recAim = FindRec(buf, kAimKey);
    uint8_t* recFire = FindRec(buf, kTmplKey);
    if (!recDraw || !recAim || !recFire || !WordsEq(recAim, kAimRecVanilla) ||
        !(WordsEq(recFire, kTmplVanilla) || WordsEq(recFire, kGroundTmpl)) ||
        U32(recDraw + 4) != 0xFFFFFFFFu || U32(recDraw + 0x88) != 14030u) {
        Log("[EquipData] sec0 records 14030/14000/14010 not found or not vanilla (draw=%p aim=%p fire=%p) -> skipped",
            static_cast<void*>(recDraw), static_cast<void*>(recAim), static_cast<void*>(recFire));
        return false;
    }
    const bool s0Done = WordsEq(recDraw, kGroundTmpl);
    // vanilla, or the round-7 state (14010's class) -> both are upgraded to the ground template
    if (!s0Done && !WordsEq(recDraw, kDrawVanilla) && !WordsEq(recDraw, kTmplVanilla)) {
        Log("[EquipData] sec0 record 14030 has unexpected bytes -> skipped");
        return false;
    }

    uint8_t* spawn = nullptr;
    int spawnRows = 0;
    for (uint32_t i = 0; i < kSec2.count; ++i) {
        uint8_t* r = Row(buf, kSec2, i);
        if (U32(r) != kDrawKey) continue;
        ++spawnRows;
        if (U32(r + 8) == kDrawUnit) spawn = r;
    }
    if (spawnRows != 1 || !spawn || !(F32(spawn + 0x0C) == 0.0f || F32(spawn + 0x0C) == kNever)) {
        Log("[EquipData] sec2 rows of 14030 unexpected (%d rows) -> skipped", spawnRows);
        return false;
    }
    const bool s2Done = F32(spawn + 0x0C) == kNever;

    uint8_t* s3[3] = {};
    int n3 = 0;
    for (uint32_t i = 0; i < kSec3.count; ++i) {
        uint8_t* r = Row(buf, kSec3, i);
        if (U32(r + 4) != kDrawKey) continue;
        if (n3 < 3) s3[n3] = r;
        ++n3;
    }
    // vanilla types 0,4,6; patched 0,0,6
    if (n3 != 3 || U32(s3[0]) != 0 || U32(s3[2]) != 6 || (U32(s3[1]) != 4 && U32(s3[1]) != 0) ||
        std::memcmp(s3[0] + 8, s3[1] + 8, 24) != 0) {
        Log("[EquipData] sec3 rows of 14030 unexpected (%d rows) -> skipped", n3);
        return false;
    }
    const bool s3Done = U32(s3[1]) == 0;

    uint8_t* s5 = nullptr;
    int n5 = 0;
    for (uint32_t i = 0; i < kSec5.count; ++i) {
        uint8_t* r = Row(buf, kSec5, i);
        if (U32(r) != kDrawKey) continue;
        ++n5;
        if (U32(r + 8) == 4) s5 = r;
    }
    if (n5 != 9 || !s5 || (U32(s5 + 4) != 0x3C && U32(s5 + 4) != 0x68)) {
        Log("[EquipData] sec5 rows of 14030 unexpected (%d rows) -> skipped", n5);
        return false;
    }
    const bool s5Done = U32(s5 + 4) == 0x68;

    uint8_t* ev[5] = {};
    int n12 = 0;
    bool evVanilla = true, evDone = true;
    for (uint32_t i = 0; i < kSec12.count; ++i) {
        uint8_t* r = Row(buf, kSec12, i);
        if (U32(r) != kDrawKey) continue;
        if (n12 < 5) {
            ev[n12] = r;
            if (U32(r + 4) != kEvIdx[n12] || U32(r + 8) != kEvType[n12]) evVanilla = false;
            if (U32(r + 4) != kEvIdx[n12] || !IsNoopEvent(r)) evDone = false;
        }
        ++n12;
    }
    if (n12 != 5 || !(evVanilla || evDone)) {
        Log("[EquipData] sec12 events of 14030 unexpected (%d rows) -> skipped", n12);
        return false;
    }

    if (s0Done && s2Done && s3Done && s5Done && evDone) {
        Log("[EquipData] Draw action 14030 (0xAC8CAFCE) ActionData already ground-safe");
        return true;
    }

    // ---- apply
    for (int i = kW0; i < kW1; ++i) W32(recDraw + i * 4, kGroundTmpl[i - kW0]);
    WF(spawn + 0x0C, kNever);
    W32(s3[1], 0);
    W32(s5 + 4, 0x68);
    for (uint8_t* r : ev) WriteNoopEvent(r);

    Log("[EquipData] Draw action 14030 (0xAC8CAFCE) made ground-safe: sec0 class/flags <- ground template (14000 "
        "stance class, group 0x1C168), sec2 unit 0x081A94D1 -> frame 9999, sec3 type-4 row -> 0, sec5 0x3C -> 0x68, "
        "5 events (0x39/0x3C x3/0x1B) -> rate-1.0 no-ops; motion stays 14030");
    return true;
}

} // namespace

} // namespace rpg7
