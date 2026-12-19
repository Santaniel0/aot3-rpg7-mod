#pragma once

#include <windows.h>
#include <cstdint>

namespace rpg7 {

bool InstallGroundMotion(HMODULE exe);
// After StartAction, not on input: only a confirmed local channel-0 request may change playback.
void NoteGroundMotionRequest(void* actor, uint8_t* ac, uint32_t key);

} // namespace rpg7
