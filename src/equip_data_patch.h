#pragma once

#include <cstdint>

namespace rpg7 {

// Agent A: makes the draw action 14030 (key 0xAC8CAFCE) safe on the ground.
//
// Call on the decrypted M0000_SOLDIER_MALE ActionData buffer (d3[75], 3,369,312 B), inside the decrypt
// hook, before or after PatchSoldierActionData (order-independent: rows are found by key, no row is added,
// removed or re-sorted, and no row PatchSoldierActionData touches is changed).
//
// Vanilla 14030 belongs to the ODM wire/anchor action family (10200-10425, 14020-14075: same sec0 flag
// class, sec3 type-4 row, sec2 frame-0 unit, events 0x39/0x3C/0x1B). Started on the ground it throws the
// player into the fall. The patch gives 14030 exactly the ActionData of the ground-proven fire action 14010
// (0xAB7E0EC0) while keeping its own key and motion (G1A 14030 = Agent A's draw clip):
//   sec0  record words +0x0C..+0x87 <- 14010's (flags, blend, group, special = -1)
//   sec2  unit 0x081A94D1 row        -> frame 9999 (never reached)
//   sec3  type-4 row                 -> type 0 (duplicate of its own type-0 row, identical payload)
//   sec5  row b=4 action 0x3C        -> 0x68 (14010 / 14000 value)
//   sec12 5 event rows               -> type 0 time-scale rows with rate 1.0 (no-op)
// Part 2 (test 5): aim action 14000 (0x7C509706) event 0x64 at frame 90 = SetActionMode(2) (event case
// 0x142AB1D9B -> 0x142AA53C0 writes [ac+0x185C]); that single row becomes the same no-op. Without it any
// aim/reaim older than 1.5 s drops the player into action mode 2 (vanilla TS motions 100043/100044/
// 103700..., "falls"; draw/fire/reaim refused).
// Part 3 (test 6): sec8 transition row 546 (group 0x2F1AE1AF, +0x14 from 14030 -> +0x10 to 14060, the
// ODM/TS "landing" action, condition id 3 = true on the ground) switched channel 0 to 14060 15-31 ms after
// every draw. Its from-key becomes 14045 (0x83A9423A), so the row is a byte-identical duplicate of row 544
// (14045 -> 14060); 14030 has no sec8 transition left. The engine binds transitions by from-key (runtime
// check [tr+0xE0] == current action key at 0x142ABFC0A), so this is effective however the list was built.
// Part 4 (option aimNoMoveStance, default on): 14000's sec3 type-6 window start 130.0 -> -1.0 (see below).
// Round 8: part 1 now writes the GROUND template (14000's stance class words 3..30 + 14010's group words
// 31..33) instead of 14010's class (14010's class is the airborne TS-fire class: user "flies in the air");
// part 1b: 14030's sec4 row (ODM-anchor value 0x65, window 0..40) -> idle 10000's values;
// part 5 (option): 14010 sec0 class -> ground template; part 6 (option): 14000 event 0x3B status 0x114 -> no-op.
// All parts are independent (one failing does not block the others); return = all enabled parts applied.
// EquipDrawActionPatched() requires parts 1, 1b and 3 (else EquipEngine draws with 14000).
// Fail-closed: every row is byte-verified as vanilla or already patched before anything is written;
// any mismatch -> log, write nothing, return false. Idempotent (re-decrypt -> "already patched", true).
bool PatchEquipActionData(uint8_t* buf, uint32_t len);

// Options for PatchEquipActionData (set before the ActionData is decrypted; read on every call).
struct EquipDataPatchOptions {
    // Part 4: unset aim action 14000's sec3 type-6 time window (opens at frame 130 = 2.17 s, never closes;
    // 14010 has it unset). Turn rate and move window in sec0 are kept. INI [Equip] AimNoMoveStance.
    bool aimNoMoveStance = true;
    // Part 5 (round 8): fire host 14010 sec0 class -> the ground template (see equip_data_patch.cpp).
    // INI [Equip] FireHostGroundClass.
    bool fireHostGroundClass = true;
    // Part 6 (round 8): aim 14000 event 0x3B 'status 0x114' (vanilla TS focus) -> no-op.
    // INI [Equip] AimDropFocusStatus.
    bool aimDropFocusStatus = true;
};
void SetEquipDataPatchOptions(const EquipDataPatchOptions& opt);

// True once the 14030 data part and the 14030 -> 14060 transition part both succeeded (or found the
// buffer already patched).
bool EquipDrawActionPatched();

// True once the 14000 mode-switch event was neutralised (or found already neutralised).
bool EquipAimModeSwitchPatched();

// [Round 9] Ground-stance class of an action key, from the decrypted M0000 ActionData (sec0 +0x30 bits 18|19,
// set only on idle / walk / run / turn / stop / landing records and the aim stance 14000/14001; never on ODM,
// jump, fall or TS-fire records). 1 = ground stance, 0 = not a ground stance, -1 = table not built yet
// (PatchEquipActionData has not seen the ActionData; callers must then keep the old behaviour).
int EquipGroundStanceKey(uint32_t key);

} // namespace rpg7
