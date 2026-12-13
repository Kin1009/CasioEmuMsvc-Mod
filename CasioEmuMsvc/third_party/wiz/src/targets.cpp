// targets.cpp - target table + `for <target>` source sections.
#include "targets.hpp"

#include <cstdlib>
#include <unordered_map>

#include "ram_policy.hpp"
#include "ram_policy_880plus.hpp"

namespace wiz {

// var_limit stops the allocator before SB2 (the shadow screen buffer):
//   cw:   SB2 = 0xDDD3-0xE5D2, stack starts at 0xE5D3
//   cwii: SB2 = 0xCA54-0xE253, stack starts at 0xE254
//   cwapp: globals 0xE820..0xEDDF, dynamic heap up to 0xEDE0,
//          app stack grows down inside 0xD16C..0xDBCF. See docs/CWAPP.md.
const Target TARGET_CWII{"cwii", "ML620909", "template_ML620909.asm", 0x9000, 0x9000,
                         0x9000, 0xCA54, 2, 0, 64, "nX-U8/100", 0, {}};
const Target TARGET_CW{"cw", "ML620906", "template_ML620906.asm", 0xD000, 0xD000, 0xD000,
                       0xDDD3, 1, 0, 63, "nX-U16/100", 1,
                       {{0xD16C, 0xD175}, {0xD180, 0xD247}, {0xD31A, 0xD391},
                        {0xD392, 0xD521}, {0xD522, 0xD5E9}, {0xD784, 0xD913}}};
// cwapp_cwii: a genuine firmware-app target for the fx-92B Secondaire
// (CWII / ML620909 / nX-U8/100, EY-007A, ROM hash
// 3c5b26a5...12b20e06).  Evidence for this map:
//   * 0x9000..0x91FF holds live firmware variables (0x91A1 = current mode id,
//     read by the main dispatcher at 0x34ACE; 0x91A3/0x91D1 are written by
//     0x25232 / 0x37BD8) - never allocate there.
//   * 0x9200..0x97FF is the app's private save area (SP pointer at 0x9200/0x9201,
//     register/stack snapshot at 0x9202..).  Live RAM reads at 0x9200..0xCA53
//     are all zero on the stock EY-007A firmware.
//   * 0x9800..0xA7FF is the app stack window (SP starts at 0xA7FE, grows down).
//   * 0xA800..0xC9FF is the globals + heap window, ending before SB2.
//   * SB2 = 0xCA54..0xE253 (build.cpp runtime_for, docs/DEV92B_PORT.md); above
//     it the firmware keeps live data and its stack (observed SP 0xECB4 in the
//     idle loop at 0x611A), so the whole 0xE254..0xEFFF band is excluded.
//   * SFRs 0xF000..0xF04F and 0xF220..0xF224, SB1 0xF800..0xFFFF, plus the
//     three immutable singletons are hardware-owned.
// User-supplied exclusions (fx-92B research notes): 0x9000-0x9185 (already
// inside the firmware variable page), 0xC620-0xC62F, 0xC860-0xCA53
// ("Registers backup (used in math input)", excluded by default and relaxable
// with -DWIZ_92B_ALLOW_REG_BACKUP), both LCD screen buffers (SB1 0xF800-0xFFFF,
// SB2 0xCA54-0xE253), and the injection window 0xE330-0xE42F by default or
// 0xE330-0xEC10 with -DWIZ_92B_EXTENDED_INJECT (inside the 0xE254-0xEFFF
// firmware band).  ram_policy.hpp is the single source of truth for these
// ranges; the allocator skips every reserved_ram entry, so globals, locals,
// the preserve block and the runtime heap never land there.  The three
// immutable singletons (F0C3/F0D1/F310) are hardened separately in targets.hpp.
// alloc_windows stays the one contiguous legal band 0xA800-0xC9FF: the
// forbidden sub-spans are removed through reserved_ram, which both allocators
// already honour.  ram92b::carve() exposes the resulting effective windows.
// rom_seg = 5: the app is installed in the 0x5xxxx ROM window (the 880 logical
// segment used by template_cwapp_880.asm), so ROM tables need DSRI #5.  It also
// enables the exit()/preserve() builtins, which is the point of this target.
const Target TARGET_CWAPP_CWII{
    "cwapp_cwii", "ML620909", "template_cwapp_880.asm", 0x9000, 0x9000,
    0xA800, 0xCA00, 2, 5, 64, "nX-U8/100", 0,
    ram92b::target_reserved_ram(),
    {{0xA800, 0xC9FF}}};
// cwapp_880plus: genuine #cwapp firmware app for the fx-880BTG PLUS (FY-523A).
//
// ROM 0x80000 (512 KiB); only the 0x60000 code window is patched.  The core
// string is nX-U16/100 because config.json has `u16_mode: true` (the 92B has
// false), and the emulator selects CM_NX_U16 for hardware_id 5 regardless of
// that flag.  The assembler emits the same bytes for the shared instruction
// subset, but the declaration must match the hardware.
//
// RAM (ram_policy_880plus.hpp, derived from FY-523A ROM/live evidence):
//   0x9000..0x91FF firmware vars (mode id 91A1, read at 0x3D87A/0x3D88A)
//   0x9200..0x97FF app save area, 0x9800..0xA7FF app stack (top A7FE)
//   0xA800..0xC9FF globals + heap, 0xCA54..0xE253 SB2, 0xE254+ firmware stack
//   SFRs F000..F04F / F220..F224, SB1 F800..FFFF, plus immutable singletons.
// rom_seg 5 because installed code lives in physical 0x5C812+ (DSRI #5) and
// because rom_seg != 0 is the compiler's gate for exit()/preserve().
const Target TARGET_CWAPP_880PLUS{
    "cwapp_880plus", "ML620909", "template_cwapp_880plus.asm", 0x9000, 0x9000,
    0xA800, 0xCA00, 2, 5, 64, "nX-U16/100", 0,
    ram880plus::target_reserved_ram(),
    {{0xA800, 0xC9FF}}};
// cwapp RAM exclusion map (inclusive).  The eight forbidden ranges and the three
// immutable single addresses come from the fx-580VN X firmware/OS contract; the
// two guide-unmapped spans are excluded conservatively (peek/poke there faults).
// Globals start at 0xE820 and stop before 0xEDE0; the app stack uses 0xD16C-0xDBCF.
const Target TARGET_CWAPP{
    "cwapp", "ML620906", "template_cwapp.asm", 0xD000, 0xD000, 0xE820,
    0xEE00, 1, 3, 63, "nX-U16/100", 1,
    {{0xD000, 0xD16B}, {0xDBD0, 0xDBDF}, {0xDBE0, 0xDBE7}, {0xDDD3, 0xE5D2},
     {0xE9D4, 0xED7F}, {0xEDE0, 0xEFFF}, {0xF000, 0xF04F}, {0xF220, 0xF224},
     {0xF800, 0xFFFF}, {0xF0C3, 0xF0C3}, {0xF0D1, 0xF0D1}, {0xF310, 0xF310},
     {0xF100, 0xF21F}, {0xF311, 0xF7FF}},
    // Three safe windows: scratch RAM above the app stack, the ordinary cwapp
    // global window below the injection stack, and the sliver between that
    // stack and the firmware-reserved EDE0-EFFF range.
    {{0xDBE8, 0xDDD2}, {0xE822, 0xE9D3}, {0xED80, 0xEDDF}}};
// cwreloc: byte-identical to `cw` (origin-0 boot-payload image, cw template),
// but with rom_seg = 3 so the DSR-aware codegen paths emit `DSRI #3` before
// ROM-data loads.  This is the mode for code that is compiled at origin 0 and
// then statically relocated into the bank-3 flash gap by relocate_blob.py:
// the relocator adds the 0x0E40 offset to data addresses, and the DSRI prefix
// selects the bank.  `--target cw` (rom_seg = 0) is unchanged.
static const Target TARGET_CWRELOC{
    "cwreloc", "ML620906", "template_ML620906.asm", 0xD000, 0xD000, 0xD000,
    0xDDD3, 1, 3, 63, "nX-U16/100", 1, TARGET_CW.reserved_ram};
// Bank-1 variant for CY-23D cwapps: same image format, but ROM data/strings are
// reached through DSR bank 1 after relocation. No ROM address is hardcoded.
const Target TARGET_CWRELOC1{
    "cwreloc1", "ML620906", "template_ML620906.asm", 0xD000, 0xD000, 0xD000,
    0xDDD3, 1, 1, 63, "nX-U16/100", 1, TARGET_CW.reserved_ram};
// CY-23D: the nX-U16/100 sibling of `cw` with bank-1 ROM data.  The RAM map
// (and therefore the ROP scratch window E9D4-ED7F) is unchanged from `cw`.
const Target TARGET_CY23D{
    "cy23d", "ML620906", "template_ML620906.asm", 0xD000, 0xD000, 0xD000,
    0xDDD3, 1, 1, 63, "nX-U16/100", 1, TARGET_CW.reserved_ram};
const Target TARGET_FW{"fwnx", "ML620906", "template_fwnx.asm", 0, 0, 0, 0x40000,
                        1, 0, 63, "nX-U16/100", 0, {}};

const std::string DEFAULT_TARGET = [] {
    const char* e = std::getenv("WIZ_TARGET");
    return std::string(e && *e ? e : "cwii");
}();

// CLI target list.  The internal CWII app ids are `--target` overrides; source
// only spells `#for 580` / `#for 880` / `#for cwii` plus `#cwapp`.
static const char* const MODELS =
    "580, 880, cwapp, cwapp_cwii, cwapp_880plus, cwreloc, cwreloc1, cy23d, fwnx";

std::optional<std::string> canonical(const std::string& name) {
    std::string key;
    for (char c : name) {
        if (c == ' ' || c == '-' || c == '_') continue;
        key += (char)std::tolower((unsigned char)c);
    }
    static const std::unordered_map<std::string, std::string> ALIASES = {
        {"580", "cw"}, {"cw", "cw"}, {"880", "cwii"}, {"cwii", "cwii"}, {"cwapp", "cwapp"},
        {"cwappcwii", "cwapp_cwii"}, {"cwapp880", "cwapp_cwii"}, {"880app", "cwapp_cwii"},
        {"cwapp_cwii", "cwapp_cwii"},
        {"cwapp880plus", "cwapp_880plus"}, {"880plusapp", "cwapp_880plus"},
        {"cwapp880plusapp", "cwapp_880plus"}, {"cwapp_880plus", "cwapp_880plus"},
        {"cwreloc", "cwreloc"}, {"cwreloc1", "cwreloc1"}, {"cy23d", "cy23d"},
        {"cy23dcwapp", "cy23d"}, {"fwnx", "fwnx"}, {"fw", "fwnx"}};
    auto it = ALIASES.find(key);
    if (it == ALIASES.end()) return std::nullopt;
    return it->second;
}

const Target& get_target(const std::string& t) {
    auto name = canonical(t);
    if (!name) throw std::runtime_error(fmt("unknown target '%s' (use %s)", t.c_str(), MODELS));
    if (*name == "cw") return TARGET_CW;
    if (*name == "cwreloc") return TARGET_CWRELOC;
    if (*name == "cwreloc1") return TARGET_CWRELOC1;
    if (*name == "cy23d") return TARGET_CY23D;
    if (*name == "cwii") return TARGET_CWII;
    if (*name == "cwapp") return TARGET_CWAPP;
    if (*name == "cwapp_cwii") return TARGET_CWAPP_CWII;
    if (*name == "cwapp_880plus") return TARGET_CWAPP_880PLUS;
    if (*name == "fwnx" || *name == "fw") return TARGET_FW;
    throw std::runtime_error(fmt("unknown target '%s' (use %s)", t.c_str(), MODELS));
}

const Target& get_target(const Target& t) { return t; }

// ------------------------------------------------------------------ scanning
static bool next_cp(const std::string& s, size_t& i, uint32_t& cp) {
    if (i >= s.size()) return false;
    unsigned char c = (unsigned char)s[i];
    if (c < 0x80) { cp = c; i += 1; return true; }
    if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
        cp = ((c & 0x1Fu) << 6) | ((unsigned char)s[i + 1] & 0x3Fu); i += 2; return true;
    }
    if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
        cp = ((c & 0x0Fu) << 12) | (((unsigned char)s[i + 1] & 0x3Fu) << 6) |
             ((unsigned char)s[i + 2] & 0x3Fu); i += 3; return true;
    }
    if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
        cp = ((c & 0x07u) << 18) | (((unsigned char)s[i + 1] & 0x3Fu) << 12) |
             (((unsigned char)s[i + 2] & 0x3Fu) << 6) | ((unsigned char)s[i + 3] & 0x3Fu);
        i += 4; return true;
    }
    cp = c; i += 1; return true;
}

static bool is_sep_char(uint32_t cp) {
    return cp == '-' || cp == '=' || cp == '_' || cp == 0x2014 || cp == 0x2013 ||
           cp == 0x2500 || cp == 0x2501 || cp == 0x2550;
}

// Parse the comma-separated name list of a header, starting at `i`.
static bool parse_header_names(const std::string& raw, size_t i, std::vector<std::string>& names) {
    auto skip_ws = [&] { while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t')) i++; };
    auto is_ident = [](char c) {
        return std::isalnum((unsigned char)c) || c == '_';
    };
    skip_ws();
    while (true) {
        if (i >= raw.size() || !is_ident(raw[i])) return false;
        size_t s = i;
        while (i < raw.size() && is_ident(raw[i])) i++;
        names.push_back(raw.substr(s, i - s));
        skip_ws();
        if (i < raw.size() && raw[i] == ',') {
            i++;
            skip_ws();
            continue;
        }
        break;
    }
    if (i < raw.size() && raw[i] == '#') i = raw.size();
    return i == raw.size();
}

// Parse `for A, B`, the CWiz target directive `#for A, B` (A, B are calculators:
// 580 / 880), or the CWiz `#cwapp` marker, which marks the section that follows
// as the fx-580VN X firmware app rather than a ROM file.
// Returns false if the line is not a header.
static bool parse_header(const std::string& raw, std::vector<std::string>& names) {
    size_t base = (raw.size() > 1 && raw[0] == '#') ? 1 : 0;
    if (raw.compare(base, 3, "for") == 0 && raw.size() > base + 3 &&
        (raw[base + 3] == ' ' || raw[base + 3] == '\t')) {
        return parse_header_names(raw, base + 4, names);
    }
    if (base == 0) return false;
    // `#cwapp`: the app flavour of the 580, optionally with a trailing comment.
    std::string rest = rstrip(raw.substr(1));
    size_t hash = rest.find('#');
    if (hash != std::string::npos) rest = rstrip(rest.substr(0, hash));
    if (rest == "cwapp") {
        names.push_back("cwapp");
        return true;
    }
    // Extra app form: `#cwapp <slot> <text> <icon> <selected>`.  The arguments
    // are parsed by the CWiz preprocessor; for section selection this is still
    // the cwapp target.
    if (rest.size() > 5 && rest.compare(0, 5, "cwapp") == 0 &&
        (rest[5] == ' ' || rest[5] == '\t')) {
        names.push_back("cwapp");
        return true;
    }
    return false;
}

static bool is_separator(const std::string& raw) {
    size_t i = 0;
    while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t')) i++;
    size_t count = 0;
    while (i < raw.size()) {
        size_t save = i;
        uint32_t cp = 0;
        if (!next_cp(raw, i, cp)) break;
        if (!is_sep_char(cp)) { i = save; break; }
        count++;
    }
    if (count < 3) return false;
    while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t')) i++;
    if (i < raw.size() && raw[i] == '#') i = raw.size();
    return i == raw.size();
}

struct ScanLine {
    int line;
    std::string raw;
    char kind;  // 'h' header, 's' sep, 'c' code
    std::vector<std::string> names;
};

static std::vector<ScanLine> scan(const std::string& src) {
    std::vector<ScanLine> out;
    std::string s = replace_all(src, "\r", "");
    auto lines = split(s, '\n');
    for (size_t k = 0; k < lines.size(); k++) {
        const std::string& raw = lines[k];
        ScanLine sl;
        sl.line = (int)k + 1;
        sl.raw = raw;
        if (parse_header(raw, sl.names)) {
            sl.kind = 'h';
        } else if (is_separator(raw)) {
            sl.kind = 's';
        } else {
            sl.kind = 'c';
        }
        out.push_back(std::move(sl));
    }
    return out;
}

namespace {

// Which firmware-app flavour a source declares.  The source spelling is always
// `#cwapp`; only the preceding `#for` section distinguishes the 580 from the
// CWII family.  A CWII app section wins if a file declares more than one.
enum class CwappFlavour { None, Fx580, Cwii };

CwappFlavour cwapp_flavour(const std::string& src) {
    CwappFlavour flavour = CwappFlavour::None;
    std::string last_for;
    for (const auto& sl : scan(src)) {
        if (sl.kind != 'h') continue;
        if (contains(sl.names, "cwapp")) {
            if (last_for == "cwii")
                flavour = CwappFlavour::Cwii;
            else if (flavour == CwappFlavour::None)
                flavour = CwappFlavour::Fx580;
            continue;
        }
        for (const auto& n : sl.names) {
            auto c = canonical(n);
            if (c) {
                last_for = *c;
                break;
            }
        }
    }
    return flavour;
}

// FY-523A (fx-880BTG PLUS) carries its version string at 0x5FFEE inside the
// 0x60000-byte code window.  This is a signature probe, not a ROM address
// constant used for patching: patch addresses are still discovered by cwlink.
bool rom_is_fy523a(const std::vector<uint8_t>& rom) {
    if (rom.size() < 0x60000) return false;
    static const char sig[] = "FY-523A";
    const size_t hi = 0x60000 < rom.size() ? 0x60000 : rom.size();
    for (size_t i = 0x5F000; i + sizeof(sig) - 1 <= hi; ++i) {
        size_t k = 0;
        for (; k + 1 < sizeof(sig); ++k)
            if (rom[i + k] != (uint8_t)sig[k]) break;
        if (k + 1 == sizeof(sig)) return true;
    }
    return false;
}

}  // namespace

std::string cwapp_target_for_source(const std::string& src, const std::vector<uint8_t>* rom) {
    switch (cwapp_flavour(src)) {
        case CwappFlavour::Cwii:
            // Default to the fx-92B Secondaire app.  When the caller supplies
            // the base firmware, an FY-523A ROM selects the 880BTG PLUS app.
            return (rom && rom_is_fy523a(*rom)) ? "cwapp_880plus" : "cwapp_cwii";
        case CwappFlavour::Fx580:
            return "cwapp";
        default:
            return "";
    }
}

std::vector<std::string> declared_targets(const std::string& src) {
    // A CWII app source selects the internal cwapp target automatically; the
    // source itself only carries `#for 880` / `#for cwii` + `#cwapp`.  Returning
    // the single internal id lets the drivers pick it without a `--target`
    // flag, while `--target cwapp_cwii` / `cwapp_880plus` stays an override.
    if (cwapp_flavour(src) == CwappFlavour::Cwii) return {std::string("cwapp_cwii")};

    std::vector<std::string> out;
    for (const auto& sl : scan(src)) {
        if (sl.kind != 'h') continue;
        for (const auto& n : sl.names) {
            if (n == "all") continue;
            auto c = canonical(n);
            if (!c) throw SectionError(fmt("line %d: unknown target '%s' (use %s, all)",
                                           sl.line, n.c_str(), MODELS));
            if (!contains(out, *c)) out.push_back(*c);
        }
    }
    return out;
}

std::string select_sections(const std::string& src, const Target& target) {
    auto slines = scan(src);
    std::vector<std::string> declared;
    for (const auto& sl : slines) {
        if (sl.kind != 'h') continue;
        for (const auto& n : sl.names) {
            if (n == "all") continue;
            auto c = canonical(n);
            if (!c)
                throw SectionError(fmt("line %d: unknown target '%s' (use %s, all)", sl.line,
                                       n.c_str(), MODELS));
            if (!contains(declared, *c)) declared.push_back(*c);
        }
    }
    bool has_all = false;
    for (const auto& sl : slines)
        if (sl.kind == 'h' && contains(sl.names, "all")) has_all = true;

    // Relocation targets emit the same origin-0 image as `cw`; their source
    // sections are therefore `for cw`. Derive that instead of hardcoding a
    // per-ROM address or requiring duplicate `#for` sections.
    // Both genuine CWII-family app targets compile the `for 880` section:
    // the 92B (nX-U8) and the fx-880BTG PLUS (FY-523A, nX-U16 core flag).
    const bool cwii_app = target.name == "cwapp_cwii" ||
                          target.name == "cwapp_880plus";
    const std::string section_name =
        (target.name == "cwreloc" || target.name == "cwreloc1") ? std::string("cw")
        : cwii_app                                               ? std::string("cwii")
                                                                : target.name;

    if (!declared.empty() && !contains(declared, section_name) &&
        !(cwii_app && contains(declared, "cwapp")) && !has_all)
        throw SectionError(fmt("this file has no 'for %s' section (it has: %s)",
                               target.name.c_str(), join(declared, ", ").c_str()));

    std::vector<std::string> out;
    bool active = true;
    for (const auto& sl : slines) {
        if (sl.kind == 'h') {
            active = contains(sl.names, "all");
            if (!active)
                for (const auto& n : sl.names) {
                    auto c = canonical(n);
                    if (c && (*c == section_name || (cwii_app && *c == "cwapp"))) {
                        active = true;
                        break;
                    }
                }
            out.push_back("");
        } else if (sl.kind == 's') {
            active = true;
            out.push_back("");
        } else {
            out.push_back(active ? sl.raw : "");
        }
    }
    return join(out, "\n");
}

}  // namespace wiz
