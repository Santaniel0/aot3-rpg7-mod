#pragma once
#include <cstdint>
namespace rpg7 {
// Called from the mod's worker tick loop (~every 5-16 ms, NOT the game thread). Cheap when nothing changes.
void ActionTrace_Tick(uint64_t nowMs);
// Optional: mark an event (e.g. "draw queued 0xAC8CAFCE") so following transitions are logged relative to it.
void ActionTrace_Mark(const char* what, uint64_t nowMs);
}
