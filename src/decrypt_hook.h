#pragma once

#include <windows.h>

namespace rpg7 {

// Installs the x64 inline detour on AOT3.exe's Aot3Crypto_DecryptInPlace (RVA 0x110680).
// Every decrypted .arc asset passes through this hook, letting us hot-patch:
//   1. M0000_SOLDIER_MALE_ActionUnitAttackData.bin (Thunder Spear blasts -> instant head-off / kill)
//   2. M0000_SOLDIER_MALE_ActionUnitBullet.bin     (faster rockets + 2.35x massive explosion VFX)
//   3. M0000_SOLDIER_MALE_ActionUnitCollision.bin  (expanded blast spheres enveloping Head + Nape)
//   4. M0000_SOLDIER_MALE_ActionUnitBulletSub.bin  (crisp 1-frame contact detonation)
//   5. data0[246] EffectDef (78,000 B)            (RPG explosion layers/scales + scaled gore rows 0x4A2..0x4A5)
//   6. GUI TextBin buffers                         ("Громовое копьё" / "Thunder Spear" -> "РПГ-7 «Аргумент»")
bool InstallDecryptHook(HMODULE hExe);

// True once the decrypted M0000 ActionData carries the rocket spawn row on Agent A's fire host action
// 14010 (0xAB7E0EC0) - FxLaunch queues 14010 only then (else the special-41 fire action).
bool ActionDataFireHostReady();

} // namespace rpg7
