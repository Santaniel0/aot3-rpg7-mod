// Minimal reference implementation of mod_state.h (the off-switch agent owns and refines this file).
// Mirrors the state into GetConfig().enabled so every existing `cfg.enabled` check keeps working.
#include "mod_state.h"
#include "hook_util.h"
#include "mod_config.h"

#include <atomic>
#include <mutex>

namespace rpg7 {
namespace {
std::atomic<bool> g_on{true};
std::atomic<uint32_t> g_gen{0};
std::mutex g_mu;
ModStateListener g_listeners[16] = {};
std::atomic<int> g_listenerCount{0};
} // namespace

bool ModEnabled() { return g_on.load(std::memory_order_acquire); }

uint32_t ModStateGeneration() { return g_gen.load(std::memory_order_acquire); }

bool AddModStateListener(ModStateListener cb) {
    std::lock_guard<std::mutex> lk(g_mu);
    const int n = g_listenerCount.load(std::memory_order_relaxed);
    if (!cb || n >= 16) return false;
    g_listeners[n] = cb;
    g_listenerCount.store(n + 1, std::memory_order_release);
    return true;
}

void InitModState() {
    const bool on = GetConfig().enabled;
    g_on.store(on, std::memory_order_release);
    Log("[ModState] initial state %s (rpg7_mod.ini [General] Enabled)", on ? "ON" : "OFF");
}

void SetModEnabled(bool on, const char* source, bool persist) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_on.load(std::memory_order_acquire) == on) return;
    g_on.store(on, std::memory_order_release);
    GetConfig().enabled = on;
    g_gen.fetch_add(1, std::memory_order_acq_rel);
    Log("[ModState] mod %s (source: %s)", on ? "ON" : "OFF", source ? source : "?");
    const int n = g_listenerCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) g_listeners[i](on);
    if (persist) {
        const std::wstring& ini = GetConfig().iniPath;
        if (ini.empty() || !WritePrivateProfileStringW(L"General", L"Enabled", on ? L"1" : L"0", ini.c_str())) {
            Log("[ModState] WARNING: could not persist Enabled=%d to rpg7_mod.ini (err %lu)", on ? 1 : 0,
                GetLastError());
        }
    }
}

} // namespace rpg7
