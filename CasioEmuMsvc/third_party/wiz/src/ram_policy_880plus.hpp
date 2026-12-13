// ram_policy_880plus.hpp - RAM exclusion policy for the genuine #cwapp target
// of the fx-880BTG PLUS (FY-523A, hardware_id 5, ML620909 / nX-U8-U16 family).
//
// Evidence (all read from the READ-ONLY stock ROM and a live stock session;
// see /Volumes/System (USB)/tmp/DEV880PLUS_CWAPP.md):
//
//   * casioctl `status` on the unpatched FY-523A model reports
//       ram 0x9000..0xF000 (24576 bytes), sp 0xECB2 in idle loop 0x731C.
//   * live reads at 0x91A0 show `00 01 00 01 01 00 ...`: 0x91A1 holds the
//     current mode id (0x01 on the native menu).  0x9000..0x91FF is
//     firmware-owned; the firmware main dispatch at 0x3D87A/0x3D88A loads
//     0x91A1 and compares 0x02..0x11 before jumping through its mode table.
//   * 0x9200, 0x9600, 0x9800, 0xA000, 0xA7F0, 0xA800, 0xC600, 0xC800 and
//     0xCA50 are all zero on the stock idle menu.  The same zero band was
//     independently verified on the 92B; the 880PLUS device uses the same
//     ML620909 64 KiB data RAM window, so the app save area, stack and
//     globals live in that verified-zero band, below SB2.
//   * 0xE000.. and 0xEC00.. contain live firmware data and the firmware
//     stack (SP 0xECB2), so the whole 0xE254..0xEFFF band is excluded.
//   * Both ROM images contain exactly one reference to 0xCA54 (92B at
//     0x17FEC, FY-523A at 0x18F58) and one to 0xA7FE (92B 0xD747, FY-523A
//     0xF6FD).  SB2 = 0xCA54..0xE253 (shadow screen buffer), SB1 = 0xF800.
//     `enable_new_screen` / `large_model` in config.json change the emulator's
//     presentation path only (Screen.cpp:1986); the CPU-visible buffers are
//     still 0xF800 / 0xCA54 and the 192x64, 2-plane geometry is unchanged.
//
// Nothing here changes the 580 / 880 / cwapp_cwii / cy23d targets.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace wiz {
namespace ram880plus {

struct Span {
    uint32_t lo;
    uint32_t hi;
    const char* name;
};

// Inclusive, ascending.  build.cpp uses this list for #preserve validation and
// for the heap ceiling; cwlink.cpp uses it to check the emitted EQU window
// before staging any bytes.
inline const std::vector<Span>& reserved_spans() {
    static const std::vector<Span> spans = {
        {0x9000, 0x91FF, "firmware variable page (mode id 91A1)"},
        {0x9200, 0x97FF, "app save area (SP pointer + snapshot)"},
        {0x9800, 0xA7FF, "app stack (SP starts A7FE)"},
        {0xC620, 0xC62F, "I/O register window"},
        {0xC860, 0xCA53, "registers backup (math input)"},
        {0xCA54, 0xE253, "SB2 shadow screen buffer"},
        {0xE254, 0xEFFF, "firmware data and stack"},
        {0xF000, 0xF04F, "SFR block F000-F04F"},
        {0xF220, 0xF224, "SFR block F220-F224"},
        {0xF800, 0xFFFF, "SB1 screen buffer"},
    };
    return spans;
}

inline std::vector<std::pair<int, int>> target_reserved_ram() {
    std::vector<std::pair<int, int>> out;
    for (const Span& s : reserved_spans()) out.emplace_back((int)s.lo, (int)s.hi);
    return out;
}

inline bool hits(const Span& s, uint32_t addr, uint64_t end) {
    return (uint64_t)addr <= (uint64_t)s.hi && end >= (uint64_t)s.lo;
}

inline bool overlaps(uint32_t addr, size_t len) {
    const uint64_t end = (uint64_t)addr + (len ? (uint64_t)len - 1ull : 0ull);
    for (const Span& s : reserved_spans())
        if (hits(s, addr, end)) return true;
    return false;
}

inline const char* hit_name(uint32_t addr, size_t len) {
    const uint64_t end = (uint64_t)addr + (len ? (uint64_t)len - 1ull : 0ull);
    for (const Span& s : reserved_spans())
        if (hits(s, addr, end)) return s.name;
    return "";
}

// Largest contiguous ceiling for a heap whose floor is `lo` in [lo, hi].
inline uint32_t heap_ceiling(uint32_t lo, uint32_t hi) {
    if (overlaps(lo, 1)) return lo;
    for (const Span& s : reserved_spans())
        if ((uint64_t)s.lo > lo && (uint64_t)s.lo <= hi) return (uint32_t)s.lo - 1;
    return hi;
}

}  // namespace ram880plus
}  // namespace wiz
