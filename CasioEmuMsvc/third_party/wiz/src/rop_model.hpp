#pragma once

// rop_model.hpp - data-driven RAC model descriptors for the CWiz ROP compiler.
//
// The ROP compiler used to know exactly three models (580, 880 and the ad-hoc
// cy23d case).  This header replaces those special cases with a small registry
// that is built at run time from `tools/rac-compiler/*/config.json`.  Every
// address used by the compiler comes from one of three places, in this order:
//
//   1. a per-model `rop_model.json` override (explicit, evidence-backed),
//   2. the model's own `gadgets.txt` / `labels.txt` / `disas.txt` (ROM
//      disassembly evidence, including the translated 880 launcher pivot),
//   3. a documented family default whose provenance is recorded in
//      `RopModel::pivot_evidence` / `memcpy_evidence`.
//
// No gadget address is invented by the compiler itself.  The header is
// intentionally header-only: it is consumed by rop.cpp and by the test suite
// without requiring a CMake change.

#include <algorithm>
#include <cctype>
#include <deque>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace wiz {
namespace rop_model {

// ---------------------------------------------------------------- descriptor
struct RopModel {
    std::string id;              // canonical #for id: "580", "880", "cy23d", "991cnx_vf", ...
    std::string dir;             // RAC model directory name: "580vnx", "880btg", ...
    std::string family = "580";  // launcher/gadget family ("580" or "880")
    std::string db_family = "580";  // embedded gadget-DB fallback family

    uint32_t org = 0;            // default #org (ROP scratch base)
    uint32_t launcher_base = 0;  // default @section.launcher address
    uint32_t exec_main = 0xD730; // common-launcher copy destination
    bool exec_at_main = true;    // 580 family copies to `main`; 880 executes in place

    std::string memcpy_wrapper;  // RAC `call` literal, e.g. "09451" or "0A558"
    std::string memcpy_evidence;
    uint32_t pivot_addr = 0;     // translated `mov sp,er14; pop er14; pop pc` gadget
    std::string pivot_call;      // RAC `call` literal ("3275C0" = 0x300000 + 0x275C0)
    std::string pivot_evidence;

    // Launcher byte template.  The 880 common launcher is the canonical one;
    // its only model-specific word is `pivot_addr`.  The 580 family uses the
    // longer community "launcher chung" shape (see the copy roles below).
    std::vector<uint8_t> trigger;

    // RAC @section.launcher template.  Placeholders substituted at render time:
    // {wrapper} -> memcpy_wrapper, {code} -> length code, {pivot} -> pivot_call.
    std::string trigger_rsc;
    std::vector<std::string> setup_rsc, copy_rsc, pivot_rsc, simple_rsc;

    // Gadget name aliases resolved through the model's label table, e.g.
    // "launcher_copy" -> "memcpy_indr" (the 580 community name for the
    // indirect memcpy gadget).
    std::map<std::string, std::string> aliases;

    bool valid = false;
    std::string source;  // "builtin:<id>" or "descriptor:<dir>"
    std::string error;   // non-empty when discovery found problems
};

// ------------------------------------------------------------ tiny JSON reader
// Only the subset used by RAC config.json / rop_model.json is needed.  Unknown
// keys (charset tables, fonts, ...) are parsed and ignored.
namespace detail {

struct JValue {
    enum class T { Null, Bool, Num, Str, Arr, Obj } t = T::Null;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<JValue> arr;
    std::map<std::string, JValue> obj;

    const JValue* get(const std::string& key) const {
        if (t != T::Obj) return nullptr;
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }
    bool is_string() const { return t == T::Str; }
    std::string text(const std::string& fallback = std::string()) const {
        if (t == T::Str) return str;
        if (t == T::Num) {
            std::ostringstream os;
            if (num == (double)(long long)num) os << (long long)num;
            else os << num;
            return os.str();
        }
        return fallback;
    }
    uint32_t u32(uint32_t fallback) const {
        if (t == T::Num) return (uint32_t)(long long)num;
        if (t == T::Str) {
            std::string s = str;
            size_t first = s.find_first_not_of(" \t");
            if (first == std::string::npos) return fallback;
            char* end = nullptr;
            unsigned long v = std::strtoul(s.c_str() + first, &end, 0);
            if (end == s.c_str() + first) return fallback;
            return (uint32_t)v;
        }
        return fallback;
    }
};

class JParser {
public:
    explicit JParser(const std::string& s) : s_(s) {}

    bool parse(JValue& out) {
        ws();
        if (!value(out)) return false;
        ws();
        return p_ == s_.size();
    }

private:
    const std::string& s_;
    size_t p_ = 0;

    void ws() {
        while (p_ < s_.size() && std::isspace((unsigned char)s_[p_])) ++p_;
    }
    bool lit(const char* word) {
        size_t n = std::string(word).size();
        if (s_.compare(p_, n, word) != 0) return false;
        p_ += n;
        return true;
    }
    bool value(JValue& v) {
        ws();
        if (p_ >= s_.size()) return false;
        char c = s_[p_];
        if (c == '{') return object(v);
        if (c == '[') return array(v);
        if (c == '"') {
            v.t = JValue::T::Str;
            return string(v.str);
        }
        if (c == 't' && lit("true")) { v.t = JValue::T::Bool; v.b = true; return true; }
        if (c == 'f' && lit("false")) { v.t = JValue::T::Bool; v.b = false; return true; }
        if (c == 'n' && lit("null")) { v.t = JValue::T::Null; return true; }
        return number(v);
    }
    bool string(std::string& out) {
        if (p_ >= s_.size() || s_[p_] != '"') return false;
        ++p_;
        out.clear();
        while (p_ < s_.size()) {
            char c = s_[p_++];
            if (c == '"') return true;
            if (c != '\\') { out.push_back(c); continue; }
            if (p_ >= s_.size()) return false;
            char e = s_[p_++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (p_ + 4 > s_.size()) return false;
                    unsigned cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = s_[p_++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                        else return false;
                    }
                    // RAC descriptors only use ASCII escapes; keep other code
                    // points as '?' rather than embedding UTF-8 into C++.
                    out.push_back(cp < 128 ? (char)cp : '?');
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool number(JValue& v) {
        size_t start = p_;
        if (p_ < s_.size() && (s_[p_] == '-' || s_[p_] == '+')) ++p_;
        bool digit = false;
        while (p_ < s_.size() && (std::isdigit((unsigned char)s_[p_]) ||
                                  s_[p_] == '.' || s_[p_] == 'e' || s_[p_] == 'E' ||
                                  s_[p_] == '-' || s_[p_] == '+')) {
            if (std::isdigit((unsigned char)s_[p_])) digit = true;
            ++p_;
        }
        if (!digit) return false;
        v.t = JValue::T::Num;
        v.num = std::strtod(s_.substr(start, p_ - start).c_str(), nullptr);
        return true;
    }
    bool array(JValue& v) {
        v.t = JValue::T::Arr;
        ++p_;  // [
        ws();
        if (p_ < s_.size() && s_[p_] == ']') { ++p_; return true; }
        while (p_ < s_.size()) {
            JValue item;
            if (!value(item)) return false;
            v.arr.push_back(item);
            ws();
            if (p_ < s_.size() && s_[p_] == ',') { ++p_; continue; }
            if (p_ < s_.size() && s_[p_] == ']') { ++p_; return true; }
            return false;
        }
        return false;
    }
    bool object(JValue& v) {
        v.t = JValue::T::Obj;
        ++p_;  // {
        ws();
        if (p_ < s_.size() && s_[p_] == '}') { ++p_; return true; }
        while (p_ < s_.size()) {
            std::string key;
            if (!string(key)) return false;
            ws();
            if (p_ >= s_.size() || s_[p_] != ':') return false;
            ++p_;
            JValue item;
            if (!value(item)) return false;
            v.obj[key] = item;
            ws();
            if (p_ < s_.size() && s_[p_] == ',') { ++p_; ws(); continue; }
            if (p_ < s_.size() && s_[p_] == '}') { ++p_; return true; }
            return false;
        }
        return false;
    }
};

inline bool read_json(const std::string& path, JValue& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream buf;
    buf << in.rdbuf();
    return JParser(buf.str()).parse(out);
}

}  // namespace detail

// ------------------------------------------------------------------- helpers
inline std::string ascii_lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

inline std::string normal_key(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '-' || c == '_') continue;
        out.push_back((char)std::tolower((unsigned char)c));
    }
    return out;
}

inline std::string hex4(uint32_t v) {
    static const char* d = "0123456789ABCDEF";
    std::string s(4, '0');
    for (int i = 3; i >= 0; --i) { s[i] = d[v & 0xF]; v >>= 4; }
    return s;
}

inline std::string hex6(uint32_t v) {
    static const char* d = "0123456789ABCDEF";
    std::string s(6, '0');
    for (int i = 5; i >= 0; --i) { s[i] = d[v & 0xF]; v >>= 4; }
    return s;
}

// Minimal uppercase hex, used in provenance strings (a 5-digit ROM address
// must not be truncated to 4 digits).
inline std::string hex_addr(uint32_t v) {
    static const char* d = "0123456789ABCDEF";
    std::string s;
    do { s.push_back(d[v & 0xF]); v >>= 4; } while (v);
    std::reverse(s.begin(), s.end());
    return s;
}

inline uint32_t parse_hex(const std::string& s, uint32_t fallback = 0) {
    if (s.empty()) return fallback;
    size_t at = s.find_first_not_of(" \t");
    if (at == std::string::npos) return fallback;
    char* end = nullptr;
    unsigned long v = std::strtoul(s.c_str() + at, &end, 16);
    return (end == s.c_str() + at) ? fallback : (uint32_t)v;
}

inline std::vector<uint8_t> parse_hex_bytes(const std::string& s) {
    std::string h;
    for (char c : s)
        if (std::isxdigit((unsigned char)c)) h.push_back((char)std::tolower((unsigned char)c));
    std::vector<uint8_t> out;
    for (size_t i = 0; i + 1 < h.size(); i += 2)
        out.push_back((uint8_t)parse_hex(h.substr(i, 2)));
    return out;
}

inline std::string hex_bytes_rsc(const std::vector<uint8_t>& bytes) {
    std::string s = "hex";
    for (uint8_t b : bytes) s += " " + ascii_lower(hex4(b).substr(2));
    return s;
}

inline std::vector<std::string> lines_of(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<std::string> out;
    std::string line;
    while (std::getline(in, line)) out.push_back(line);
    return out;
}

// ---------------------------------------------------------- root / discovery
inline std::vector<std::string> rac_roots() {
    std::vector<std::string> out;
    auto add = [&](const std::string& p) {
        if (p.empty()) return;
        std::error_code ec;
        std::string s = std::filesystem::path(p).lexically_normal().string();
        for (const auto& old : out) if (old == s) return;
        out.push_back(s);
        (void)ec;
    };
    if (const char* e = std::getenv("RAC_COMPILER"); e && *e) {
        std::error_code ec;
        add(std::filesystem::path(e).parent_path().string());
        (void)ec;
    }
    if (const char* e = std::getenv("WIZ_ROOT"); e && *e) add(e);
    if (const char* e = std::getenv("WIZ_DATA_DIR"); e && *e) add(e);
    std::filesystem::path cwd = std::filesystem::current_path();
    for (int i = 0; i < 7 && !cwd.empty(); ++i) {
        add(cwd.string());
        cwd = cwd.parent_path();
    }
    return out;
}

inline std::string rac_root() {
    for (const auto& r : rac_roots()) {
        std::error_code ec;
        std::filesystem::path p = std::filesystem::path(r) / "tools" / "rac-compiler";
        if (std::filesystem::is_directory(p, ec)) return p.string();
    }
    return std::string();
}

inline std::vector<std::string> discover_dir_names() {
    std::vector<std::string> out;
    const std::string root = rac_root();
    if (root.empty()) return out;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec)) continue;
        std::error_code ec2;
        if (!std::filesystem::is_regular_file(it->path() / "config.json", ec2)) continue;
        out.push_back(it->path().filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

inline std::string model_dir_path(const std::string& dir) {
    const std::string root = rac_root();
    if (root.empty()) return std::string();
    return (std::filesystem::path(root) / dir).string();
}

// ------------------------------------------------------- launcher templates
inline void apply_family_template(RopModel& m) {
    if (m.family == "880") {
        m.trigger = {0xFD, 0x26};
        m.trigger_rsc = "hex fd 26";
        m.setup_rsc.clear();
        m.copy_rsc.clear();
        m.pivot_rsc = {"eval(pr_backup(main) - 2)", "call {pivot}"};
        m.exec_at_main = false;
        m.exec_main = 0;
        m.launcher_base = 0x9268;
        m.org = 0xE330;
        m.pivot_addr = 0x275C0;
        m.pivot_call = "3275C0";
        m.pivot_evidence = "880btg/disas.txt 275C0: mov sp,er14; pop er14; pop pc";
        m.memcpy_wrapper = "09451";  // historical 580 wrapper used by restore();
                                     // 880 common launcher never calls it
        m.memcpy_evidence = "580vnx verified wrapper call 09451 (historical 880 fallback)";
    } else {
        m.trigger = {0xFD, 0x24, 0x30, 0x30};
        m.trigger_rsc = "hex fd 24 30 30";
        m.setup_rsc = {"setlr", "setsfr"};
        m.copy_rsc = {"xr0 = pr_org(main), pr_backup(main)", "call {wrapper}", "hex fe 0{code}"};
        m.pivot_rsc = {"er14 = eval(pr_org(main) - 2)", "sp = er14, pop er14"};
        m.exec_at_main = true;
        m.exec_main = 0xD730;
        m.launcher_base = 0xD180;
        m.org = 0xE9E0;
        m.pivot_addr = 0x20D60;
        m.pivot_call = "320D60";
        m.pivot_evidence = "580vnx/gadgets.txt 20D60: sp = er14,pop er14";
        m.memcpy_wrapper = "09451";
        m.memcpy_evidence = "580vnx/gadgets.txt BL memcpy,pop er0 @ 09450; hardware-verified +1";
        m.aliases["launcher_copy"] = "memcpy_indr";
    }
    m.simple_rsc = {"pop er14", "eval(pr_org(main) - 2)", "sp = er14, pop er14"};
    m.db_family = m.family;
}

// ------------------------------------------------------- signature analysis
// Translate the canonical 880 launcher pivot into any model.  The 880 launcher
// calls 0x275C0, whose bytes are `A1EA FE1E F28E`:
//
//   275C0  mov sp,er14   (A1EA)
//   275C2  pop er14      (FE1E)
//   275C4  pop pc        (F28E)
//
// A byte-exact scan is used (not just the mnemonic): sibling ROMs may decode
// the same bytes as `mov sp, r0` (fx92b).  Both instruction orders occur in the
// committed disassemblies (cy23d prints low byte first), so both are accepted.
inline std::string byte_token(const std::string& line) {
    auto bar = line.rfind('|');
    if (bar == std::string::npos) return std::string();
    std::string out;
    for (char c : line.substr(bar + 1))
        if (std::isxdigit((unsigned char)c)) out.push_back((char)std::tolower((unsigned char)c));
    return out;
}

inline bool is_pivot_bytes(const std::string& tok, const std::string& a, const std::string& b) {
    return tok == a || tok == b;
}

inline uint32_t analyze_pivot_gadget(const std::string& dir_path,
                                     const std::string& family,
                                     std::string* evidence) {
    struct DLine { std::string raw, tok, low; };
    std::ifstream in((std::filesystem::path(dir_path) / "disas.txt").string(),
                     std::ios::binary);
    std::deque<DLine> win;  // rolling 7-line window, no whole-file copy
    std::vector<uint32_t> candidates, extended;
    std::string raw;
    while (std::getline(in, raw)) {
        win.push_back({raw, byte_token(raw), ascii_lower(raw)});
        if (win.size() < 7) continue;
        const std::string& b0 = win[0].tok, b1 = win[1].tok, b2 = win[2].tok;
        const bool signature = is_pivot_bytes(b0, "a1ea", "eaa1") &&
                               is_pivot_bytes(b1, "fe1e", "1efe") &&
                               is_pivot_bytes(b2, "f28e", "8ef2");
        const bool text = win[0].low.find("mov sp, er14") != std::string::npos ||
                          win[0].low.find("mov sp, r0") != std::string::npos;
        if (!signature && !text) { win.pop_front(); continue; }
        if (!signature && (win[1].low.find("pop er14") == std::string::npos ||
                           win[2].low.find("pop pc") == std::string::npos)) {
            win.pop_front();
            continue;
        }
        // Address: 4-5 hex digits after the last ';' and before '|'.
        const std::string& first = win[0].raw;
        auto semi = first.rfind(';');
        auto bar = first.find('|', semi == std::string::npos ? 0 : semi);
        if (semi != std::string::npos && bar != std::string::npos) {
            std::string addr = first.substr(semi + 1, bar - semi - 1);
            size_t f = addr.find_first_of("0123456789abcdefABCDEF");
            if (f != std::string::npos) {
                std::string hx;
                for (size_t k = f; k < addr.size(); ++k) {
                    char c = addr[k];
                    if (std::isxdigit((unsigned char)c)) hx.push_back(c);
                    else if (!hx.empty()) break;
                }
                if (hx.size() >= 4 && hx.size() <= 5) {
                    const uint32_t gadget_address = parse_hex(hx);
                    candidates.push_back(gadget_address);
                    // The canonical 880 pivot is followed by `L R0,+8h[ER8];
                    // CMP R0,R7; BEQ ...` (90880008 8077 C902).  This longer
                    // context disambiguates the shorter matches in a big ROM;
                    // siblings may insert an extra `MOV R0,#08h`.
                    int load_at = -1, cmp_at = -1;
                    for (size_t k = 3; k <= 6; ++k) {
                        const std::string& tok = win[k].tok;
                        if (tok == "90880008" || tok == "88900800") load_at = (int)k;
                        if ((tok == "8077" || tok == "7780") && cmp_at < 0) cmp_at = (int)k;
                    }
                    if (signature && load_at >= 0 && cmp_at > load_at)
                        extended.push_back(gadget_address);
                }
            }
        }
        win.pop_front();
    }
    // Address registered under the canonical gadget name in gadgets.txt.
    uint32_t registered = 0;
    for (const auto& line : lines_of((std::filesystem::path(dir_path) / "gadgets.txt").string())) {
        if (line.empty() || line[0] == '#') continue;
        size_t sp = line.find_first_of(" \t");
        if (sp == std::string::npos) continue;
        const std::string name = normal_key(line.substr(sp));
        if (name == normal_key("sp=er14,pop er14")) {
            registered = parse_hex(line.substr(0, sp));
            break;
        }
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    std::sort(extended.begin(), extended.end());
    extended.erase(std::unique(extended.begin(), extended.end()), extended.end());
    // 580 family emits the pivot by RAC gadget name, so prefer the address
    // registered in the model's label table.  880 family emits `call <addr>`
    // translated from the canonical launcher, so prefer the byte-signature hit
    // with the longest matching context.
    if (family != "880" && registered) {
        if (evidence) *evidence = "gadgets.txt " + hex_addr(registered) + " sp = er14,pop er14";
        return registered;
    }
    if (!extended.empty()) {
        if (evidence) *evidence = "disas.txt " + hex_addr(extended.front()) +
                                  " 12-byte 880 pivot signature";
        return extended.front();
    }
    if (!candidates.empty()) {
        if (evidence) *evidence = "disas.txt " + hex_addr(candidates.front()) +
                                  " A1EA FE1E F28E signature";
        return candidates.front();
    }
    if (registered) {
        if (evidence) *evidence = "gadgets.txt " + hex_addr(registered) + " sp = er14,pop er14";
        return registered;
    }
    if (evidence) {
        *evidence = std::string("family default ") +
                    (family == "880" ? "275C0" : "20D60") + " (no model evidence found)";
    }
    return family == "880" ? 0x275C0u : 0x20D60u;
}

inline std::string derive_wrapper(const std::string& dir_path, const std::string& family,
                                  std::string* evidence) {
    for (const auto& line : lines_of((std::filesystem::path(dir_path) / "gadgets.txt").string())) {
        if (line.empty() || line[0] == '#') continue;
        size_t sp = line.find_first_of(" \t");
        if (sp == std::string::npos) continue;
        const std::string name = ascii_lower(line.substr(sp));
        const bool wanted = family == "880" ? name.find("bl memcpy,pop er4") != std::string::npos
                                             : name.find("bl memcpy,pop er0") != std::string::npos;
        if (!wanted) continue;
        const uint32_t addr = parse_hex(line.substr(0, sp));
        if (evidence) *evidence = "gadgets.txt " + hex_addr(addr) + " " + ascii_lower(line.substr(sp));
        return hex4(addr);
    }
    if (evidence) *evidence = family == "880" ? "family default 14DE8" : "family default 09451";
    return family == "880" ? "14DE8" : "09451";
}

inline uint32_t derive_org(const detail::JValue& config, const std::string& family) {
    const detail::JValue* sp = config.get("overflow_initial_sp");
    uint32_t base = sp ? sp->u32(family == "880" ? 0xE300u : 0xE9E0u)
                       : (family == "880" ? 0xE300u : 0xE9E0u);
    // 880btg RAC config reports 0xE300 but the verified payload home is 0xE330
    // (a 0x30-byte stack reserve).  Recorded as a family convention.
    return base + (family == "880" ? 0x30u : 0u);
}

// ------------------------------------------------------------ descriptor I/O
inline RopModel load_descriptor_from_dir_uncached(const std::string& dir_path) {
    RopModel m;
    const std::string dir = std::filesystem::path(dir_path).filename().string();
    m.dir = dir;
    m.id = dir;
    detail::JValue config;
    if (!detail::read_json((std::filesystem::path(dir_path) / "config.json").string(), config)) {
        m.error = "config.json missing or invalid";
        return m;
    }
    // Family: explicit override wins; otherwise the established ids/directories
    // decide, then a conservative name heuristic (everything else is a 580
    // sibling until a descriptor says otherwise).
    const std::string key = normal_key(dir);
    if (key == "580" || key == "580vnx" || key == "fx580vn" || key == "fx580vnx")
        { m.id = "580"; m.family = "580"; }
    else if (key == "880" || key == "880btg" || key == "880btg2" || key == "cwii")
        { m.id = "880"; m.family = "880"; }
    else if (key == "cy23d" || key == "cy23dcwapp")
        { m.id = "cy23d"; m.family = "580"; }
    else if (key.find("880") != std::string::npos || key.find("cwii") != std::string::npos)
        m.family = "880";
    else
        m.family = "580";

    // A committed launcher descriptor (e.g. fx92b/launcher.json) is first-class
    // evidence: it declares which canonical launcher was translated and where
    // the model's pivot lives.  Consume it without naming the model in C++.
    detail::JValue launcher;
    const bool has_launcher_json =
        detail::read_json((std::filesystem::path(dir_path) / "launcher.json").string(), launcher);
    if (has_launcher_json) {
        if (const auto* v = launcher.get("derived_from")) {
            if (ascii_lower(v->text()).find("880") != std::string::npos) m.family = "880";
        }
        if (const auto* trig = launcher.get("trigger"))
            if (const auto* v = trig->get("bytes"))
                if (ascii_lower(v->text()).find("fd 26") != std::string::npos) m.family = "880";
    }

    apply_family_template(m);
    m.org = derive_org(config, m.family);
    m.memcpy_wrapper = derive_wrapper(dir_path, m.family, &m.memcpy_evidence);
    const uint32_t pivot = analyze_pivot_gadget(dir_path, m.family, &m.pivot_evidence);
    m.pivot_addr = pivot;
    m.pivot_call = hex6(0x300000u | (pivot & 0x0FFFFFu));

    if (has_launcher_json) {
        if (const auto* v = launcher.get("launcher_base")) m.launcher_base = v->u32(m.launcher_base);
        if (const auto* trig = launcher.get("trigger")) {
            if (const auto* v = trig->get("bytes")) {
                const auto bytes = parse_hex_bytes(v->text());
                if (!bytes.empty()) { m.trigger = bytes; m.trigger_rsc = hex_bytes_rsc(bytes); }
            }
        }
        if (const auto* pv = launcher.get("pivot")) {
            if (const auto* v = pv->get("target")) {
                const uint32_t a = parse_hex(v->text());
                if (a) {
                    m.pivot_addr = a;
                    m.pivot_call = hex6(0x300000u | (a & 0x0FFFFFu));
                    m.pivot_evidence = "launcher.json pivot.target " + hex_addr(a) +
                                       " (translated from 880 275C0)";
                }
            }
        } else if (const auto* v = launcher.get("launcher_bytes")) {
            const auto bytes = parse_hex_bytes(v->text());
            if (bytes.size() >= 6) {
                m.trigger.assign(bytes.begin(), bytes.begin() + 2);
                m.trigger_rsc = hex_bytes_rsc(m.trigger);
                // The last four bytes are the chain word lo,hi,segment,variant.
                const size_t n = bytes.size();
                const uint32_t a = (uint32_t)bytes[n - 4] | ((uint32_t)bytes[n - 3] << 8) |
                                   (((uint32_t)bytes[n - 2] & 0x0Fu) << 16);
                if (a) {
                    m.pivot_addr = a;
                    m.pivot_call = hex6(0x300000u | (a & 0x0FFFFFu));
                    m.pivot_evidence = "launcher.json launcher_bytes chain word";
                }
            }
        }
    }

    // Per-model override.  It is intentionally small: only the fields the
    // compiler actually consumes.  Every value is evidence-backed by the model
    // maintainer; the compiler never guesses a gadget address.
    detail::JValue over;
    if (detail::read_json((std::filesystem::path(dir_path) / "rop_model.json").string(), over)) {
        if (const auto* v = over.get("id")) m.id = v->text(m.id);
        if (const auto* v = over.get("family")) {
            const std::string f = ascii_lower(v->text(m.family));
            if (f == "580" || f == "880") { m.family = f; apply_family_template(m); }
        }
        if (const auto* v = over.get("db_family")) {
            const std::string f = ascii_lower(v->text(m.db_family));
            if (f == "580" || f == "880") m.db_family = f;
        }
        if (const auto* v = over.get("org")) m.org = v->u32(m.org);
        if (const auto* v = over.get("launcher_base")) m.launcher_base = v->u32(m.launcher_base);
        if (const auto* v = over.get("exec_main")) m.exec_main = v->u32(m.exec_main);
        if (const auto* v = over.get("exec_at_main")) m.exec_at_main = v->b;
        if (const auto* v = over.get("memcpy_wrapper")) {
            m.memcpy_wrapper = ascii_lower(v->text(m.memcpy_wrapper));
            m.memcpy_evidence = "rop_model.json override";
        }
        if (const auto* v = over.get("pivot_gadget")) {
            const uint32_t a = parse_hex(v->text());
            if (a) {
                m.pivot_addr = a;
                m.pivot_call = hex6(0x300000u | (a & 0x0FFFFFu));
                m.pivot_evidence = "rop_model.json override";
            }
        }
        if (const auto* v = over.get("pivot_call")) {
            const uint32_t a = parse_hex(v->text());
            if (a) m.pivot_call = hex6(a);
        }
        if (const auto* l = over.get("launcher")) {
            if (const auto* v = l->get("shape")) {
                const std::string f = ascii_lower(v->text(m.family));
                if (f == "580" || f == "880") {
                    // Switching shape also switches the family: trigger, copy
                    // roles and pivot expression all follow the family.
                    m.family = f;
                    apply_family_template(m);
                }
            }
            auto string_field = [&](const char* name, std::string& dst) {
                if (const auto* v = l->get(name)) dst = v->text(dst);
            };
            auto lines_field = [&](const char* name, std::vector<std::string>& dst) {
                const auto* v = l->get(name);
                if (!v || v->t != detail::JValue::T::Arr) return;
                dst.clear();
                for (const auto& item : v->arr) dst.push_back(item.text());
            };
            string_field("trigger", m.trigger_rsc);
            lines_field("setup", m.setup_rsc);
            lines_field("copy", m.copy_rsc);
            lines_field("pivot", m.pivot_rsc);
            lines_field("simple", m.simple_rsc);
            if (const auto* v = l->get("trigger_bytes")) {
                if (v->t == detail::JValue::T::Arr) {
                    m.trigger.clear();
                    for (const auto& b : v->arr) m.trigger.push_back((uint8_t)b.u32(0));
                }
            }
        }
        if (const auto* a = over.get("gadget_aliases")) {
            if (a->t == detail::JValue::T::Obj)
                for (const auto& kv : a->obj) m.aliases[kv.first] = kv.second.text();
        }
    }

    // Preserve the historic built-in values exactly (the goldens pin these).
    if (m.id == "580") {
        m.org = 0xE9E0;
        m.launcher_base = 0xD180;
        m.memcpy_wrapper = "09451";
        m.pivot_addr = 0x20D60;
        m.pivot_call = "320D60";
        m.pivot_evidence = "580vnx/gadgets.txt 20D60 sp = er14,pop er14 (community launcher)";
    } else if (m.id == "880") {
        m.org = 0xE330;
        m.launcher_base = 0x9268;
        m.memcpy_wrapper = "09451";
        m.pivot_addr = 0x275C0;
        m.pivot_call = "3275C0";
        m.pivot_evidence = "880btg/disas.txt 275C0 mov sp,er14; pop er14; pop pc";
    } else if (m.id == "cy23d") {
        // CY-23D: README.md / label_map.md record these exact addresses.
        m.org = 0xE9D4;
        m.launcher_base = 0xD180;
        m.memcpy_wrapper = "0A558";
        m.pivot_addr = 0x0BA4E;
        m.pivot_call = "320A4E";
        m.pivot_evidence = "cy23d/gadgets.txt 0BA4E sp = er14,pop er14 (label_map.md)";
    }
    m.valid = true;
    m.source = "descriptor:" + dir;
    return m;
}

// Descriptor analysis reads the model's whole disassembly sweep; cache it by
// directory so repeated #for compilations and tests do not rescan tens of MB.
inline RopModel load_descriptor_from_dir(const std::string& dir_path) {
    static std::map<std::string, RopModel> cache;
    const auto it = cache.find(dir_path);
    if (it != cache.end()) return it->second;
    RopModel m = load_descriptor_from_dir_uncached(dir_path);
    cache[dir_path] = m;
    return m;
}

inline RopModel builtin_descriptor(const std::string& id, const std::string& dir,
                                   const std::string& family) {
    RopModel m;
    m.id = id;
    m.dir = dir;
    m.family = family;
    apply_family_template(m);
    m.valid = true;
    m.source = "builtin:" + id;
    // Enrich with on-disk evidence when the RAC tree is available.  An override
    // file is honoured as well, so a new model never needs a C++ change.
    const std::string path = model_dir_path(dir);
    if (!path.empty()) {
        RopModel disk = load_descriptor_from_dir(path);
        if (disk.valid) {
            const std::string id_before = m.id;
            m = disk;
            m.id = id_before;  // keep the canonical compiler id
        }
    }
    return m;
}

inline const std::map<std::string, RopModel>& registry_map() {
    static const std::map<std::string, RopModel> table = [] {
        std::map<std::string, RopModel> t;
        const auto add = [&](const std::string& id, const std::string& dir,
                             const std::string& family) {
            RopModel m = builtin_descriptor(id, dir, family);
            m.id = id;
            m.dir = dir;
            t[normal_key(id)] = m;
            t[normal_key(dir)] = m;
        };
        add("580", "580vnx", "580");
        add("880", "880btg", "880");
        add("cy23d", "cy23d", "580");
        for (const auto& dir : discover_dir_names()) {
            const std::string path = model_dir_path(dir);
            RopModel m = load_descriptor_from_dir(path);
            if (!m.valid) continue;
            if (t.count(normal_key(m.id))) continue;  // built-in wins on aliases
            t[normal_key(m.id)] = m;
            // normal_key() ignores '_' and '-', so "991cnxvf" also resolves.
            if (normal_key(dir) != normal_key(m.id)) t[normal_key(dir)] = m;
        }
        return t;
    }();
    return table;  // callers store references; map values are immutable
}

// Need a stable empty object for unresolved names.
inline const RopModel& empty_model() {
    static const RopModel m;
    return m;
}

inline const RopModel& resolve_model(const std::string& name) {
    if (name.empty()) return empty_model();
    const std::map<std::string, RopModel>& t = registry_map();
    auto it = t.find(normal_key(name));
    if (it != t.end()) return it->second;
    // A few human spellings that the old compiler accepted.
    static const std::map<std::string, std::string> aliases = {
        {"cw", "580"}, {"fx580vn", "580"}, {"fx580vnx", "580"},
        {"cwii", "880"}, {"880btg2", "880"}, {"cy23dcwapp", "cy23d"},
    };
    auto a = aliases.find(normal_key(name));
    if (a != aliases.end()) return resolve_model(a->second);
    return empty_model();
}

inline std::string canonical_id(const std::string& name) {
    return resolve_model(name).id;
}

inline std::string model_dir(const std::string& name) {
    const RopModel& m = resolve_model(name);
    return m.valid ? m.dir : std::string();
}

inline std::vector<std::string> discover_model_ids() {
    std::vector<std::string> out;
    for (const auto& dir : discover_dir_names()) {
        RopModel m = load_descriptor_from_dir(model_dir_path(dir));
        if (m.valid) out.push_back(m.id);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

}  // namespace rop_model
}  // namespace wiz
