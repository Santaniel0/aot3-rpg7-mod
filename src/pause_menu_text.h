#pragma once
// [PauseMenu] Pure, header-only text logic of the pause-menu row (no hooks, no game calls), shared by
// pause_menu.cpp and the offline harness (research/pause_menu_re.md, "Verification").
//
// In-memory PauseMenuItemText table (the decrypted TextBin used in place, table = buffer + 16):
//   entry i = table + i*20 : u32 globalId, u32 rel, 12 B meta
//   string  = (char*)(entry + 4) + (u32)rel        (AOT3.exe 0x1430C4678: mov ecx,[rax+4]; add rax,4; add rcx,rax)
// Entries 0..12 are the vanilla items, 13..49 (ids 0x99CF0D..0x99CF31) are empty and unused by the game.
// The row uses entry 13 via a call-site hook on PauseListItem::SetItem -> Caption::SetPauseMenuItemText
// that temporarily swaps [dm+0x182988] to a private FakeTextBlock (14 entries + label strings in one block,
// so entry 13's u32 rel is a tiny positive offset with no +-2 GB memory-layout constraint).
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace rpg7 {
namespace pausetext {

constexpr uint32_t kEntrySize = 20;
constexpr uint32_t kRowIndex = 13;               // item id passed to PauseListItem::SetItem
constexpr uint32_t kRowGlobalId = 0x0099CF0Du;   // 10,000,000 + 7*10,000 + 13 (PauseMenuItemText #13)
constexpr uint32_t kVanillaItems = 13;           // 0..12 used by the game
constexpr uint32_t kMaxSaneCount = 4096;

// Label slot offsets inside FakeTextBlock::strings (64 B each, NUL-terminated UTF-8)
constexpr uint32_t kSlotRuOn = 0, kSlotRuOff = 64, kSlotEnOn = 128, kSlotEnOff = 192;

// Private block layout: [14 fake entries (280 B)] [pad] [4 UTF-8 label strings (256 B)]
constexpr uint32_t kFakeTableEntries = kRowIndex + 1;
constexpr uint32_t kFakeTableBytes = kFakeTableEntries * kEntrySize;
constexpr uint32_t kFakeStringsOffset = 320;
constexpr uint32_t kFakeStringsBytes = 256;

struct FakeTextBlock {
    uint8_t entries[kFakeTableBytes];
    uint8_t pad[kFakeStringsOffset - kFakeTableBytes];
    uint8_t strings[kFakeStringsBytes];
};

static_assert(sizeof(FakeTextBlock) == kFakeStringsOffset + kFakeStringsBytes, "FakeTextBlock layout");
static_assert(kFakeStringsOffset > kRowIndex * kEntrySize + 4, "forward u32 rel");
static_assert(kSlotEnOff + 64 <= kFakeStringsBytes, "label slots fit in FakeTextBlock::strings");

// "Мод РПГ-7: ВКЛ" / "Мод РПГ-7: ВЫКЛ" (UTF-8) and the Latin fallback for non-Cyrillic UI fonts.
inline const char* LabelRuOn() { return "\xD0\x9C\xD0\xBE\xD0\xB4 \xD0\xA0\xD0\x9F\xD0\x93-7: \xD0\x92\xD0\x9A\xD0\x9B"; }
inline const char* LabelRuOff() {
    return "\xD0\x9C\xD0\xBE\xD0\xB4 \xD0\xA0\xD0\x9F\xD0\x93-7: \xD0\x92\xD0\xAB\xD0\x9A\xD0\x9B";
}
inline const char* LabelEnOn() { return "RPG-7 Mod: ON"; }
inline const char* LabelEnOff() { return "RPG-7 Mod: OFF"; }

inline uint32_t PoolSlot(bool russian, bool on) {
    return russian ? (on ? kSlotRuOn : kSlotRuOff) : (on ? kSlotEnOn : kSlotEnOff);
}

inline void FillLabels(uint8_t* dst, size_t dstSize) {
    std::memset(dst, 0, dstSize);
    std::memcpy(dst + kSlotRuOn, LabelRuOn(), std::strlen(LabelRuOn()) + 1);
    std::memcpy(dst + kSlotRuOff, LabelRuOff(), std::strlen(LabelRuOff()) + 1);
    std::memcpy(dst + kSlotEnOn, LabelEnOn(), std::strlen(LabelEnOn()) + 1);
    std::memcpy(dst + kSlotEnOff, LabelEnOff(), std::strlen(LabelEnOff()) + 1);
}

inline void SetFakeRowLabel(FakeTextBlock& blk, bool russian, bool on) {
    constexpr uint32_t kRelFieldOff = kRowIndex * kEntrySize + 4;
    const uint32_t strOff = kFakeStringsOffset + PoolSlot(russian, on);
    const uint32_t rel = strOff - kRelFieldOff;
    std::memcpy(blk.entries + kRelFieldOff, &rel, 4);
}

inline void InitFakeTextBlock(FakeTextBlock& blk) {
    std::memset(&blk, 0, sizeof(blk));
    const uint32_t id = kRowGlobalId;
    std::memcpy(blk.entries + static_cast<size_t>(kRowIndex) * kEntrySize, &id, 4);
    FillLabels(blk.strings, sizeof(blk.strings));
    SetFakeRowLabel(blk, false, true);
}

inline const char* EntryString(const uint8_t* table, uint32_t idx) {
    const uint8_t* e = table + static_cast<size_t>(idx) * kEntrySize;
    uint32_t rel = 0;
    std::memcpy(&rel, e + 4, 4);
    return reinterpret_cast<const char*>(e + 4) + rel;
}

// True if any vanilla pause item (0..12) contains a Cyrillic UTF-8 letter (the localized FRA slot).
inline bool TableIsCyrillic(const uint8_t* table, uint32_t count) {
    if (!table || count <= kRowIndex || count > kMaxSaneCount) return false;
    for (uint32_t i = 0; i < kVanillaItems; ++i) {
        const auto* s = reinterpret_cast<const uint8_t*>(EntryString(table, i));
        for (int k = 0; k < 96 && s[k]; ++k) {
            if ((s[k] == 0xD0 || s[k] == 0xD1) && (s[k + 1] & 0xC0) == 0x80) return true;
        }
    }
    return false;
}

inline bool WantRussianLabel(int langCfg, const uint8_t* table, uint32_t count) {
    return langCfg == 1 || (langCfg == 0 && TableIsCyrillic(table, count));
}

enum class TableCheck { Ok, BadTable, WrongId };

inline const char* TableCheckName(TableCheck c) {
    switch (c) {
        case TableCheck::Ok: return "ok";
        case TableCheck::BadTable: return "bad-table";
        case TableCheck::WrongId: return "wrong-id";
    }
    return "?";
}

// Verifies that the game's PauseMenuItemText table looks sane (count > 13, entry 13 id == 0x99CF0D).
// Read-only; never mutates the game's table.
inline TableCheck VerifyRowEntry(const uint8_t* table, uint32_t count) {
    if (!table || count <= kRowIndex || count > kMaxSaneCount) return TableCheck::BadTable;
    const uint8_t* e = table + static_cast<size_t>(kRowIndex) * kEntrySize;
    uint32_t id = 0;
    std::memcpy(&id, e, 4);
    if (id != kRowGlobalId) return TableCheck::WrongId;
    return TableCheck::Ok;
}

} // namespace pausetext
} // namespace rpg7
