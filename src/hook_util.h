#pragma once

#include <windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace rpg7 {

inline CRITICAL_SECTION& GetLogLock() {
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

inline std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

inline std::wstring& GetLogPath() {
    static std::wstring p;
    return p;
}

inline FILE*& GetLogFile() {
    static FILE* f = nullptr;
    return f;
}

inline std::atomic<bool>& GetLogReady() {
    static std::atomic<bool> ready{false};
    return ready;
}

// Keeps the previous launches: rpg7_mod.log -> rpg7_mod.1.log -> ... -> .10 (oldest dropped). Best effort:
// a failed move (file locked, read-only dir) never blocks the new log.
inline void RotateLogFiles(const std::wstring& gameDir, int keep = 10) {
    auto name = [&](int i) {
        return i == 0 ? gameDir + L"\\rpg7_mod.log" : gameDir + L"\\rpg7_mod." + std::to_wstring(i) + L".log";
    };
    if (GetFileAttributesW(name(0).c_str()) == INVALID_FILE_ATTRIBUTES) return;
    for (int i = keep - 1; i >= 0; --i) {
        const std::wstring src = name(i);
        if (GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        MoveFileExW(src.c_str(), name(i + 1).c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

inline void InitLogger(const std::wstring& gameDir) {
    EnterCriticalSection(&GetLogLock());
    GetLogReady().store(false, std::memory_order_release);
    if (FILE*& prev = GetLogFile(); prev != nullptr) {
        std::fclose(prev);
        prev = nullptr;
    }
    RotateLogFiles(gameDir, 10);
    GetLogPath() = gameDir + L"\\rpg7_mod.log";
    FILE* f = _wfopen(GetLogPath().c_str(), L"w");
    if (f) {
        static constexpr char kBanner[] = "=== A.O.T. 3 RPG-7V 'ARGUMENT-01' Mod (dinput8.dll x64 proxy) ===\n";
        std::fwrite(kBanner, 1, sizeof(kBanner) - 1, f);
        std::fflush(f);
        GetLogFile() = f;
        GetLogReady().store(true, std::memory_order_release);
    }
    LeaveCriticalSection(&GetLogLock());
}

inline void ShutdownLogger() {
    EnterCriticalSection(&GetLogLock());
    GetLogReady().store(false, std::memory_order_release);
    if (FILE*& f = GetLogFile(); f != nullptr) {
        std::fflush(f);
        std::fclose(f);
        f = nullptr;
    }
    LeaveCriticalSection(&GetLogLock());
}

inline void Log(const char* fmt, ...) {
    if (!GetLogReady().load(std::memory_order_acquire) || !fmt) return;

    char msg[1920];
    va_list ap;
    va_start(ap, fmt);
    const int mLen = std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (mLen < 0) return;
    size_t msgBytes = static_cast<size_t>(mLen);
    if (msgBytes >= sizeof(msg)) msgBytes = sizeof(msg) - 1;

    EnterCriticalSection(&GetLogLock());
    FILE* f = GetLogFile();
    if (f) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        char line[2048];
        const int pLen = std::snprintf(
            line, sizeof(line), "[%02u:%02u:%02u.%03u] ",
            static_cast<unsigned>(st.wHour % 100u),
            static_cast<unsigned>(st.wMinute % 100u),
            static_cast<unsigned>(st.wSecond % 100u),
            static_cast<unsigned>(st.wMilliseconds % 1000u));
        if (pLen > 0) {
            size_t pos = static_cast<size_t>(pLen);
            const size_t maxMsg = sizeof(line) - pos - 1;
            if (msgBytes > maxMsg) msgBytes = maxMsg;
            if (msgBytes > 0) {
                std::memcpy(line + pos, msg, msgBytes);
                pos += msgBytes;
            }
            line[pos++] = '\n';
            std::fwrite(line, 1, pos, f);
            std::fflush(f);
        }
    }
    LeaveCriticalSection(&GetLogLock());
}

// Get .text section range of host PE for safe RVA bounds checks & AOB scanning
inline bool GetTextSectionRange(HMODULE hMod, uint8_t*& outStart, size_t& outSize) {
    if (!hMod) return false;
    auto* base = reinterpret_cast<uint8_t*>(hMod);
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (std::memcmp(sec->Name, ".text", 5) == 0) {
            outStart = base + sec->VirtualAddress;
            outSize = sec->Misc.VirtualSize;
            return outSize > 0;
        }
    }
    return false;
}

// Check if (base + rva .. base + rva + len) lies safely inside the PE .text section
inline bool IsRvaInTextSection(HMODULE hMod, uintptr_t rva, size_t len) {
    uint8_t* textStart = nullptr;
    size_t textSize = 0;
    if (!GetTextSectionRange(hMod, textStart, textSize)) return false;
    auto* base = reinterpret_cast<uint8_t*>(hMod);
    const uintptr_t textStartOff = static_cast<uintptr_t>(textStart - base);
    if (rva < textStartOff) return false;
    const uintptr_t rel = rva - textStartOff;
    return (rel <= textSize) && (len <= textSize - rel);
}

// Verify exact-mask signature (-1 = wildcard) at a validated pointer
inline bool MatchSignatureAt(const uint8_t* addr, const int* pattern, size_t patLen) {
    if (!addr || !pattern || patLen == 0) return false;
    for (size_t i = 0; i < patLen; ++i) {
        if (pattern[i] >= 0 && addr[i] != static_cast<uint8_t>(pattern[i])) {
            return false;
        }
    }
    return true;
}

// Fast exact-mask AOB scanner (-1 in pattern = wildcard)
inline uint8_t* FindPattern(uint8_t* start, size_t size, const int* pattern, size_t patLen) {
    if (!start || size < patLen || patLen == 0) return nullptr;
    const size_t end = size - patLen;
    for (size_t i = 0; i <= end; ++i) {
        bool match = true;
        for (size_t j = 0; j < patLen; ++j) {
            if (pattern[j] >= 0 && start[i + j] != static_cast<uint8_t>(pattern[j])) {
                match = false;
                break;
            }
        }
        if (match) return start + i;
    }
    return nullptr;
}

// Resolve a hook target: verify AOB at expected RVA first (bounds-checked!),
// otherwise fall back to scanning .text (returning nullptr if not found).
inline uint8_t* ResolveHookTarget(
    HMODULE hExe,
    uintptr_t expectedRva,
    const int* sig,
    size_t sigLen,
    const char* name
) {
    auto* base = reinterpret_cast<uint8_t*>(hExe);
    if (IsRvaInTextSection(hExe, expectedRva, sigLen)) {
        uint8_t* candidate = base + expectedRva;
        if (MatchSignatureAt(candidate, sig, sigLen)) {
            return candidate;
        }
        Log("[HookUtil] %s: RVA 0x%llx signature mismatch; falling back to .text AOB scan...",
            name, static_cast<unsigned long long>(expectedRva));
    } else {
        Log("[HookUtil] %s: RVA 0x%llx outside host .text bounds; falling back to .text AOB scan...",
            name, static_cast<unsigned long long>(expectedRva));
    }

    uint8_t* textStart = nullptr;
    size_t textSize = 0;
    if (!GetTextSectionRange(hExe, textStart, textSize)) return nullptr;

    uint8_t* found = FindPattern(textStart, textSize, sig, sigLen);
    if (!found) {
        Log("[HookUtil] %s: AOB signature not found in host .text (skipping hook safely)", name);
        return nullptr;
    }
    Log("[HookUtil] %s: resolved via AOB at RVA 0x%llx",
        name, static_cast<unsigned long long>(found - base));
    return found;
}

// Write a 14-byte x64 absolute jump: FF 25 00 00 00 00 <uint64_t target>
inline void WriteAbsJmp64(uint8_t* dst, const void* target) {
    dst[0] = 0xFF;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    uint64_t addr = reinterpret_cast<uint64_t>(target);
    std::memcpy(dst + 6, &addr, 8);
}

// Patch code bytes with VirtualProtect + FlushInstructionCache
inline bool PatchCodeBytes(uint8_t* dst, const uint8_t* src, size_t len) {
    DWORD oldProt = 0;
    if (!VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    std::memcpy(dst, src, len);
    DWORD dummy = 0;
    VirtualProtect(dst, len, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), dst, len);
    return true;
}

// (Agent C, additive) Detour a function whose first `stolen` bytes (14..32) are position-independent
// whole instructions (caller verified them with the AOB). Trampoline = stolen bytes + abs JMP back.
// Returns the trampoline (call it as the original function) or nullptr; nothing is patched on failure.
inline void* InstallStolenBytesDetour(uint8_t* target, size_t stolen, const void* hookFn, const char* name) {
    if (!target || !hookFn || stolen < 14 || stolen > 32) return nullptr;
    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return nullptr;
    std::memcpy(tramp, target, stolen);
    WriteAbsJmp64(tramp + stolen, target + stolen);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);

    uint8_t patch[32];
    WriteAbsJmp64(patch, hookFn);
    for (size_t i = 14; i < stolen; ++i) patch[i] = 0x90;
    if (!PatchCodeBytes(target, patch, stolen)) {
        Log("[HookUtil] %s: VirtualProtect failed, hook not installed", name);
        VirtualFree(tramp, 0, MEM_RELEASE);
        return nullptr;
    }
    Log("[HookUtil] %s: detour installed at %p (%zu stolen bytes, trampoline %p)", name, target, stolen, tramp);
    return tramp;
}

// (Agent C, additive) Like InstallStolenBytesDetour, but publishes the trampoline into *outTramp BEFORE the
// target is patched, so a hook already firing on another thread (render thread) never calls a null original.
// On failure *outTramp is reset to nullptr and nothing is patched.
inline bool InstallStolenBytesDetourPublished(uint8_t* target, size_t stolen, const void* hookFn,
                                              void* volatile* outTramp, const char* name) {
    if (!target || !hookFn || !outTramp || stolen < 14 || stolen > 32) return false;
    auto* tramp = reinterpret_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;
    std::memcpy(tramp, target, stolen);
    WriteAbsJmp64(tramp + stolen, target + stolen);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    *outTramp = tramp;
    MemoryBarrier();

    uint8_t patch[32];
    WriteAbsJmp64(patch, hookFn);
    for (size_t i = 14; i < stolen; ++i) patch[i] = 0x90;
    if (!PatchCodeBytes(target, patch, stolen)) {
        Log("[HookUtil] %s: VirtualProtect failed, hook not installed", name);
        *outTramp = nullptr;
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }
    Log("[HookUtil] %s: detour installed at %p (%zu stolen bytes, trampoline %p, published)", name, target, stolen,
        tramp);
    return true;
}

// Allocate RW page within +-1.75 GB of anchor so signed 32-bit relative offsets (TextBin.rel) reach it
inline uint8_t* AllocNearAddress(const void* anchor, size_t size, DWORD protect = PAGE_READWRITE) {
    uintptr_t base = reinterpret_cast<uintptr_t>(anchor) & ~uintptr_t(0xFFFF);
    const uintptr_t maxDelta = 0x70000000ULL;
    const uintptr_t step = 0x10000ULL;

    for (uintptr_t delta = step; delta < maxDelta; delta += step * 16) {
        void* p = VirtualAlloc(reinterpret_cast<void*>(base + delta), size, MEM_COMMIT | MEM_RESERVE, protect);
        if (p) return reinterpret_cast<uint8_t*>(p);
        if (base > delta + 0x100000ULL) {
            p = VirtualAlloc(reinterpret_cast<void*>(base - delta), size, MEM_COMMIT | MEM_RESERVE, protect);
            if (p) return reinterpret_cast<uint8_t*>(p);
        }
    }
    return nullptr;
}

} // namespace rpg7
