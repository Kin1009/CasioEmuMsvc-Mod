// cwmode_880plus.hpp - signature discovery for the fx-880BTG PLUS FY-523A
// firmware (512 KiB, hardware_id 5) and a thin adapter that lets the existing
// cwmode::patch() writer install a mode using those discovered addresses.
//
// Why this exists
// ---------------
// cwmode::analyze(Model::Cw880) carries the EY-007A (fx-92B) signatures.  The
// FY-523A firmware is the same ML620909 family and has byte-identical menu /
// mode-table code, but four signature *sites* differ by a few bytes and the
// mode count lives at 0x230C instead of 0x1F34.  cwmode.cpp is owned by the
// parent session, so this header discovers the FY-523A addresses itself and
// builds a temporary "canonical-signature ROM": only the bytes cwmode's
// analyzer looks at are rewritten to its canonical pattern, with the real
// addresses embedded.  cwmode::patch() then runs unchanged on that copy, and
// every planted byte that the patcher did not itself overwrite is restored
// from the pristine input.  All actual patch addresses therefore come from
// signatures discovered in the supplied ROM; none is a hardcoded offset.
//
// Discovered on the read-only stock ROM (see DEV880PLUS_CWAPP.md):
//   mode count ref 0x49DA5, count byte 0x230C (13), mode table 0x655E,
//   string table 0xA0C8, menu hook 0xEBF8, mode hooks 0x49E92 / 0x4A10A
//   (+0x12), main entry 0x7480 -> main func 0x3D800, main hook 0x3D8FC
//   (BL 0x4B338; resume B 0x3D900), code end 0x5C812.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "cwmode.hpp"

namespace wiz {
namespace cwmode880plus {

struct Analysis {
    bool ok = false;
    std::string error;
    cwmode::Analysis canon;  // filled with the discovered FY-523A addresses

    uint32_t mode_num_ref = 0;
    uint32_t mode_num_addr = 0;
    uint32_t main_entry = 0;
    uint32_t main_func = 0;
    uint32_t main_hook = 0;
    uint32_t comp_func = 0;
    uint32_t menu_hook = 0;
    uint32_t mode_hook_1 = 0;
    uint32_t mode_hook_2 = 0;
    uint32_t sys_mode_table = 0;
    uint32_t sys_str_table = 0;
    uint32_t code_end = 0;
};

// ------------------------------------------------------------------ patterns
struct PatByte {
    uint8_t value = 0;
    uint8_t mask = 0;
};

inline std::vector<PatByte> parse(const char* sig) {
    std::vector<PatByte> out;
    int hi = -2;
    for (const char* p = sig; *p; ++p) {
        char c = *p;
        if (c == ' ') { hi = -2; continue; }
        if (c == '?') {
            if (hi == -2) hi = -1;
            else { out.push_back({(uint8_t)(hi > 0 ? (hi << 4) : 0), (uint8_t)(hi > 0 ? 0xF0 : 0)}); hi = -2; }
            continue;
        }
        int d = -1;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        if (d < 0) { hi = -2; continue; }
        if (hi == -2) hi = d;
        else { out.push_back({(uint8_t)((hi << 4) | d), 0xFF}); hi = -2; }
    }
    return out;
}

inline int64_t find(const std::vector<uint8_t>& rom, uint32_t start, uint32_t size,
                    const char* sig) {
    auto p = parse(sig);
    if (p.empty()) return -1;
    uint64_t end = (uint64_t)start + size;
    if (end > rom.size()) end = rom.size();
    for (uint64_t i = start; i + p.size() <= end; ++i) {
        bool hit = true;
        for (size_t k = 0; k < p.size(); ++k)
            if ((rom[(size_t)i + k] & p[k].mask) != p[k].value) { hit = false; break; }
        if (hit) return (int64_t)i;
    }
    return -1;
}

inline uint16_t u16(const std::vector<uint8_t>& rom, uint32_t at) {
    return (uint16_t)(rom[at] | (rom[at + 1] << 8));
}
inline uint32_t branch_target(const std::vector<uint8_t>& rom, uint32_t at) {
    return ((rom[at + 1] & 0x0F) << 16) | (uint32_t)(rom[at + 2] | (rom[at + 3] << 8));
}

// Discover every FY-523A signature site from the bytes of `rom`.  No address
// is hardcoded; the version marker is only used to reject other firmwares.
inline Analysis analyze(const std::vector<uint8_t>& rom) {
    Analysis a;
    const uint32_t window = cwmode::model_window(cwmode::Model::Cw880);
    if (rom.size() < 0x60000) { a.error = "FY-523A needs at least a 0x60000-byte ROM"; return a; }

    // Structural discriminator: FY-523A's mode-count routine has the extra
    // `fe e1` bytes that EY-007A lacks.  (Version string FY-523A at 0x5FFEE is
    // the independent model authority; it is never used as a patch address.)
    const char* fy = "FY-523A ";
    bool version_ok = true;
    for (size_t i = 0; i < 8; ++i)
        if (0x5FFEE + i >= rom.size() || (char)rom[0x5FFEE + i] != fy[i]) version_ok = false;
    int64_t ref = find(rom, 0, window,
        "ce f8 01 f? ?? ?? fe e1 10 90 ?? ?? 03 70 02 c0 01 10 01 ce");
    if (ref < 0 || !version_ok) {
        a.error = "not FY-523A firmware (mode-count signature / version not found)";
        return a;
    }
    a.mode_num_ref = (uint32_t)ref;
    a.mode_num_addr = u16(rom, a.mode_num_ref + 10);
    if (a.mode_num_addr + 1 >= window) { a.error = "mode count byte outside ROM"; return a; }

    int64_t main = find(rom, 0, 0x10000, "00 00 11 90 00 f0 00 ?? ?? ??");
    if (main < 0) { a.error = "main entry signature not found"; return a; }
    a.main_entry = (uint32_t)main + 6;
    a.main_func = branch_target(rom, a.main_entry);
    if (a.main_func >= window) { a.error = "main function outside ROM"; return a; }

    int64_t menu = find(rom, 0, window,
        "02 e1 a0 80 00 01 3b 91 3a 90 08 a2 ?? ?? 08 94");
    if (menu < 0) { a.error = "menu hook signature not found"; return a; }
    a.menu_hook = (uint32_t)menu + 10;
    // The string table is NOT at menu_hook+0x8E on FY-523A: those bytes are a
    // branch into code (0xA0C8).  The real table is the pointer array the menu
    // loads a few bytes later (0x6938 here).  Discover it structurally: count+1
    // consecutive 4-byte records `ptr24, 00`, then an erased slot.  This also
    // accepts EY-007A's 7-entry table at 0x4F14 if the analyzer is reused.
    {
        const uint32_t count = rom[u16(rom, a.mode_num_ref + 10)];
        bool found = false;
        for (uint32_t at = 0x4000; at + 4 * (count + 2) < window && !found; ++at) {
            bool ok = true;
            for (uint32_t i = 0; i <= count && ok; ++i) {
                uint32_t p = (uint32_t)(rom[at + 4 * i] | (rom[at + 4 * i + 1] << 8) |
                                        (rom[at + 4 * i + 2] << 16));
                if (rom[at + 4 * i + 3] != 0 || p < 0x40000 || p >= window) ok = false;
            }
            if (!ok) continue;
            for (uint32_t k = 0; k < 8; ++k)
                if (rom[at + 4 * (count + 1) + k] != 0) { ok = false; break; }
            if (ok) { a.sys_str_table = at; found = true; }
        }
        if (!found) { a.error = "string pointer table not found"; return a; }
    }

    // Mode table loader sites: `08 90 <disp lo> <disp hi>` (L R0, ER0[disp])
    // preceded by the mode-id shift sequence.  The first matching site with
    // the FY-523A `01 f2 fe ff` prefix is the mode-hook-1 lookup; the two
    // sites with the `60 80 01 f2 fe ff` prefix are mode hook 2 and +0x12.
    std::vector<uint32_t> loaders;
    for (uint32_t i = 0x10000; i + 4 < window; ++i)
        if (rom[i] == 0x08 && rom[i + 1] == 0x90) loaders.push_back(i);
    uint32_t h1 = 0, h2 = 0;
    for (uint32_t at : loaders) {
        uint16_t disp = u16(rom, at + 2);
        if (disp < 7) continue;
        // Both sites share the 10-byte tail `01 f2 fe ff 00 01 3b 91 3a 90`.
        // The two bytes before it identify which hook it is: `00 86` on hook 1
        // and `60 80` on hook 2 (exactly the canonical EY-007A prefix).
        bool tail = at >= 10 && rom[at - 10] == 0x01 && rom[at - 9] == 0xf2 &&
                    rom[at - 8] == 0xfe && rom[at - 7] == 0xff && rom[at - 6] == 0x00 &&
                    rom[at - 5] == 0x01 && rom[at - 4] == 0x3b && rom[at - 3] == 0x91 &&
                    rom[at - 2] == 0x3a && rom[at - 1] == 0x90;
        bool p1 = tail && at >= 12 && rom[at - 12] == 0x00 && rom[at - 11] == 0x86;
        bool p2 = tail && at >= 12 && rom[at - 12] == 0x60 && rom[at - 11] == 0x80;
        if (p2 && !h2) h2 = at;
        if (p1 && !p2 && !h1) { h1 = at; a.sys_mode_table = disp - 7; }
    }
    if (!h1 || !h2 || a.sys_mode_table == 0) { a.error = "mode hook / table signature not found"; return a; }
    a.mode_hook_1 = h1;
    a.mode_hook_2 = h2;
    if (rom[a.mode_hook_2 + 0x12] != 0x08 || rom[a.mode_hook_2 + 0x13] != 0x90) {
        a.error = "mode hook 2 + 0x12 is not a table load"; return a;
    }

    // Main hook: in the main function the mode id is loaded from 0x91A1, then
    // a conditional branch sends out-of-range ids to a `BL <func>; B <loop>`
    // handler.  That BL is where the dispatcher is installed (comp_func is its
    // target, main_hook+4 is the resume address).
    uint32_t id_load = 0;
    for (uint32_t i = a.main_func; i + 4 < a.main_func + 0x300 && i + 4 < window; ++i)
        if (rom[i] == 0x10 && rom[i + 1] == 0x90 && rom[i + 2] == 0xA1 && rom[i + 3] == 0x91)
            id_load = i + 4;
    if (!id_load) { a.error = "mode-id load not found in main function"; return a; }
    for (uint32_t i = id_load; i + 2 < id_load + 0x80 && i + 2 < window; ++i) {
        if (rom[i + 1] != 0xC2 || (rom[i] & 0x0F) != 3) continue;  // BGT
        int8_t rel = (int8_t)rom[i];
        int64_t target = (int64_t)i + 2 + 2 * rel;
        if (target < 0 || (uint64_t)target + 8 > window) continue;
        if (rom[(size_t)target] != 0x01 || (rom[(size_t)target + 1] & 0xF0) != 0xF0) continue;
        // The BL is followed by a 2-byte B (rel, 0xCE) back to the main loop.
        if (rom[(size_t)target + 5] != 0xCE) continue;
        a.main_hook = (uint32_t)target;
        a.comp_func = branch_target(rom, a.main_hook);
        break;
    }
    if (!a.main_hook) { a.error = "main hook signature not found"; return a; }

    int64_t end = find(rom, 0x10000, 0x50000,
        "ff ff ff ff ff ff ff ff ff ff ff ff ff ff ff ff");
    if (end < 0) { a.error = "code end (16-byte erased run) not found"; return a; }
    a.code_end = (uint32_t)end + 2;
    if (a.code_end & 1) ++a.code_end;

    const uint8_t count = rom[a.mode_num_addr];
    if (count == 0 || count > 64) { a.error = "implausible FY-523A mode count"; return a; }

    // Fill the canonical Analysis used by cwmode::patch on the planted copy.
    cwmode::Analysis& c = a.canon;
    c.ok = true;
    c.model = cwmode::Model::Cw880;
    c.window = window;
    c.rom_size = (uint32_t)rom.size();
    c.mode_num_ref = a.mode_num_ref;
    c.mode_num_addr = a.mode_num_addr;
    c.mode_count = count;
    c.main_entry = a.main_entry;
    c.main_func = a.main_func;
    c.main_hook = a.main_hook;
    c.comp_func = a.comp_func;
    c.menu_hook = a.menu_hook;
    c.mode_hook_1 = a.mode_hook_1;
    c.mode_hook_2 = a.mode_hook_2;
    c.sys_mode_table = a.sys_mode_table;
    c.sys_str_table = a.sys_str_table;
    c.code_end = a.code_end;
    a.ok = true;
    return a;
}

struct Planted {
    std::vector<std::pair<uint32_t, uint32_t>> spans;
};

// Rewrite only the bytes cwmode::analyze() inspects.  The real FY-523A
// addresses are embedded in the canonical patterns, so analysis of the copy
// yields exactly the addresses found above.
inline std::vector<uint8_t> plant(const std::vector<uint8_t>& rom, const Analysis& a,
                                  Planted& out) {
    std::vector<uint8_t> copy = rom;
    auto put = [&](uint32_t at, const std::vector<uint8_t>& bytes) {
        for (size_t i = 0; i < bytes.size(); ++i)
            if (at + i < copy.size()) copy[at + i] = bytes[i];
        out.spans.emplace_back(at, at + (uint32_t)bytes.size());
    };
    // Canonical mode-count signature with the discovered count-byte address.
    std::vector<uint8_t> cnt = {0xCE, 0xF8, 0x01, 0xF0, 0x9C, 0x86, 0x10, 0x90};
    cnt.push_back((uint8_t)(a.mode_num_addr & 0xFF));
    cnt.push_back((uint8_t)(a.mode_num_addr >> 8));
    cnt.insert(cnt.end(), {0x03, 0x70, 0x02, 0xC0, 0x01, 0x10, 0x01, 0xCE});
    put(a.mode_num_ref, cnt);

    // cwmode reads sys_str_table from menu_hook+0x8E.  On FY-523A that slot
    // holds an unrelated branch target, so plant the discovered table address
    // there; the two original bytes are restored after patching.
    put(a.menu_hook + 0x8E,
        {(uint8_t)(a.sys_str_table & 0xFF), (uint8_t)(a.sys_str_table >> 8)});

    // Canonical main-hook pattern.  Bytes 3..6 are the real BL at main_hook;
    // cwmode reads comp_func from them and overwrites the same 4 bytes.
    std::vector<uint8_t> mh(13, 0);
    mh[0] = 0x70; mh[1] = 0x05; mh[2] = 0xC9;
    for (int i = 0; i < 4; ++i) mh[3 + i] = rom[a.main_hook + i];
    mh[7] = 0x01; mh[8] = 0xF0; mh[9] = 0x00; mh[10] = 0x00; mh[11] = 0x00; mh[12] = 0xCE;
    put(a.main_hook - 3, mh);

    // Canonical mode-hook-1 signature (20 bytes; hook at +18).
    put(a.mode_hook_1 - 18, {0x00, 0x84, 0x00, 0x70, 0x01, 0xC8, 0x03, 0x04, 0x00, 0xE2,
                             0x0C, 0xCE, 0x25, 0xF0, 0x3B, 0x91, 0x3A, 0x90, 0x08, 0x90});
    // The displacement at mode_hook_1+2 is read separately; ensure it encodes
    // the discovered mode table + 7 (normally already identical in the ROM).
    uint16_t d = (uint16_t)(a.sys_mode_table + 7);
    copy[a.mode_hook_1 + 2] = (uint8_t)(d & 0xFF);
    copy[a.mode_hook_1 + 3] = (uint8_t)(d >> 8);

    // Canonical mode-hook-2 signature (16 bytes; hook at +8).  Only the first
    // two bytes differ on FY-523A (`fe ff` instead of `60 80`).
    std::vector<uint8_t> h2(16, 0);
    h2[0] = 0x60; h2[1] = 0x80;
    for (int i = 2; i < 16; ++i) h2[i] = rom[a.mode_hook_2 - 8 + i];
    put(a.mode_hook_2 - 8, h2);
    return copy;
}

inline bool in_changed(uint32_t at, const std::vector<std::pair<uint32_t, uint32_t>>& spans) {
    for (const auto& s : spans)
        if (at >= s.first && at < s.second) return true;
    return false;
}

// Run cwmode::patch on the planted copy and undo every planted byte the
// patcher did not itself overwrite.  The returned analysis is re-derived from
// the planted copy; `error` uses the pristine ROM's discovery result when the
// patch fails.
inline cwmode::PatchResult patch(const std::vector<uint8_t>& rom, const Analysis& a,
                                 const std::vector<cwmode::ModeSpec>& modes,
                                 const cwmode::Options& options) {
    Planted planted;
    std::vector<uint8_t> copy = plant(rom, a, planted);
    cwmode::PatchResult r = cwmode::patch(copy, modes, options);
    if (!r.ok) return r;
    for (const auto& span : planted.spans)
        for (uint32_t at = span.first; at < span.second && at < r.rom.size(); ++at)
            if (!in_changed(at, r.changed)) r.rom[at] = rom[at];
    // Recompute the changed spans against the pristine input, which is what
    // callers (and tests) compare against.
    r.changed.clear();
    uint32_t start = 0;
    bool open = false;
    for (uint32_t i = 0; i < (uint32_t)r.rom.size(); ++i) {
        if (r.rom[i] != rom[i]) {
            if (!open) { start = i; open = true; }
        } else if (open) { r.changed.emplace_back(start, i); open = false; }
    }
    if (open) r.changed.emplace_back(start, (uint32_t)r.rom.size());
    return r;
}

}  // namespace cwmode880plus
}  // namespace wiz
