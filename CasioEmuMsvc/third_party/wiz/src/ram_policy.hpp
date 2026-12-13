// ram_policy.hpp - compile-time RAM exclusion policy for the fx-92B Secondaire
// (CWII / ML620909 / nX-U8/100) firmware-app target `cwapp_cwii`.
//
// Why this exists
// ---------------
// The user-supplied fx-92B research notes ("92b_rop_user_input.txt") list RAM
// that must never be claimed by an app's globals, dynamic heap or ROP staging:
//
//   * 0x9000-0x9185  live firmware variables (mode id at 0x91A1, etc.)
//   * 0xC620-0xC62F  I/O / register window
//   * 0xC860-0xCA53  "Registers backup (used in math input)" -- optional
//   * SB1 = 0xF800-0xFFFF and SB2 = 0xCA54-0xE253 (both LCD screen buffers)
//   * 0xE330-0xE42F (default) or 0xE330-0xEC10 (extended): injection window
//
// Those spans are added to TARGET_CWAPP_CWII.reserved_ram so both C++ RAM
// allocators (wiz.cpp and cwiz.cpp) skip them, and build.cpp clamps the runtime
// heap watermark so it cannot grow into them.  Nothing in this header affects
// the legacy 580 / 880 / cy23d targets.
//
// Build-time settings (C++ preprocessor definitions, not CWiz `#ifdef`s):
//
//   WIZ_92B_EXTENDED_INJECT   Select the extended 0xE330-0xEC10 injection
//                             window.  Undefined (the default, and the user's
//                             recommendation) selects 0xE330-0xE42F.
//   WIZ_92B_ALLOW_REG_BACKUP  Relax the optional 0xC860-0xCA53 exclusion.
//                             Undefined (the default) keeps it excluded.
//
// Example: cmake -S compiler -B build -DCMAKE_CXX_FLAGS=-DWIZ_92B_EXTENDED_INJECT
//
// Address evidence: targets.cpp (TARGET_CWAPP_CWII map), build.cpp::runtime_for
// (_SB1=0F800h, _SB2=0CA54h for cwii), vrm_shadow.hpp, rop.cpp / rop_model.hpp
// (default payload #org 0xE330) and docs/DEV92B_ROP.md.  No new address is
// invented here: 0xE42F is the task-pinned 0xE330 + 0xFF upper bound; see the
// ambiguity note at the end of the implementation report.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace wiz {
namespace ram92b {

// ------------------------------------------------------------------ settings
#ifdef WIZ_92B_EXTENDED_INJECT
inline constexpr uint32_t kInjectLo = 0xE330;
inline constexpr uint32_t kInjectHi = 0xEC10;  // extended injection space
#else
inline constexpr uint32_t kInjectLo = 0xE330;
inline constexpr uint32_t kInjectHi = 0xE42F;  // recommended default window
#endif

// The constants always exist; only their use in the exclusion lists is
// conditional, so the `if (kRegBackupExcluded)` checks below stay well-formed.
inline constexpr uint32_t kRegBackupLo = 0xC860;
inline constexpr uint32_t kRegBackupHi = 0xCA53;
#ifdef WIZ_92B_ALLOW_REG_BACKUP
inline constexpr bool kRegBackupExcluded = false;
#else
inline constexpr bool kRegBackupExcluded = true;
#endif

// ------------------------------------------------------------ user's spans
inline constexpr uint32_t kFirmwareVarsLo = 0x9000;
inline constexpr uint32_t kFirmwareVarsHi = 0x9185;  // user: 9000-9185
inline constexpr uint32_t kIoRegsLo = 0xC620;
inline constexpr uint32_t kIoRegsHi = 0xC62F;
inline constexpr uint32_t kSb1Lo = 0xF800;           // screen buffer 1
inline constexpr uint32_t kSb1Hi = 0xFFFF;
inline constexpr uint32_t kSb2Lo = 0xCA54;           // screen buffer 2 (shadow)
inline constexpr uint32_t kSb2Hi = 0xE253;

// Pre-existing conservative bands in TARGET_CWAPP_CWII.reserved_ram.  They
// strictly contain the user's spans, so keeping them costs no compatibility:
//   * 0x9000-0x91FF firmware variable page (contains 9000-9185)
//   * 0xE254-0xEFFF firmware data/stack (contains the injection window)
inline constexpr uint32_t kFirmwareVarsPageHi = 0x91FF;
inline constexpr uint32_t kFirmwareDataLo = 0xE254;
inline constexpr uint32_t kFirmwareDataHi = 0xEFFF;

struct Span {
    uint32_t lo;
    uint32_t hi;
    const char* name;  // human-readable reason, used in diagnostics
};

// The exact spans the user asked to avoid.  The injection window itself is
// excluded from app globals/heap (it is firmware RAM reserved for ROP staging),
// so it appears here too.  This is the single source of truth for validation.
inline const std::vector<Span>& forbidden_spans() {
    static const std::vector<Span> spans = [] {
        std::vector<Span> v;
        v.push_back({kFirmwareVarsLo, kFirmwareVarsHi, "firmware vars 9000-9185"});
        v.push_back({kIoRegsLo, kIoRegsHi, "I/O registers C620-C62F"});
        if (kRegBackupExcluded)
            v.push_back({kRegBackupLo, kRegBackupHi, "registers backup C860-CA53"});
        v.push_back({kSb2Lo, kSb2Hi, "screen buffer 2 CA54-E253"});
        v.push_back({kInjectLo, kInjectHi, "injection window"});
        v.push_back({kSb1Lo, kSb1Hi, "screen buffer 1 F800-FFFF"});
        return v;
    }();
    return spans;
}

// The complete reserved map used by TARGET_CWAPP_CWII.reserved_ram: the
// user's spans plus the already-present conservative bands and SFRs.  Inclusive
// endpoints and ascending order, matching the Target struct's convention.
inline const std::vector<Span>& reserved_spans() {
    static const std::vector<Span> spans = [] {
        std::vector<Span> v;
        v.push_back({0x9000, kFirmwareVarsPageHi, "firmware variable page"});
        v.push_back({0x9200, 0x97FF, "app save area"});
        v.push_back({0x9800, 0xA7FF, "app stack"});
        v.push_back({kIoRegsLo, kIoRegsHi, "I/O registers C620-C62F"});
        if (kRegBackupExcluded)
            v.push_back({kRegBackupLo, kRegBackupHi, "registers backup C860-CA53"});
        v.push_back({kSb2Lo, kSb2Hi, "screen buffer 2 CA54-E253"});
        v.push_back({kFirmwareDataLo, kFirmwareDataHi, "firmware data/stack (injection)"});
        v.push_back({0xF000, 0xF04F, "SFR block F000-F04F"});
        v.push_back({0xF220, 0xF224, "SFR block F220-F224"});
        v.push_back({kSb1Lo, kSb1Hi, "screen buffer 1 F800-FFFF"});
        return v;
    }();
    return spans;
}

// Same data in the exact type Target::reserved_ram uses.  Called once while
// TARGET_CWAPP_CWII is initialised; the function-local static above is
// initialised on first use, so there is no static-init-order hazard.
inline std::vector<std::pair<int, int>> target_reserved_ram() {
    std::vector<std::pair<int, int>> out;
    for (const Span& s : reserved_spans()) out.emplace_back((int)s.lo, (int)s.hi);
    return out;
}

inline bool hits(const Span& s, uint32_t addr, uint64_t end) {
    return (uint64_t)addr <= (uint64_t)s.hi && end >= (uint64_t)s.lo;
}

// The single range validator: true when [addr, addr + len - 1] intersects any
// forbidden span.  len == 0 denotes a single point address.  Uses the full
// reserved map so app globals, heap and #preserve windows are all covered.
inline bool overlaps(uint32_t addr, size_t len) {
    const uint64_t end = (uint64_t)addr + (len ? (uint64_t)len - 1ull : 0ull);
    for (const Span& s : reserved_spans())
        if (hits(s, addr, end)) return true;
    return false;
}

// Name of the first reserved span hit by [addr, addr + len - 1], or "".
inline const char* hit_name(uint32_t addr, size_t len) {
    const uint64_t end = (uint64_t)addr + (len ? (uint64_t)len - 1ull : 0ull);
    for (const Span& s : reserved_spans())
        if (hits(s, addr, end)) return s.name;
    return "";
}

// Allocation windows with every reserved span removed, in ascending order.
// targets.cpp keeps A800-C9FF as its single alloc_windows entry (the allocator
// already skips reserved_ram); this helper exposes the *effective* windows and
// is also used to clamp the runtime heap ceiling in build.cpp.
inline std::vector<std::pair<uint32_t, uint32_t>> carve(uint32_t lo, uint32_t hi) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    if (lo > hi) return out;
    for (const Span& s : reserved_spans()) {
        if ((uint64_t)s.hi < lo || (uint64_t)s.lo > hi) continue;
        if ((uint64_t)s.lo > lo) out.emplace_back(lo, (uint32_t)s.lo - 1);
        if ((uint64_t)s.hi >= hi) return out;
        lo = (uint32_t)s.hi + 1;
    }
    if (lo <= hi) out.emplace_back(lo, hi);
    return out;
}

// Largest safe heap ceiling for a heap that starts at `lo` inside [lo, hi].
// The runtime heap is one contiguous free block, so it must stop at the first
// reserved span above its floor; it may not skip over one.
inline uint32_t heap_ceiling(uint32_t lo, uint32_t hi) {
    // If the floor is already forbidden there is no safe window; return it so
    // the caller's overlaps(lo, 1) check produces a precise diagnostic.
    if (overlaps(lo, 1)) return lo;
    for (const Span& s : reserved_spans())
        if ((uint64_t)s.lo > lo && (uint64_t)s.lo <= hi) return (uint32_t)s.lo - 1;
    return hi;
}

// Compile-time sanity: the injection window must be strictly between SB2 and
// SB1, above the firmware variable page and (when excluded) the register backup.
static_assert(kInjectLo > kFirmwareVarsPageHi, "injection window overlaps firmware vars");
static_assert(kInjectLo > kSb2Hi, "injection window overlaps screen buffer 2");
static_assert(kInjectHi < kSb1Lo, "injection window overlaps screen buffer 1");
static_assert(kInjectLo > kIoRegsHi, "injection window overlaps the C620-C62F I/O span");
#if !defined(WIZ_92B_ALLOW_REG_BACKUP)
static_assert(kInjectLo > kRegBackupHi, "injection window overlaps the C860-CA53 backup span");
#endif

// Runtime form of the same check, with a human-readable reason.  Used by the
// cwapplink builder to validate the configured staging window before it stages
// any bytes.  The injection window is allowed to live in the firmware data band
// (that band is the designated injection scratch), so it is checked against the
// *user's* spans, not against reserved_spans().
inline bool injection_window_ok(std::string* why = nullptr) {
    if (kInjectLo <= kFirmwareVarsHi) {
        if (why) *why = "injection window starts inside firmware vars 9000-9185";
        return false;
    }
    if (kInjectLo <= kIoRegsHi) {
        if (why) *why = "injection window starts inside C620-C62F";
        return false;
    }
    if (kRegBackupExcluded && kInjectLo <= kRegBackupHi) {
        if (why) *why = "injection window starts inside registers backup C860-CA53";
        return false;
    }
    if (kInjectLo <= kSb2Hi) {
        if (why) *why = "injection window starts inside screen buffer 2 CA54-E253";
        return false;
    }
    if (kInjectHi >= kSb1Lo) {
        if (why) *why = "injection window reaches screen buffer 1 F800-FFFF";
        return false;
    }
    return true;
}

}  // namespace ram92b
}  // namespace wiz
