// [PauseMenu] Native "Мод РПГ-7: ВКЛ / ВЫКЛ" row in AOT3's Esc (pause) menu + overlay fallback panel.
// Offline RE, addresses and verification: research/pause_menu_re.md.
//
// How the vanilla menu works (AOT3.exe, Steam build 68,943,792 B):
//   CGameStatePause (0x1434F2360) opens the menu with PauseMenu::Open (0x142DE05A0), which calls the
//   list builder PauseList::Build (0x142DE0FF0). The builder walks the 10 candidates (0 Close, 1 Abandon,
//   2 Return-to-HQ, 3 Save, 4 Load, 5 Accessibility, 6 Options, 7 Tutorials, 8 Title, 9 Quit), stores the
//   candidate of each used slot in list+0x140[slot] (0xFF = unused), shows the slot node (0x1430CB330),
//   captions it with PauseListItem::SetItem(slot, itemId) (0x142DE33B0 -> PauseMenuItemText[itemId]) and
//   finally sizes the background and sets up the cursor controller with the item count (r14w).
//   Confirm (mouse / keyboard / pad, all through the engine controller at list+0xB8) copies the focused
//   candidate to list+0x14A and sets list+0x14B. PauseMenu::Update (0x142DE0890, vtable slot +0x1C0) then
//   either rejects it (word list+0x14A = 0x00FF, menu stays open) or decides (this+0x18 = 1) and closes.
//
// What this file adds (every part AOB-verified, fails closed, logs and skips on mismatch):
//   1. Mid-function hook at the builder tail (0x142DE11E4): if a slot is free, appends candidate 0x0A
//      in that slot with item id 13 and returns count+1, so the game's own tail sizes the background and
//      the cursor controller for one more row (mouse hover/click, keyboard and pad work natively).
//   2. PauseMenu::Update vtable slot (data-only pointer swap): a decision on candidate 0x0A toggles the
//      mod via rpg7::SetModEnabled(!ModEnabled(), "pause-menu"), plays the game's decide sound and
//      resets the decision exactly like the vanilla "rejected item" path -> the menu stays open.
//      Also refreshes the caption whenever ModEnabled() changes (F9, INI) and feeds the open heartbeat.
//   3. Text: only the call at PauseListItem::SetItem+0x20 (0x142DE33D0 -> Caption::SetPauseMenuItemText)
//      is redirected via a near stub to our wrapper. For item id 13, it temporarily swaps [dm+0x182988] to
//      a private 14-entry FakeTextBlock (pause_menu_text.h), calls the original, and restores the pointer.
//      No +-2 GB memory-layout constraint, and the game's text table is never written to.
//   Fallback: list full (10 vanilla items) or row unavailable -> GetPausePanelInfo().wanted; the overlay
//   draws a small panel, input_wrap routes LMB presses on it to PausePanelTryClick(), F9 still works.
#include "pause_menu.h"

#include "ads_overlay.h"
#include "hook_util.h"
#include "mod_config.h"
#include "mod_state.h"
#include "pause_menu_text.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace rpg7 {

// ---- User-fillable hints (toast after a toggle from the pause menu; empty = no toast) ------------
// Example: L"Оружие уберётся сразу, правки данных вернутся при следующей загрузке задания"
const wchar_t* const kPauseToggleHintOff = L"";
const wchar_t* const kPauseToggleHintOn = L"";

namespace {

// =================================================================================================
// Signatures (checks/sigscan.py: each must match exactly once in AOT3.exe .text)
// =================================================================================================

// PauseList::Build (0x142DE0FF0) tail: last "add item" block, loop end, hook site, cursor search,
// background sizing. Sig starts at 0x142DE11AB.
constexpr uintptr_t kPauseListTailRva = 0x2DE11AB;
constexpr size_t kTailSetItemCall = 0x14;  // E8 -> PauseListItem::SetItem
constexpr size_t kTailHookSite = 0x39;     // 0x142DE11E4: first instruction after the candidate loop
constexpr size_t kTailStolen = 17;         // mov r13,[rsp+50h] / movzx ebx,r12w / mov rdi,[rsp+98h]
constexpr size_t kTailOpenNodeCall = 0x9E; // E8 -> UiNode::Open (0x1430CB330)
constexpr int kPauseListTailSig[] = {
    0x4D, 0x39, 0x64, 0xF7, 0x68,                   // +0x00 cmp [r15+rsi*8+68h], r12  (slot node ptr)
    0x74, 0x12,                                     // +0x05 je
    0x42, 0x88, 0x9C, 0x3E, 0x40, 0x01, 0x00, 0x00, // +0x07 mov [rsi+r15+140h], bl    (slot candidate)
    0x49, 0x8B, 0x4C, 0xF7, 0x68,                   // +0x0F mov rcx, [r15+rsi*8+68h]
    0xE8, -1, -1, -1, -1,                           // +0x14 call PauseListItem::SetItem
    0x48, 0x8B, 0x3D, -1, -1, -1, -1,               // +0x19 mov rdi, [g_DataManager]
    0x40, 0xFE, 0xC5,                               // +0x20 inc bpl
    0x40, 0x80, 0xFD, 0x0A,                         // +0x23 cmp bpl, 10                (10 slots)
    0x73, 0x10,                                     // +0x27 jae hook site
    0xB9, 0xE7, 0x03, 0x00, 0x00,                   // +0x29 mov ecx, 3E7h
    0xFE, 0xC3,                                     // +0x2E inc bl
    0x80, 0xFB, 0x0A,                               // +0x30 cmp bl, 10                 (10 candidates)
    0x0F, 0x82, -1, -1, -1, -1,                     // +0x33 jb loop
    0x4C, 0x8B, 0x6C, 0x24, 0x50,                   // +0x39 mov r13, [rsp+50h]          <- hook site
    0x41, 0x0F, 0xB7, 0xDC,                         // +0x3E movzx ebx, r12w
    0x48, 0x8B, 0xBC, 0x24, 0x98, 0x00, 0x00, 0x00, // +0x42 mov rdi, [rsp+98h]
    0x41, 0x0F, 0xB7, 0xCC,                         // +0x4A movzx ecx, r12w
    0x48, 0x8B, 0xB4, 0x24, 0x90, 0x00, 0x00, 0x00, // +0x4E mov rsi, [rsp+90h]
    0x66, 0x45, 0x3B, 0xE6,                         // +0x56 cmp r12w, r14w               (r14w = count)
    0x44, 0x0F, 0xB6, 0xA4, 0x24, 0x88, 0x00, 0x00, 0x00, // +0x5A movzx r12d, byte [rsp+88h]
    0x48, 0x8B, 0xAC, 0x24, 0x80, 0x00, 0x00, 0x00, // +0x63 mov rbp, [rsp+80h]
    0x7D, 0x23,                                     // +0x6B jge
    0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, // +0x6D nop
    0x0F, 0xB7, 0xC1,                               // +0x75 movzx eax, cx
    0x46, 0x3A, 0xA4, 0x38, 0x40, 0x01, 0x00, 0x00, // +0x78 cmp r12b, [rax+r15+140h]
    0x74, 0x0B,                                     // +0x80 je
    0x66, 0xFF, 0xC1,                               // +0x82 inc cx
    0x66, 0x41, 0x3B, 0xCE,                         // +0x85 cmp cx, r14w
    0x7C, 0xEA,                                     // +0x89 jl
    0xEB, 0x03,                                     // +0x8B jmp
    0x0F, 0xB7, 0xD9,                               // +0x8D movzx ebx, cx
    0x49, 0x8B, 0x4F, 0x60,                         // +0x90 mov rcx, [r15+60h]           (background)
    0x4C, 0x8B, 0x64, 0x24, 0x58,                   // +0x94 mov r12, [rsp+58h]
    0x48, 0x85, 0xC9,                               // +0x99 test rcx, rcx
    0x74, 0x12,                                     // +0x9C je
    0xE8, -1, -1, -1, -1,                           // +0x9E call UiNode::Open
    0x49, 0x8B, 0x4F, 0x60,                         // +0xA3 mov rcx, [r15+60h]
    0x41, 0x0F, 0xB7, 0xD6,                         // +0xA7 movzx edx, r14w
    0xE8, -1, -1, -1, -1,                           // +0xAB call PauseBg::SetItemCount
    0xB8, 0x01, 0x00, 0x00, 0x00,                   // +0xB0 mov eax, 1
};

// PauseListItem::SetItem(item, u8 itemId) (0x142DE33B0): caption at item+0xD0 <- PauseMenuItemText[itemId]
constexpr size_t kSetItemCaptionCall = 0x20;
constexpr int kPauseSetItemSig[] = {
    0x80, 0xFA, 0x31,                   // +0x00 cmp dl, 31h   (50 text entries)
    0x0F, 0x87, -1, -1, -1, -1,         // +0x03 ja
    0x57,                               // +0x09 push rdi
    0x48, 0x83, 0xEC, 0x20,             // +0x0A sub rsp, 20h
    0x48, 0x89, 0x5C, 0x24, 0x30,       // +0x0E mov [rsp+30h], rbx
    0x0F, 0xB6, 0xFA,                   // +0x13 movzx edi, dl
    0x48, 0x8D, 0x99, 0xD0, 0x00, 0x00, 0x00, // +0x16 lea rbx, [rcx+0D0h]
    0x48, 0x8B, 0xCB,                   // +0x1D mov rcx, rbx
    0xE8, -1, -1, -1, -1,               // +0x20 call Caption::SetPauseMenuItemText
};

// Caption::SetPauseMenuItemText (0x1430C4640): table = [g_DataManager + 182988h], count at +182990h
constexpr uintptr_t kPauseCaptionRva = 0x30C4640;
constexpr size_t kCaptionDmMov = 0x0D;    // 48 8B 15 rel32 (7 bytes)
constexpr size_t kCaptionTblDisp = 0x17;  // disp32 of mov rcx, [rdx + disp]
constexpr size_t kCaptionCntDisp = 0x22;  // disp32 of mov eax, [rdx + disp]
constexpr int kPauseCaptionSig[] = {
    0x40, 0x53,                               // +0x00 push rbx
    0x48, 0x83, 0xEC, 0x30,                   // +0x02 sub rsp, 30h
    0x44, 0x0F, 0xB6, 0xCA,                   // +0x06 movzx r9d, dl
    0x48, 0x8B, 0xD9,                         // +0x0A mov rbx, rcx
    0x48, 0x8B, 0x15, -1, -1, -1, -1,         // +0x0D mov rdx, [g_DataManager]
    0x48, 0x8B, 0x8A, 0x88, 0x29, 0x18, 0x00, // +0x14 mov rcx, [rdx+182988h]  (PauseMenuItemText table)
    0x48, 0x85, 0xC9,                         // +0x1B test rcx, rcx
    0x74, 0x24,                               // +0x1E je
    0x8B, 0x82, 0x90, 0x29, 0x18, 0x00,       // +0x20 mov eax, [rdx+182990h]  (count)
    0x4C, 0x3B, 0xC8,                         // +0x26 cmp r9, rax
    0x73, 0x19,                               // +0x29 jae
    0x4B, 0x8D, 0x04, 0x89,                   // +0x2B lea rax, [r9+r9*4]
    0x48, 0x8D, 0x04, 0x81,                   // +0x2F lea rax, [rcx+rax*4]     (20-byte entries)
    0x48, 0x85, 0xC0,                         // +0x33 test rax, rax
    0x74, 0x0C,                               // +0x36 je
    0x8B, 0x48, 0x04,                         // +0x38 mov ecx, [rax+4]          (u32 rel)
    0x48, 0x83, 0xC0, 0x04,                   // +0x3B add rax, 4
    0x48, 0x03, 0xC8,                         // +0x3F add rcx, rax              (string = entry+4+rel)
    0xEB, 0x07,                               // +0x42 jmp
    0x48, 0x8D, 0x0D, -1, -1, -1, -1,         // +0x44 lea rcx, [empty string]
};

// UiNode::Open (0x1430CB330), called by the builder on each used slot before SetItem
constexpr int kPauseOpenNodeSig[] = {
    0x40, 0x53,                   // +0x00 push rbx
    0x48, 0x83, 0xEC, 0x20,       // +0x02 sub rsp, 20h
    0x8B, 0x41, 0x14,             // +0x06 mov eax, [rcx+14h]   (node state flags)
    0x48, 0x8B, 0xD9,             // +0x09 mov rbx, rcx
    0xA8, 0x02,                   // +0x0C test al, 2
    0x0F, 0x87, -1, -1, -1, -1,   // +0x0E ja
    0xA8, 0x04,                   // +0x14 test al, 4
    0x0F, 0x87, -1, -1, -1, -1,   // +0x16 ja
    0x48, 0x89, 0x74, 0x24, 0x40, // +0x1C mov [rsp+40h], rsi
    0x48, 0x8B, 0x71, 0x60,       // +0x21 mov rsi, [rcx+60h]   (anim list)
    0x48, 0x89, 0x7C, 0x24, 0x48, // +0x25 mov [rsp+48h], rdi
    0x48, 0x89, 0x6C, 0x24, 0x38, // +0x2A mov [rsp+38h], rbp
    0x48, 0x85, 0xF6,             // +0x2F test rsi, rsi
    0x0F, 0x84, -1, -1, -1, -1,   // +0x32 je
};

// PauseMenu::Update (0x142DE0890), vtable slot +0x1C0 (data at 0x143B97508): decision dispatch.
constexpr uintptr_t kPauseUpdateRva = 0x2DE0890;
constexpr size_t kUpdMsgWinMov = 0x06; // 48 8B 05 rel32 (7 bytes) -> message-window manager global
constexpr int kPauseUpdateSig[] = {
    0x40, 0x53,                               // +0x00 push rbx
    0x48, 0x83, 0xEC, 0x20,                   // +0x02 sub rsp, 20h
    0x48, 0x8B, 0x05, -1, -1, -1, -1,         // +0x06 mov rax, [g_UiManager]
    0x48, 0x8B, 0xD9,                         // +0x0D mov rbx, rcx
    0x48, 0x85, 0xC0,                         // +0x10 test rax, rax
    0x74, 0x19,                               // +0x13 je
    0x48, 0x8B, 0x80, 0xB8, 0x1E, 0x00, 0x00, // +0x15 mov rax, [rax+1EB8h]   (message window)
    0x48, 0x85, 0xC0,                         // +0x1C test rax, rax
    0x74, 0x0D,                               // +0x1F je
    0x80, 0xB8, 0x8F, 0x00, 0x00, 0x00, 0x00, // +0x21 cmp byte [rax+8Fh], 0  (0 = busy)
    0x0F, 0x84, -1, -1, -1, -1,               // +0x28 je return
    0x48, 0x8B, 0x41, 0x70,                   // +0x2E mov rax, [rcx+70h]     (pause list)
    0x48, 0x85, 0xC0,                         // +0x32 test rax, rax
    0x0F, 0x84, -1, -1, -1, -1,               // +0x35 je
    0x80, 0xB8, 0x4B, 0x01, 0x00, 0x00, 0x00, // +0x3B cmp byte [rax+14Bh], 0 (decided)
    0x0F, 0x84, -1, -1, -1, -1,               // +0x42 je
    0xE8, -1, -1, -1, -1,                     // +0x48 call
    0x4C, 0x8B, 0x5B, 0x70,                   // +0x4D mov r11, [rbx+70h]
    0x41, 0x80, 0xBB, 0x4B, 0x01, 0x00, 0x00, 0x00, // +0x51 cmp byte [r11+14Bh], 0
    0x0F, 0x84, -1, -1, -1, -1,               // +0x59 je
    0x45, 0x0F, 0xB6, 0x9B, 0x4A, 0x01, 0x00, 0x00, // +0x5F movzx r11d, byte [r11+14Ah] (candidate)
    0x41, 0x80, 0xFB, 0x09,                   // +0x67 cmp r11b, 9
    0x0F, 0x87,                               // +0x6B ja (candidates > 9 -> cancel path)
};

// PauseMenu::Update "decide" sound block (0x142DE0B84): SE table entry 0x66 -> PlaySe(id, pos, 0)
constexpr uintptr_t kPauseDecideSeRva = 0x2DE0B84;
constexpr int kPauseDecideSeSig[] = {
    0x48, 0x8B, 0x05, -1, -1, -1, -1,         // +0x00 mov rax, [g_DataManager]
    0x8B, 0x0D, -1, -1, -1, -1,               // +0x07 mov ecx, [g_SeBankIndex]
    0x48, 0x8B, 0x94, 0xC8, 0x40, 0x0A, 0x00, 0x00, // +0x0D mov rdx, [rax+rcx*8+0A40h]
    0x48, 0x8B, 0x42, 0x20,                   // +0x15 mov rax, [rdx+20h]
    0x48, 0x85, 0xC0,                         // +0x19 test rax, rax
    0x74, 0x0F,                               // +0x1C je
    0x48, 0x83, 0x7A, 0x10, 0x66,             // +0x1E cmp qword [rdx+10h], 66h
    0x76, 0x08,                               // +0x23 jbe
    0x48, 0x05, 0x98, 0x01, 0x00, 0x00,       // +0x25 add rax, 198h          (entry 0x66)
    0xEB, 0x07,                               // +0x2B jmp
    0x48, 0x8D, 0x05, -1, -1, -1, -1,         // +0x2D lea rax, [default entry]
    0x8B, 0x08,                               // +0x34 mov ecx, [rax]
    0x85, 0xC9,                               // +0x36 test ecx, ecx
    0x74, 0x0F,                               // +0x38 je
    0x45, 0x33, 0xC0,                         // +0x3A xor r8d, r8d
    0x48, 0x8D, 0x15, -1, -1, -1, -1,         // +0x3D lea rdx, [zero position]
    0xE8, -1, -1, -1, -1,                     // +0x44 call PlaySe
    0xB8, 0x01, 0x00, 0x00, 0x00,             // +0x49 mov eax, 1
    0x89, 0x44, 0x24, 0x40,                   // +0x4E mov [rsp+40h], eax
    0x89, 0x43, 0x18,                         // +0x52 mov [rbx+18h], eax     (decided)
};

// PauseMenu::OpenSingle (0x142DE04A0) - round 8. The second way the SAME PauseMenu object is opened:
// a one-item list (slot 0 = candidate 0 "Close", item id 1) built inline, without PauseList::Build.
// Callers: game-state handler 0x1434F2090 (vtable 0x143C9F428) and the battle sites 0x143329503,
// 0x14332FEB1, 0x1433358DC, 0x1433370E7, 0x143374186 (jmp). Test 7: four Esc menus in battle, the
// PauseMenu::Update heartbeat ran but PauseList::Build never did (no "opened:" line) -> this path.
// Whole function 0x142DE04A0..0x142DE0591; the cursor/background block 0x142DE0508..0x142DE0581 is
// replaced by a stub that appends our row in slot 1 and passes count 2 to the cursor controller
// (desc word [rsp+30h]) and to PauseBg::SetItemCount, then resumes at 0x142DE0582 (epilogue).
constexpr uintptr_t kPauseOpenSingleRva = 0x2DE04A0;
constexpr size_t kSingleOpenNodeCall = 0x4C;  // E8 -> UiNode::Open(slot 0)
constexpr size_t kSingleSetItemCall = 0x63;   // E8 -> PauseListItem::SetItem(slot 0, 1)
constexpr size_t kSingleHookSite = 0x68;      // 0x142DE0508: mov rax,[rdi+0B8h] (both je's land here)
constexpr size_t kSinglePatchLen = 17;        // 7 + 5 + 5 (whole instructions; the rest of the block is dead)
constexpr size_t kSingleCursorCall = 0xC4;    // E8 -> cursor controller finish (0x1430CFB30)
constexpr size_t kSingleBgOpenCall = 0xD2;    // E8 -> UiNode::Open(background)
constexpr size_t kSingleBgCountCall = 0xDD;   // E8 -> PauseBg::SetItemCount(bg, esi)
constexpr size_t kSingleResume = 0xE2;        // 0x142DE0582: mov rsi,[rsp+60h] (epilogue)
constexpr int kPauseOpenSingleSig[] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0xD9, // +0x00
    0xFF, 0x50, 0x20, 0x48, 0x8B, 0x7B, 0x70, 0x48, 0x85, 0xFF, 0x0F, 0x84, 0xC7, 0x00, 0x00, 0x00, // +0x10 rdi = list
    0x48, 0x8B, 0x07, 0x48, 0x8B, 0xCF, 0x48, 0x89, 0x74, 0x24, 0x60, 0xFF, 0x50, 0x20, 0x48, 0xC7, // +0x20
    0xC3, 0xFF, 0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x9F, 0x40, 0x01, 0x00, 0x00, 0x66, 0x89, 0x9F, 0x48, // +0x30 cand[] = 0xFF
    0x01, 0x00, 0x00, 0x48, 0x8B, 0x4F, 0x68, 0x48, 0x85, 0xC9, 0x74, 0x1C, 0xE8, -1, -1, -1,       // +0x40 Open(slot0)
    -1, 0x48, 0x8B, 0x4F, 0x68, 0x48, 0x85, 0xC9, 0x74, 0x0E, 0xB2, 0x01, 0xC6, 0x87, 0x40, 0x01,   // +0x50 cand[0] = 0
    0x00, 0x00, 0x00, 0xE8, -1, -1, -1, -1, 0x48, 0x8B, 0x87, 0xB8, 0x00, 0x00, 0x00, 0x48,         // +0x60 SetItem; site
    0x8D, 0x54, 0x24, 0x30, 0xBE, 0x01, 0x00, 0x00, 0x00, 0xC7, 0x44, 0x24, 0x38, 0x92, 0x00, 0x93, // +0x70 esi = 1
    0x00, 0x44, 0x0F, 0xB6, 0xCE, 0x48, 0x89, 0x74, 0x24, 0x30, 0x44, 0x0F, 0xB6, 0xC6, 0xC7, 0x44, // +0x80 desc count
    0x24, 0x3C, 0xFF, 0xFF, 0xFF, 0xFF, 0x48, 0x8D, 0x8F, 0xB8, 0x00, 0x00, 0x00, 0x66, 0x89, 0x74, // +0x90
    0x24, 0x40, 0xC7, 0x44, 0x24, 0x42, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0x50, 0x48, 0x45, 0x33, 0xC9, // +0xA0 Setup
    0xC6, 0x44, 0x24, 0x20, 0x00, 0x44, 0x0F, 0xB6, 0xC6, 0x48, 0x8D, 0x8F, 0xB8, 0x00, 0x00, 0x00, // +0xB0
    0x40, 0x0F, 0xB6, 0xD6, 0xE8, -1, -1, -1, -1, 0x48, 0x8B, 0x4F, 0x60, 0x48, 0x85, 0xC9,         // +0xC0 finish; bg
    0x74, 0x10, 0xE8, -1, -1, -1, -1, 0x48, 0x8B, 0x4F, 0x60, 0x8B, 0xD6, 0xE8, -1, -1,             // +0xD0 Open(bg); count
    -1, -1, 0x48, 0x8B, 0x74, 0x24, 0x60, 0x48, 0x8B, 0x5C, 0x24, 0x68, 0x48, 0x83, 0xC4, 0x50,     // +0xE0 resume
    0x5F, 0xC3,                                                                                     // +0xF0
};

// Cursor controller finish (0x1430CFB30), called right after Setup by Build and OpenSingle.
constexpr int kPauseCursorFinishSig[] = {
    0x44, 0x88, 0x44, 0x24, 0x18, 0x56, 0x41, 0x54, 0x48, 0x83, 0xEC, 0x68, 0x4C, 0x8B, 0x51, 0x68,
    0x45, 0x0F, 0xB6, 0xD8, 0x44, 0x0F, 0xB6, 0xE2, 0x48, 0x8B, 0xF1, 0x4D, 0x85, 0xD2,
};

#define RPG7_SIGLEN(s) (sizeof(s) / sizeof((s)[0]))

// ---- Engine layout (literal bytes of the signatures above) ----------------------------------------
constexpr size_t kPauseListOff = 0x70;   // PauseMenu -> PauseList
constexpr size_t kListSlotsOff = 0x68;   // PauseList: 10 slot node pointers
constexpr size_t kListCandOff = 0x140;   // PauseList: candidate per slot (0xFF = unused)
constexpr size_t kListChoiceOff = 0x14A; // PauseList: decided candidate
constexpr size_t kListDecidedOff = 0x14B;
constexpr size_t kMsgWinOff = 0x1EB8;    // UiManager -> message window
constexpr size_t kMsgWinIdleOff = 0x8F;  // message window: 0 = busy
constexpr uint32_t kSlots = 10;
constexpr uint8_t kRowCandidate = 0x0A;  // first id past the vanilla 0..9 candidates
constexpr uint8_t kRowItemId = static_cast<uint8_t>(pausetext::kRowIndex);
constexpr uint64_t kHeartbeatMs = 150;   // menu counts as open while its update ran this recently

// =================================================================================================
// Resolved engine pointers
// =================================================================================================
using SetItemFn = void (*)(void* item, uint8_t itemId);
using CaptionFn = void (*)(void* caption, uint8_t id);
using OpenNodeFn = void (*)(void* node);
using PlaySeFn = void (*)(uint32_t seId, const void* pos, uint32_t flags);
using PauseUpdateFn = void (*)(void* self, float dt);

struct Resolved {
    uint8_t* tailSig = nullptr;
    SetItemFn setItem = nullptr;
    OpenNodeFn openNode = nullptr;
    uint8_t* captionFn = nullptr;
    uint8_t* captionCallSite = nullptr;
    uint8_t* const* dataManager = nullptr;
    uint32_t textTableOff = 0;
    uint32_t textCountOff = 0;
    uint8_t* updateFn = nullptr;
    void** updateSlot = nullptr;
    uint8_t* const* uiManager = nullptr;
    // decide sound (optional)
    uint8_t* const* seDm = nullptr;
    const uint32_t* seBankIndex = nullptr;
    const uint32_t* seDefault = nullptr;
    const void* sePos = nullptr;
    PlaySeFn playSe = nullptr;
    // single-item menu (round 8, optional)
    uint8_t* openSingle = nullptr;    // PauseMenu::OpenSingle (all call targets verified)
    uint8_t* cursorFinish = nullptr;  // 0x1430CFB30
    uint8_t* bgCount = nullptr;       // PauseBg::SetItemCount 0x142DE3840
};

Resolved g_r;
std::atomic<PauseUpdateFn> g_origUpdate{nullptr};
std::atomic<CaptionFn> g_origCaption{nullptr};
std::atomic<bool> g_captionHooked{false};
std::atomic<bool> g_rowReady{false}; // builder stub + caption redirect + update hook verified (set once at init)
bool g_seReady = false;

// ---- shared state (atomics: read by overlay / input threads) -----------------------------------
std::atomic<uint64_t> g_heartbeatMs{0};
std::atomic<bool> g_menuHasRow{false};
std::atomic<bool> g_msgBusy{false}; // a game message window (confirmation dialog) is up over the menu
std::atomic<bool> g_updHooked{false};
std::atomic<bool> g_pendingPanelSe{false};
std::atomic<bool> g_openLogged{false};

// ---- game-thread state ------------------------------------------------------------------------
uint8_t* g_rowList = nullptr;
uint32_t g_rowSlot = 0;
bool g_rowShown = true;
SRWLOCK g_textLock = SRWLOCK_INIT;
pausetext::FakeTextBlock* g_fakeBlock = nullptr;
int g_lastTextResult = -1;

// =================================================================================================
// Helpers
// =================================================================================================
uint8_t* RipTarget(uint8_t* insn, size_t dispOff, size_t insnLen) {
    int32_t disp = 0;
    std::memcpy(&disp, insn + dispOff, 4);
    return insn + insnLen + disp;
}

uint8_t* CallTarget(uint8_t* insn) {
    if (insn[0] != 0xE8) return nullptr;
    return RipTarget(insn, 1, 5);
}

bool InTextWithSig(HMODULE hExe, uint8_t* p, const int* sig, size_t len) {
    if (!p) return false;
    const uintptr_t rva = static_cast<uintptr_t>(p - reinterpret_cast<uint8_t*>(hExe));
    return IsRvaInTextSection(hExe, rva, len) && MatchSignatureAt(p, sig, len);
}

// Finds the single 8-byte-aligned qword == value in the image's .rdata (vtable slot). Fails on 0 or 2+.
void** FindUniqueRdataQword(HMODULE hExe, uint64_t value) {
    auto* base = reinterpret_cast<uint8_t*>(hExe);
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    const auto* sec = IMAGE_FIRST_SECTION(nt);
    void** found = nullptr;
    int hits = 0;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (std::memcmp(sec->Name, ".rdata", 6) != 0) continue;
        const size_t size = std::min<size_t>(sec->Misc.VirtualSize, sec->SizeOfRawData) & ~size_t(7);
        auto* q = reinterpret_cast<uint64_t*>(base + sec->VirtualAddress);
        for (size_t k = 0; k < size / 8; ++k) {
            if (q[k] == value) {
                found = reinterpret_cast<void**>(&q[k]);
                ++hits;
            }
        }
    }
    return hits == 1 ? found : nullptr;
}

// Resolves every address without patching anything (also used by the offline harness).
// `vtableValue` = the qword the vtable holds for PauseMenu::Update (= its runtime address in the game).
bool ResolveAddrs(HMODULE hExe, Resolved& r, uint64_t vtableValueDelta, bool verbose) {
    r = Resolved{};
    // 1. Builder tail -> SetItem -> Caption::SetPauseMenuItemText call site (0x142DE33D0), and UiNode::Open
    r.tailSig = ResolveHookTarget(hExe, kPauseListTailRva, kPauseListTailSig, RPG7_SIGLEN(kPauseListTailSig),
                                  "PauseListBuildTail");
    uint8_t* captionAob = ResolveHookTarget(hExe, kPauseCaptionRva, kPauseCaptionSig, RPG7_SIGLEN(kPauseCaptionSig),
                                            "PauseMenuCaption");
    if (r.tailSig && captionAob) {
        uint8_t* setItem = CallTarget(r.tailSig + kTailSetItemCall);
        uint8_t* openNode = CallTarget(r.tailSig + kTailOpenNodeCall);
        if (InTextWithSig(hExe, setItem, kPauseSetItemSig, RPG7_SIGLEN(kPauseSetItemSig)) &&
            InTextWithSig(hExe, openNode, kPauseOpenNodeSig, RPG7_SIGLEN(kPauseOpenNodeSig))) {
            uint8_t* callSite = setItem + kSetItemCaptionCall;
            uint8_t* callTarget = CallTarget(callSite);
            if (callTarget == captionAob) {
                std::memcpy(&r.textTableOff, captionAob + kCaptionTblDisp, 4);
                std::memcpy(&r.textCountOff, captionAob + kCaptionCntDisp, 4);
                if (r.textCountOff == r.textTableOff + 8) {
                    r.setItem = reinterpret_cast<SetItemFn>(setItem);
                    r.openNode = reinterpret_cast<OpenNodeFn>(openNode);
                    r.captionFn = captionAob;
                    r.captionCallSite = callSite;
                    r.dataManager = reinterpret_cast<uint8_t* const*>(RipTarget(captionAob + kCaptionDmMov, 3, 7));
                } else if (verbose) {
                    Log("[PauseMenu] text table offsets 0x%X/0x%X inconsistent; row disabled",
                        static_cast<unsigned>(r.textTableOff), static_cast<unsigned>(r.textCountOff));
                }
            } else if (verbose) {
                Log("[PauseMenu] SetItem caption call site %p target %p != AOB %p; row disabled",
                    static_cast<void*>(callSite), static_cast<void*>(callTarget), static_cast<void*>(captionAob));
            }
        } else if (verbose) {
            Log("[PauseMenu] SetItem/UiNode::Open call targets mismatch; row disabled");
        }
    } else if (r.tailSig && !captionAob && verbose) {
        Log("[PauseMenu] PauseMenuItemText caption setter mismatch; row disabled");
    }
    // 2. PauseMenu::Update + its single vtable slot
    r.updateFn = ResolveHookTarget(hExe, kPauseUpdateRva, kPauseUpdateSig, RPG7_SIGLEN(kPauseUpdateSig),
                                   "PauseMenuUpdate");
    if (r.updateFn) {
        r.uiManager = reinterpret_cast<uint8_t* const*>(RipTarget(r.updateFn + kUpdMsgWinMov, 3, 7));
        const uint64_t want = reinterpret_cast<uint64_t>(r.updateFn) + vtableValueDelta;
        r.updateSlot = FindUniqueRdataQword(hExe, want);
        if (!r.updateSlot && verbose) Log("[PauseMenu] PauseMenu::Update vtable slot not unique/absent; hooks skipped");
    }
    // 3. Decide sound (optional)
    if (uint8_t* se = ResolveHookTarget(hExe, kPauseDecideSeRva, kPauseDecideSeSig, RPG7_SIGLEN(kPauseDecideSeSig),
                                        "PauseDecideSe")) {
        r.seDm = reinterpret_cast<uint8_t* const*>(RipTarget(se + 0x00, 3, 7));
        r.seBankIndex = reinterpret_cast<const uint32_t*>(RipTarget(se + 0x07, 2, 6));
        r.seDefault = reinterpret_cast<const uint32_t*>(RipTarget(se + 0x2D, 3, 7));
        r.sePos = RipTarget(se + 0x3D, 3, 7);
        uint8_t* play = CallTarget(se + 0x44);
        const uintptr_t playRva = play ? static_cast<uintptr_t>(play - reinterpret_cast<uint8_t*>(hExe)) : 0;
        r.playSe = (play && IsRvaInTextSection(hExe, playRva, 16)) ? reinterpret_cast<PlaySeFn>(play) : nullptr;
    }
    // 4. Single-item menu (optional; needs the builder-side helpers resolved above)
    if (r.tailSig && r.setItem && r.openNode) {
        if (uint8_t* os = ResolveHookTarget(hExe, kPauseOpenSingleRva, kPauseOpenSingleSig,
                                            RPG7_SIGLEN(kPauseOpenSingleSig), "PauseMenuOpenSingle")) {
            uint8_t* bgCount = CallTarget(r.tailSig + 0xAB);  // Build tail: call PauseBg::SetItemCount
            uint8_t* finish = CallTarget(os + kSingleCursorCall);
            const bool ok =
                CallTarget(os + kSingleOpenNodeCall) == reinterpret_cast<uint8_t*>(r.openNode) &&
                CallTarget(os + kSingleBgOpenCall) == reinterpret_cast<uint8_t*>(r.openNode) &&
                CallTarget(os + kSingleSetItemCall) == reinterpret_cast<uint8_t*>(r.setItem) &&
                bgCount && CallTarget(os + kSingleBgCountCall) == bgCount &&
                InTextWithSig(hExe, finish, kPauseCursorFinishSig, RPG7_SIGLEN(kPauseCursorFinishSig));
            if (ok) {
                r.openSingle = os;
                r.cursorFinish = finish;
                r.bgCount = bgCount;
            } else if (verbose) {
                Log("[PauseMenu] PauseMenu::OpenSingle call targets mismatch; single-item menu keeps vanilla");
            }
        }
    }
    return r.tailSig && r.setItem && r.captionFn && r.captionCallSite && r.updateSlot;
}

// ---- text table verification & private fake block ----------------------------------------------
bool IsWritable(const void* p) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    return (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

struct SrwExclusiveGuard {
    SRWLOCK* lock;
    explicit SrwExclusiveGuard(SRWLOCK* l) : lock(l) { AcquireSRWLockExclusive(lock); }
    ~SrwExclusiveGuard() { ReleaseSRWLockExclusive(lock); }
    SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
    SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
};

struct TableSwapGuard {
    uint8_t** slot;
    uint8_t* saved;
    TableSwapGuard(uint8_t** s, uint8_t* orig) : slot(s), saved(orig) {}
    ~TableSwapGuard() {
        if (slot) *slot = saved;
    }
    TableSwapGuard(const TableSwapGuard&) = delete;
    TableSwapGuard& operator=(const TableSwapGuard&) = delete;
};

pausetext::FakeTextBlock* EnsureFakeBlockLocked() {
    if (!g_fakeBlock) {
        void* p = VirtualAlloc(nullptr, sizeof(pausetext::FakeTextBlock), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!p) return nullptr;
        auto* blk = static_cast<pausetext::FakeTextBlock*>(p);
        pausetext::InitFakeTextBlock(*blk);
        g_fakeBlock = blk;
    }
    return g_fakeBlock;
}

// Verifies the caption redirect is installed and PauseMenuItemText #13 looks sane (count > 13,
// entry 13 id == 0x99CF0D). Never writes into the game's text table. Logs only on status changes.
bool VerifyRowTextTable() {
    SrwExclusiveGuard lock(&g_textLock);
    bool ok = false;
    bool ru = false;
    const char* status = "hook-missing";
    int statusId = 0;
    if (g_captionHooked.load(std::memory_order_acquire) && g_fakeBlock) {
        pausetext::TableCheck chk = pausetext::TableCheck::BadTable;
        uint8_t* dm = g_r.dataManager ? *g_r.dataManager : nullptr;
        if (dm) {
            uint8_t** tableSlot = reinterpret_cast<uint8_t**>(dm + g_r.textTableOff);
            if (IsWritable(tableSlot)) {
                const uint8_t* table = *tableSlot;
                uint32_t count = 0;
                std::memcpy(&count, dm + g_r.textCountOff, 4);
                chk = pausetext::VerifyRowEntry(table, count);
                if (chk == pausetext::TableCheck::Ok) {
                    ru = pausetext::WantRussianLabel(GetConfig().pauseMenuLabelLang, table, count);
                    ok = true;
                }
            }
        }
        status = pausetext::TableCheckName(chk);
        statusId = 1 + static_cast<int>(chk);
    }
    const int code = (ok ? 0 : 1 + statusId) * 2 + (ru ? 1 : 0);
    if (code != g_lastTextResult) {
        Log("[PauseMenu] text entry #13 (id 0x%X): %s, label %s",
            static_cast<unsigned>(pausetext::kRowGlobalId), status, ru ? "RU" : "EN");
    }
    g_lastTextResult = code;
    return ok;
}

// ---- sound / hint -------------------------------------------------------------------------------
void PlayDecideSe() {
    if (!g_seReady || !GetConfig().pauseMenuSfx) return;
    uint8_t* dm = *g_r.seDm;
    if (!dm) return;
    const uint32_t bank = *g_r.seBankIndex;
    if (bank >= 64) return;
    uint8_t* tbl = *reinterpret_cast<uint8_t**>(dm + static_cast<size_t>(bank) * 8 + 0xA40);
    if (!tbl) return;
    uint8_t* arr = *reinterpret_cast<uint8_t**>(tbl + 0x20);
    uint64_t n = 0;
    std::memcpy(&n, tbl + 0x10, 8);
    const uint32_t* entry = (arr && n > 0x66) ? reinterpret_cast<const uint32_t*>(arr + 0x198) : g_r.seDefault;
    if (entry && *entry) g_r.playSe(*entry, g_r.sePos, 0);
}

void ShowToggleHint(bool on) {
    const wchar_t* hint = on ? kPauseToggleHintOn : kPauseToggleHintOff;
    if (hint && hint[0]) ShowOverlayToast(hint, 4.5f);
}

bool MessageWindowBusy() {
    uint8_t* ui = *g_r.uiManager;
    if (!ui) return false;
    uint8_t* mw = *reinterpret_cast<uint8_t**>(ui + kMsgWinOff);
    return mw && mw[kMsgWinIdleOff] == 0;
}

// =================================================================================================
// Hooks (game thread)
// =================================================================================================

// Redirected target of PauseListItem::SetItem's call to Caption::SetPauseMenuItemText (0x142DE33D0).
// For id == 13 while the row feature is active, temporarily swaps [dm + textTableOff] to our private
// FakeTextBlock so entry #13 resolves to our label with no +-2 GB constraint, then restores the qword.
void Hook_SetPauseMenuItemText(void* caption, uint8_t id) {
    CaptionFn orig = g_origCaption.load(std::memory_order_acquire);
    if (!orig) return;
    if (id != kRowItemId || !g_rowReady.load(std::memory_order_acquire) ||
        !g_captionHooked.load(std::memory_order_acquire) || !GetConfig().pauseMenuToggle) {
        orig(caption, id);
        return;
    }

    SrwExclusiveGuard lock(&g_textLock);
    uint8_t* dm = g_r.dataManager ? *g_r.dataManager : nullptr;
    if (dm) {
        uint8_t** tableSlot = reinterpret_cast<uint8_t**>(dm + g_r.textTableOff);
        if (IsWritable(tableSlot)) {
            uint8_t* realTable = *tableSlot;
            uint32_t count = 0;
            std::memcpy(&count, dm + g_r.textCountOff, 4);
            if (pausetext::VerifyRowEntry(realTable, count) == pausetext::TableCheck::Ok) {
                if (pausetext::FakeTextBlock* blk = EnsureFakeBlockLocked()) {
                    const bool ru = pausetext::WantRussianLabel(GetConfig().pauseMenuLabelLang, realTable, count);
                    const bool on = ModEnabled();
                    pausetext::SetFakeRowLabel(*blk, ru, on);
                    g_rowShown = on;
                    TableSwapGuard restore(tableSlot, realTable);
                    *tableSlot = blk->entries;
                    orig(caption, id);
                    return;
                }
            }
        }
    }
    orig(caption, id);
}

// Called by the builder-tail stub with r15 = list, r14w = vanilla item count; returns the new count.
uint32_t OnListBuilt(uint8_t* list, uint32_t count) {
    count &= 0xFFFFu;
    g_rowList = nullptr;
    g_menuHasRow.store(false, std::memory_order_relaxed);
    const char* why = nullptr;
    if (!list || !g_rowReady.load(std::memory_order_acquire)) {
        why = "row unavailable";
    } else if (!GetConfig().pauseMenuToggle) {
        why = "disabled in [PauseMenu]";
    } else if (count >= kSlots) {
        why = "list full";
    } else {
        uint8_t* slot = *reinterpret_cast<uint8_t**>(list + kListSlotsOff + count * 8);
        if (!slot) {
            why = "slot node missing";
        } else if (list[kListCandOff + count] != 0xFF) {
            why = "slot not empty";
        } else {
            const bool on = ModEnabled();
            if (!VerifyRowTextTable()) {
                why = "text entry unavailable";
            } else {
                list[kListCandOff + count] = kRowCandidate;
                g_r.openNode(slot);
                g_rowShown = on;
                g_r.setItem(slot, kRowItemId);
                g_rowList = list;
                g_rowSlot = count;
                g_menuHasRow.store(true, std::memory_order_relaxed);
                Log("[PauseMenu] opened: %u game items, row added at slot %u (mod %s)",
                    static_cast<unsigned>(count), static_cast<unsigned>(count), g_rowShown ? "ON" : "OFF");
                return count + 1;
            }
        }
    }
    Log("[PauseMenu] opened: %u game items, no row (%s) -> fallback panel / [F9]",
        static_cast<unsigned>(count), why);
    return count;
}

// Called by the OpenSingle stub (rdi = list) after the game built its one-item list (slot 0 = candidate 0).
// Returns the item count the stub hands to the cursor controller and the background: 2 with our row, else 1.
uint32_t OnSingleBuilt(uint8_t* list) {
    // [Round 14] While the window is in the background the game re-runs OpenSingle every frame (log had ~3000
    // identical lines in 8 s). The row is still re-added each time (vanilla rebuild), but log once per burst.
    // [Round 14 review] Quiet gap 1 s; an outcome change (row / no row reason / mod state) is always logged.
    static uint64_t previousBuild = 0;
    static const char* previousOutcome = "";
    const uint64_t now = GetTickCount64();
    const bool burstStart = !previousBuild || now - previousBuild >= 1000;
    previousBuild = now;
    const auto shouldReport = [&](const char* outcome) {
        const bool r = burstStart || outcome != previousOutcome;
        previousOutcome = outcome;
        return r;
    };
    g_rowList = nullptr;
    g_menuHasRow.store(false, std::memory_order_relaxed);
    const char* why = nullptr;
    if (!list || !g_rowReady.load(std::memory_order_acquire)) {
        why = "row unavailable";
    } else if (!GetConfig().pauseMenuToggle) {
        why = "disabled in [PauseMenu]";
    } else if (!*reinterpret_cast<uint8_t**>(list + kListSlotsOff) || list[kListCandOff] != 0) {
        why = "game item missing"; // vanilla slot 0 not built -> leave the menu exactly as the game made it
    } else {
        uint8_t* slot = *reinterpret_cast<uint8_t**>(list + kListSlotsOff + 8);
        if (!slot) {
            why = "slot node missing";
        } else if (list[kListCandOff + 1] != 0xFF) {
            why = "slot not empty";
        } else if (!VerifyRowTextTable()) {
            why = "text entry unavailable";
        } else {
            list[kListCandOff + 1] = kRowCandidate;
            g_r.openNode(slot);
            g_rowShown = ModEnabled();
            g_r.setItem(slot, kRowItemId);
            g_rowList = list;
            g_rowSlot = 1;
            g_menuHasRow.store(true, std::memory_order_relaxed);
            if (shouldReport(g_rowShown ? "row-on" : "row-off")) {
                Log("[PauseMenu] opened (single-item menu): 1 game item, row added at slot 1 (mod %s)",
                    g_rowShown ? "ON" : "OFF");
            }
            return 2;
        }
    }
    if (shouldReport(why)) {
        Log("[PauseMenu] opened (single-item menu): no row (%s) -> fallback panel / [F9]", why);
    }
    return 1;
}

void RefreshRow(uint8_t* list, bool on) {
    g_rowShown = on; // one attempt per state change (no per-frame retries)
    uint8_t* slot = *reinterpret_cast<uint8_t**>(list + kListSlotsOff + g_rowSlot * 8);
    if (!slot || !VerifyRowTextTable()) return;
    g_r.setItem(slot, kRowItemId);
}

void PreUpdate(uint8_t* self) {
    const bool busy = MessageWindowBusy();
    if (g_msgBusy.load(std::memory_order_relaxed) != busy) {
        g_msgBusy.store(busy, std::memory_order_relaxed);
    }
    const bool wasClosed = (g_heartbeatMs.load(std::memory_order_relaxed) == 0);
    g_heartbeatMs.store(GetTickCount64(), std::memory_order_relaxed);
    if (g_pendingPanelSe.load(std::memory_order_acquire) && g_pendingPanelSe.exchange(false, std::memory_order_acq_rel)) {
        PlayDecideSe();
    }
    uint8_t* list = *reinterpret_cast<uint8_t**>(self + kPauseListOff);
    const bool hasRow = list && list == g_rowList && g_rowSlot < kSlots && list[kListCandOff + g_rowSlot] == kRowCandidate;
    if (g_menuHasRow.load(std::memory_order_relaxed) != hasRow) {
        g_menuHasRow.store(hasRow, std::memory_order_relaxed);
    }
    if (!hasRow) {
        if (wasClosed) WakeAdsOverlay();
        return;
    }

    if (list[kListDecidedOff] != 0 && list[kListChoiceOff] == kRowCandidate && !busy) {
        const bool on = !ModEnabled();
        SetModEnabled(on, "pause-menu");
        const uint16_t reset = 0x00FF; // = the game's own "rejected item" reset: menu stays open
        std::memcpy(list + kListChoiceOff, &reset, 2);
        PlayDecideSe();
        Log("[PauseMenu] toggle -> %s (menu row)", on ? "ON" : "OFF");
        ShowToggleHint(on);
    }
    const bool want = ModEnabled();
    if (want != g_rowShown) RefreshRow(list, want);
}

void Hook_PauseMenuUpdate(void* self, float dt) {
    if (self) PreUpdate(static_cast<uint8_t*>(self));
    if (PauseUpdateFn fn = g_origUpdate.load(std::memory_order_acquire)) fn(self, dt);
}

// ---- installers --------------------------------------------------------------------------------
bool InstallUpdateVtableHook() {
    void** slot = g_r.updateSlot;
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        Log("[PauseMenu] VirtualProtect on vtable slot failed (%lu); hooks skipped", GetLastError());
        return false;
    }
    g_origUpdate.store(reinterpret_cast<PauseUpdateFn>(g_r.updateFn), std::memory_order_release);
    const LONG64 prev = InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(slot),
                                                     reinterpret_cast<LONG64>(&Hook_PauseMenuUpdate),
                                                     reinterpret_cast<LONG64>(g_r.updateFn));
    DWORD dummy = 0;
    VirtualProtect(slot, sizeof(void*), old, &dummy);
    if (prev != reinterpret_cast<LONG64>(g_r.updateFn)) {
        Log("[PauseMenu] vtable slot %p changed under us (0x%llX); hooks skipped", slot,
            static_cast<unsigned long long>(prev));
        return false;
    }
    Log("[PauseMenu] PauseMenu::Update vtable slot %p -> hook (orig %p)", slot, g_r.updateFn);
    return true;
}

bool InstallCaptionHook() {
    uint8_t* callSite = g_r.captionCallSite;
    uint8_t* captionFn = g_r.captionFn;
    if (!callSite || !captionFn) return false;
    if (callSite[0] != 0xE8 || CallTarget(callSite) != captionFn) {
        Log("[PauseMenu] caption call site %p changed under us; row disabled", static_cast<void*>(callSite));
        return false;
    }
    {
        SrwExclusiveGuard lock(&g_textLock);
        if (!EnsureFakeBlockLocked()) {
            Log("[PauseMenu] failed to allocate private text block; row disabled");
            return false;
        }
    }
    uint8_t* stub = AllocNearAddress(callSite, 64, PAGE_EXECUTE_READWRITE);
    if (!stub) {
        Log("[PauseMenu] AllocNearAddress failed near call site %p; row disabled", static_cast<void*>(callSite));
        return false;
    }
    const int64_t diff = reinterpret_cast<intptr_t>(stub) - reinterpret_cast<intptr_t>(callSite + 5);
    if (diff < static_cast<int64_t>(INT32_MIN) || diff > static_cast<int64_t>(INT32_MAX)) {
        Log("[PauseMenu] caption stub %p out of rel32 range from %p; row disabled", static_cast<void*>(stub),
            static_cast<void*>(callSite));
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    WriteAbsJmp64(stub, reinterpret_cast<const void*>(&Hook_SetPauseMenuItemText));
    DWORD old = 0;
    VirtualProtect(stub, 64, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), stub, 14);

    // Publish original before patching the call site so any concurrent call is safe.
    g_origCaption.store(reinterpret_cast<CaptionFn>(captionFn), std::memory_order_release);

    const int32_t rel = static_cast<int32_t>(diff);
    uint8_t relBytes[4];
    std::memcpy(relBytes, &rel, 4);
    if (!PatchCodeBytes(callSite + 1, relBytes, 4)) {
        Log("[PauseMenu] VirtualProtect on caption call site %p failed; row disabled", static_cast<void*>(callSite));
        g_origCaption.store(nullptr, std::memory_order_release);
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    g_captionHooked.store(true, std::memory_order_release);
    Log("[PauseMenu] caption hook at %p (call site %p)", static_cast<void*>(captionFn), static_cast<void*>(callSite));
    return true;
}

// Builder-tail stub (r15 = list, r14w = count, rsp 16-aligned at the site; volatiles saved anyway):
//   push rax,rcx,rdx,r8..r11 / sub rsp,28h / mov rcx,r15 / movzx edx,r14w / call [OnListBuilt]
//   add rsp,28h / movzx r14d,ax / pop r11..r8,rdx,rcx,rax / <17 stolen bytes> / jmp site+17
size_t BuildTailStub(uint8_t* stub, const uint8_t* site, const void* callee) {
    static const uint8_t kPre[] = {
        0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, // push rax rcx rdx r8 r9 r10 r11
        0x48, 0x83, 0xEC, 0x28,                                           // sub rsp, 28h
        0x4C, 0x89, 0xF9,                                                 // mov rcx, r15
        0x41, 0x0F, 0xB7, 0xD6,                                           // movzx edx, r14w
        0xFF, 0x15, 0x00, 0x00, 0x00, 0x00,                               // call [rip+X] (patched below)
        0x48, 0x83, 0xC4, 0x28,                                           // add rsp, 28h
        0x44, 0x0F, 0xB7, 0xF0,                                           // movzx r14d, ax
        0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58, // pop r11 r10 r9 r8 rdx rcx rax
    };
    constexpr size_t kCallDisp = 24; // offset of the rel32 of "call [rip+X]" inside kPre
    size_t n = 0;
    std::memcpy(stub, kPre, sizeof(kPre));
    n += sizeof(kPre);
    std::memcpy(stub + n, site, kTailStolen);
    n += kTailStolen;
    WriteAbsJmp64(stub + n, site + kTailStolen);
    n += 14;
    const size_t dataOff = n;
    const uint64_t target = reinterpret_cast<uint64_t>(callee);
    std::memcpy(stub + dataOff, &target, 8);
    n += 8;
    const int32_t rel = static_cast<int32_t>(dataOff - (kCallDisp + 4));
    std::memcpy(stub + kCallDisp, &rel, 4);
    return n;
}

bool InstallTailHook() {
    uint8_t* site = g_r.tailSig + kTailHookSite;
    auto* stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 128, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!stub) return false;
    const size_t n = BuildTailStub(stub, site, reinterpret_cast<const void*>(&OnListBuilt));
    DWORD old = 0;
    VirtualProtect(stub, 128, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), stub, n);

    uint8_t patch[kTailStolen];
    WriteAbsJmp64(patch, stub);
    for (size_t i = 14; i < kTailStolen; ++i) patch[i] = 0x90;
    if (!PatchCodeBytes(site, patch, kTailStolen)) {
        Log("[PauseMenu] VirtualProtect on builder tail failed; row disabled");
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    Log("[PauseMenu] PauseList::Build tail hook at %p (stub %p, %zu B)", site, stub, n);
    return true;
}

// OpenSingle stub: replaces 0x142DE0508..0x142DE0581 (cursor setup + background) of the one-item menu.
// Entered by jmp with the function's own frame (rsp 16-aligned, rbx = PauseMenu, rdi = list, rsi saved at
// [rsp+60h] and restored by the epilogue). rax/rcx/rdx/r8..r11 and flags are dead at the site (the
// original block reloads all of them). Identical to the original block except: esi = item count returned
// by OnSingleBuilt (the original hard-codes esi = 1 and reuses sil for the "1" constants, which stay 1).
//   mov rcx,rdi / call [OnSingleBuilt] / movzx esi,ax
//   <original Setup block with literal 1s; desc qword [rsp+30h] = rsi (count, cursor 0)> / call [rax+48h]
//   xor r9d,r9d / mov byte [rsp+20h],0 / mov r8d,1 / lea rcx,[rdi+0B8h] / mov edx,1 / call [finish]
//   mov rcx,[rdi+60h] / test rcx,rcx / je L / call [UiNode::Open] / mov rcx,[rdi+60h] / mov edx,esi /
//   call [PauseBg::SetItemCount] / L: jmp [resume = 0x142DE0582]
constexpr size_t kSingleStubCode = 0x93;
constexpr size_t kSingleStubData = 0x98; // 5 qwords: OnSingleBuilt, finish, UiNode::Open, SetItemCount, resume
constexpr size_t kSingleStubSize = kSingleStubData + 5 * 8;

size_t BuildSingleStub(uint8_t* stub, const void* onBuilt, const void* finish, const void* openNode,
                       const void* bgCount, const void* resume) {
    static const uint8_t kCode[kSingleStubCode] = {
        0x48, 0x8B, 0xCF,                               // 00 mov rcx, rdi
        0xFF, 0x15, 0x00, 0x00, 0x00, 0x00,             // 03 call [rip+d0]          (disp @05, next 09)
        0x0F, 0xB7, 0xF0,                               // 09 movzx esi, ax
        0x48, 0x8B, 0x87, 0xB8, 0x00, 0x00, 0x00,       // 0C mov rax, [rdi+0B8h]
        0x48, 0x8D, 0x54, 0x24, 0x30,                   // 13 lea rdx, [rsp+30h]
        0xC7, 0x44, 0x24, 0x38, 0x92, 0x00, 0x93, 0x00, // 18 mov dword [rsp+38h], 930092h
        0x41, 0xB9, 0x01, 0x00, 0x00, 0x00,             // 20 mov r9d, 1
        0x48, 0x89, 0x74, 0x24, 0x30,                   // 26 mov [rsp+30h], rsi
        0x41, 0xB8, 0x01, 0x00, 0x00, 0x00,             // 2B mov r8d, 1
        0xC7, 0x44, 0x24, 0x3C, 0xFF, 0xFF, 0xFF, 0xFF, // 31 mov dword [rsp+3Ch], -1
        0x48, 0x8D, 0x8F, 0xB8, 0x00, 0x00, 0x00,       // 39 lea rcx, [rdi+0B8h]
        0x66, 0xC7, 0x44, 0x24, 0x40, 0x01, 0x00,       // 40 mov word [rsp+40h], 1
        0xC7, 0x44, 0x24, 0x42, 0x01, 0x00, 0xFF, 0xFF, // 47 mov dword [rsp+42h], 0FFFF0001h
        0xFF, 0x50, 0x48,                               // 4F call [rax+48h]          (cursor Setup)
        0x45, 0x33, 0xC9,                               // 52 xor r9d, r9d
        0xC6, 0x44, 0x24, 0x20, 0x00,                   // 55 mov byte [rsp+20h], 0
        0x41, 0xB8, 0x01, 0x00, 0x00, 0x00,             // 5A mov r8d, 1
        0x48, 0x8D, 0x8F, 0xB8, 0x00, 0x00, 0x00,       // 60 lea rcx, [rdi+0B8h]
        0xBA, 0x01, 0x00, 0x00, 0x00,                   // 67 mov edx, 1
        0xFF, 0x15, 0x00, 0x00, 0x00, 0x00,             // 6C call [rip+d1]          (disp @6E, next 72)
        0x48, 0x8B, 0x4F, 0x60,                         // 72 mov rcx, [rdi+60h]
        0x48, 0x85, 0xC9,                               // 76 test rcx, rcx
        0x74, 0x12,                                     // 79 je 8D
        0xFF, 0x15, 0x00, 0x00, 0x00, 0x00,             // 7B call [rip+d2]          (disp @7D, next 81)
        0x48, 0x8B, 0x4F, 0x60,                         // 81 mov rcx, [rdi+60h]
        0x8B, 0xD6,                                     // 85 mov edx, esi
        0xFF, 0x15, 0x00, 0x00, 0x00, 0x00,             // 87 call [rip+d3]          (disp @89, next 8D)
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00,             // 8D jmp [rip+d4]           (disp @8F, next 93)
    };
    struct Fix { size_t dispAt; size_t nextIp; int slot; };
    static const Fix kFix[] = {{0x05, 0x09, 0}, {0x6E, 0x72, 1}, {0x7D, 0x81, 2}, {0x89, 0x8D, 3}, {0x8F, 0x93, 4}};
    std::memset(stub, 0xCC, kSingleStubSize);
    std::memcpy(stub, kCode, sizeof(kCode));
    const void* data[5] = {onBuilt, finish, openNode, bgCount, resume};
    for (int i = 0; i < 5; ++i) {
        const uint64_t q = reinterpret_cast<uint64_t>(data[i]);
        std::memcpy(stub + kSingleStubData + i * 8, &q, 8);
    }
    for (const Fix& f : kFix) {
        const int32_t rel = static_cast<int32_t>(kSingleStubData + f.slot * 8) - static_cast<int32_t>(f.nextIp);
        std::memcpy(stub + f.dispAt, &rel, 4);
    }
    return kSingleStubSize;
}

bool InstallSingleHook() {
    uint8_t* fn = g_r.openSingle;
    if (!fn || !g_r.cursorFinish || !g_r.bgCount || !g_r.openNode) return false;
    uint8_t* site = fn + kSingleHookSite;
    auto* stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 256, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!stub) return false;
    const size_t n = BuildSingleStub(stub, reinterpret_cast<const void*>(&OnSingleBuilt), g_r.cursorFinish,
                                     reinterpret_cast<const void*>(g_r.openNode), g_r.bgCount, fn + kSingleResume);
    DWORD old = 0;
    VirtualProtect(stub, 256, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), stub, n);

    uint8_t patch[kSinglePatchLen];
    WriteAbsJmp64(patch, stub);
    for (size_t i = 14; i < kSinglePatchLen; ++i) patch[i] = 0x90;
    if (!PatchCodeBytes(site, patch, kSinglePatchLen)) {
        Log("[PauseMenu] VirtualProtect on OpenSingle failed; single-item menu keeps vanilla");
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    Log("[PauseMenu] PauseMenu::OpenSingle hook at %p (stub %p, %zu B)", static_cast<void*>(site),
        static_cast<void*>(stub), n);
    return true;
}

bool HeartbeatFresh() {
    uint64_t hb = g_heartbeatMs.load(std::memory_order_relaxed);
    if (hb == 0) return false;
    if (GetTickCount64() - hb < kHeartbeatMs) return true;
    g_heartbeatMs.compare_exchange_strong(hb, 0, std::memory_order_relaxed);
    return false;
}

HWND ForegroundGameWindow() {
    HWND fg = GetForegroundWindow();
    if (!fg || IsIconic(fg)) return nullptr;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId() ? fg : nullptr;
}

} // namespace

// =================================================================================================
// Public API
// =================================================================================================
bool InitPauseMenu(HMODULE hExe) {
    const auto& cfg = GetConfig();
    if (!cfg.pauseMenuToggle) {
        Log("[PauseMenu] disabled ([PauseMenu] ShowToggle=0); F9 still toggles the mod");
        return true;
    }
    ResolveAddrs(hExe, g_r, 0, true);
    if (!g_r.updateFn || !g_r.updateSlot || !g_r.uiManager) {
        Log("[PauseMenu] PauseMenu::Update not verified -> no row, no panel (F9 only)");
        return false;
    }
    g_seReady = g_r.seDm && g_r.seBankIndex && g_r.seDefault && g_r.sePos && g_r.playSe;
    if (!InstallUpdateVtableHook()) return false;
    g_updHooked.store(true, std::memory_order_release);

    bool tailOk = false;
    if (g_r.tailSig && g_r.setItem && g_r.openNode && g_r.captionFn && g_r.captionCallSite && g_r.dataManager) {
        if (InstallCaptionHook()) {
            g_rowReady.store(true, std::memory_order_release); // published before the stub can ever run
            tailOk = InstallTailHook();
            if (!tailOk) g_rowReady.store(false, std::memory_order_release);
        }
    }
    // Round 8: the one-item pause menu (PauseMenu::OpenSingle) gets the row too. Only with the builder row
    // live (same caption hook / text check / update handler); fails closed to the vanilla one-item menu.
    const bool singleOk = tailOk && InstallSingleHook();
    if (tailOk && !singleOk) Log("[PauseMenu] single-item menu: no row (OpenSingle not verified) -> panel / [F9]");
    Log("[PauseMenu] ready: native row=%d (single-item menu %d), fallback panel=%d, decide SE=%d", tailOk ? 1 : 0,
        singleOk ? 1 : 0, cfg.pauseMenuPanel ? 1 : 0, g_seReady ? 1 : 0);
    return true;
}

bool PauseMenuOpen() {
    const bool open = g_updHooked.load(std::memory_order_acquire) && HeartbeatFresh();
    if (open != g_openLogged.load(std::memory_order_relaxed) &&
        open != g_openLogged.exchange(open, std::memory_order_acq_rel)) {
        if (open) {
            Log("[PauseMenu] menu visible (%s)", g_menuHasRow.load(std::memory_order_relaxed) ? "native row" : "no row");
        } else {
            Log("[PauseMenu] closed");
        }
    }
    return open;
}

PausePanelInfo GetPausePanelInfo() {
    PausePanelInfo info;
    info.modOn = ModEnabled();
    if (!PauseMenuOpen()) return info;
    const auto& cfg = GetConfig();
    info.wanted = cfg.pauseMenuToggle && cfg.pauseMenuPanel &&
                  !g_menuHasRow.load(std::memory_order_relaxed) && !g_msgBusy.load(std::memory_order_relaxed);
    return info;
}

void GetPausePanelRect(int w, int h, float& x0, float& y0, float& x1, float& y1) {
    const auto& cfg = GetConfig();
    const float W = static_cast<float>(w), H = static_cast<float>(h);
    const float unit = std::min(W, H) / 1080.0f;
    const float pw = 300.0f * unit, ph = 44.0f * unit;
    x1 = std::clamp(cfg.pauseMenuPanelRight, 0.2f, 1.0f) * W;
    y0 = std::clamp(cfg.pauseMenuPanelTop, 0.0f, 0.9f) * H;
    x0 = x1 - pw;
    y1 = y0 + ph;
}

bool PausePanelTryClick() {
    if (!GetPausePanelInfo().wanted) return false;
    HWND hw = ForegroundGameWindow();
    if (!hw) return false;
    POINT pt{};
    RECT rc{};
    if (!GetCursorPos(&pt) || !ScreenToClient(hw, &pt) || !GetClientRect(hw, &rc)) return false;
    float x0, y0, x1, y1;
    GetPausePanelRect(rc.right - rc.left, rc.bottom - rc.top, x0, y0, x1, y1);
    if (pt.x < x0 || pt.x >= x1 || pt.y < y0 || pt.y >= y1) return false;
    const bool on = !ModEnabled();
    SetModEnabled(on, "pause-menu");
    g_pendingPanelSe.store(true, std::memory_order_release); // decide SE on the game thread
    Log("[PauseMenu] toggle -> %s (panel click)", on ? "ON" : "OFF");
    ShowToggleHint(on);
    return true;
}

} // namespace rpg7
