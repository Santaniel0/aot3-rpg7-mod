#pragma once

#include <windows.h>
#include <cstdint>

namespace rpg7 {

// Self-blast guard: the local player is not hit (no damage, no knockback, no reaction) by the blast of
// their OWN RPG rocket.
//
// Hook: the per-actor hit-queue pre-pass 0x142A79510(queue, -, targetActor), called exactly once per
// actor per frame from the hit processor 0x142A76A90 (at 0x142A77089), after every push into the queue
// and right before the apply loop. For the local player only, queue entries whose attacker is an
// RPG/Thunder Spear chain bullet (or carries the TS-blast AttackData flag) AND whose owner handle is the
// player are neutralised by zeroing the entry's attacker handle: the engine's own "attacker gone" path
// then skips the entry (0x142A771C5 -> 0x142A78A13). Titans and every other actor are untouched.
//
// Fails closed: signature mismatch, unreadable memory, a busy queue lock or ModEnabled()==false all
// leave the vanilla behaviour. See research_self_blast.md for the layout and call chain.
bool InstallSelfBlastGuard(HMODULE hExe);

} // namespace rpg7
