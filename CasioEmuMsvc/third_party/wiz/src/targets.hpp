// targets.hpp - hardware description of each calculator + `for <target>` sections.
#pragma once

#include <optional>
#include <string>
#include <vector>
#include <utility>

#include "common.hpp"

namespace wiz {

struct Target {
    std::string name;
    std::string chip;
    std::string tmpl;      // boot template file
    int rom_limit;
    int ram_lo;
    int var_base;
    int var_limit;
    // Inclusive RAM holes which the global allocator must not occupy.
    int planes;            // LCD bitplanes
    int rom_seg = 0;       // data segment (DSR) of ROM tables; 3 for 'cwapp'
    int rows = 64;         // visible LCD rows (width is always 192)
    std::string core = "nX-U8/100";
    int row_off = 0;       // VRAM row of user y=0 (cw: 1)
    // Inclusive RAM holes which the global allocator must not occupy.
    std::vector<std::pair<int, int>> reserved_ram;
    // Disjoint inclusive windows the bump allocator may use. Empty means the
    // legacy single window var_base..var_limit. Multiple windows let a target
    // skip a reserved window (e.g. cwapp's E9D4-ED89 stack/injection area)
    // without losing the RAM on either side of it.
    std::vector<std::pair<int, int>> alloc_windows;
};

// C-RAM-44 / BRIEF Requirement C: immutable single-address hardware registers.
// Their addresses are fixed by hardware and must never be claimed by an
// allocator, #preserve window, ROP variable or relocation path.  F0C3's NAME is
// still OPEN (boss decision O-C10: DCL "RTCWEEK" vs prelude "DAY"); the ADDRESS
// is immutable either way.  The naming conflict / emulator MMU overlap remain
// documentation + risk-register items only — no rename or emulator change here.
inline constexpr int kImmutableSfr0C3 = 0xF0C3;
inline constexpr int kImmutableSfr0D1 = 0xF0D1;
inline constexpr int kImmutableSfrF310 = 0xF310;
inline constexpr int kImmutableSingletons[3] = {
    kImmutableSfr0C3, kImmutableSfr0D1, kImmutableSfrF310};

// True when [addr, addr + bytes - 1] covers any immutable singleton.
inline bool overlaps_immutable_sfr(int addr, int bytes) {
    if (bytes <= 0) return false;
    const int end = addr + bytes - 1;
    for (int imm : kImmutableSingletons)
        if (addr <= imm && end >= imm) return true;
    return false;
}

extern const Target TARGET_CWII;
extern const Target TARGET_CW;
extern const Target TARGET_CWAPP;
// cwapp_cwii: the genuine #cwapp firmware-app target for the fx-92B Secondaire
// (CWII / ML620909 / nX-U8/100). rom_seg = 5 enables exit()/preserve() and
// selects DSRI #5 for ROM tables; the RAM map is documented in targets.cpp.
extern const Target TARGET_CWAPP_CWII;
// cwapp_880plus: the genuine #cwapp firmware-app target for the fx-880BTG PLUS
// (FY-523A, hardware_id 5).  ML620909 with the nX-U16/100 core selected by
// config.json `u16_mode: true`; 512 KiB ROM.  rom_seg = 5 enables exit() /
// preserve() and selects DSRI #5 for ROM tables in the installed 0x5xxxx code
// window.  RAM map and SFRs are derived from FY-523A evidence (not copied
// blindly from the 92B) in ram_policy_880plus.hpp.
extern const Target TARGET_CWAPP_880PLUS;
// cwreloc1: origin-0 image relocated into bank 1 (CY-23D cwapps). Derived
// from cwreloc; only the ROM data segment differs, so `_rpeek` emits DSRI #1.
extern const Target TARGET_CWRELOC1;
// cy23d: the CY-23D hardware (same nX-U16/100 RAM/constraints as `cw`, but
// bank 1 for relocated ROM data, like cwreloc1).  Used for `#rop` sources that
// target the CY-23D firmware; its RAC model directory is `cy23d/`.
extern const Target TARGET_CY23D;

// cwapp firmware stack / ROP-injection scratch window (inclusive).
// This is live stack at runtime, so ROP tooling must not overwrite it. It is
// deliberately NOT in TARGET_CWAPP.reserved_ram: the cwapp global+heap window
// ends at 0xEDE0, and excluding E9D4-ED89 from global allocation leaves no
// room for the 162-byte preserve block or the heap (verified by wiztests).
constexpr int kCwappStackInjectLo = 0xE9D4;
constexpr int kCwappStackInjectHi = 0xED7F;

extern const std::string DEFAULT_TARGET;

std::optional<std::string> canonical(const std::string& name);
const Target& get_target(const std::string& t);
const Target& get_target(const Target& t);

struct SectionError : std::runtime_error {
    explicit SectionError(const std::string& m) : std::runtime_error(m) {}
};

// Resolve the target a source asks for.  The only source spelling for a
// firmware app is `#cwapp` after `#for 580` (fx-580VN X) or after `#for 880` /
// `#for cwii` (CWII family).  For a CWII app this returns `cwapp_cwii` by
// default, or `cwapp_880plus` when `rom` is supplied and carries FY-523A
// signatures.  Returns "" when the source declares no `#cwapp`.
// Drivers may use this for source auto-selection; an explicit `--target
// cwapp_cwii` / `cwapp_880plus` still takes precedence over it.
std::string cwapp_target_for_source(const std::string& src,
                                   const std::vector<uint8_t>* rom = nullptr);

std::vector<std::string> declared_targets(const std::string& src);
std::string select_sections(const std::string& src, const Target& target);

}  // namespace wiz
