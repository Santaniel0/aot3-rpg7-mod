#include "action_trace.h"
#include "hook_util.h"   // rpg7::Log (thread-safe, printf-style)
#include "equip_hook.h"  // GetLastKnownPlayerActor / GetBazookaState / BazookaStateToString
#include "mod_config.h"  // [Debug] ActionTrace

#include <windows.h>     // VirtualQuery
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

// =====================================================================================
// ActionTrace: lightweight diagnostic tracer for the player action controller.
// WHY: sometimes the player "falls down" (action mode 2 = downed/grabbed/dead/cutscene) right
// after the mod plays its RPG draw animation. Ticked from the mod worker thread (~5-16 ms, NOT
// the game thread); logs ONLY transitions so the test log shows exactly which action keys were
// current/queued on each channel when the mode flipped.
//
// Layout (AOT3.exe, same offsets as fx_launch.cpp's RE notes):
//   actor = GetLastKnownPlayerActor() (may be null/stale; changes on mission reload)
//   ActionCtrl* ac = *[actor+0x2D0];  mode (u8) = *[ac+0x185C]  (0=ground, 2=blocked, up to 15)
//   ch cur key (u32) = *(*[ac+0x20+ch*0x160]) (entry+0; 0 when the entry is null)
//   ch pending/queued (u8) = *[ac+ch*0x160+0x4F/0x50];  ch qkey (u32) = *[ac+ch*0x160+0x60]
// All reads go through the VirtualQuery-guarded SafeRead below (own copy of fx_launch.cpp's
// file-local pattern). No allocations per tick, no exceptions, no RTTI.
// =====================================================================================

namespace rpg7 {

namespace {

constexpr size_t   kOffActorActionCtrl = 0x2D0;
constexpr size_t   kOffAcMode          = 0x185C;
constexpr size_t   kChannelStride      = 0x160;
constexpr size_t   kOffChanEntry       = 0x20;  // current ActionEntry* of the channel
constexpr size_t   kOffChanPending     = 0x4F;  // StartAction request pending (no-op while != 0)
constexpr size_t   kOffChanQueued      = 0x50;  // request queued
constexpr size_t   kOffChanQueuedKey   = 0x60;  // queued action key
constexpr int      kNumChannels        = 4;
constexpr uint8_t  kModeBlocked        = 2;     // downed/grabbed/dead/cutscene
constexpr uint32_t kMaxLinesPerSec     = 60;

// ---- safe memory reads (VirtualQuery with a 4-region cache; avoids thrashing between ac & entries) ----
struct ReadCache { uintptr_t lo = 0, hi = 0; };
constexpr int kReadCacheSlots = 4;
ReadCache g_rc[kReadCacheSlots];
int g_rcNext = 0;

bool Readable(const void* p, size_t len) {
    const auto a = reinterpret_cast<uintptr_t>(p);
    if (a < 0x10000 || a > 0x00007FFFFFFEFFFFull) return false;
    for (int i = 0; i < kReadCacheSlots; ++i) {
        if (a >= g_rc[i].lo && a + len <= g_rc[i].hi) return true;  // cached region hit
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const DWORD okProt = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                         PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & okProt)) return false;
    const auto lo = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const auto hi = lo + mbi.RegionSize;
    if (a + len > hi) return false;
    g_rc[g_rcNext] = ReadCache{lo, hi};
    g_rcNext = (g_rcNext + 1) % kReadCacheSlots;
    return true;
}

template <typename T>
bool SafeRead(const void* base, size_t off, T& out) {
    const auto* p = static_cast<const uint8_t*>(base) + off;
    if (!base || !Readable(p, sizeof(T))) return false;
    std::memcpy(&out, p, sizeof(T));
    return true;
}

// Current action key of channel ch (0 when the channel has no entry).
uint32_t ChannelKey(const uint8_t* ac, int ch) {
    uint8_t* entry = nullptr;
    if (!SafeRead(ac, kOffChanEntry + static_cast<size_t>(ch) * kChannelStride, entry) || !entry) return 0;
    uint32_t key = 0;
    SafeRead(entry, 0, key);
    return key;
}

// ---- mark: written by ANY thread, read by the tick thread ----
std::mutex            g_markMutex;          // guards g_markLabel
char                  g_markLabel[64] = {}; // fixed-size, truncated copy of the last mark text
std::atomic<uint64_t> g_markMs{0};          // 0 = no mark yet; stored AFTER the label

// ---- tick-thread state (Tick is single-threaded; these need no locking) ----
struct Snap {
    uint8_t  mode = 0;
    uint32_t key[kNumChannels] = {};
    uint8_t  pending[kNumChannels] = {};  // [0] refreshed every tick; [1..3] only for the downed dump
    uint8_t  queued[kNumChannels] = {};
    uint32_t qkey[kNumChannels] = {};
    int      baz = 0;                     // BazookaState as int for trivial comparisons
};
Snap     g_snap;
bool     g_haveSnap = false;   // false until the first readable snapshot after an actor change
void*    g_actor    = nullptr;
bool     g_actorOk  = false;   // actor was non-null AND readable on the previous tick
uint64_t g_markSeen = 0;       // last mark timestamp copied into g_labelCache
char     g_labelCache[64] = {};

// ---- rate limiter: <= 60 trace lines/sec; overflow reported once per second ----
uint64_t g_rateSecond = 0;     // nowMs / 1000 of the current window
uint32_t g_lines      = 0;     // lines emitted in the current second
uint32_t g_suppressed = 0;     // lines dropped in the current second

// Called once per tick so the suppression report is emitted even when nothing changes.
void RateRollover(uint64_t nowMs) {
    const uint64_t sec = nowMs / 1000;
    if (sec == g_rateSecond) return;
    if (g_suppressed > 0) Log("[Trace] (%u lines suppressed)", static_cast<unsigned>(g_suppressed));
    g_rateSecond = sec;
    g_lines      = (g_suppressed > 0) ? 1u : 0u;  // the report line itself counts
    g_suppressed = 0;
}

bool RateAllow() {
    if (g_lines >= kMaxLinesPerSec) { ++g_suppressed; return false; }
    ++g_lines;
    return true;
}

// Append printf-formatted text into a fixed buffer; truncates safely, never allocates.
void AppendFmt(char* buf, size_t cap, size_t& len, const char* fmt, ...) {
    if (len >= cap - 1) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(buf + len, cap - len, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    const size_t room = cap - len;
    len += (static_cast<size_t>(n) < room) ? static_cast<size_t>(n) : room - 1;
}

// Fresh-read pending/queued/qkey of channel ch into `s`.
void ReadChannelQueue(const uint8_t* ac, int ch, Snap& s) {
    const size_t base = static_cast<size_t>(ch) * kChannelStride;
    SafeRead(ac, base + kOffChanPending,   s.pending[ch]);
    SafeRead(ac, base + kOffChanQueued,    s.queued[ch]);
    SafeRead(ac, base + kOffChanQueuedKey, s.qkey[ch]);
}

} // namespace

void ActionTrace_Mark(const char* what, uint64_t nowMs) {
    if (!what || !GetConfig().actionTrace) return;
    std::lock_guard<std::mutex> lk(g_markMutex);
    std::snprintf(g_markLabel, sizeof(g_markLabel), "%s", what);
    g_markMs.store(nowMs, std::memory_order_release);  // inside the lock: label+time stay paired
}

void ActionTrace_Tick(uint64_t nowMs) {
    if (!GetConfig().actionTrace) {
        if (g_haveSnap || g_actor != nullptr || g_actorOk) {
            g_haveSnap = false;
            g_actor = nullptr;
            g_actorOk = false;
            for (int i = 0; i < kReadCacheSlots; ++i) g_rc[i] = ReadCache{};
        }
        return;
    }
    RateRollover(nowMs);

    void* actor = GetLastKnownPlayerActor();
    uint8_t* ac = nullptr;
    uint8_t mode = 0;
    const bool ok = actor != nullptr &&
                    SafeRead(actor, kOffActorActionCtrl, ac) && ac != nullptr &&
                    SafeRead(ac, kOffAcMode, mode);  // mode read doubles as the readability probe

    // Actor swap / became null / became unreadable: note it once and drop the old baseline so the
    // next tick does not diff against stale values and spam a fake transition storm.
    if (actor != g_actor || ok != g_actorOk) {
        if (RateAllow()) Log("[Trace] player actor -> %p", static_cast<void*>(actor));
        g_actor = actor; g_actorOk = ok; g_haveSnap = false;
    }
    if (!ok) return;

    Snap cur{};
    cur.mode = mode;
    for (int ch = 0; ch < kNumChannels; ++ch) cur.key[ch] = ChannelKey(ac, ch);
    ReadChannelQueue(ac, 0, cur);  // ch0 queue state is part of the per-tick reads
    cur.baz = static_cast<int>(GetBazookaState());

    if (!g_haveSnap) { g_snap = cur; g_haveSnap = true; return; }  // silent baseline, no diff storm

    bool keyCh[kNumChannels];
    bool anyKey = false;
    for (int ch = 0; ch < kNumChannels; ++ch) {
        keyCh[ch] = cur.key[ch] != g_snap.key[ch];
        anyKey = anyKey || keyCh[ch];
    }
    const bool modeCh = cur.mode != g_snap.mode;
    const bool bazCh  = cur.baz  != g_snap.baz;
    if (!modeCh && !anyKey && !bazCh) { g_snap = cur; return; }  // nothing changed: stay quiet

    // Build "mode 0->2 ch0 0xA->0xB ... " with ONLY the fields that changed.
    char fields[192];
    size_t flen = 0; fields[0] = '\0';
    if (modeCh) AppendFmt(fields, sizeof(fields), flen, "mode %u->%u ",
                          static_cast<unsigned>(g_snap.mode), static_cast<unsigned>(cur.mode));
    for (int ch = 0; ch < kNumChannels; ++ch)
        if (keyCh[ch]) AppendFmt(fields, sizeof(fields), flen, "ch%d 0x%08X->0x%08X ", ch,
                                 static_cast<unsigned>(g_snap.key[ch]), static_cast<unsigned>(cur.key[ch]));

    const bool downed  = modeCh && cur.mode == kModeBlocked;
    const char* suffix = downed ? "  <-- DOWNED/GRABBED" : "";
    const char* bazStr = BazookaStateToString(static_cast<BazookaState>(cur.baz));

    if (RateAllow()) {
        const uint64_t markMs = g_markMs.load(std::memory_order_acquire);
        if (markMs != 0) {
            if (markMs != g_markSeen) {  // re-copy the label only when a newer mark arrived
                std::lock_guard<std::mutex> lk(g_markMutex);
                std::memcpy(g_labelCache, g_markLabel, sizeof(g_labelCache));
                g_markSeen = markMs;
            }
            Log("[Trace] +%llums since '%s': %sbaz=%s%s",
                static_cast<unsigned long long>(nowMs >= markMs ? nowMs - markMs : 0), g_labelCache, fields, bazStr, suffix);
        } else {
            Log("[Trace] +?: %sbaz=%s%s", fields, bazStr, suffix);
        }
    }

    if (downed) {
        // Mode flipped to 2: dump the full snapshot of all 4 channels (cur/pending/queued/qkey).
        for (int ch = 1; ch < kNumChannels; ++ch) ReadChannelQueue(ac, ch, cur);
        char line[512];
        size_t llen = 0; line[0] = '\0';
        for (int ch = 0; ch < kNumChannels; ++ch)
            AppendFmt(line, sizeof(line), llen, "ch%d{cur=0x%08X pend=%u que=%u qkey=0x%08X} ", ch,
                      static_cast<unsigned>(cur.key[ch]), static_cast<unsigned>(cur.pending[ch]),
                      static_cast<unsigned>(cur.queued[ch]), static_cast<unsigned>(cur.qkey[ch]));
        if (RateAllow()) Log("[Trace] snapshot: %s", line);
    }

    g_snap = cur;
}

} // namespace rpg7
