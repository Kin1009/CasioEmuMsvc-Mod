// build.cpp - implementation of the shared build pipeline.
#include "build.hpp"

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "asm.hpp"
#include "asset_fallback.hpp"
#include "cwapp_880plus_template.hpp"
#include "cpre.hpp"
#include "cwiz.hpp"
#include "cwx_find.hpp"
#include "ram_policy.hpp"
#include "ram_policy_880plus.hpp"
#include "wiz.hpp"

namespace wiz {

static bool has_asset(const std::string& dir) {
    bool ok = false;
    read_text_file(dir + "/runtime.asm", &ok);
    if (ok) return true;
    read_text_file(dir + "/template_ML620909.asm", &ok);
    return ok;
}

// Embeds call set_data_dir() at start-up, but lint/preview paths and the first
// compile can run before that.  Resolve a usable directory from the
// environment/known layouts; read_asset() still has an embedded fallback.
static std::string default_data_dir() {
    if (const char* e = std::getenv("WIZ_DATA_DIR"); e && *e) return e;
    for (const char* d : {"compiler", "data", "compiler/data", "."})
        if (has_asset(d)) return d;
    return "compiler";
}

static std::string g_data_dir = default_data_dir();

void set_data_dir(const std::string& dir) {
    if (!dir.empty()) g_data_dir = dir;
}
const std::string& data_dir() { return g_data_dir; }

// Look for `name` in the configured directory, then common bundle/repo
// layouts, then the copy embedded in wizcore.  `ok` is false only when the
// asset is unknown and every location failed.
static std::string read_asset(const std::string& name, bool& ok) {
    std::vector<std::string> dirs;
    auto add = [&](const std::string& d) {
        if (!d.empty() && !contains(dirs, d)) dirs.push_back(d);
    };
    add(g_data_dir);
    if (const char* e = std::getenv("WIZ_DATA_DIR")) add(e);
    add("compiler");
    add("compiler/data");
    add("data");
    add(".");
    for (const std::string& d : dirs) {
        std::string path = d + (d.back() == '/' ? "" : "/") + name;
        std::string text = read_text_file(path, &ok);
        if (ok) return text;
    }
    const std::string& embedded = embedded_asset(name);
    if (!embedded.empty()) {
        ok = true;
        return embedded;
    }
    ok = false;
    return "";
}

// ------------------------------------------------------------------ templates
// `re.match(r'^\s*(type\s*\(|model\b|romwindow\b|extrn\b|public\b)', line, re.I)`
static bool is_dir_directive(const std::string& line) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
    std::string rest = to_lower(line.substr(i));
    if (rest.compare(0, 4, "type") == 0) {
        size_t j = 4;
        while (j < rest.size() && (rest[j] == ' ' || rest[j] == '\t')) j++;
        if (j < rest.size() && rest[j] == '(') return true;
    }
    for (const char* w : {"model", "romwindow", "extrn", "public"}) {
        size_t n = std::strlen(w);
        if (rest.compare(0, n, w) == 0) {
            if (rest.size() == n || !(std::isalnum((unsigned char)rest[n]) || rest[n] == '_'))
                return true;
        }
    }
    return false;
}

// `re.match(r'^\s*b\s+_main\s*$', line, re.I)`
static bool is_org_directive(const std::string& line) {
    std::string t = to_lower(strip(line));
    return t.compare(0, 3, "org") == 0 &&
           (t.size() == 3 || t[3] == ' ' || t[3] == '\t');
}

static bool is_b_main(const std::string& line) {
    std::vector<std::string> toks;
    std::string cur;
    for (char c : strip(line)) {
        if (c == ' ' || c == '\t') {
            if (!cur.empty()) { toks.push_back(cur); cur.clear(); }
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) toks.push_back(cur);
    if (toks.size() != 2) return false;
    return to_lower(toks[0]) == "b" && to_lower(toks[1]) == "_main";
}

std::string make_boot(const Target& target, uint32_t org) {
    bool ok = false;
    // The fx-880BTG PLUS template is a compiler header so the new target can be
    // built from this repository without changing shared .asm data assets.
    // Its ORG is still replaced below with the signature-discovered code_base.
    std::string t = target.name == "cwapp_880plus"
                        ? std::string(kTemplateCwapp880Plus)
                        : read_asset(target.tmpl, ok);
    if (target.name == "cwapp_880plus") ok = true;
    if (!ok) throw std::runtime_error("cannot read boot template " + target.tmpl +
                                      " (set WIZ_DATA_DIR or call set_data_dir())");
    t = replace_all(replace_all(t, "\r", ""), "\t", " ");
    std::vector<std::string> keep;
    for (const std::string& raw : split(t, '\n')) {
        std::string line = raw;
        if (is_dir_directive(line)) continue;
        if (is_b_main(line)) line = "    B __wiz_entry";
        if (org && is_org_directive(line)) line = fmt("    ORG %Xh", org);
        keep.push_back(line);
    }
    return join(keep, "\n") + "\n";
}

static const char* kCwappReturnLegacy =
    "__cwapp_return:\n"
    "    l r0, 0E7F4H\n"
    "    mov r1, #0\n"
    "    cmp r0, r1\n"
    "    bne __cwapp_return_boot\n"
    "    l r0, 0E5D3H\n"
    "    l r1, 0E5D4H\n"
    "    mov er4, #0\n"
    "    cmp er0, er4\n"
    "    bne __cwapp_return_go_l\n"
    "    b __cwapp_reset\n"
    "__cwapp_return_go_l:\n"
    "    mov er8, er0\n"
    "    mov r2, #0D5h\n"
    "    mov r3, #0E5h\n"
    "    mov r4, #0\n"
    "    mov r5, #0F0h\n"
    "__cwapp_return_loop_l:\n"
    "    cmp er0, er4\n"
    "    beq __cwapp_return_pop_l\n"
    "    l r6, [er2]\n"
    "    st r6, [er0]\n"
    "    add er0, #1\n"
    "    add er2, #1\n"
    "    b __cwapp_return_loop_l\n"
    "__cwapp_return_pop_l:\n"
    "    mov sp, er8\n"
    "    pop er14\n"
    "    pop er12\n"
    "    pop er10\n"
    "    pop er8\n"
    "    pop er6\n"
    "    pop er4\n"
    "    pop er2\n"
    "    pop er0\n"
    "    pop psw\n"
    "    pop lr\n"
    "    bl __restore_preserved\n"
    "    mov r0, #1\n"
    "    st r0, 0D113H\n"
    "    mov r0, #0\n"
    "    bl 2AD4CH\n"
    "    b 25E22h\n"
    "__cwapp_return_boot:\n"
    "    l r0, 0E5D3H\n"
    "    l r1, 0E5D4H\n"
    "    mov er4, #0\n"
    "    cmp er0, er4\n"
    "    bne __cwapp_return_go_b\n"
    "    b __cwapp_reset\n"
    "__cwapp_return_go_b:\n"
    "    mov er8, er0\n"
    "    mov r2, #0D5h\n"
    "    mov r3, #0E5h\n"
    "    mov r4, #0\n"
    "    mov r5, #0F0h\n"
    "__cwapp_return_loop_b:\n"
    "    cmp er0, er4\n"
    "    beq __cwapp_return_pop_b\n"
    "    l r6, [er2]\n"
    "    st r6, [er0]\n"
    "    add er0, #1\n"
    "    add er2, #1\n"
    "    b __cwapp_return_loop_b\n"
    "__cwapp_return_pop_b:\n"
    "    mov sp, er8\n"
    "    pop er14\n"
    "    pop er12\n"
    "    pop er10\n"
    "    pop er8\n"
    "    pop er6\n"
    "    pop er4\n"
    "    pop er2\n"
    "    pop er0\n"
    "    pop psw\n"
    "    bl __restore_preserved\n"
    "    mov r0, #0C1H\n"
    "    st r0, 0D111H\n"
    "    mov r0, #1\n"
    "    st r0, 0D113H\n"
    "    mov r0, #0\n"
    "    bl 2AD4CH\n"
    "    b 25E22h\n";

static const char* kCwappReturnExtra =
    "; cwapp clean return to the mode routine that called this app.\n"
    "__cwapp_return:\n"
    "    l r0, 0E5D3h\n"
    "    l r1, 0E5D4h\n"
    "    mov er4, #0\n"
    "    cmp er0, er4\n"
    "    bne __cwapp_return_go\n"
    "    b __cwapp_reset\n"
    "__cwapp_return_go:\n"
    "    mov er8, er0\n"
    "    mov r2, #0D5h\n"
    "    mov r3, #0E5h\n"
    "    mov r4, #0\n"
    "    mov r5, #0F0h\n"
    "__cwapp_return_loop:\n"
    "    cmp er0, er4\n"
    "    beq __cwapp_return_pop\n"
    "    l r6, [er2]\n"
    "    st r6, [er0]\n"
    "    add er0, #1\n"
    "    add er2, #1\n"
    "    b __cwapp_return_loop\n"
    "__cwapp_return_pop:\n"
    "    mov sp, er8\n"
    "    pop er14\n"
    "    pop er12\n"
    "    pop er10\n"
    "    pop er8\n"
    "    pop er6\n"
    "    pop er4\n"
    "    pop er2\n"
    "    pop er0\n"
    "    pop psw\n"
    "    bl __restore_preserved\n"
    "    mov r0, #0C1H\n"
    "    st r0, 0D111H\n"
    "    mov r0, #1\n"
    "    st r0, 0D113H\n"
    "    mov r0, #0\n"
    "    bl 2AD4CH\n"
    "    pop pc\n";

// fx-92B Secondaire (CWII / nX-U8/100) clean return.  This is NOT the 580
// kCwappReturnExtra with the addresses swapped: the 580's `bl 2AD4CH` is a
// mode-menu dispatcher there, but disassembly of the stock EY-007A ROM shows
// 0x2AD4C is an unrelated linked-list walk (`mov er6,er8; mov er0,er8;
// bl f_a640; ...`), so calling it would corrupt firmware state.  On the 92B the
// cwmode dispatcher invokes a mode with `BL <entry>` and its next instruction
// is `B <main_hook+4>` (0x34AF2 here), which enters the firmware main loop and
// repaints the native menu (proved in docs/DEV92B_EXIT_TO_MENU.md).  Therefore
// the only correct handoff is to restore the saved state and POP PC back into
// that dispatcher - no firmware call and no D111/D113 pokes (those are 580
// mode ids).  Save pointer/area addresses come from TARGET_CWAPP_CWII's map.
static const char* kCwappReturnCwii =
    "; cwapp_cwii: restore the firmware state and return to the cwmode dispatcher.\n"
    "__cwapp_return:\n"
    "    l r0, 9200h\n"
    "    l r1, 9201h\n"
    "    mov er4, #0\n"
    "    cmp er0, er4\n"
    "    bne __cwapp_return_go\n"
    "    b __cwapp_reset\n"
    "__cwapp_return_go:\n"
    "    mov er8, er0\n"
    "    mov r2, #002h\n"
    "    mov r3, #092h\n"
    "    mov r4, #0\n"
    "    mov r5, #0F0h\n"
    "__cwapp_return_loop:\n"
    "    cmp er0, er4\n"
    "    beq __cwapp_return_pop\n"
    "    l r6, [er2]\n"
    "    st r6, [er0]\n"
    "    add er0, #1\n"
    "    add er2, #1\n"
    "    b __cwapp_return_loop\n"
    "__cwapp_return_pop:\n"
    "    mov sp, er8\n"
    "    pop er14\n"
    "    pop er12\n"
    "    pop er10\n"
    "    pop er8\n"
    "    pop er6\n"
    "    pop er4\n"
    "    pop er2\n"
    "    pop er0\n"
    "    pop psw\n"
    "    bl __restore_preserved\n"
    "    pop pc\n";

// fx-880BTG PLUS (FY-523A) clean return.  Derived from the stock ROM and the
// dispatcher that cwmode generates there, not copied blindly from EY-007A:
//   * the installed dispatcher at the discovered main hook (0x3D8FC on FY-523A)
//     calls the mode entry with `BL <_APP>` and its next instruction is
//     `B <main_hook+4>` (0x3D900 -> main loop at 0x3D8A8); after BL _APP the
//     generated code emits a short branch back to the compare chain, so a
//     `POP PC` from the trampoline lands in the dispatcher and then in the
//     firmware menu loop.  There is no 580-style `bl 2AD4CH` on this ROM:
//     FY-523A's dispatch reads mode id from RAM 0x91A1 (verified at 0x3D87A /
//     0x3D88A) and uses a jump table at 0x01A8, so no firmware call and no
//     D111/D113 pokes are correct here either.
//   * _APP saves LR first, then PSW/ER0..ER14, and stores the caller's SP at
//     0x9200/0x9201 with the snapshot at 0x9202.. up to 0xF000.  The observed
//     firmware SP in the idle loop is 0xECB2, so 0xF000-0xECB2 = 0x34E bytes
//     fit the save area.  Restoring that snapshot and popping in reverse order
//     hands control back with the exact firmware register state.
// The instruction bytes are the same nX-U16/U8 subset as the 92B trampoline;
// the core string on the target is nX-U16/100 (config.json u16_mode=true).
static const char* kCwappReturn880Plus =
    "; cwapp_880plus (FY-523A): restore firmware state, POP PC to dispatcher.\n"
    "__cwapp_return:\n"
    "    l r0, 9200h\n"
    "    l r1, 9201h\n"
    "    mov er4, #0\n"
    "    cmp er0, er4\n"
    "    bne __cwapp_return_go\n"
    "    b __cwapp_reset\n"
    "__cwapp_return_go:\n"
    "    mov er8, er0\n"
    "    mov r2, #002h\n"
    "    mov r3, #092h\n"
    "    mov r4, #0\n"
    "    mov r5, #0F0h\n"
    "__cwapp_return_loop:\n"
    "    cmp er0, er4\n"
    "    beq __cwapp_return_pop\n"
    "    l r6, [er2]\n"
    "    st r6, [er0]\n"
    "    add er0, #1\n"
    "    add er2, #1\n"
    "    b __cwapp_return_loop\n"
    "__cwapp_return_pop:\n"
    "    mov sp, er8\n"
    "    pop er14\n"
    "    pop er12\n"
    "    pop er10\n"
    "    pop er8\n"
    "    pop er6\n"
    "    pop er4\n"
    "    pop er2\n"
    "    pop er0\n"
    "    pop psw\n"
    "    bl __restore_preserved\n"
    "    pop pc\n";

static bool is_cwapp_target(const Target& t){
    return t.name == "cwapp" || t.name == "cwapp_cwii" || t.name == "cwapp_880plus";
}

// Routines that cannot live in the one shared copy: each app has its own
// __exit / __restore_preserved / heap watermark / preserve state, and the key
// wrappers branch to that per-app __exit.  Everything else in runtime.asm is
// position-independent helper code and is emitted exactly once by cwapplink.
static const std::set<std::string>& perapp_runtime_labels() {
    static const std::set<std::string> labels = {
        "__key_down", "__cwapp_menu_ok1", "__cwapp_off_ok1",
        "__key_hit", "__cwapp_menu_ok2", "__cwapp_off_ok2", "__key_hit_up", "__key_hit_no",
        "__key", "__cwapp_menu_ok3", "__cwapp_off_ok3", "__key_x", "__key_y", "__key_f",
        "__cwapp_off", "__cwapp_off_m", "__cwapp_off_w",
        "__rt_init",
        "__preserve", "__pres_area_ok", "__pres_copy", "__pres_fail", "__pres_done",
        "__restore_preserved", "__rst_one", "__rst_copy", "__rst_done"};
    return labels;
}

// Return the label at the start of `line` (column 0), or "" for other lines.
static std::string column0_label(const std::string& line) {
    if (line.empty() || !std::isalpha((unsigned char)line[0]) && line[0] != '_') return "";
    size_t i = 0;
    while (i < line.size() && (std::isalnum((unsigned char)line[i]) || line[i] == '_')) i++;
    if (i < line.size() && line[i] == ':') return line.substr(0, i);
    return "";
}

std::string runtime_for(const Target& target, bool extra_app, bool preserve_runtime,
                        RuntimePart part) {
    std::string drop = target.planes == 2 ? ";@1p" : ";@2p";
    bool ok = false;
    std::string text = read_asset("runtime.asm", ok);
    if (!ok) throw std::runtime_error("cannot read runtime.asm (set WIZ_DATA_DIR or call set_data_dir())");
    std::vector<std::string> out;
    out.push_back(fmt("_ROWS EQU %d", target.rows));  // pixel() ignores y >= _ROWS
    // Drawing targets the shadow buffer (SB2); render() copies it to the LCD (SB1).
    out.push_back(fmt("_SB1 EQU %s", "0F800H"));
    out.push_back(fmt("_SB2 EQU %s", (target.name == "cwii" || target.name == "cwapp_cwii" ||
                                      target.name == "cwapp_880plus")
                                         ? "0CA54H" : "0DDD3H"));
    // CWII firmware apps keep their globals and heap at 0xA800..0xC9FF --
    // well below runtime.asm's generic 0xD000 "RAM starts here" threshold in
    // __rpeek.  Without this adjustment print()/text() read RAM char arrays
    // (line1..line4, addr1..addr4, status) as ROM data: the bytes are garbage,
    // the f_text loop never sees a NUL, and the app spins in glyph rendering
    // forever (boot text still appears because string literals are real ROM).
    // The 580 cwapp keeps its 0xE820+ globals and therefore keeps 0xD000.
    const bool cwii_app = target.name == "cwapp_cwii" || target.name == "cwapp_880plus";
    bool in_perapp = false;
    for (const std::string& raw : split(text, '\n')) {
        std::string label = column0_label(raw);
        if (!label.empty()) in_perapp = perapp_runtime_labels().count(label) != 0;
        if (part == RuntimePart::Shared && in_perapp) continue;
        if (part == RuntimePart::PerApp && !in_perapp) continue;
        std::string line = raw;
        std::string r = rstrip(line);
        if (ends_with(r, drop)) continue;
        if (ends_with(r, ";@seg") && !target.rom_seg) continue;
        if (ends_with(r, ";@cwapp") && !is_cwapp_target(target)) continue;
        if (ends_with(r, ";@preserve") && !preserve_runtime) continue;
        if (ends_with(r, ";@off")) {  // VRAM row offset (cw: user y=0 is VRAM row 1)
            if (!target.row_off) continue;
            line = replace_all(line, "#32 ;@off", fmt("#%d ;@off", 32 * target.row_off));
        }
        if (cwii_app && line.find("CMP R1, #0D0H") != std::string::npos &&
            line.find(";@seg") != std::string::npos)
            line = replace_all(line, "#0D0H", "#090H");
        out.push_back(line);
    }
    if (target.name == "cwapp_880plus") {
        // The stock cwapp runtime checks MENU at scan (ki=3, ko=0) = 24.  On
        // FY-523A the key the firmware itself treats as HOME/MENU is ki=7,
        // ko=1 (config.json kiko 23, casioctl `key list` code 0x17), which is
        // scan 57.  Re-target the three inlined MENU checks only; leave the
        // generic __key_down_raw scan loop and the OFF (Shift+AC) path alone.
        for (size_t i = 0; i + 2 < out.size(); ++i) {
            if (out[i].find("MOV R2, #10H") != std::string::npos &&
                out[i].find(";@cwapp") != std::string::npos &&
                out[i + 1].find("ST R2, 0F046H") != std::string::npos &&
                out[i + 2].find("MOV R3, #80H") != std::string::npos) {
                out[i] = replace_all(out[i], "#10H", "#01H");
                out[i + 2] = replace_all(out[i + 2], "#80H", "#40H");
            }
        }
    }
    // Shared mode emits only the pure helpers; the return path is per-app.
    if (part != RuntimePart::Shared && is_cwapp_target(target)) {
        const std::string block = target.name == "cwapp_880plus"
                                      ? kCwappReturn880Plus
                                      : (target.name == "cwapp_cwii"
                                             ? kCwappReturnCwii
                                             : (extra_app ? kCwappReturnExtra
                                                          : kCwappReturnLegacy));
        for (const std::string& line : split(block, '\n')) out.push_back(line);
    }
    return join(out, "\n");
}

// One four-byte branch per shared runtime label.  The app's original symbol
// names stay in the source; they simply resolve to these forwarding stubs.
static std::string runtime_stubs(const SharedRuntimeInfo& shared) {
    std::string out = "; #sharedruntime: forwarders to the single runtime copy at " +
                      fmt("%05X", shared.base) + "\n";
    for (const auto& kv : shared.symbols) {
        if (kv.second < (int)shared.base) continue;  // EQU constant, not code
        out += kv.first + ":\n    b " + fmt("%XH", kv.second) + "\n";
    }
    return out;
}

BuildResult build_cwapp_shared_runtime(uint32_t base, bool extra_app, bool preserve_runtime,
                                       SharedRuntimeInfo& info) {
    const Target& tg = get_target("cwapp");
    std::string full = "_ROMSEG EQU 3\n" +
                       fmt("__HEAP_LO EQU 0x%04X\n__HEAP_HI EQU 0x%04X\n", 0xE820, 0xEDE0) +
                       runtime_for(tg, extra_app, preserve_runtime, RuntimePart::Shared);
    Assembler as(tg.core);
    auto img = as.assemble(full, (int)base);
    BuildResult res;
    res.rom = to_bin(img);
    res.full_asm = full;
    res.syms = as.syms;
    if (!img.empty()) info.size = (uint32_t)(img.rbegin()->first + 1 - base);
    info.base = base;
    info.symbols = as.syms;
    info.active = true;
    return res;
}

// ------------------------------------------------------------------ pipeline
static void validate_preserve_ranges(const std::vector<PreserveRange>& ranges,
                                     const Target& tg) {
    if (ranges.empty()) return;
    if (!is_cwapp_target(tg))
        throw CompileError("#preserve is only available for the cwapp target", 0, 0,
                           "move the range to a #cwapp source", "build.preserve-target");
    if ((int)ranges.size() > kCwappPreserveRanges)
        throw CompileError(fmt("#preserve has %d ranges; at most %d are supported",
                               (int)ranges.size(), kCwappPreserveRanges),
                           0, 0, "combine adjacent ranges or remove one", "build.preserve-full");
    unsigned long total = 0;
    for (size_t i = 0; i < ranges.size(); i++) {
        const PreserveRange& r = ranges[i];
        const bool cwii_family = tg.name == "cwapp_cwii" || tg.name == "cwapp_880plus";
        const unsigned long ram_lo = cwii_family ? 0x9000ul : 0xD000ul;
        const unsigned long save_lo = cwii_family ? 0x9200ul : 0xE5D3ul;
        const unsigned long save_hi = cwii_family ? 0x97FFul : 0xE7FFul;
        if (r.addr < ram_lo || r.addr > 0xFFFFul || r.len == 0 ||
            r.addr + r.len - 1 > 0xFFFFul)
            throw CompileError(fmt("#preserve range %lu+%lu is outside cwapp RAM "
                                   "0x%04lX..0xFFFF", r.addr, r.len, ram_lo),
                               r.line, 0, "use #preserve 0xD111 2 with a 16-bit address",
                               "build.preserve-range");
        const unsigned long end = r.addr + r.len - 1;
        if (r.addr <= save_hi && end >= save_lo)
            throw CompileError(fmt("#preserve range %04lX..%04lX overlaps the cwapp "
                                   "save area 0x%04lX..0x%04lX", r.addr, end, save_lo, save_hi),
                               r.line, 0, "choose an address outside the saved stack",
                               "build.preserve-save-area");
        // fx-92B: a snapshot may not read live firmware RAM.  The cwapp_cwii
        // exclusion map (firmware vars, register windows, both screen buffers,
        // injection space) is authoritative; the 580 target is unchanged.
        if (tg.name == "cwapp_cwii" && ram92b::overlaps((uint32_t)r.addr, (size_t)r.len))
            throw CompileError(
                fmt("#preserve range %04lX..%04lX touches %s (fx-92B forbidden RAM)",
                    r.addr, end, ram92b::hit_name((uint32_t)r.addr, (size_t)r.len)),
                r.line, 0, "choose an address outside the cwapp_cwii exclusion map",
                "build.preserve-forbidden-ram");
        if (tg.name == "cwapp_880plus" &&
            ram880plus::overlaps((uint32_t)r.addr, (size_t)r.len))
            throw CompileError(
                fmt("#preserve range %04lX..%04lX touches %s (fx-880BTG PLUS forbidden RAM)",
                    r.addr, end, ram880plus::hit_name((uint32_t)r.addr, (size_t)r.len)),
                r.line, 0, "choose an address outside the cwapp_880plus exclusion map",
                "build.preserve-forbidden-ram");
        for (size_t j = 0; j < i; j++) {
            const PreserveRange& p = ranges[j];
            const unsigned long p_end = p.addr + p.len - 1;
            if (r.addr <= p_end && end >= p.addr)
                throw CompileError(fmt("#preserve range %04lX..%04lX overlaps %04lX..%04lX",
                                       r.addr, end, p.addr, p_end),
                                   r.line, 0, "merge or remove the overlapping range",
                                   "build.preserve-overlap");
        }
        total += r.len;
    }
    if (total > (unsigned long)kCwappPreserveBytes)
        throw CompileError(fmt("#preserve needs %lu snapshot bytes; at most %d are "
                               "supported", total, kCwappPreserveBytes),
                           0, 0, "preserve fewer bytes", "build.preserve-full");
}

static BuildResult finish(const std::string& body, const std::map<std::string, int>& variables,
                          const Target& tg, uint32_t org = 0, bool extra_app = false,
                          const std::vector<PreserveRange>& preserve = {},
                          bool preserve_used = false, int heap_lo = 0,
                          const SharedRuntimeInfo* shared = nullptr) {
    validate_preserve_ranges(preserve, tg);
    // The runtime heap starts after the compiler's last RAM allocation. With
    // multiple allocation windows it uses whatever remains in the window the
    // allocator ended in (never crossing a reserved window such as cwapp's
    // E9D4-ED89 stack/injection scratch). Legacy targets keep the old ceiling.
    // The 580 cwapp keeps its historical 0xE820 floor.  cwapp_cwii uses its own
    // globals window (0xA800..), so a small program must not be pushed up into
    // the 580 floor.  Non-cwapp targets are unchanged byte-for-byte.
    const int heap_floor = is_cwapp_target(tg) ? tg.var_base : 0xE820;
    int lo = heap_lo < heap_floor ? heap_floor : heap_lo;
    int hi = -1;
    if (!tg.alloc_windows.empty()) {
        for (const auto& w : tg.alloc_windows) {
            if (lo >= w.first && lo <= w.second) { hi = w.second; break; }
            if (w.first > lo) { lo = w.first; hi = w.second; break; }
        }
    } else {
        hi = is_cwapp_target(tg) ? 0xEDE0 : 0xEF00;
    }
    if (tg.name == "cwapp_cwii") {
        // The runtime heap is one contiguous free block from __HEAP_LO to
        // __HEAP_HI.  The window's end (0xC9FF) is past the user's C620-C62F
        // and C860-CA53 exclusions, so clamp it to the first forbidden span
        // above the watermark; otherwise the heap could overwrite live
        // firmware RAM at runtime even though the allocator skipped it.
        if (ram92b::overlaps((uint32_t)lo, 1))
            throw CompileError(fmt("the cwapp_cwii heap floor %04X is in forbidden RAM (%s)",
                                   lo, ram92b::hit_name((uint32_t)lo, 1)),
                               0, 0, "reduce global/array usage", "memory.forbidden-ram");
        hi = (int)ram92b::heap_ceiling((uint32_t)lo, (uint32_t)hi);
    } else if (tg.name == "cwapp_880plus") {
        // Same single-block heap rule, with the independently derived FY-523A
        // exclusion map (SB2 at CA54..E253, firmware stack above E253).
        if (ram880plus::overlaps((uint32_t)lo, 1))
            throw CompileError(fmt("the cwapp_880plus heap floor %04X is in forbidden RAM (%s)",
                                   lo, ram880plus::hit_name((uint32_t)lo, 1)),
                               0, 0, "reduce global/array usage", "memory.forbidden-ram");
        hi = (int)ram880plus::heap_ceiling((uint32_t)lo, (uint32_t)hi);
    }
    if (hi < 0 || lo >= hi)
        throw CompileError("no RAM left for the heap", 0, 0,
                           "reduce global/array usage", "memory.out-of-ram");
    std::string full = fmt("__HEAP_LO EQU 0x%04X\n__HEAP_HI EQU 0x%04X\n", lo, hi) +
                       make_boot(tg, org) + body;
    if (is_cwapp_target(tg)) {
        full += "__cwapp_preserve_init:\n";
        full += "    push lr\n";
        // The state block lives in RAM; clear count and used before the first
        // registration.  RAM is not guaranteed to be zero on entry.
        full += "    mov r0,#(__cwapp_preserve_state & 0FFH)\n";
        full += "    mov r1,#((__cwapp_preserve_state >> 8) & 0FFH)\n";
        full += "    mov r2,#0\n";
        full += "    st r2,[er0]\n";
        full += "    add er0,#1\n";
        full += "    st r2,[er0]\n";
        for (const PreserveRange& r : preserve) {
            full += fmt("    mov r0,#0x%02lX\n", r.addr & 0xFFul);
            full += fmt("    mov r1,#0x%02lX\n", (r.addr >> 8) & 0xFFul);
            full += fmt("    mov r2,#0x%02lX\n", r.len & 0xFFul);
            full += fmt("    mov r3,#0x%02lX\n", (r.len >> 8) & 0xFFul);
            full += "    bl __preserve\n";
        }
        full += "    pop pc\n";
        if (!preserve_used) {
            // The clean-return path always calls the restore hook and the init
            // hook always exists; keep the unused versions tiny.
            full += "__preserve:\n    mov er0,#0\n    rt\n";
            full += "__restore_preserved:\n    rt\n";
        }
    }
    if (tg.name != "fwnx") {
        if (shared && shared->active && is_cwapp_target(tg)) {
            full += runtime_for(tg, extra_app, preserve_used, RuntimePart::PerApp);
            full += runtime_stubs(*shared);
        } else {
            full += runtime_for(tg, extra_app, preserve_used);
        }
    }
    Assembler as(tg.core);
    auto img = as.assemble(full);
    BuildResult res;
    res.rom = to_bin(img);
    res.full_asm = full;
    res.variables = variables;
    res.syms = as.syms;
    return res;
}

// `import name` / `from name import symbol` - the upstream wizimport.py
// behaviour, implemented for the C++ driver.  Files are searched next to the
// including file and next to the main source, with .wz/.cw/no extension.
static std::string expand_wiz_imports(const std::string& src, const std::string& target,
                                      const std::string& path) {
    namespace fs = std::filesystem;
    const std::string main_dir = path.empty() ? std::string(".")
                                              : fs::path(path).parent_path().string();
    std::set<std::string> seen;
    if (!path.empty()) {
        std::error_code ec;
        seen.insert(fs::weakly_canonical(fs::absolute(path, ec), ec).string());
    }
    std::function<std::string(const std::string&, const std::string&)> expand =
        [&](const std::string& text, const std::string& cur_dir) -> std::string {
        std::string out;
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line)) {
            std::string t = strip(line);
            std::string name;
            if (t.rfind("import ", 0) == 0) name = strip(t.substr(7));
            else if (t.rfind("from ", 0) == 0) {
                size_t sp = t.find(" import ");
                if (sp != std::string::npos) name = strip(t.substr(5, sp - 5));
            }
            if (name.empty() || name.find_first_of(" .") != std::string::npos) {
                out += line + "\n";
                continue;
            }
            std::string found;
            for (const std::string& dir : {cur_dir, main_dir}) {
                for (const char* ext : {".wz", ".cw", ""}) {
                    std::string cand = dir + "/" + name + ext;
                    std::error_code ec;
                    if (fs::is_regular_file(cand, ec)) { found = cand; break; }
                }
                if (!found.empty()) break;
            }
            if (found.empty())
                throw CompileError("cannot import '" + name + "' (looked next to the source)",
                                   0, 0, "place " + name + ".wz next to the importing file",
                                   "wiz.import-not-found");
            std::error_code ec;
            std::string canon = fs::weakly_canonical(fs::absolute(found, ec), ec).string();
            out += "\n";
            if (seen.count(canon)) continue;
            seen.insert(canon);
            bool ok = false;
            std::string sub = read_text_file(found, &ok);
            if (!ok)
                throw CompileError("cannot read import '" + found + "'", 0, 0, "",
                                   "wiz.import-not-found");
            sub = select_sections(sub, get_target(target.empty() ? DEFAULT_TARGET : target));
            out += expand(sub, fs::path(found).parent_path().string());
        }
        return out;
    };
    return expand(src, main_dir);
}

static int extra_cwapp_line(const std::string& src) {
    int number = 0;
    for (const std::string& raw : split(src, '\n')) {
        number++;
        const std::string t = strip(raw);
        if (t.rfind("#cwapp", 0) == 0 && t.size() > 6 &&
            (t[6] == ' ' || t[6] == '\t'))
            return number;
    }
    return 0;
}

BuildResult build_source(const std::string& src, const std::string& target,
                         const std::string& path, uint32_t org) {
    const Target& tg = get_target(target.empty() ? DEFAULT_TARGET : target);
    const int extra_line = is_cwapp_target(tg) ? extra_cwapp_line(src) : 0;
    if (extra_line > 0) {
        throw CompileError(
            "the '#cwapp <slot> <text> <icon> <selected>' form is CWiz only",
            extra_line, 0,
            "use a .cwiz source for an extra app, or the bare '#cwapp' + '#slot n' form",
            "build.cwapp-extra-wiz");
    }
    std::string selected = select_sections(expand_wiz_imports(src, target, path), tg);
    WizResult r = compile_to_asm(selected, tg);
    const bool preserve_used =
        is_cwapp_target(tg) && (selected.find("preserve(") != std::string::npos ||
                                selected.find("restore_preserved(") != std::string::npos);
    BuildResult res = finish(r.asm_body, r.variables, tg, org, false, {}, preserve_used,
                             r.heap_lo);
    res.cwapp = is_cwapp_target(tg);
    return res;
}

BuildResult build_cwiz(const std::string& src, const std::string& target,
                       const std::string& path, uint32_t org, const SharedRuntimeInfo* shared) {
    const Target& tg = get_target(target.empty() ? DEFAULT_TARGET : target);
    // CWiz is the language with preprocessor directives; Wiz uses `#` for comments.
    CwizPreprocessInfo pp = preprocess_cwiz_info(src, path, tg.name);
    if (!pp.binary_path.empty()) {
        if (tg.name != "fwnx")
            throw CompileError("#binary is only valid for the fwnx target", 0, 0,
                               "build with --target fwnx, or remove #binary",
                               "build.binary-target");
        std::string binary_path = pp.binary_path;
        if (binary_path[0] != '/') {
            std::string dir = path.find_last_of('/') == std::string::npos
                                  ? std::string(".")
                                  : path.substr(0, path.find_last_of('/'));
            binary_path = dir + "/" + binary_path;
        }
        bool ok = false;
        std::vector<uint8_t> bin_data = read_binary_file(binary_path, &ok);
        if (!ok) throw CompileError("#binary file not found: " + binary_path, 0, 0,
                                    "place the image next to the source", "build.binary");
        std::string asm_body = "; firmware ROM binary image (reconstructed)\n";
        for (size_t i = 0; i < bin_data.size(); i += 8) {
            std::string line = "DB ";
            for (size_t j = i; j < std::min(i + 8, bin_data.size()); j++) {
                if (j > i) line += ",";
                line += fmt("0x%02X", (int)(uint8_t)bin_data[j]);
            }
            asm_body += line + "\n";
        }
        BuildResult res;
        res.rom = bin_data;
        res.full_asm = "ORG 0\n" + asm_body;
        res.variables = {};
        res.syms = {};
        res.cwapp = false;
        res.slot = pp.slot;
        return res;
    }
    std::string selected = select_sections(pp.text, tg);
    CwizResult r = compile_cwiz(selected, tg, pp.patch_add_f4_table);
    std::map<std::string, int> vars;
    for (const auto& kv : r.variables) vars[kv.first] = kv.second.addr;
    const bool preserve_used =
        !pp.preserve.empty() || pp.text.find("preserve(") != std::string::npos ||
        pp.text.find("restore_preserved(") != std::string::npos;
    BuildResult res = finish(r.asm_body, vars, tg, org, pp.cwapp_extra, pp.preserve,
                             preserve_used, r.heap_lo, shared);
    res.cwapp = is_cwapp_target(tg);
    res.slot = pp.slot;
    res.cwapp_extra = pp.cwapp_extra;
    res.cwapp_slot = pp.cwapp_extra ? pp.cwapp_slot : pp.slot;
    res.cwapp_text = pp.cwapp_text;
    res.cwapp_icon = pp.cwapp_icon;
    res.cwapp_icon_selected = pp.cwapp_icon_selected;
    res.cwapp_replace_slot = pp.cwapp_replace_slot;
    res.patch_target = pp.patch_target;
    res.patch_add_f4_table = pp.patch_add_f4_table;
    return res;
}

BuildResult build_patched_cwiz(const std::string& src, const std::string& path,
                               const std::vector<uint8_t>& base_rom,
                               std::string& descriptor_json,
                               std::vector<std::string>& notes,
                               std::vector<std::string>& warnings) {
    descriptor_json.clear();
    notes.clear();
    warnings.clear();

    // A metadata-only preprocessing pass selects the patch target before the
    // real compile: cwreloc1 compiles at origin 0 with rom_seg=1 (DSRI #1).
    const std::string patch_target = cwiz_patch_target(src, path);
    if (patch_target.empty())
        throw CompileError("source has no '#patch <target>' directive", 0, 0,
                           "add '#patch cwreloc1' to the CWiz source",
                           "build.patch-missing");

    const Target& ptg = get_target(patch_target);
    BuildResult br = build_cwiz(src, patch_target, path, 0);

    uint32_t blob_entry = 0;
    auto sit = br.syms.find("_START");
    if (sit != br.syms.end())
        blob_entry = (uint32_t)sit->second;
    else if (br.rom.size() >= 4)
        blob_entry = (uint32_t)(br.rom[2] | (br.rom[3] << 8));
    if (blob_entry == 0)
        throw CompileError("the #patch blob has no _START entry", 0, 0,
                           "define main() so the boot template emits _START",
                           "build.patch-entry");

    const int slot = br.cwapp_extra ? br.cwapp_slot
                                    : (br.cwapp_replace_slot ? br.cwapp_replace_slot : br.slot);

    PatchResult pr = patch_cwx_reloc(base_rom, br.rom, blob_entry,
                                     (uint32_t)ptg.rom_seg, slot);
    for (const std::string& w : pr.warnings) warnings.push_back(w);
    if (!pr.ok)
        throw CompileError("#patch failed: " + pr.error, 0, 0,
                           "choose another #slot or pass a valid 256 KiB base ROM",
                           "build.patch-failed");

    br.rom = std::move(pr.rom);
    descriptor_json = std::move(pr.descriptor);
    for (const std::string& line : pr.changes) notes.push_back(line);

    // The image is a complete ROM now, not an unrelocated blob.
    br.patch_target.clear();
    return br;
}

std::string language_of(const std::string& path, const std::string& forced) {
    if (!forced.empty()) return forced;
    std::string ext;
    size_t dot = path.find_last_of('.');
    if (dot != std::string::npos) ext = to_lower(path.substr(dot));
    if (ext == ".cwiz") return "cwiz";
    return "wiz";
}

PathBuild build_path(const std::string& path, const std::string& target,
                     const std::string& forced_lang, uint32_t org,
                     const SharedRuntimeInfo* shared) {
    bool ok = false;
    std::string text = read_text_file(path, &ok);
    if (!ok) throw CompileError("cannot read file: " + path);
    PathBuild pb;
    pb.lang = language_of(path, forced_lang);
    if (pb.lang == "cwiz")
        pb.r = build_cwiz(text, target, path, org, shared);
    else if (shared && shared->active)
        throw CompileError("#sharedruntime requires CWiz sources (.cwiz / .wz with directives)",
                           0, 0, "convert the app to CWiz", "build.sharedruntime-language");
    else
        pb.r = build_source(text, target, path, org);
    return pb;
}

}  // namespace wiz
