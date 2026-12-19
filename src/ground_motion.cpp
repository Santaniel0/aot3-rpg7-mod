#include "ground_motion.h"
#include "equip_data_patch.h"
#include "equip_hook.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"
#include "unlock_hook.h"

#include <atomic>
#include <cstddef>
#include <cstring>

namespace rpg7 {
namespace {

constexpr uint32_t kAim = 0x7C509706, kFire = 0xAB7E0EC0;
constexpr uint16_t kShoulder = 450, kShoulderF = 1076, kIdle = 0, kIdleF = 783;
constexpr uintptr_t kCall = 0x2ABBEAA, kActivate = 0x2ACBEF0;
using ActivateFn = void(__fastcall*)(uint8_t*, void*, int, const void*, uint8_t, void*);
using SetMotionFn = void(__fastcall*)(void*, uint16_t);
using LookupFn = void*(__fastcall*)(void*, uint16_t);
using HeaderFn = const void*(__fastcall*)(void*);
std::atomic<ActivateFn> g_activate{nullptr};
SetMotionFn g_setMotion = nullptr;
LookupFn g_lookup = nullptr;
HeaderFn g_header = nullptr;
uintptr_t g_base = 0;

struct Request {
    void* actor;
    uint8_t* ac;
    uint32_t key, battle, mod;
    uint64_t tick;
};
SRWLOCK g_lock = SRWLOCK_INIT;
Request g_request{};
// [Round 13 review] Mirror of g_request.ac: activations of other actors / with no pending request skip the lock.
std::atomic<uint8_t*> g_pendingAc{nullptr};

// 0x299CE80 converts sec4 to 0x38-byte rows, with the time window in seconds.
// 0x125740 indexes 0x140-byte action entries. Neither shared object may be edited.
struct Motion {
    uint32_t key, layer;
    uint16_t index;
    uint8_t blend, variant;
    float first, last, rate;
    uint8_t rest[0x20];
};
struct Entry {
    uint32_t key;
    uint8_t prefix[0x14];
    const Motion* motion;
    const Motion* secondary;
    uint8_t rest[0x118];
};
static_assert(sizeof(Motion) == 0x38 && offsetof(Motion, first) == 0xC);
static_assert(sizeof(Entry) == 0x140 && offsetof(Entry, motion) == 0x18);

template<class T>
bool Read(uintptr_t address, T& value) {
    SIZE_T got = 0;
    return address >= 0x10000 && address <= 0x7FFFFFFFFFFFULL - sizeof(T) &&
        ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
                          &value, sizeof(T), &got) && got == sizeof(T);
}

// Mirror the character remap at 0x2ACD03A before asking the engine for a resident clip.
bool Table(uintptr_t dm, uintptr_t slotRva, size_t index, uintptr_t& rows) {
    uint32_t slot = 0;
    uintptr_t table = 0, count = 0;
    return Read(g_base + slotRva, slot) && slot < 1024 &&
        Read(dm + 0xA40 + 8 * slot, table) && table && Read(table + 0x10, count) &&
        index < count && Read(table + 0x20, rows) && rows;
}

// data0[7] is a fixed 8671 x 10 matrix. Unlike the character and motion
// tables, its loader (26E120) just copies bytes to +20 and leaves +10 zero.
// Match its class and the entire requested row before using any remap.
struct Selection {
    void* clip = nullptr;
    uint16_t index = kShoulder, resolved = kShoulder;
    uint16_t character = 0, frames = 0;
    uint8_t variant = 0;
    uintptr_t matrixField = 0;
    float fps = 0;
};

const char* FindClip(void* actor, Selection& out) {
    uintptr_t dm = 0, manager = 0, chars = 0, matrix = 0, rows = 0, vt = 0;
    uint32_t slot = 0, width = 0;
    if (!Read(g_base + 0x3F675D8, dm) || !dm || !Read(dm + 0x920, manager) || !manager)
        return "manager";
    if (!Read(reinterpret_cast<uintptr_t>(actor) + 0x36, out.character) || out.character > 0x47D ||
        !Table(dm, 0x3F2388C, out.character, chars) ||
        !Read(chars + 36 * out.character + 0x23, out.variant)) return "character";
    if (out.variant < 10 &&
        (!Read(g_base + 0x3F22AB0, slot) || slot >= 1024 ||
         !Read(dm + 0xA40 + 8 * slot, matrix) || !matrix ||
         !Read(matrix, vt) || vt != g_base + 0x3BF0280 ||
         !Read(matrix + 0x10, out.matrixField) ||
         !Read(matrix + 0x28, width) || width != 10 ||
         !Read(matrix + 0x20, rows) || !rows)) return "variant-matrix";

    // Prefer the staged shoulder. Native 0x3E8 (sec4 #610) supplies a
    // standing alternative if 450 is absent from this load set.
    for (int attempt = 0; attempt < 2; ++attempt) {
        const bool idle = attempt != 0;
        out.index = idle ? kIdle : kShoulder;
        out.resolved = out.index;
        if (out.variant < 10) {
            uint16_t remap[10]{};
            const uint16_t female = idle ? kIdleF : kShoulderF;
            if (!Read(rows + 20 * out.index, remap)) return "variant-read";
            for (unsigned i = 0; i < 10; ++i) {
                if (remap[i] != (i >= 3 && i <= 5 ? female : 0xFFFF)) return "variant-row";
            }
            if (remap[out.variant] == female) out.resolved = female;
        }
        uintptr_t motions = 0;
        uint32_t ids[2]{};
        if (!Table(dm, 0x3F23830, out.resolved, motions) ||
            !Read(motions + 12 * out.resolved, ids)) return "motion-table";
        const bool f = out.resolved != out.index;
        const uint32_t resourceId = idle ? (f ? 0xF0314AA5u : 0xCE22922Bu) : (f ? 0x6DFB9351u : 0x4BECDAD7u);
        const uint32_t motionId = idle ? (f ? 0xE15A2873u : 0x77F655F9u) : (f ? 0x96B324B0u : 0x2D4F5236u);
        if (ids[0] != resourceId || ids[1] != motionId) return "motion-ids";
        out.clip = g_lookup(reinterpret_cast<void*>(manager), out.resolved);
        if (!out.clip) continue;
        const uintptr_t header = reinterpret_cast<uintptr_t>(g_header(out.clip));
        // [Round 14 review] A registered but not-yet-resident shoulder clip falls back to the standing clip too.
        if (!header) {
            if (!idle) continue;
            return "header-null";
        }
        if (!Read(header, out.fps) || !Read(header + 4, out.frames)) return "header-read";
        if (out.fps != 60.0f || out.frames != (idle ? 80 : 48)) return "header-format";
        return nullptr;
    }
    return "lookup-both-null";
}

void __fastcall Activate(uint8_t* ac, void* context, int channel, const void* entry,
                         uint8_t carry, void* transition) {
    const auto original = g_activate.load(std::memory_order_acquire);
    Request req{};
    // Consume even a cancelled request: it must not authorize a later activation.
    if (channel == 0 && ac && g_pendingAc.load(std::memory_order_acquire) == ac) {
        AcquireSRWLockExclusive(&g_lock);
        if (g_request.ac == ac) {
            req = g_request;
            g_request = {};
            g_pendingAc.store(nullptr, std::memory_order_release);
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    const auto pass = [&] { original(ac, context, channel, entry, carry, transition); };
    if (!req.actor) return pass();
    // [Round 13 review] An armed request that is rejected here must be visible in the log (one line per request).
    const uint64_t age = GetTickCount64() - req.tick;
    if (carry || transition || req.actor != GetLastKnownPlayerActor() || age > 500 ||
        req.battle != GetBattleGeneration() || req.mod != ModStateGeneration() ||
        !IsGroundAimLockEligible() || !IsBattleActive()) {
        Log("[GroundMotion] key=0x%08X precheck skipped (carry=%u transition=%p age=%llu ms eligible=%d battle=%d); unchanged",
            req.key, unsigned(carry), transition, static_cast<unsigned long long>(age),
            IsGroundAimLockEligible() ? 1 : 0, IsBattleActive() ? 1 : 0);
        return pass();
    }

    const uintptr_t ctrl = reinterpret_cast<uintptr_t>(ac);
    void* owner = nullptr;
    uint8_t* liveCtrl = nullptr;
    const void* current = nullptr;
    uint8_t mode = 0xFF;
    alignas(16) Entry copy{};
    Motion row{};
    const bool aim = req.key == kAim;
    if (!Read(reinterpret_cast<uintptr_t>(context) + 0x10, owner) || owner != req.actor ||
        !Read(reinterpret_cast<uintptr_t>(owner) + 0x2D0, liveCtrl) || liveCtrl != ac ||
        !Read(ctrl + 0x185C, mode) || mode != 0 || !Read(ctrl + 0x20, current) || current != entry ||
        !Read(reinterpret_cast<uintptr_t>(entry), copy) || copy.key != req.key || copy.secondary ||
        !Read(reinterpret_cast<uintptr_t>(copy.motion), row) || row.key != req.key || row.layer ||
        row.blend != 0xFF || row.variant != 0xFF || row.rate != 1.0f ||
        row.index != (aim ? 6226 : 535) || row.first != (aim ? -1.0f : 30 * (1.0f / 60)) ||
        row.last != (aim ? 120 * (1.0f / 60) : -1.0f)) {
        Log("[GroundMotion] key=0x%08X owner/entry/sec4 mismatch; unchanged", req.key);
        return pass();
    }
    Selection sel{};
    const char* reason = FindClip(owner, sel);
    if (!reason && !IsGroundAimLockEligible()) reason = "lost-ground";
    if (!reason && (owner != GetLastKnownPlayerActor() || req.mod != ModStateGeneration() ||
                    req.battle != GetBattleGeneration() || !IsBattleActive())) reason = "stale-request";
    if (reason) {
        Log("[GroundMotion] key=0x%08X index=%u char=%u variant=%u matrix10=%llu reason=%s fps=%.2f frames=%u; unchanged",
            req.key, unsigned(sel.resolved), unsigned(sel.character), unsigned(sel.variant),
            static_cast<unsigned long long>(sel.matrixField), reason, sel.fps, unsigned(sel.frames));
        return pass();
    }

    // Six intervals over two seconds, clamped at the end. Fire crosses
    // action frame 3 at normal speed even on the native standing fallback.
    const uint16_t old = row.index, resolved = sel.resolved;
    const bool idle = sel.index == kIdle;
    row.index = sel.index;
    row.first = aim && !idle ? 41.0f / 60 : 0.0f;
    row.last = aim && idle ? 6.0f / 60 : 47.0f / 60;
    row.rate = aim ? 6.0f / 120 : 1.0f;
    copy.motion = &row;

    // 0x2AD58B0 already built the channel's +0x30 object from the old row.
    // The engine rebuilds it itself on a character remap (0x2ACD227); otherwise
    // use its explicit-index setter. Never publish our stack copies in ActionCtrl.
    if (resolved == sel.index) {
        g_setMotion(ac + 0x20, resolved);
        void* object = nullptr;
        if (!Read(ctrl + 0x30, object) || !object) {
            g_setMotion(ac + 0x20, old);
            Log("[GroundMotion] channel object unavailable; restoring index %u", unsigned(old));
            return pass();
        }
    }
    original(ac, context, channel, &copy, carry, transition);
    void* bound = nullptr;
    float window[2]{};
    const bool haveBound = Read(ctrl + 0xF98, bound);
    const bool haveWindow = Read(ctrl + 0xA8, window);
    const bool ok = haveBound && bound == sel.clip && haveWindow && window[0] == row.first && window[1] == row.last;
    Log("[GroundMotion] %s %u -> %u, bound=%d window=%.1f..%.1f frames matrix10=%llu variant=%u source=%s",
        aim ? "aim" : "fire", unsigned(old), unsigned(resolved), ok ? 1 : 0, window[0] * 60, window[1] * 60,
        static_cast<unsigned long long>(sel.matrixField), unsigned(sel.variant),
        idle ? "idle(shoulder-unavailable)" : "shoulder");
}

// Fixed build only: the call site, argument layout, selection, timing, resource
// lookups and channel setter must agree. No scanning for a similar call elsewhere.
template<size_t N>
bool Match(HMODULE exe, uintptr_t rva, const char (&bytes)[N]) {
    return IsRvaInTextSection(exe, rva, N - 1) &&
           std::memcmp(reinterpret_cast<uint8_t*>(exe) + rva, bytes, N - 1) == 0;
}

bool Verified(HMODULE exe) {
    return Match(exe, 0x243750, "\x48\x89\x58\x08\x48\x89\x58\x10\x48\x89\x58\x18\x48\x89\x58\x20\xc7\x40\x28\x0a\x00\x00\x00\x48\x8d\x0d\x12"
                              "\xcb\x9a\x03\x48\x89\x08") &&
        Match(exe, 0x26E170, "\xc7\x44\x24\x20\x36\x00\x00\x00\xff\x50\x28\x4c\x8b\xc7\x48\x8b\xd6\x48\x8b\xc8\x48\x89\x43\x20\xe8\xc3\xa2"
                              "\x2b\x03\x48\x8b\x03\x33\xd2\x48\x8b\xcb\x48\x8b\x5c\x24\x40\x48\x8b\x74\x24\x48\x48\x83\xc4\x30\x5f\x48\xff\x60\x50") &&
        Match(exe, 0x2ACD0A4, "\x48\x8b\x41\x20\x41\x0f\xb7\xd9\x66\x44\x39\x14\x50\x66\x0f\x46\x1c\x50\xeb\x04\x41\x0f\xb7\xd9") &&
        Match(exe, 0x3469658, "\x48\x8b\x4e\x28\x48\x85\xc9\x74\x0e\x8b\x41\x14\xc1\xe8\x1f\x84\xc0\x74\x04\x48\x8b\x79\x18") &&
        Match(exe, 0x299CE80, "\x8b\x02\x0f\x57\xdb\xf3\x0f\x10\x0d\x5f\xf7\x34\x01\xf3\x0f\x10\x15\x8f\xe4\x34\x01"
                                 "\x89\x01\x0f\xb6\x42\x04\x89\x41\x04\x0f\xb7\x42\x08\x66\x89\x41\x08\x0f\xb6\x42\x0c\x88\x41\x0a") &&
        Match(exe, 0x2AA5D1C, "\x48\x63\x02\x48\x69\xc8\x60\x01\x00\x00\x41\x8b\x00\x89\x44\x39\x60") &&
        Match(exe, 0x2AA5E2A, "\x48\x63\x03\x48\x69\xc8\x60\x01\x00\x00\x8b\x43\x24\x89\x44\x39\x5c"
                              "\x48\x63\x03\x48\x69\xc8\x60\x01\x00\x00\xc6\x44\x39\x50\x01\x48\x8b\x5c\x24\x38") &&
        Match(exe, 0x2ABBE7B, "\x48\x8b\xcb\xe8\x2d\x9a\x01\x00\x45\x33\xc9\x45\x8b\xc6\x49\x8b\xd7"
                                 "\x48\x8b\xcf\xe8\x7c\x76\x00\x00\x4c\x8b\x0b\x45\x8b\xc6\x49\x8b\xd7"
                                 "\x48\x89\x74\x24\x28\x48\x8b\xcf\xc6\x44\x24\x20\x00\xe8\x41\x00\x01\x00") &&
        Match(exe, 0x2ACBEF0, "\x48\x8b\xc4\x55\x53\x56\x57\x41\x54\x41\x55\x41\x56\x41\x57\x48\x8d\xa8\x58\xfe\xff\xff") &&
        Match(exe, 0x2ACBF6A, "\x49\x63\xc8\x4c\x69\xf9\x60\x01\x00\x00\x4c\x03\xfe\x4c\x8d\x34\xcd\xf3\x01\x00\x00") &&
        Match(exe, 0x2ACCFFA, "\x49\x8b\x79\x18\x48\x85\xff\x0f\x84\x59\x0b\x00\x00\x8b\x47\x14\x41\x89\x47\x6c"
                              "\x0f\xb6\x47\x0a\x88\x44\x24\x58\x44\x0f\xb7\x4f\x08\x66\x44\x89\x4c\x24\x70\x49\x8b\x44\x24\x10") &&
        Match(exe, 0x2ACD03A, "\x0f\xb7\x50\x36\x66\x3b\xd1\x77\x75\x8b\x0d\x43\x68\x45\x01\x48\x8b\x05\x88\xa5\x49\x01"
                              "\x4c\x8b\x84\xc8\x40\x0a\x00\x00\x49\x8b\x48\x20") &&
        Match(exe, 0x2ACD078, "\x0f\xb6\x51\x23\x80\xfa\x09\x77\x37\x66\x45\x3b\xca\x77\x31\x4b\x8d\x0c\x89\x48\x8d\x14\x4a"
                              "\x8b\x0d\x1b\x5a\x45\x01\x48\x8b\x05\x3c\xa5\x49\x01\x48\x8b\x8c\xc8\x40\x0a\x00\x00") &&
        Match(exe, 0x2ACD227, "\x66\x39\x5c\x24\x70\x0f\x84\x84\x00\x00\x00\x49\x8b\x4f\x30\x48\x85\xc9\x74\x1c") &&
        Match(exe, 0x2ACD2C4, "\x0f\xb7\xd3\x48\x8b\x0d\x0a\xa3\x49\x01\x48\x8b\x89\x20\x09\x00\x00\xe8\xa6\x03\xa1\x00\x49\x89\x06") &&
        Match(exe, 0x2ACD3F2, "\xe8\xc9\xc1\x99\x00\x48\x85\xc0\x0f\x84\x92\x00\x00\x00\x0f\xb7\x48\x04\x66\x0f\x6e\xc1\x0f\x5b\xc0\xf3\x0f\x5e\x00") &&
        Match(exe, 0x2ACD4E2, "\xf3\x0f\x10\x47\x0c\x41\x0f\x2f\xc4\x72\x26\xf3\x41\x0f\x11\x46\x18\xf3\x0f\x10\x47\x0c") &&
        Match(exe, 0x2ACD4F8, "\xf3\x41\x0f\x11\x87\xa4\x00\x00\x00\xf3\x41\x0f\x11\x87\xa0\x00\x00\x00\xf3\x41\x0f\x11\x87\xa8\x00\x00\x00") &&
        Match(exe, 0x2ACD57D, "\xf3\x0f\x10\x47\x10\x49\x8b\xc7\x41\x0f\x2f\xc4\x72\x0d\xf3\x41\x0f\x11\x46\x10") &&
        Match(exe, 0x2ACD5A4, "\xf3\x0f\x11\x80\xac\x00\x00\x00\x4d\x8b\x4c\x24\x10\x4d\x85\xc9\x0f\x84\x05\x01\x00\x00"
                              "\x41\xf6\x81\xf4\x01\x00\x00\x02\x0f\x84\xf7\x00\x00\x00\x49\x8b\x47\x20") &&
        Match(exe, 0x2AD16C8, "\xf3\x41\x0f\x10\x84\x1f\xac\x00\x00\x00\x48\x8d\x04\xf6\xf3\x0f\x5d\xc1\xf3\x41\x0f\x59\xd0"
                              "\xf3\x41\x0f\x5f\x84\x1f\xa8\x00\x00\x00\xf3\x0f\x11\x94\xc3\xb4\x0f\x00\x00\xf3\x0f\x11\x84\xc3\xb0\x0f\x00\x00") &&
        Match(exe, 0x2AD5810, "\x48\x89\x5c\x24\x08\x57\x48\x83\xec\x20\x48\x8b\xd9\x0f\xb7\xfa\x48\x8b\x49\x10\x48\x85\xc9\x74\x1c") &&
        Match(exe, 0x2AD5829, "\x48\x8b\x05\xc8\x12\x49\x01\x48\x85\xc0\x75\x05\x45\x33\xc0\xeb\x04\x4c\x8b\x40\x08\x33\xd2"
                              "\xe8\xdb\x40\x69\xfd\xb8\xde\x21\x00\x00\x48\xc7\x43\x10\x00\x00\x00\x00\x66\x3b\xf8\x77\x46") &&
        Match(exe, 0x2AD5857, "\x8b\x0d\xd3\xdf\x44\x01\x48\x8b\x05\x74\x1d\x49\x01\x48\x8b\x94\xc8\x40\x0a\x00\x00") &&
        Match(exe, 0x2AD588C, "\x8b\x52\x04\x45\x33\xc0\x33\xc9\xe8\xa7\xee\x9e\x00\x48\x89\x43\x10") &&
        Match(exe, 0x2AD58DE, "\x48\x8b\x03\x48\xc7\x43\x10\x00\x00\x00\x00\x48\x85\xc0\x74\x5d\x48\x8b\x48\x18\x48\x85\xc9\x74\x54\x0f\xb7\x51\x08") &&
        Match(exe, 0x34DD680, "\x48\x89\x5c\x24\x10\x48\x89\x6c\x24\x18\x56\x57\x41\x56\x48\x83\xec\x20\x4c\x8b\xf1\x0f\xb7\xea"
                              "\x48\x8d\x59\x08\x48\x89\x5c\x24\x40\x33\xf6\x33\xc0\xf0\x0f\xb1\x33\xbf\x01\x00\x00\x00\x66\x90"
                              "\x85\xc0\x79\x1f\x8b\xc7\xff\xc7\xa9\xff\x0f\x00\x00\x75\x08\x33\xc9\xff\x15\xa1\x1a\x08\x00") &&
        Match(exe, 0x34695C0, "\x48\x89\x74\x24\x18\x57\x48\x83\xec\x20\x48\x8b\x05\x27\xd5\xaf\x00\x33\xff\x48\x8b\xf1\x48\x85\xc0");
}

} // namespace

void NoteGroundMotionRequest(void* actor, uint8_t* ac, uint32_t key) {
    const uint32_t mod = ModStateGeneration();
    if (!g_activate.load(std::memory_order_acquire) || !ac || !actor || actor != GetLastKnownPlayerActor() ||
        (key != kAim && key != kFire) || GetConfig().actionChannel != 0 || (key == kAim && GetConfig().aimActionKey != kAim) ||
        !IsGroundAimLockEligible() || !EquipAimModeSwitchPatched()) return;
    const uintptr_t ctrl = reinterpret_cast<uintptr_t>(ac);
    uint8_t queued = 0;
    uint32_t queuedKey = 0;
    if (!Read(ctrl + 0x50, queued) || queued != 1 || !Read(ctrl + 0x60, queuedKey) || queuedKey != key) return;
    AcquireSRWLockExclusive(&g_lock);
    g_request = {actor, ac, key, GetBattleGeneration(), mod, GetTickCount64()};
    g_pendingAc.store(ac, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_lock);
}

bool InstallGroundMotion(HMODULE exe) {
    if (!Verified(exe)) return false;
    auto* site = reinterpret_cast<uint8_t*>(exe) + kCall;
    auto* stub = AllocNearAddress(site, 14);
    if (!stub) return false;
    WriteAbsJmp64(stub, reinterpret_cast<const void*>(&Activate));
    const intptr_t delta = reinterpret_cast<intptr_t>(stub) - reinterpret_cast<intptr_t>(site + 5);
    DWORD old = 0;
    if (delta < INT32_MIN || delta > INT32_MAX || !VirtualProtect(stub, 14, PAGE_EXECUTE_READ, &old) ||
        !FlushInstructionCache(GetCurrentProcess(), stub, 14)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    g_base = reinterpret_cast<uintptr_t>(exe);
    g_lookup = reinterpret_cast<LookupFn>(g_base + 0x34DD680);
    g_header = reinterpret_cast<HeaderFn>(g_base + 0x34695C0);
    g_setMotion = reinterpret_cast<SetMotionFn>(g_base + 0x2AD5810);
    g_activate.store(reinterpret_cast<ActivateFn>(g_base + kActivate), std::memory_order_release);
    const int32_t rel = static_cast<int32_t>(delta);
    if (PatchCodeBytes(site + 1, reinterpret_cast<const uint8_t*>(&rel), sizeof(rel))) return true;
    g_activate.store(nullptr, std::memory_order_release);
    VirtualFree(stub, 0, MEM_RELEASE);
    return false;
}

} // namespace rpg7
