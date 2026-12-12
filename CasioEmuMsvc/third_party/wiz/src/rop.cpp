// rop.cpp - CWiz-syntax front-end for the ROP (gadget chain) backend.
//
// The language is CWiz's C-like syntax with several extra directives:
//
//   #rop                 selects the ROP backend
//   #for <model>         picks the RAC model (gadget DB, #org, launcher, wrapper)
//   #org E9E0            payload base address (the `opn` of hdcompiler)
//   #launcher common     the "launcher chung": copies the payload to its
//                        execution address and jumps into it
//   #launcher simple     the 10-byte pop er14 / sp = er14 stub
//   #launcher <address>  the simple stub placed at an explicit address
//
// `#launcher common` accepts three optional values:
//
//   #launcher common <length> <backup> <main>
//
// length is short | medium | long (FE01/FE02/FE03), backup is where the
// payload is injected (defaults to #org) and main is the address it is copied
// to before it runs (580 defaults to D730).
//
// and fixed-address globals:
//
//   int counter at [EB40] = 0;
//
// The emitter is a C++ port of CasioC's casio-asm (v0): a call is a chain word
// built from the gadget address (segment in byte 3, call variant in byte 4),
// `print("s", x, y)` builds an xr0 argument block, and strings are appended to
// a pool whose addresses are patched in.
//
// RAC-compatible ROP startup is inserted when the source does not provide it:
// setlr; setsfr.  This is the exact hdcompiler preamble required before
// BL-based display routines on the 580.

#include "rop.hpp"
#include "asm.hpp"
#include "build.hpp"
#include "directives.hpp"
#include "rop_data.hpp"
#include "vn_f4.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

#ifndef _WIN32
#include <sys/wait.h>
#endif

#include "targets.hpp"

namespace wiz {

// ---- ROP model helpers ----------------------------------------------------
namespace {
// All model-specific values now come from the descriptor registry in
// rop_model.hpp: the registry is built from tools/rac-compiler/*/config.json
// plus each model's gadgets/labels/disassembly evidence and an optional
// rop_model.json override.  The wrappers below keep the call sites readable;
// 580/880/cy23d resolve to exactly their historical values.
inline const rop_model::RopModel& rop_desc(const std::string& m) {
    return rop_model::resolve_model(m);
}
inline bool rop_is_880(const std::string& m) { return rop_desc(m).family == "880"; }
inline std::string rac_model_dir(const std::string& m) {
    const auto& d = rop_desc(m);
    return d.valid ? d.dir : "580vnx";
}
inline uint32_t rop_default_org(const std::string& m) { return rop_desc(m).org; }
inline uint32_t rop_default_launcher_base(const std::string& m) {
    return rop_desc(m).launcher_base;
}
inline std::string rac_memcpy_wrapper(const std::string& m) {
    return rop_desc(m).memcpy_wrapper;
}

// Canonical model id used in RopResult/RAC output.  Unknown names keep the
// historical "580" fallback (and select the family's RAM map below).
std::string rop_canonical_model(const std::string& model) {
    const auto& d = rop_model::resolve_model(model);
    if (d.valid) return d.id;
    std::string canon;
    if (canonical_target_name(model, canon) &&
        (canon == "580" || canon == "880" || canon == "cy23d"))
        return canon;
    return "580";
}

// `select_sections()` only knows the fixed Target list.  A newly discovered
// model's `#for <model>` header is therefore rewritten to the family's target
// ("cw"/"cwii") before section selection.  Section headers are dropped from
// the selected output, so this never changes the ROP source the emitter sees;
// the model id itself still comes from the `#for`/CLI model argument.
std::string normalize_section_headers(const std::string& source) {
    std::istringstream in(source);
    std::ostringstream out;
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        std::string t = strip(line);
        if (t.rfind("#for", 0) == 0 && t.size() > 5 &&
            (t[4] == ' ' || t[4] == '\t')) {
            std::istringstream ls(t.substr(5));
            std::string name;
            if (ls >> name) {
                const auto& d = rop_model::resolve_model(name);
                if (d.valid && !d.id.empty()) {
                    std::string canon;
                    if (!canonical_target_name(name, canon) ||
                        (canon != "580" && canon != "880" && canon != "cy23d")) {
                        const std::string family_target = d.family == "880" ? "cwii" : "cw";
                        size_t rest = line.find(name);
                        if (rest != std::string::npos)
                            line.replace(rest, name.size(), family_target);
                    }
                }
            }
        }
        if (!first) out << "\n";
        first = false;
        out << line;
    }
    return out.str();
}

// Newly discovered models have no entry in the compiler's Target table; use
// the family target ("cwii" for 880, "cw" for 580) for section selection and
// placement checks.  An explicit --target is always honoured as before.
const Target& rop_target_for(const std::string& model, const std::string& explicit_target) {
    if (!explicit_target.empty()) return get_target(explicit_target);
    try {
        return get_target(model);
    } catch (const std::exception&) {
        return get_target(rop_is_880(model) ? "cwii" : "cw");
    }
}
} // namespace

// ---- C-RAM-37 placement guards (read the C1 13-entry Target map) ----------
namespace {
static bool placement_fail(std::string* why, const char* text) {
    if (why) *why = text;
    return false;
}
// Inclusive overlap of [addr, addr+len) with [lo, hi]; 64-bit end avoids a
// 0xFFFF wrap.  len == 0 denotes a single point address.
static bool placement_hits(uint32_t addr, size_t len, uint32_t lo, uint32_t hi) {
    const uint64_t end = (uint64_t)addr + (len ? (uint64_t)len - 1ull : 0ull);
    return (uint64_t)addr <= (uint64_t)hi && end >= (uint64_t)lo;
}
} // namespace

bool rop_placement_ok(uint32_t addr, size_t len, const Target& tg, std::string* why) {
    // Only cwapp has the authoritative exclusion map.  Model-derived targets
    // (580/880) keep their historical addresses and verified payload bytes.
    if (tg.name != "cwapp") return true;
    if ((uint64_t)addr + (uint64_t)len > 0x10000ull)
        return placement_fail(why, "span wraps past 0xFFFF");
    for (const auto& r : tg.reserved_ram) {  // 8 ranges + 3 singles + 2 guide gaps
        if (placement_hits(addr, len, (uint32_t)r.first, (uint32_t)r.second)) {
            const std::string reason = fmt("reserved RAM %04X-%04X", r.first, r.second);
            return placement_fail(why, reason.c_str());
        }
    }
    if (placement_hits(addr, len, 0xD16Cu, 0xDBCFu))
        return placement_fail(why, "cwapp stack D16C-DBCF");
    if (placement_hits(addr, len, 0xE820u, 0xEDE0u))
        return placement_fail(why, "cwapp globals/heap E820-EDE0");
    return true;
}

bool rop_launcher_ok(uint32_t addr, size_t len, const Target& tg, std::string* why) {
    if (tg.name != "cwapp") return true;
    if ((uint64_t)addr + (uint64_t)len > 0x10000ull)
        return placement_fail(why, "span wraps past 0xFFFF");
    // D180-D247 is the calculator's program input area.  Waive exactly that
    // one reserved entry (and the stack overlap) only for a launcher that fits
    // wholly inside the input window.
    const uint64_t span = len ? (uint64_t)len : 1ull;
    const bool input_waiver =
        addr >= 0xD180u && (uint64_t)addr + span - 1ull <= 0xD247u;
    for (const auto& r : tg.reserved_ram)
        if (placement_hits(addr, len, (uint32_t)r.first, (uint32_t)r.second)) {
            if (input_waiver && r.first == 0xD180 && r.second == 0xD247) continue;
            const std::string reason = fmt("reserved RAM %04X-%04X", r.first, r.second);
            return placement_fail(why, reason.c_str());
        }
    if (!input_waiver && placement_hits(addr, len, 0xD16Cu, 0xDBCFu))
        return placement_fail(why, "cwapp stack D16C-DBCF (outside D180-D247 input)");
    if (placement_hits(addr, len, 0xE820u, 0xEDE0u))
        return placement_fail(why, "cwapp globals/heap E820-EDE0");
    return true;
}

namespace {

// ---------------------------------------------------------------- charset
struct CharMap {
    std::unordered_map<unsigned, std::vector<uint8_t>> map;
    CharMap() {
        // ASCII and the calculator's extra symbols.  Vietnamese letters are
        // merged from VN_F4_TABLE (vn_f4.hpp) below, the same source used by
        // the CWiz/Wiz front ends, so this table is not duplicated here.
        static const char* chars =
            "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz~@_&-+()/*"
            "':!?|√÷×^°{}[]%.,";
        static const char* hexes[] = {
            "30", "31", "32", "33", "34", "35", "36", "37", "38", "39",
            "41", "42", "43", "44", "45", "46", "47", "48", "49", "4A",
            "4B", "4C", "4D", "4E", "4F", "50", "51", "52", "53", "54",
            "55", "56", "57", "58", "59", "5A", "61", "62", "63", "64",
            "65", "66", "67", "68", "69", "6A", "6B", "6C", "6D", "6E",
            "6F", "70", "71", "72", "73", "74", "75", "76", "77", "78",
            "79", "7A", "20", "40", "5F", "1A", "2D", "2B", "28", "29",
            "2F", "2A", "27", "3A", "21", "3F", "7C", "98", "26", "24",
            "5E", "85", "7B", "7D", "5B", "5D", "25", "2E", "2C",
        };
        // decode UTF-8 so the symbols above work as codepoints
        std::vector<unsigned> cps;
        for (const unsigned char* p = (const unsigned char*)chars; *p;) {
            unsigned c = *p++;
            if (c < 0x80) { cps.push_back(c); continue; }
            int n = (c >> 5) == 0x6 ? 1 : (c >> 4) == 0xE ? 2 : 3;
            c &= (0x3F >> n);
            while (n--) c = (c << 6) | (*p++ & 0x3F);
            cps.push_back(c);
        }
        for (size_t i = 0; i < cps.size(); i++) {
            unsigned cp = cps[i];
            const char* h = hexes[i];
            std::vector<uint8_t> b;
            for (size_t k = 0; h[k]; k += 2)
                b.push_back((uint8_t)std::strtoul(std::string(h + k, 2).c_str(), nullptr, 16));
            map[cp] = std::move(b);
        }
        // Vietnamese: the firmware F4 key encoding is 0xF4 followed by a
        // column byte.  rop.cpp, cwiz.cpp and wiz.cpp all use this table.
        for (const auto& e : VN_F4_TABLE) map[e.cp] = {0xF4, e.code};
        map[' '] = {0x20};
        map['~'] = {0x20};
    }
    bool encode(const std::string& s, std::vector<uint8_t>& out, std::string& err) const {
        for (size_t i = 0; i < s.size();) {
            unsigned char c = (unsigned char)s[i];
            unsigned cp = c;
            if (c >= 0x80) {
                int n = (c >> 5) == 0x6 ? 1 : (c >> 4) == 0xE ? 2 : 3;
                cp = c & (0x3F >> n);
                for (int k = 0; k < n && i + 1 < s.size(); k++) cp = (cp << 6) | ((unsigned char)s[++i] & 0x3F);
            }
            auto it = map.find(cp);
            if (it == map.end()) {
                err = "character not in the calculator charset";
                return false;
            }
            out.insert(out.end(), it->second.begin(), it->second.end());
            i++;
        }
        return true;
    }
};
const CharMap& charmap() { static CharMap m; return m; }

// ---------------------------------------------------------------- token
enum class Tk { End, Ident, Number, Addr, Str, Sym };
struct Tok {
    Tk k = Tk::End;
    std::string s;   // ident text or symbol
    uint32_t n = 0;  // number / address
};
[[noreturn]] void fail(const std::string& m) { throw std::runtime_error(m); }

bool is_sym_char(char c) {
    static const std::string s = "+-*/%=<>!&|^~(){}[];,:";
    return s.find(c) != std::string::npos;
}

std::vector<Tok> lex(const std::string& src) {
    std::vector<Tok> out;
    size_t i = 0;
    auto push = [&](Tk k, std::string s, uint32_t n = 0) { Tok t; t.k = k; t.s = std::move(s); t.n = n; out.push_back(t); };
    while (i < src.size()) {
        char c = src[i];
        if (c == '\n') { i++; continue; }
        if (std::isspace((unsigned char)c)) { i++; continue; }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') { while (i < src.size() && src[i] != '\n') i++; continue; }
        if (c == '#') { while (i < src.size() && src[i] != '\n') i++; continue; }
        if (c == '[') {  // [ADDR]
            size_t j = i + 1;
            std::string h;
            while (j < src.size() && src[j] != ']') h += src[j++];
            if (j >= src.size()) fail("unterminated address literal");
            std::string hex;
            for (char ch : h)
                if (std::isxdigit((unsigned char)ch)) hex += ch;
            bool address = !hex.empty();
            for (char ch : h)
                if (!std::isxdigit((unsigned char)ch) && !std::isspace((unsigned char)ch)) address = false;
            std::string compact = h;
            if (compact == "ea" || compact.rfind("er", 0) == 0 ||
                compact.rfind("xr", 0) == 0 || compact.rfind("qr", 0) == 0)
                address = false;
            if (address) {
                push(Tk::Addr, hex, (uint32_t)std::strtoul(hex.c_str(), nullptr, 16));
                i = j + 1;
                continue;
            }
            push(Tk::Sym, "[");
            i++;
            continue;
        }
        if (c == '"') {
            std::string s;
            i++;
            while (i < src.size() && src[i] != '"') {
                if (src[i] == '\\' && i + 1 < src.size()) {
                    char e = src[++i];
                    s += (e == 'n') ? '\n' : (e == 't') ? '\t' : e;
                } else s += src[i];
                i++;
            }
            if (i >= src.size()) fail("unterminated string");
            i++;
            push(Tk::Str, s);
            continue;
        }
        if (std::isdigit((unsigned char)c)) {
            size_t j = i;
            std::string num;
            if (c == '0' && i + 1 < src.size() && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                j = i + 2; std::string h;
                while (j < src.size() && std::isxdigit((unsigned char)src[j])) h += src[j++];
                push(Tk::Number, "0x" + h, (uint32_t)std::strtoul(h.c_str(), nullptr, 16));
                i = j;
                continue;
            }
            size_t bare = i;
            while (bare < src.size() && std::isalnum((unsigned char)src[bare])) ++bare;
            const std::string bare_text = src.substr(i, bare - i);
            if (bare_text.find_first_of("abcdefABCDEF") != std::string::npos) {
                push(Tk::Number, bare_text,
                     (uint32_t)std::strtoul(bare_text.c_str(), nullptr, 16));
                i = bare;
                continue;
            }
            while (j < src.size() && std::isdigit((unsigned char)src[j])) num += src[j++];
            push(Tk::Number, num, (uint32_t)std::strtoul(num.c_str(), nullptr, 10));
            i = j;
            continue;
        }
        if (std::isalpha((unsigned char)c) || c == '_') {
            size_t j = i;
            // RAC names may contain a dot (`dist.main`, firmware aliases).
            // Keep them as one token so CWiz inline ROP statements can use
            // the same qualified symbols without quoting the instruction.
            while (j < src.size() && (std::isalnum((unsigned char)src[j]) ||
                                      src[j] == '_' || src[j] == '.')) j++;
            push(Tk::Ident, src.substr(i, j - i));
            i = j;
            continue;
        }
        if (is_sym_char(c)) {
            std::string two = src.substr(i, 2);
            if (two == "==" || two == "!=" || two == "<=" || two == ">=" || two == "&&" || two == "||" ||
                two == "+=" || two == "-=" || two == "++" || two == "--" || two == "<<" || two == ">>") {
                push(Tk::Sym, two);
                i += 2;
                continue;
            }
            push(Tk::Sym, std::string(1, c));
            i++;
            continue;
        }
        fail(std::string("unexpected character '") + c + "'");
    }
    push(Tk::End, "");
    return out;
}

static std::string normalize_rop_text(std::string s) {
    const std::string punct = ",[]=+|&<>";
    for (size_t i = 0; i < s.size();) {
        if (std::isspace((unsigned char)s[i]) && i > 0 && i + 1 < s.size() &&
            (punct.find(s[i - 1]) != std::string::npos ||
             punct.find(s[i + 1]) != std::string::npos)) {
            s.erase(i, 1);
        } else ++i;
    }
    return s;
}

// ---------------------------------------------------------------- AST
struct Expr;
using ExprP = std::shared_ptr<Expr>;
struct Expr {
    enum Kind { Num, Addr, Var, Str, Bin, Call, Unary } k = Num;
    uint32_t n = 0;
    std::string s;
    ExprP a, b;
    std::vector<ExprP> args;
};
struct Stmt;
using StmtP = std::shared_ptr<Stmt>;
struct Stmt {
    enum Kind { Assign, Call, EmitExpr, If, While, For, Goto, Label, Asm, Raw, Return } k = Assign;
    bool key_assign = false;
    std::string lhs;
    ExprP rhs;
    std::vector<StmtP> then_b, else_b, body;
    StmtP init, step;
    ExprP cond;
    std::string name;
    std::vector<ExprP> args;
    std::vector<std::string> asm_lines;
    std::string raw;
};
struct Global {
    std::string ty, name;
    bool has_addr = false;
    uint32_t addr = 0;
    bool has_init = false;
    uint32_t init = 0;
};
struct Func {
    std::string name;
    std::vector<StmtP> body;
};
struct Program {
    std::string model;
    uint32_t org = 0xE9E0;
    bool has_org = false;
    std::vector<Global> globals;
    std::vector<Func> funcs;
};

class Parser {
public:
    explicit Parser(std::vector<Tok> toks) : t_(std::move(toks)) {}
    Program parse() {
        Program p;
        while (peek().k != Tk::End) {
            if (is_ident("model")) {
                next();
                p.model = next_ident_or_num();
                eat_sym(";");
                continue;
            }
            if (is_ident("opn")) {
                next();
                if (peek().k != Tk::Addr) fail("opn needs [ADDR]");
                p.org = next().n;
                p.has_org = true;
                eat_sym(";");
                continue;
            }
            if (is_ident("csc")) { next(); p.funcs.push_back(func("")); continue; }
            if (peek().k == Tk::Ident && at(1).k == Tk::Ident && at(2).s == "(") {
                std::string ty = next().s;
                p.funcs.push_back(func(ty));
                continue;
            }
            if (peek().k == Tk::Ident && at(1).s == "(") {
                p.funcs.push_back(func(""));
                continue;
            }
            p.globals.push_back(global());
        }
        return p;
    }
private:
    std::vector<Tok> t_;
    size_t p_ = 0;
    const Tok& peek() const { return t_[p_]; }
    const Tok& at(size_t i) const { return p_ + i < t_.size() ? t_[p_ + i] : t_.back(); }
    Tok next() { Tok x = t_[p_]; if (p_ + 1 < t_.size()) p_++; return x; }
    bool is_ident(const char* s) const { return peek().k == Tk::Ident && peek().s == s; }
    bool eat_sym(const char* s) { if (peek().k == Tk::Sym && peek().s == s) { next(); return true; } return false; }
    void expect_sym(const char* s) { if (!eat_sym(s)) fail(std::string("expected '") + s + "'"); }
    std::string next_ident_or_num() {
        Tok x = next();
        if (x.k == Tk::Ident) return x.s;
        if (x.k == Tk::Number) return std::to_string(x.n);
        fail("expected identifier");
    }
    Global global() {
        Global g;
        if (is_ident("let") || is_ident("var")) next();
        if (peek().k == Tk::Ident && at(1).k == Tk::Ident) g.ty = next().s;
        if (peek().k != Tk::Ident) fail("expected variable name");
        g.name = next().s;
        if (is_ident("at")) {
            next();
            if (peek().k != Tk::Addr) fail("at needs [ADDR]");
            g.addr = next().n;
            g.has_addr = true;
        }
        if (eat_sym("=")) {
            Tok v = next();
            if (v.k == Tk::Number || v.k == Tk::Addr) { g.init = v.n; g.has_init = true; }
            else fail("ROP global initializers must be numeric constants");
        }
        eat_sym(";");
        return g;
    }
    Func func(std::string ty) {
        (void)ty;
        Func f;
        if (peek().k != Tk::Ident) fail("expected function name");
        f.name = next().s;
        expect_sym("(");
        while (peek().k != Tk::Sym || peek().s != ")") {
            if (peek().k == Tk::Ident && at(1).k == Tk::Ident) next();
            if (peek().k == Tk::Ident) next(); else fail("bad parameter");
            if (!eat_sym(",")) break;
        }
        expect_sym(")");
        expect_sym("{");
        f.body = block();
        expect_sym("}");
        return f;
    }
    std::vector<StmtP> block() {
        std::vector<StmtP> v;
        while (!(peek().k == Tk::Sym && peek().s == "}") && peek().k != Tk::End)
            v.push_back(stmt());
        return v;
    }
    StmtP stmt() {
        if (peek().k == Tk::Ident && at(1).s == ":") {
            auto s = std::make_shared<Stmt>(); s->k = Stmt::Label; s->name = next().s; next(); return s;
        }
        if (is_ident("if")) {
            next(); expect_sym("(");
            auto s = std::make_shared<Stmt>(); s->k = Stmt::If; s->cond = expr();
            expect_sym(")"); expect_sym("{"); s->then_b = block(); expect_sym("}");
            if (is_ident("else")) {
                next();
                if (is_ident("if")) { s->else_b.push_back(stmt()); }
                else { expect_sym("{"); s->else_b = block(); expect_sym("}"); }
            }
            return s;
        }
        if (is_ident("while")) {
            next(); expect_sym("(");
            auto s = std::make_shared<Stmt>(); s->k = Stmt::While; s->cond = expr();
            expect_sym(")"); expect_sym("{"); s->body = block(); expect_sym("}");
            return s;
        }
        if (is_ident("for")) {
            next(); expect_sym("(");
            auto s = std::make_shared<Stmt>(); s->k = Stmt::For;
            if (!(peek().k == Tk::Sym && peek().s == ";")) s->init = stmt_no_semi();
            expect_sym(";");
            if (!(peek().k == Tk::Sym && peek().s == ";")) s->cond = expr();
            expect_sym(";");
            if (!(peek().k == Tk::Sym && peek().s == ")")) s->step = stmt_no_semi();
            expect_sym(")"); expect_sym("{"); s->body = block(); expect_sym("}");
            return s;
        }
        if (is_ident("asm")) {
            next(); expect_sym("{");
            auto s = std::make_shared<Stmt>(); s->k = Stmt::Asm;
            while (!(peek().k == Tk::Sym && peek().s == "}") && peek().k != Tk::End) {
                if (peek().k == Tk::Str) { s->asm_lines.push_back(next().s); continue; }
                std::string cur;
                while (!(peek().k == Tk::Sym && peek().s == ";") && !(peek().k == Tk::Sym && peek().s == "}") && peek().k != Tk::End) {
                    Tok x = next();
                    if (x.k == Tk::Addr) cur += "[0x" + to_hex(x.n) + "]";
                    else cur += (cur.empty() ? "" : " ") + x.s;
                }
                if (!cur.empty()) s->asm_lines.push_back(cur);
                eat_sym(";");
            }
            expect_sym("}");
            return s;
        }
        if (is_ident("goto")) {
            next();
            auto s = std::make_shared<Stmt>(); s->k = Stmt::Goto; s->name = next_ident_or_num(); eat_sym(";"); return s;
        }
        if (is_ident("return")) {
            next();
            auto s = std::make_shared<Stmt>(); s->k = Stmt::Return;
            if (!(peek().k == Tk::Sym && peek().s == ";")) s->rhs = expr();
            eat_sym(";"); return s;
        }
        auto s = stmt_no_semi();
        eat_sym(";");
        return s;
    }
    StmtP stmt_no_semi() {
        auto s = std::make_shared<Stmt>();
        // Direct ROP operations are valid CWiz statements in a #rop
        // function. They are deliberately not an asm/escape block: the
        // source remains ordinary statement syntax and the backend receives
        // one operation at a time.
        if (is_ident("lbl")) {
            next();
            s->k = Stmt::Label;
            s->name = next_ident_or_num();
            return s;
        }
        // Firmware register/memory expressions use RAC-shaped operands such
        // as `[er0]` and comma-separated register tuples. Keep those as one
        // direct operation instead of forcing them through the C expression
        // grammar; they are still ordinary statements in the #rop function.
        if (peek().k == Tk::Ident && at(1).s == "=" &&
            ((peek().s.size() >= 2 &&
              ((peek().s[0] == 'r' || peek().s[0] == 'e' || peek().s[0] == 'q' ||
                peek().s[0] == 'x') && std::isdigit((unsigned char)peek().s[1])) ||
               (peek().s.size() >= 3 &&
                (peek().s[0] == 'e' || peek().s[0] == 'x' || peek().s[0] == 'q') &&
                peek().s[1] == 'r' && std::isdigit((unsigned char)peek().s[2]))) ||
             peek().s == "ea" || peek().s == "sp")) {
            s->k = Stmt::Raw;
            while (!(peek().k == Tk::Sym && peek().s == ";") &&
                   !(peek().k == Tk::Sym && peek().s == "}") && peek().k != Tk::End) {
                Tok x = next();
                s->raw += (s->raw.empty() ? "" : " ") + x.s;
            }
            return s;
        }
        if (peek().k == Tk::Sym && peek().s == "[") {
            s->k = Stmt::Raw;
            while (!(peek().k == Tk::Sym && peek().s == ";") &&
                   !(peek().k == Tk::Sym && peek().s == "}") && peek().k != Tk::End) {
                Tok x = next();
                s->raw += (s->raw.empty() ? "" : " ") + x.s;
            }
            return s;
        }
        {
            size_t q = p_;
            bool low_level_tuple = false;
            while (q < t_.size() && !(t_[q].k == Tk::Sym && t_[q].s == ";") &&
                   !(t_[q].k == Tk::Sym && t_[q].s == "}")) {
                bool direct_head = peek().s == "pop" || peek().s == "push" ||
                    peek().s == "sp" || peek().s == "ea" ||
                    (peek().s.size() >= 2 &&
                     ((peek().s[0] == 'r' || peek().s[0] == 'e' ||
                       peek().s[0] == 'q' || peek().s[0] == 'x') &&
                      (std::isdigit((unsigned char)peek().s[1]) || peek().s[1] == 'r')));
                if (direct_head && (t_[q].s == "=" || t_[q].s == "+=" ||
                    t_[q].s == "-=" || t_[q].s == "|=" || t_[q].s == ",")) {
                    low_level_tuple = true; break;
                }
                ++q;
            }
            if (low_level_tuple && peek().k == Tk::Ident &&
                peek().s != "if" && peek().s != "while" && peek().s != "for") {
                s->k = Stmt::Raw;
                while (!(peek().k == Tk::Sym && peek().s == ";") &&
                       !(peek().k == Tk::Sym && peek().s == "}") && peek().k != Tk::End) {
                    Tok x = next();
                    s->raw += (s->raw.empty() ? "" : " ") + x.s;
                }
                return s;
            }
        }
        if (peek().k == Tk::Ident && (at(1).s == "=" || at(1).s == "+=" || at(1).s == "-=")) {
            s->k = Stmt::Assign;
            s->lhs = next().s;
            std::string op = next().s;
            s->rhs = expr();
            if (s->rhs && s->rhs->k == Expr::Call) {
                const std::string fn = s->rhs->s;
                if (fn == "getkey" || fn == "get_key" || fn == "getkeycode" ||
                    fn == "get_keycode" || fn == "getscancode" ||
                    fn == "getscankey" || fn == "getscancode_nodelay") {
                    s->key_assign = true;
                    s->name = s->rhs->s;
                    s->args = s->rhs->args;
                    s->rhs = nullptr;
                }
            }
            if (op == "+=" || op == "-=") {
                auto v = std::make_shared<Expr>(); v->k = Expr::Var; v->s = s->lhs;
                auto b = std::make_shared<Expr>(); b->k = Expr::Bin; b->s = op == "+=" ? "+" : "-";
                b->a = v; b->b = s->rhs; s->rhs = b;
            }
            return s;
        }
        if (peek().k == Tk::Ident && (at(1).s == "++" || at(1).s == "--")) {
            s->k = Stmt::Assign; s->lhs = next().s; std::string op = next().s;
            auto v = std::make_shared<Expr>(); v->k = Expr::Var; v->s = s->lhs;
            auto one = std::make_shared<Expr>(); one->k = Expr::Num; one->n = 1;
            auto b = std::make_shared<Expr>(); b->k = Expr::Bin; b->s = op == "++" ? "+" : "-";
            b->a = v; b->b = one; s->rhs = b;
            return s;
        }
        if (peek().k == Tk::Ident && at(1).s == "(") {
            const std::string name = next().s;
            if (name == "eval" || name == "adr") {
                s->k = Stmt::EmitExpr;
                s->rhs = std::make_shared<Expr>();
                s->rhs->k = Expr::Call;
                s->rhs->s = name;
                next();
                while (!(peek().k == Tk::Sym && peek().s == ")")) {
                    s->rhs->args.push_back(expr());
                    if (!eat_sym(",")) break;
                }
                expect_sym(")");
                return s;
            }
            s->k = Stmt::Call; s->name = name; next();
            while (!(peek().k == Tk::Sym && peek().s == ")")) {
                s->args.push_back(expr());
                if (!eat_sym(",")) break;
            }
            expect_sym(")");
            return s;
        }
        auto e = expr();
        if (e->k == Expr::Call) {
            if (e->s == "eval" || e->s == "adr") { s->k = Stmt::EmitExpr; s->rhs = e; return s; }
            s->k = Stmt::Call; s->name = e->s; s->args = e->args; return s;
        }
        if (e->k == Expr::Var) {
            s->k = Stmt::Raw;
            s->raw = e->s;
            while (!(peek().k == Tk::Sym && peek().s == ";") &&
                   !(peek().k == Tk::Sym && peek().s == "}") && peek().k != Tk::End) {
                Tok x = next();
                s->raw += (s->raw.empty() ? "" : " ") + x.s;
            }
            return s;
        }
        s->k = Stmt::EmitExpr;
        s->rhs = e;
        return s;
    }
    static std::string to_hex(uint32_t n) { char b[16]; std::snprintf(b, sizeof b, "%04X", n); return b; }
    ExprP expr() { return or_(); }
    ExprP bin(ExprP a, const std::string& op, ExprP b) {
        auto e = std::make_shared<Expr>(); e->k = Expr::Bin; e->s = op; e->a = a; e->b = b; return e;
    }
    ExprP or_() { auto l = and_(); while (eat_sym("||")) l = bin(l, "||", and_()); return l; }
    ExprP and_() { auto l = cmp(); while (eat_sym("&&")) l = bin(l, "&&", cmp()); return l; }
    ExprP cmp() {
        auto l = add();
        for (;;) {
            std::string op;
            if (eat_sym("==")) op = "=="; else if (eat_sym("!=")) op = "!=";
            else if (eat_sym("<=")) op = "<="; else if (eat_sym(">=")) op = ">=";
            else if (eat_sym("<")) op = "<"; else if (eat_sym(">")) op = ">";
            else break;
            l = bin(l, op, add());
        }
        return l;
    }
    ExprP add() {
        auto l = mul();
        for (;;) {
            std::string op;
            if (eat_sym("+")) op = "+"; else if (eat_sym("-")) op = "-";
            else if (eat_sym("|")) op = "|"; else if (eat_sym("^")) op = "^";
            else break;
            l = bin(l, op, mul());
        }
        return l;
    }
    ExprP mul() {
        auto l = unary();
        for (;;) {
            std::string op;
            if (eat_sym("*")) op = "*"; else if (eat_sym("/")) op = "/";
            else if (eat_sym("%")) op = "%"; else if (eat_sym("&")) op = "&";
            else if (eat_sym("<<")) op = "<<"; else if (eat_sym(">>")) op = ">>";
            else break;
            l = bin(l, op, unary());
        }
        return l;
    }
    ExprP unary() {
        if (eat_sym("!")) { auto e = std::make_shared<Expr>(); e->k = Expr::Unary; e->s = "!"; e->a = unary(); return e; }
        if (eat_sym("+")) return unary();
        if (eat_sym("-")) {
            auto z = std::make_shared<Expr>(); z->k = Expr::Num; z->n = 0;
            return bin(z, "-", unary());
        }
        return primary();
    }
    ExprP primary() {
        Tok x = next();
        if (x.k == Tk::Number) { auto e = std::make_shared<Expr>(); e->k = Expr::Num; e->n = x.n; return e; }
        if (x.k == Tk::Addr) { auto e = std::make_shared<Expr>(); e->k = Expr::Addr; e->n = x.n; return e; }
        if (x.k == Tk::Str) { auto e = std::make_shared<Expr>(); e->k = Expr::Str; e->s = x.s; return e; }
        if (x.k == Tk::Ident) {
            auto e = std::make_shared<Expr>(); e->k = Expr::Var; e->s = x.s;
            if (eat_sym("(")) {
                e->k = Expr::Call;
                while (!(peek().k == Tk::Sym && peek().s == ")")) {
                    e->args.push_back(expr());
                    if (!eat_sym(",")) break;
                }
                expect_sym(")");
            }
            return e;
        }
        if (x.k == Tk::Sym && x.s == "(") {
            auto e = expr();
            expect_sym(")");
            return e;
        }
        fail("unexpected token in expression: '" + x.s + "'");
    }
};

// ---------------------------------------------------------------- DB
struct Db {
    std::unordered_map<std::string, uint32_t> gadgets;
    std::unordered_map<std::string, uint32_t> labels;
    std::unordered_map<std::string, uint32_t> data;
    std::string model;
    void load(const char* text) {
        if (!text) return;
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            size_t sp = line.find_first_of(" \t");
            if (sp == std::string::npos) continue;
            std::string a = line.substr(0, sp);
            std::string name = line.substr(sp);
            name.erase(0, name.find_first_not_of(" \t"));
            name.erase(name.find_last_not_of(" \t") + 1);
            if (name.empty()) continue;
            const bool is_bl = name.size() > 3 && std::tolower((unsigned char)name[0]) == 'b' &&
                               std::tolower((unsigned char)name[1]) == 'l' && std::isspace((unsigned char)name[2]);
            if (is_bl)
                name.erase(0, name.find_first_not_of(" \t", 2));
            name = key(name);
            uint32_t addr = (uint32_t)std::strtoul(a.c_str(), nullptr, 16);
            if (name.size() > 2 && name[0] == 'd' && name[1] == '_') data[name.substr(2)] = addr;
            else {
                labels[name] = addr;
                if (is_bl) labels["bl_" + name] = addr;
            }
        }
    }
    // Layer a model's own gadget/label tables over the embedded family DB.
    // Every address comes from the model's committed disassembly evidence;
    // entries absent from the model files keep the documented family value.
    void load_file(const std::string& path) {
        bool ok = false;
        const std::string text = read_text_file(path, &ok);
        if (ok) load(text.c_str());
    }
    static std::string key(const std::string& s) {
        std::string r;
        for (char c : s)
            if (!std::isspace((unsigned char)c)) r += (char)std::tolower((unsigned char)c);
        return r;
    }
    uint32_t find_gadget(const std::string& n) const {
        auto it = labels.find(key(n));
        return it == labels.end() ? 0xFFFFFFFFu : it->second;
    }
};

// Load the gadget DB for a model.  The two verified built-ins keep their
// embedded tables byte-for-byte (the RAC goldens pin them).  Every other
// model starts from its documented family table and then overlays its own
// gadgets.txt / labels.txt, so all addresses are ROM-backed evidence.
void load_model_db(Db& db, const std::string& model) {
    const auto& d = rop_desc(model);
    db.model = d.db_family;
    if (model == "580") { db.load(ROP_DB_580); return; }
    if (model == "880") { db.load(ROP_DB_880); return; }
    db.load(d.db_family == "880" ? ROP_DB_880 : ROP_DB_580);
    const std::string dir = rop_model::model_dir_path(d.dir);
    if (!dir.empty()) {
        db.load_file(dir + "/gadgets.txt");
        db.load_file(dir + "/labels.txt");
        for (const auto& a : d.aliases) {
            const uint32_t addr = db.find_gadget(a.second);
            if (addr != 0xFFFFFFFFu) db.labels[Db::key(a.first)] = addr;
        }
    }
}

// Render the @section.launcher body from the model descriptor.  The 580/880
// templates reproduce their historical lines verbatim; a new model only has
// to describe its shape (and the translated pivot) in rop_model.json.
std::string render_launcher_rsc(const rop_model::RopModel& d, bool simple,
                                const std::string& wrapper, unsigned code) {
    std::vector<std::string> lines;
    if (simple) {
        lines = d.simple_rsc;
    } else {
        lines.push_back(d.trigger_rsc);
        for (const auto& l : d.setup_rsc) lines.push_back(l);
        for (const auto& l : d.copy_rsc) lines.push_back(l);
        for (const auto& l : d.pivot_rsc) lines.push_back(l);
    }
    std::ostringstream os;
    for (const auto& raw : lines) {
        std::string s = raw;
        auto replace = [&](const std::string& ph, const std::string& val) {
            for (size_t p = s.find(ph); p != std::string::npos; p = s.find(ph, p + val.size()))
                s.replace(p, ph.size(), val);
        };
        replace("{wrapper}", wrapper);
        replace("{code}", std::to_string(code));
        replace("{pivot}", d.pivot_call);
        os << "    " << s << "\n";
    }
    return os.str();
}

std::string lower(std::string s) { for (auto& c : s) c = (char)std::tolower((unsigned char)c); return s; }

bool is_register(const std::string& r) {
    static const std::set<std::string> regs = {
        "r0","r1","r2","r3","r4","r5","r6","r7","r8","r9","r12",
        "er0","er2","er4","er6","er8","er10","er12","er14",
        "xr0","xr4","xr8","xr12","qr0","qr8","ea","sp"};
    return regs.count(lower(r)) != 0;
}
int reg_size(const std::string& r) {
    char c = (char)std::tolower((unsigned char)r[0]);
    return c == 'q' ? 8 : c == 'x' ? 4 : c == 'e' ? 2 : 1;
}

// Direct 8x7 key-matrix scan: the same loop as runtime.asm `__key`.  It only
// touches F046/F040 and returns 0..63, or -1 when no key is down.
static const char* kRopKeyAsm =
    "MOV R0, #0\n"
    "MOV R1, #0\n"
    "MOV R2, #80H\n"
    "__rop_key_x:\n"
    "ST R2, 0F046H\n"
    "MOV R3, #80H\n"
    "__rop_key_y:\n"
    "L R4, 0F040H\n"
    "AND R4, R3\n"
    "BEQ __rop_key_f\n"
    "ADD R0, #1\n"
    "SRL R3, #1\n"
    "CMP R3, #0\n"
    "BNE __rop_key_y\n"
    "SRL R2, #1\n"
    "CMP R2, #0\n"
    "BNE __rop_key_x\n"
    "MOV ER0, #-1\n"
    "__rop_key_f:\n"
    "RT\n";

std::vector<std::string> stdlib_candidates(const std::string& name) {
    std::vector<std::string> v;
    auto push = [&](std::initializer_list<const char*> xs) { for (auto* x : xs) v.push_back(x); };
    std::string k = lower(name);
    if (k == "screen_del" || k == "screen_clear" || k == "cls") push({"buffer_clear","buffer_clear.ca54","buffer_clear.d654"});
    else if (k == "reset_sfr" || k == "setsfr") push({"setsfr"});
    else if (k == "ea_switchcase" || k == "switch_case") push({"cmp_ea"});
    else if (k == "screen_fill") push({"fill_screen"});
    else if (k == "draw_line" || k == "line") push({"line_draw"});
    else if (k == "draw_pixel" || k == "pixel") push({"pixel_draw"});
    else if (k == "draw_byte") push({"draw_byte"});
    else if (k == "print" || k == "print_line") push({"smallprint","line_print","printline","basen_base_print"});
    else if (k == "print_at" || k == "draw_text") push({"line_print"});
    else if (k == "print_small") push({"smallprint"});
    else if (k == "render" || k == "flush" || k == "flip") push({"render","render.ddd4","render.ca54"});
    else if (k == "delay" || k == "sleep") push({"delay"});
    else if (k == "wait_shift" || k == "waitshift" || k == "wait") push({"waitshift"});
    else if (k == "wait_shift_striped" || k == "waitshift_striped") push({"waitshift_striped"});
    else if (k == "render_bitmap") push({"render_bitmap"});
    // getkeycode in the C++ DB (0x2F5E8) is a PUSH LR prologue, not a ROP entry.
    // The ROP entry is 0x2F5EA = "getkey". Never expose the prologue to chains.
    else if (k == "get_key" || k == "key") push({"getkey","getscancode","cvt_key"});
    else if (k == "is_key_pressed" || k == "check_key") push({"check_any_key_pressed__"});
    else if (k == "wait_key" || k == "pause") push({"diagnostic_wait_key"});
    else if (k == "mem_copy" || k == "memcpy") push({"memcpy","smart_strcpy","memmove"});
    else if (k == "mem_set" || k == "memset") push({"memset","memzero"});
    else if (k == "mem_zero" || k == "memzero") push({"memzero"});
    else if (k == "mem_move") push({"memmove"});
    else if (k == "double_buffer_flip") push({"buf1_to_buf2"});
    else if (k == "str_copy") push({"strcpy","smart_strcpy"});
    else if (k == "str_cat") push({"strcat","smart_strcat"});
    else if (k == "str_len") push({"strlen","smart_strlen_n","byte_strlen_n"});
    else if (k == "fill_screen") push({"fill_screen"});
    else if (k == "buffer_clear") push({"buffer_clear","buffer_clear.ca54"});
    v.push_back(k);
    return v;
}

// ---------------------------------------------------------------- chain words
// Every gadget reference in a ROP chain is a four byte word:
//
//     [addr_lo, addr_hi, 0x30 | segment, variant]
//
// The nX-U16 code space is 20 bit: a four bit code segment (CSR) plus a 16 bit
// program counter.  The community guide (section 2.3 and 2.4 of
// docs/rop-notes/rop-580-guide.txt) spells the encoding out:
//
//     address = Z:YYXXH  =>  code = XX YY ?Z ??
//
// so the segment nibble Z goes into the third byte (0x3Z) and the fourth byte
// selects the call variant; 0x30 is the usual one.  Examples:
//
//     pop xr0    @ 0x17B34 -> 34 7B 31 30
//     pop qr0    @ 0x17BDA -> DA 7B 31 30
//     printline  @ 0x23DC8 -> C8 3D 32 30
//     smallprint @ 0x23DCC -> CC 3D 32 30
//     brk        @ 0x33030 -> 30 30 33 30
//
// The variant byte is a property of the call site, not of the gadget: the same
// "sp = er6,pop er8" gadget is called with 0x30 inside a payload and with 0x48
// by the community launcher, which hands control over to the payload without
// linking (0x30 = "call and link", 0x48 = "branch").
constexpr uint8_t kChainVariantCall = 0x30;
constexpr uint8_t kChainVariantBranch = 0x48;

uint8_t chain_segment(uint32_t addr) {
    return (uint8_t)(0x30 | ((addr >> 16) & 0x0F));
}

void emit_gadget(std::vector<uint8_t>& out, uint32_t addr, uint8_t variant = kChainVariantCall) {
    out.push_back((uint8_t)(addr & 0xFF));
    out.push_back((uint8_t)((addr >> 8) & 0xFF));
    out.push_back(chain_segment(addr));
    out.push_back(variant);
}

// What a gadget does.  This only drives the low level listing; the bytes of
// the chain word come from the address (see emit_gadget).
enum class GKind : uint8_t {
    Call = 0,      // plain function call
    Pop,           // register pop (pop er0, pop xr0, ...)
    Flow,          // stack / flow control (sp = ..., pop pc)
    SetlrPc,       // setlr + pc redirect
};

// Normalised gadget name: lower case, no whitespace.
std::string gadget_key(const std::string& name) {
    std::string k;
    for (char c : name)
        if (!std::isspace((unsigned char)c)) k += (char)std::tolower((unsigned char)c);
    return k;
}

// Which kind of gadget is this?
GKind gadget_kind(const std::string& name) {
    const std::string k = gadget_key(name);
    if (k.rfind("setlr_pc", 0) == 0) return GKind::SetlrPc;
    if (k.rfind("pop", 0) == 0) {
        // "pop pc" redirects the program counter, every other pop loads a
        // register.
        if (k.compare(3, 2, "pc") == 0) return GKind::Flow;
        return GKind::Pop;
    }
    if (k.rfind("sp", 0) == 0) return GKind::Flow;
    return GKind::Call;
}

// The register a "pop <reg>" gadget loads ("pop xr0" -> "xr0").
std::string pop_register(const std::string& name) {
    std::string k = gadget_key(name);
    if (k.rfind("pop", 0) != 0) return name;
    std::string rest = k.substr(3);
    const size_t comma = rest.find(',');
    if (comma != std::string::npos) rest = rest.substr(0, comma);
    return rest;
}

// "ff8181" and "ff 81 81" both describe the same bytes.
std::vector<uint8_t> parse_hex_bytes(const std::string& s) {
    std::string h;
    for (char c : s)
        if (std::isxdigit((unsigned char)c)) h += c;
    std::vector<uint8_t> bytes;
    for (size_t i = 0; i + 1 < h.size(); i += 2)
        bytes.push_back((uint8_t)std::strtoul(h.substr(i, 2).c_str(), nullptr, 16));
    return bytes;
}

// ---------------------------------------------------------------- listing
// One row of the low level view of the chain.
struct ChainRow {
    size_t offset = 0;   // offset of the word inside the payload
    uint32_t addr = 0;   // gadget address
    GKind kind = GKind::Call;
    std::string name;    // gadget name (or the register for a pop)
};

// ---------------------------------------------------------------- asm listing

// ---------------------------------------------------------------- key tables
// A cmp_ea table is a list of (16 bit key, 16 bit target) entries.  The
// target is stored as "label - 2" because the branch gadget is
// "sp = er6, pop er8" (see jump_label).
struct KeyTableEntry {
    uint16_t key = 0;
    std::string label;
    // 4-word (community/ea_switchcase) ABI: (key, marker, param, target).
    // 0 => the legacy 2-word cmp_ea ABI (target biased by -2).
    bool wide = false;
    uint16_t marker = 0;
    uint16_t param = 0;
};
struct KeyTable {
    size_t addr_pos = 0;   // where the dispatch sequence stores the table address
    bool wide = false;     // use 1C2C0/ea_switchcase dispatch, target bias -62
    std::vector<KeyTableEntry> entries;
};

// ---------------------------------------------------------------- emitter
struct Emitter {
    const Db& db;
    std::vector<uint8_t> out;
    std::string log;
    std::map<std::string, uint32_t> alloc;
    uint32_t next_alloc = 0xE800;
    std::map<std::string, size_t> labels;
    std::set<std::string> explicit_labels;  // source labels, for duplicate detection
    struct PatchRef { size_t pos; std::string label; int32_t bias = -2; };
    std::vector<PatchRef> patches;
    std::vector<size_t> key_call_sites;      // chain words to patch with __rop_key
    std::vector<size_t> restore_len_pos;     // FE <code> bytes in restore blocks
    int key_routine_offset = -1;
    std::vector<std::pair<size_t, std::vector<uint8_t>>> str_pool;
    std::map<size_t, std::string> str_text;   // pointer position -> source text
    std::map<size_t, uint32_t> key_words;     // key table offset -> KI/KO word
    std::vector<ChainRow> rows;      // the chain, for the low level listing
    std::vector<KeyTable> key_tables;
    // Names the listing prints with `lbl`: key tables, string pool entries and
    // the getkey() slots.  The offset is relative to the payload.
    std::map<size_t, std::string> data_labels;
    std::map<size_t, std::string> data_comments;
    // Annotations for --emit-rsc: labels, label-relative address words and
    // string literals that can be expressed in RAC syntax.
    std::vector<RopRscItem> rsc_items;
    size_t str_start = 0;    // first string-pool byte
    size_t pad_start = 0;    // first null-buffer byte
    int slot_count = 0;
    uint32_t home = 0xE9E0;
    uint32_t data_home = 0xE9E0;
    int pad_size = 256;
    bool has_key_slot = false;
    uint32_t key_slot = 0;
    bool failed = false;
    std::string first_error;

    explicit Emitter(const Db& d) : db(d) {}

    void report_error(const std::string& message, const std::string& code = "E100") {
        failed = true;
        if (first_error.empty()) first_error = message;
        log += "  ; error [" + code + "]: " + message + "\n";
    }

    // ------------------------------------------------------------ RAC source
    void rsc_item(RopRscItem::Kind kind, size_t offset, const std::string& text,
                  size_t length = 0) {
        RopRscItem item;
        item.kind = kind;
        item.offset = offset;
        item.text = text;
        item.length = length;
        rsc_items.push_back(std::move(item));
    }
    // A string literal is only re-emitted as `"..."` when every character maps
    // to the same byte through both charsets.  Anything else stays `hex`, which
    // is always byte-exact.
    bool rsc_literal_ok(const std::string& text) const {
        if (text.empty()) return false;
        for (char c : text) {
            const unsigned char uc = (unsigned char)c;
            if (uc < 0x20 || uc > 0x7E) return false;
            if (c == '"' || c == '\\') return false;
            std::vector<uint8_t> enc;
            std::string err;
            if (!charmap().encode(std::string(1, c), enc, err)) return false;
            const uint8_t expected = c == ' ' ? 0x20 : uc;
            if (enc.size() != 1 || enc[0] != expected) return false;
        }
        return true;
    }

    uint32_t alloc_var(const std::string& n) {
        auto it = alloc.find(n);
        if (it != alloc.end()) return it->second;
        uint32_t a = next_alloc;
        // C-RAM-44: this bump allocator can walk past the globals window into
        // F0C3/F0D1/F310.  Skip the immutable singletons; normal ROP globals
        // (E800 onward on the legacy targets) are unaffected, so verified
        // payload bytes stay unchanged.  The full exclusion-aware rewrite and
        // the cwapp E820/EDE0 rebasing are left to C-RAM-37's placement checks.
        while (a <= 0xFFFEu && overlaps_immutable_sfr((int)a, 2)) a += 2;
        alloc[n] = a;
        next_alloc = a + 2;
        return a;
    }
    void emit_le(uint32_t v, int sz) {
        for (int i = 0; i < sz; i++) { out.push_back((uint8_t)(v & 0xFF)); v >>= 8; }
    }
    void emit_word_store(uint32_t address, uint32_t value) {
        call("setlr");
        call("pop xr0");
        emit_le(address, 2);
        emit_le(value, 2);
        call("[er0]=er2,rt");
    }
    bool find_addr(const std::string& name, uint32_t& addr, std::string& found) {
        for (auto& c : stdlib_candidates(name)) {
            const std::string k = Db::key(c);
            auto l = db.labels.find(k);
            if (l != db.labels.end()) { addr = l->second; found = c; return true; }
            auto d = db.data.find(k);
            if (d != db.data.end()) { addr = d->second; found = c; return true; }
        }
        return false;
    }
    void call(const std::string& name) {
        uint32_t addr = 0; std::string found;
        if (!find_addr(name, addr, found)) {
            report_error("gadget/label " + name + " not found (aliases tried)");
            return;
        }
        // The chain word is built from the gadget address: the low two bytes
        // are the program counter, the third byte carries the code segment
        // (0x30 | segment) and the fourth byte the call variant (0x30).
        const GKind kind = gadget_kind(found);
        emit_gadget(out, addr);
        // Remember the word for the low level listing.
        ChainRow row;
        row.offset = out.size() - 4;
        row.addr = addr;
        row.kind = kind;
        row.name = (kind == GKind::Pop) ? pop_register(found) : found;
        rows.push_back(row);
        // RAC's `call <hex>` produces exactly the same four-byte chain word
        // (address, 0x30 | segment, 0x30) when the gadget address is spelled
        // out, so the emitted .rsc stays byte-identical.
        RopRscItem item;
        item.kind = RopRscItem::Kind::Call;
        item.offset = row.offset;
        item.text = hex5(addr);
        item.name = found;
        rsc_items.push_back(std::move(item));
    }
    uint32_t eval(const ExprP& e, std::string& err) {
        switch (e->k) {
            case Expr::Num: case Expr::Addr: return e->n;
            case Expr::Var: {
                const std::string k = Db::key(e->s);
                auto d = db.data.find(k);
                if (d != db.data.end()) return d->second;
                auto g = db.labels.find(k);
                if (g != db.labels.end()) return g->second;
                auto v = alloc.find(e->s);
                if (v != alloc.end()) return v->second;
                report_error("unknown ROP value '" + e->s + "'", "E103");
                return 0;
            }
            case Expr::Str: return (uint32_t)e->s.size();
            case Expr::Unary: {
                uint32_t v = eval(e->a, err);
                return e->s == "!" ? (v == 0 ? 1u : 0u) : v;
            }
            case Expr::Call:
                report_error("function calls cannot be used inside ROP expressions", "E103");
                return 0;
            case Expr::Bin: {
                uint32_t a = eval(e->a, err), b = eval(e->b, err);
                const std::string& o = e->s;
                if (o == "+") return a + b; if (o == "-") return a - b;
                if (o == "*") return a * b; if (o == "/") return b ? a / b : 0;
                if (o == "%") return b ? a % b : 0;
                if (o == "&") return a & b; if (o == "|") return a | b; if (o == "^") return a ^ b;
                if (o == "<<") return a << (b & 31); if (o == ">>") return a >> (b & 31);
                if (o == "==") return a == b; if (o == "!=") return a != b;
                if (o == "<") return a < b; if (o == ">") return a > b;
                if (o == "<=") return a <= b; if (o == ">=") return a >= b;
                if (o == "&&") return a && b; if (o == "||") return a || b;
                return 0;
            }
        }
        return 0;
    }
    // 0 = always false, 1 = always true, 2 = dynamic
    int eval_cond(const ExprP& e) {
        if (e->k == Expr::Num || e->k == Expr::Addr) return eval(e, log) ? 1 : 0;
        if (e->k == Expr::Bin) {
            const std::string& o = e->s;
            if (o == "==" || o == "!=" || o == "<" || o == ">" || o == "<=" || o == ">=") {
                bool lc = e->a->k == Expr::Num || e->a->k == Expr::Addr;
                bool rc = e->b->k == Expr::Num || e->b->k == Expr::Addr;
                return (lc && rc) ? (eval(e, log) ? 1 : 0) : 2;
            }
        }
        return 2;
    }
    void jump_label(const std::string& lbl, const std::string& why) {
        if (!why.empty()) log += "  ; " + why + "\n";
        call("pop er6");
        size_t pos = out.size();
        out.push_back(0); out.push_back(0);
        patches.push_back({pos, lbl});
        call("sp=er6,pop er8");
    }
    // Index of the string argument of a call, or -1.
    static int text_arg_index(const std::vector<ExprP>& args) {
        for (size_t i = 0; i < args.size(); i++)
            if (args[i]->k == Expr::Str) return (int)i;
        return -1;
    }
    bool encode_text(const std::string& s, std::vector<uint8_t>& enc) {
        std::string err;
        if (!charmap().encode(s, enc, err)) { log += "  ; error: " + err + "\n"; return false; }
        enc.push_back(0);   // strings are NUL terminated
        return true;
    }
    // print(pad, linepos, "text") / print("text", pad, linepos)
    //   -> pop xr0 with [linepos, pad, addr_lo, addr_hi], then printline.
    // print_small(font, linepos, "text") / print_small("text", font, linepos)
    //   -> pop xr0 with [font, linepos, addr_lo, addr_hi], then smallprint.
    void emit_print(const StmtP& s, bool small) {
        const std::vector<ExprP>& args = s->args;
        const int ti = text_arg_index(args);
        if (ti < 0 || args.size() != 3) {
            report_error(std::string(small ? "print_small" : "print") +
                         " expects exactly two numeric arguments and one string literal", "E101");
            return;
        }
        std::vector<const ExprP*> rest;
        for (size_t i = 0; i < args.size(); i++)
            if ((int)i != ti) rest.push_back(&args[i]);
        const uint32_t a = eval(*rest[0], log);   // pad (print) / font (print_small)
        const uint32_t b = eval(*rest[1], log);   // line position
        std::vector<uint8_t> enc;
        if (!encode_text(args[ti]->s, enc)) return;
        uint32_t addr = 0; std::string found;
        if (!find_addr(small ? "smallprint" : "printline", addr, found) &&
            !find_addr("line_print", addr, found)) {
            log += "  ; error [E100]: gadget " + std::string(small ? "smallprint" : "printline") +
                   " not found (aliases tried)\n";
            return;
        }
        // printline wants ER0 = pad << 8 | linepos, smallprint and line_print
        // want ER0 = linepos << 8 | font.
        const bool swap = !small && found == "printline";
        call("pop xr0");
        if (swap) {
            out.push_back((uint8_t)(b & 0xFF));   // linepos
            out.push_back((uint8_t)(a & 0xFF));   // pad
        } else {
            out.push_back((uint8_t)(a & 0xFF));   // font
            out.push_back((uint8_t)(b & 0xFF));   // linepos
        }
        size_t sp = out.size();
        out.push_back(0); out.push_back(0);
        str_pool.push_back({sp, enc});
        str_text[sp] = args[ti]->s;
        log += "  ; " + std::string(small ? "print_small" : "print") + " \"" + args[ti]->s + "\" " +
               (small ? "font=0x" : "pad=0x") + hex2(a) + " linepos=0x" + hex2(b) + " -> " + found + "\n";
        call(found);
    }
    // line(x1, y1, x2, y2) -> pop xr0 with [x1, y1, x2, y2], then line_draw.
    void emit_line_coords(uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2) {
        call("pop xr0");
        const uint32_t c[4] = {x1, y1, x2, y2};
        for (int i = 0; i < 4; i++) {
            if (c[i] > 0xFF)
                log += "  ; warning [W003]: line coordinate " + std::to_string(c[i]) +
                       " does not fit in one byte\n";
            out.push_back((uint8_t)(c[i] & 0xFF));
        }
        call("line_draw");
    }
    void emit_line(const StmtP& s) {
        if (s->args.size() != 4) { report_error("line expects four coordinates", "E101"); return; }
        emit_line_coords(eval(s->args[0], log), eval(s->args[1], log),
                         eval(s->args[2], log), eval(s->args[3], log));
    }
    // rect(x, y, w, h) -> four line_draw calls (top, bottom, left, right).
    // line_draw only knows two points, so a rectangle cannot be a single
    // call with x, y, w, h in the coordinate slots.
    void emit_rect(const StmtP& s) {
        if (s->args.size() != 4) { report_error("rect expects x, y, width, and height", "E101"); return; }
        const uint32_t x = eval(s->args[0], log), y = eval(s->args[1], log);
        const uint32_t w = eval(s->args[2], log), h = eval(s->args[3], log);
        const uint32_t x2 = x + w, y2 = y + h;
        emit_line_coords(x, y, x2, y);
        emit_line_coords(x, y2, x2, y2);
        emit_line_coords(x, y, x, y2);
        emit_line_coords(x2, y, x2, y2);
        log += "  ; rect " + std::to_string(x) + "," + std::to_string(y) + " " +
               std::to_string(w) + "x" + std::to_string(h) + " -> 4 line_draw calls\n";
    }
    // bitmap(x, y, w, h, "ff8181") -> pop xr0 with [x, y, w, h], render_bitmap,
    // pop er0 with the bitmap address, then render.ddd4.
    void emit_bitmap(const StmtP& s) {
        if (s->args.size() != 5 || s->args[4]->k != Expr::Str) {
            report_error("bitmap expects x, y, width, height, and a quoted hexadecimal byte string", "E101");
            return;
        }
        const std::vector<uint8_t> data = parse_hex_bytes(s->args[4]->s);
        if (data.empty()) { report_error("bitmap data is empty", "E101"); return; }
        call("pop xr0");
        for (size_t i = 0; i < 4; i++) {
            const uint32_t v = eval(s->args[i], log);
            if (v > 0xFF)
                log += "  ; warning [W003]: bitmap size " + std::to_string(v) + " does not fit in one byte\n";
            out.push_back((uint8_t)(v & 0xFF));
        }
        call("render_bitmap");
        call("pop er0");
        size_t sp = out.size();
        out.push_back(0); out.push_back(0);
        str_pool.push_back({sp, data});
        log += "  ; bitmap " + std::to_string(data.size()) + " bytes\n";
        call("render");
    }
    // The generic form: the call, then one 16 bit word per argument.
    void emit_generic_call(const StmtP& s) {
        const std::string key = lower(s->name);
        uint32_t a = 0; std::string f;
        if (!s->args.empty()) {
            report_error("no registered argument ABI for " + s->name +
                         "; use the dedicated API or load registers before calling the gadget", "E107");
            return;
        }
        if (find_addr(key, a, f)) {
            call(key);
        } else {
            report_error("function " + s->name + " is not a supported ROP API or gadget", "E104");
        }
    }
    // getkey() follows the community sequence.  The inline slot is cleared
    // before every read because getkey() leaves [ER0] unchanged when no key is
    // down: the community loops re-copy the payload from backup, which has the
    // same effect, but a compiler `goto` does not re-copy.
    //
    //     setlr           ; render/BL before this point may clobber LR
    //     pop xr0
    //     <slot>, 0000    ; ER0 = slot, ER2 = 0
    //     [er0]=er2,rt    ; clear the 2-byte KI/KO slot
    //     pop er0
    //     <slot>          ; ER0 = address of the 2-byte KI/KO slot
    //     getkey          ; writes the scancode into [ER0]
    //     setlr           ; establish LR before the final pop
    //     pop er0         ; load the word getkey just wrote
    //     slot: 00 00     ; inline data consumed by the pop above
    //
    // The final pop reads the value, not the address.  ER0 is left holding the
    // KI/KO word for keytable().
    bool is_blocking_key_call(const StmtP& s) const {
        if (!s) return false;
        if (s->k == Stmt::Call || s->key_assign) {
            const std::string n = lower(s->name);
            return n == "getscancode" || n == "getscankey";
        }
        return false;
    }
    bool body_has_blocking_key(const std::vector<StmtP>& body) const {
        for (const auto& st : body) {
            if (is_blocking_key_call(st)) return true;
            if (body_has_blocking_key(st->body)) return true;
            if (body_has_blocking_key(st->then_b)) return true;
            if (body_has_blocking_key(st->else_b)) return true;
            if (st->init && is_blocking_key_call(st->init)) return true;
            if (st->step && is_blocking_key_call(st->step)) return true;
        }
        return false;
    }
    void emit_restore_to(size_t loop_offset) {
        call("pop xr0");
        out.push_back((uint8_t)(home & 0xFF));
        out.push_back((uint8_t)((home >> 8) & 0xFF));
        out.push_back((uint8_t)(data_home & 0xFF));
        out.push_back((uint8_t)((data_home >> 8) & 0xFF));
        // The hardware-verified arrow_keys reference uses 0x09451 here
        // (RAC `call 09451`).  Keep the byte-exact address so the high-level
        // emitter reproduces the pinned 232-byte payload.
        emit_gadget(out, 0x09451);
        restore_len_pos.push_back(out.size());
        out.push_back(0xFE);
        out.push_back(0x01);
        // 0x10742 is absent from the C++ DB (pop er14 resolves to 0x15C78).
        // Use the named gadget so this path matches the launcher fallback.
        call("pop er14");
        const uint32_t target = home + (uint32_t)loop_offset - 2;
        out.push_back((uint8_t)(target & 0xFF));
        out.push_back((uint8_t)((target >> 8) & 0xFF));
        call("sp = er14,pop er14");
        log += "  ; restore payload and loop to " + hex4(target) + "\n";
    }
    void emit_print_addr(const StmtP& s) {
        if (s->args.size() != 3) {
            report_error("print_addr expects (x, y, address)", "E101");
            return;
        }
        const uint32_t x = eval(s->args[0], log);
        const uint32_t y = eval(s->args[1], log);
        const uint32_t a = eval(s->args[2], log);
        uint32_t addr = 0; std::string found;
        if (!find_addr("line_print", addr, found)) {
            log += "  ; error [E100]: line_print gadget not found\n";
            return;
        }
        call("pop xr0");
        out.push_back((uint8_t)(x & 0xFF));
        out.push_back((uint8_t)(y & 0xFF));
        out.push_back((uint8_t)(a & 0xFF));
        out.push_back((uint8_t)((a >> 8) & 0xFF));
        call("line_print");
        log += "  ; print_addr " + hex4(a) + " at (" + std::to_string(x) + "," +
               std::to_string(y) + ")\n";
    }
    void emit_getkey(const StmtP& s) {
        if (!s->args.empty()) {
            report_error(s->name + " takes no arguments", "E101");
            return;
        }
        if (db.model == "580") {
            // Clear the inline slot at run time before every read.  getkey /
            // getscancode leave [ER0] unchanged when no key is down, so a
            // compile-time zero alone would re-dispatch the previous key in a
            // loop.  Exact block (also documented in docs/ROP.md):
            //     setlr
            //     pop xr0                 ; ER0 = slot address, ER2 = 0
            //     <slot>, 0000
            //     [er0]=er2,rt
            //     pop er0                 ; ER0 = slot address
            //     <slot>
            //     getkey  (2:F5EA, BL ENTER) / getscancode (1:F24E)
            //     setlr
            //     pop er0                 ; load the word just written
            //     slot: 00 00
            const std::string name = lower(s->name);
            const std::string gc = (name == "getscancode" || name == "getscankey")
                ? "getscancode" : "getkey";
            call("setlr");
            call("pop xr0");
            const size_t zero_pos = out.size();
            out.push_back(0);
            out.push_back(0);
            out.push_back(0);
            out.push_back(0);
            call("[er0]=er2,rt");
            call("pop er0");
            const size_t addr_pos = out.size();
            out.push_back(0);
            out.push_back(0);
            call(gc);
            call(gc == "getscancode" ? "setlr_pc" : "setlr");
            call("pop er0");
            const size_t slot_pos = out.size();
            out.push_back(0x00);
            out.push_back(0x00);
            key_slot = home + (uint32_t)slot_pos;
            has_key_slot = true;
            out[zero_pos] = (uint8_t)(key_slot & 0xFF);
            out[zero_pos + 1] = (uint8_t)((key_slot >> 8) & 0xFF);
            out[addr_pos] = (uint8_t)(key_slot & 0xFF);
            out[addr_pos + 1] = (uint8_t)((key_slot >> 8) & 0xFF);
            data_labels[slot_pos] = slot_count++ ? "keyslot_" + std::to_string(slot_count) : "keyslot";
            log += "  ; " + name + " -> inline slot [" + hex4(key_slot) +
                   "] (cleared before read)\n";
            return;
        }
        // 880: clear the inline slot, write KI/KO, then reload the value.
        call("setlr");
        call("pop xr0");
        const size_t zero_pos = out.size();
        out.push_back(0);
        out.push_back(0);
        out.push_back(0);
        out.push_back(0);
        call("[er0]=er2,rt");
        call("pop er0");
        const size_t addr_pos = out.size();
        out.push_back(0);
        out.push_back(0);
        const std::string name = lower(s->name);
        const std::string gc = (name == "getscancode" || name == "getscankey")
                ? "getscancode" : "getkey";
        call(gc);
        call("setlr");
        call("pop er0");
        const size_t slot_pos = out.size();
        out.push_back(0);
        out.push_back(0);
        key_slot = home + (uint32_t)slot_pos;
        has_key_slot = true;
        out[zero_pos] = (uint8_t)(key_slot & 0xFF);
        out[zero_pos + 1] = (uint8_t)((key_slot >> 8) & 0xFF);
        out[addr_pos] = (uint8_t)(key_slot & 0xFF);
        out[addr_pos + 1] = (uint8_t)((key_slot >> 8) & 0xFF);
        data_labels[slot_pos] = slot_count++ ? "keyslot_" + std::to_string(slot_count) : "keyslot";
        log += "  ; " + name + " -> inline KI/KO slot [" + hex4(key_slot) +
               "] (cleared before read)\n";
    }
    // key() - call the direct matrix scanner appended to the payload.  It is
    // the cwapp `__key` mechanism: no OS buffer, no timers, no D150 state.
    void emit_key(const StmtP& s) {
        if (!s->args.empty()) {
            report_error("key() takes no arguments", "E101");
            return;
        }
        size_t pos = out.size();
        out.push_back(0);
        out.push_back(0);
        out.push_back(0);
        out.push_back(0);
        key_call_sites.push_back(pos);
        log += "  ; key() -> direct matrix scan\n";
    }

    // keytable4(key, marker, param, label, ...): community 4-word ABI.
    // Uses cmp_ea + 0x1C2C0 (qr0=[ea]; lea D002H; [ea]=qr0) and the
    // sp=er4,sp+=32h,pop xr4,pop qr8 pivot (0x1939E).  Table entries are
    // 4 words (key, marker, param, target) and the target bias is -62
    // because LEAVE pops 8 words + 4 words of registers.
    //
    // The pivot reads its PC from [ER4 + 0x32 + 4 + 8] = [ER4 + 62].  The
    // community launcher establishes ER4 with `pop xr4` before copying the
    // payload (dst, length, src, ret), and the dispatch itself re-establishes
    // ER4 from the QR0 word the cmp_ea match loaded.  A high-level chain has
    // no launcher preamble of its own, so emit an explicit `pop er4` with the
    // execution base before the pivot; this is the table/handler base that
    // makes the -62 target bias land on the handler label.
    void emit_keytable4(const StmtP& s) {
        const std::vector<ExprP>& args = s->args;
        if (args.size() < 4 || args.size() % 4 != 0) {
            report_error("keytable4 needs (key, marker, param, label) groups", "E101");
            return;
        }
        for (const char* gadget : {"cmp_ea", "pop er4", "setlr_pc",
                                   "sp = er4,sp += 32h,pop xr4,pop qr8"}) {
            uint32_t address = 0; std::string found;
            if (!find_addr(gadget, address, found)) {
                report_error("keytable4 is not supported by the " + std::string(db.model) +
                             " gadget table (missing " + gadget + ")", "E102");
                return;
            }
        }
        KeyTable table;
        table.wide = true;
        for (size_t i = 0; i < args.size(); i += 4) {
            KeyTableEntry e;
            e.wide = true;
            e.key = (uint16_t)eval(args[i], log);
            e.marker = (uint16_t)eval(args[i + 1], log);
            e.param = (uint16_t)eval(args[i + 2], log);
            if (args[i + 3]->k != Expr::Var && args[i + 3]->k != Expr::Str) {
                report_error("keytable4 target must be a label", "E101");
                return;
            }
            e.label = args[i + 3]->s;
            table.entries.push_back(e);
        }
        call("pop ea");
        table.addr_pos = out.size();
        out.push_back(0); out.push_back(0);
        call("cmp_ea");
        call("qr0 = [ea],lea D002H,[ea] = qr0");
        // Establish ER4 = execution base (the table/handler base) before the
        // pivot, matching the community `pop xr4` launcher preamble.
        call("pop er4");
        out.push_back((uint8_t)(home & 0xFF));
        out.push_back((uint8_t)((home >> 8) & 0xFF));
        call("setlr_pc");
        call("sp = er4,sp += 32h,pop xr4,pop qr8");
        log += "  ; keytable4: " + std::to_string(table.entries.size()) +
               " entries (4-word ABI), ER4 base [" + hex4(home) + "]\n";
        key_tables.push_back(std::move(table));
    }

    // keytable(0x0480, up, 0x0840, down, ..., 0x0000, loop)
    //
    // Reads the KI/KO word written by getkey(), scans the table with cmp_ea
    // and jumps to the matching label.  The last pair is usually
    // (0x0000, loop): cmp_ea treats 00 00 as the default entry.
    void emit_keytable(const StmtP& s) {
        const std::vector<ExprP>& args = s->args;
        if (args.size() < 2 || args.size() % 2 != 0) {
            report_error("keytable needs (key, label) pairs", "E101");
            return;
        }
        for (const char* gadget : {"pop ea", "cmp_ea", "er6 = [ea]", "sp=er6,pop er8"}) {
            uint32_t address = 0;
            std::string found;
            if (!find_addr(gadget, address, found)) {
                report_error("keytable is not supported by the " + std::string(db.model) +
                             " gadget table (missing " + gadget + ")", "E102");
                return;
            }
        }
        KeyTable table;
        bool has_default = false;
        for (size_t i = 0; i < args.size(); i += 2) {
            KeyTableEntry e;
            e.key = (uint16_t)eval(args[i], log);
            // getkey() returns raw KI/KO words; accept the FCxx key IDs too so
            // tables written either way dispatch the same key.
            if (db.model == "580") {
                // ROM table bank0 0x7B0E/0x83DA: FC1C=UP 0x0480,
                // FC1D=DOWN 0x0840, FC1E=RIGHT 0x0880, FC1F=LEFT 0x0440.
                switch (e.key) {
                case 0xFC1C: e.key = 0x0480; break;   // UP
                case 0xFC1D: e.key = 0x0840; break;   // DOWN
                case 0xFC1E: e.key = 0x0880; break;   // RIGHT
                case 0xFC1F: e.key = 0x0440; break;   // LEFT
                default: break;
                }
            }
            if (args[i + 1]->k != Expr::Var && args[i + 1]->k != Expr::Str) {
                report_error("keytable target must be a label", "E101");
                return;
            }
            e.label = args[i + 1]->s;
            if (e.key == 0) has_default = true;
            table.entries.push_back(e);
        }
        if (!has_key_slot)
            log += "  ; warning [W004]: keytable without a getkey(); ER0 is not a scancode\n";
        if (!has_default)
            log += "  ; warning [W005]: keytable has no 0x0000 default entry\n";
        // ER0 holds the key id returned by getkey(); only the table address
        // still has to be put into EA.
        call("pop ea");
        table.addr_pos = out.size();
        out.push_back(0);
        out.push_back(0);
        call("cmp_ea");
        call("er6 = [ea]");
        // The key handler returns through LEAVE, so LR is not the chain's
        // POP PC by the time the branch target starts.  The community .rsc
        // re-arms LR and disables interrupts before the branch:
        // setlr; di,rt; sp=er6,pop er8.  getkey() re-enables them with setlr
        // (BL 0A058 = EI;RT) on the next read.
        //
        // Patch 3 of firmware-re/fx580/proposals/rop-getkey.md: DI,RT at
        // 0A05C is registered in the 580 gadget table (rop_data.hpp), so
        // call("di,rt") resolves there.  Chain effect: setlr leaves
        // LR=0x9FAC (POP PC); di,rt disables interrupts and RTs to 0x9FAC;
        // POP PC consumes the next word, which is sp=er6,pop er8.
        // The RAC-generator dispatch (wizc --emit-rsc) is not changed by this
        // patch; its restore() block already emits `di, rt`.
        call("setlr");
        call("di,rt");
        call("sp=er6,pop er8");
        log += "  ; keytable: " + std::to_string(table.entries.size()) + " entries\n";
        for (const auto& e : table.entries)
            log += "  ;   " + hex4(e.key) + " -> " + e.label + "\n";
        key_tables.push_back(std::move(table));
    }
    // calc_func(ptr, result): XR0 = address of the token pointer, result area.
    void emit_calc(const StmtP& s) {
        if (s->args.size() != 2) { report_error("calc_func expects token pointer and NUM result area", "E101"); return; }
        call("pop xr0");
        emit_le(eval(s->args[0], log), 2);
        emit_le(eval(s->args[1], log), 2);
        call("calc_func");
    }
    // num_to_str(num, text): XR0 = NUM area, destination text buffer.
    void emit_num_to_str(const StmtP& s) {
        if (s->args.size() != 2) { report_error("num_to_str expects NUM area and destination text", "E101"); return; }
        call("pop xr0");
        emit_le(eval(s->args[0], log), 2);
        emit_le(eval(s->args[1], log), 2);
        call("num_to_str");
    }
    // delay(ticks): ER0 = ticks, 0x1F40 (8000) is about one second.
    void emit_delay(const StmtP& s) {
        if (s->args.size() != 1) { report_error("delay expects one tick count", "E101"); return; }
        call("pop er0");
        emit_le(eval(s->args[0], log), 2);
        call("delay");
    }
    // pixel(x, y, color): XR0 = x, y, color, pad.  color 0 = black, 1 = white.
    void emit_pixel(const StmtP& s) {
        if (s->args.size() != 3) { report_error("pixel expects x, y, and color", "E101"); return; }
        call("pop xr0");
        for (int i = 0; i < 3; i++) {
            const uint32_t v = eval(s->args[i], log);
            if (v > 0xFF)
                log += "  ; warning [W003]: pixel value " + std::to_string(v) +
                       " does not fit in one byte\n";
            out.push_back((uint8_t)(v & 0xFF));
        }
        out.push_back(0);   // r3 is unused padding
        call("pixel_draw");
    }
    // memcpy(dst, src, length): QR8 = dst, src, length, pad.
    void emit_memcpy(const StmtP& s) {
        if (s->args.size() != 3) { report_error("memcpy expects destination, source, and byte count", "E101"); return; }
        uint32_t address = 0;
        std::string found;
        if (!find_addr("memcpy_length_rn/8", address, found)) {
            report_error("memcpy is not supported by the " + std::string(db.model) +
                         " gadget table", "E102");
            return;
        }
        call("pop qr8");
        for (int i = 0; i < 3; i++) emit_le(eval(s->args[i], log), 2);
        emit_le(0, 2);   // pad
        call("memcpy_length_rn/8");
    }
    // strcpy(dst, src): XR0 = dst, src.
    void emit_strcpy(const StmtP& s) {
        if (s->args.size() != 2) { report_error("strcpy expects destination and source", "E101"); return; }
        call("pop xr0");
        emit_le(eval(s->args[0], log), 2);
        emit_le(eval(s->args[1], log), 2);
        // The 580 table has both `BL strcpy` (203CC) and `strcpy` (0E5C8);
        // the community loops use the BL variant.  The 880 only has strcpy.
        call(db.find_gadget("bl_strcpy") != 0xFFFFFFFFu ? "bl_strcpy" : "strcpy");
    }
    void emit_strcat(const StmtP& s) {
        if (s->args.size() != 2) { report_error("str_cat expects destination and source", "E101"); return; }
        call("pop xr0");
        emit_le(eval(s->args[0], log), 2);
        emit_le(eval(s->args[1], log), 2);
        call(db.find_gadget("bl_strcat") != 0xFFFFFFFFu ? "bl_strcat" : "strcat");
    }
    void emit_strlen(const StmtP& s) {
        if (s->args.size() != 1) { report_error("str_len expects a string address", "E101"); return; }
        call("setlr");
        call("pop er0");
        emit_le(eval(s->args[0], log), 2);
        call("strlen");
    }
    // set_byte(addr, value): XR0 = addr, value, 0; [er0] = r2.
    void emit_set_byte(const StmtP& s) {
        if (s->args.size() != 2) { report_error("set_byte expects address and value", "E101"); return; }
        const uint32_t addr = eval(s->args[0], log);
        const uint32_t value = eval(s->args[1], log);
        if (value > 0xFF)
            log += "  ; warning [W003]: byte value " + std::to_string(value) + " is truncated\n";
        call("pop xr0");
        emit_le(addr, 2);
        out.push_back((uint8_t)(value & 0xFF));
        out.push_back(0);
        call("[er0]=r2");
    }
    // set_word(addr, value): XR0 = addr, value; [er0] = er2.
    void emit_set_word(const StmtP& s) {
        if (s->args.size() != 2) { report_error("set_word expects address and value", "E101"); return; }
        // [er0]=er2,rt returns through LR, which a previous BL may have lost.
        call("setlr");
        call("pop xr0");
        emit_le(eval(s->args[0], log), 2);
        emit_le(eval(s->args[1], log), 2);
        call("[er0]=er2,rt");
    }
    // add_word(addr, delta): ER2 = delta, ER8 = addr, [er8] += er2.
    void emit_add_word(const StmtP& s) {
        if (s->args.size() != 2) { report_error("add_word expects address and delta", "E101"); return; }
        uint32_t address = 0;
        std::string found;
        if (!find_addr("[er8]+=er2,pop xr8", address, found)) {
            report_error("add_word is not supported by the " + std::string(db.model) +
                         " gadget table", "E102");
            return;
        }
        call("pop er2");
        emit_le(eval(s->args[1], log), 2);
        call("pop er8");
        emit_le(eval(s->args[0], log), 2);
        call("[er8]+=er2,pop xr8");
        out.push_back(0x30);   // the gadget pops XR8 from the chain
        out.push_back(0x30);
        out.push_back(0x30);
        out.push_back(0x30);
    }
    void stmt(const StmtP& s) {
        switch (s->k) {
            case Stmt::Assign: {
                if (s->key_assign) {
                    auto call = std::make_shared<Stmt>();
                    call->name = s->name;
                    call->args = s->args;
                    emit_getkey(call);
                    alloc[s->lhs] = key_slot;
                    log += "  ; " + s->lhs + " -> key slot " + hex4(key_slot) + "\n";
                    return;
                }
                if (is_register(s->lhs)) {
                    call("pop " + lower(s->lhs));
                    emit_le(eval(s->rhs, log), reg_size(s->lhs));
                } else {
                    uint32_t v = eval(s->rhs, log);
                    uint32_t addr = alloc_var(s->lhs);
                    log += "  ; " + s->lhs + " @ " + hex4(addr) + " = " + std::to_string(v) + "\n";
                    emit_word_store(addr, v);
                }
                return;
            }
            case Stmt::Call: {
                std::string key = lower(s->name);
                // The text/graphics builtins have their own argument ABI and
                // are emitted by hand; everything else goes through the
                // generic "call then arguments" path.
                if (key == "print" || key == "print_line") { emit_print(s, false); return; }
                if (key == "print_addr" || key == "line_print") { emit_print_addr(s); return; }
                if (key == "print_small") { emit_print(s, true); return; }
                if (key == "line" || key == "draw_line") {
                    emit_line(s);
                    return;
                }
                if (key == "rect" || key == "draw_rect") { emit_rect(s); return; }
                if (key == "bitmap" || key == "draw_bitmap") { emit_bitmap(s); return; }
                if (key == "key" || key == "key_scan" || key == "read_key") { emit_key(s); return; }
                if (key == "getkey" || key == "get_key" ||
                    key == "getkeycode" || key == "get_keycode" ||
                    key == "getscancode_nodelay" || key == "getscancode" ||
                    key == "getscankey") { emit_getkey(s); return; }
                if (key == "restore_payload") {
                    // The calculator OS overwrites the execution copy at D730
                    // while it services getscancode/getkey between key events.
                    // Refresh it from the backup on every loop iteration.
                    call("pop xr0");
                    out.push_back((uint8_t)(home & 0xFF));
                    out.push_back((uint8_t)((home >> 8) & 0xFF));
                    out.push_back((uint8_t)(data_home & 0xFF));
                    out.push_back((uint8_t)((data_home >> 8) & 0xFF));
                    emit_gadget(out, 0x09451);
                    out.push_back(0xFE);
                    out.push_back(0x01);
                    log += "  ; restore_payload: refresh execution copy from backup\n";
                    return;
                }
                if (key == "loop_restore") {
                    // Loop-safe counterpart of restore(): setlr repairs LR,
                    // refresh the execution copy, then jump back to the input
                    // read label through the sp=er14 pivot.
                    call("setlr");
                    call("pop xr0");
                    out.push_back((uint8_t)(home & 0xFF));
                    out.push_back((uint8_t)((home >> 8) & 0xFF));
                    out.push_back((uint8_t)(data_home & 0xFF));
                    out.push_back((uint8_t)((data_home >> 8) & 0xFF));
                    emit_gadget(out, 0x09451);
                    out.push_back(0xFE);
                    out.push_back(0x01);
                    call("pop er14");
                    const size_t target_pos = out.size();
                    out.push_back(0);
                    out.push_back(0);
                    patches.push_back({target_pos, "read_input", -2});
                    call("sp = er14,pop er14");
                    log += "  ; loop_restore: repair LR, refresh payload, loop to read_input\n";
                    return;
                }
                if (key == "keytable" || key == "table") { emit_keytable(s); return; }
                if (key == "keytable4") { emit_keytable4(s); return; }
                if (key == "delay" || key == "sleep") { emit_delay(s); return; }
                if (key == "calc_func" || key == "calc") { emit_calc(s); return; }
                if (key == "num_to_str") { emit_num_to_str(s); return; }
                if (key == "pixel" || key == "draw_pixel") { emit_pixel(s); return; }
                if (key == "memcpy" || key == "mem_copy") { emit_memcpy(s); return; }
                if (key == "strcpy" || key == "str_copy") { emit_strcpy(s); return; }
                if (key == "strcat" || key == "str_cat") { emit_strcat(s); return; }
                if (key == "strlen" || key == "str_len") { emit_strlen(s); return; }
                if (key == "set_byte" || key == "poke") { emit_set_byte(s); return; }
                if (key == "set_word" || key == "poke_word") { emit_set_word(s); return; }
                if (key == "add_word" || key == "add16") { emit_add_word(s); return; }
                // Relocation expressions are emitted by the RSC backend;
                // they are not gadget calls.
                if (key == "eval" || key == "adr") return;
                if (key == "pr_org" || key == "pr_backup" || key == "pr_length" ||
                    key == "memcpy_auto_jump" || key == "sizeof") return;
                emit_generic_call(s);
                return;
            }
            case Stmt::EmitExpr:
                // The RSC backend emits relocation expressions.
                return;
            case Stmt::If: {
                int c = eval_cond(s->cond);
                if (c == 0) { for (auto& x : s->else_b) stmt(x); return; }
                if (c == 1) { for (auto& x : s->then_b) stmt(x); return; }
                report_error("dynamic if conditions are not supported by the ROP chain backend; use keytable() or explicit gadget flow", "E105");
                return;
            }
            case Stmt::While: {
                std::string lp = "loop_" + std::to_string(out.size());
                std::string en = "end_" + std::to_string(out.size());
                labels[lp] = out.size();
                log += "; " + lp + "\n";
                int c = eval_cond(s->cond);
                if (c == 0) { labels[en] = out.size(); log += "  ; while false\n"; return; }
                if (c == 2) {
                    report_error("dynamic while conditions are not supported by the ROP chain backend; use labels and gadget flow", "E105");
                    return;
                }
                for (auto& x : s->body) stmt(x);
                if (body_has_blocking_key(s->body))
                    emit_restore_to(labels[lp]);
                else
                    jump_label(lp, "goto " + lp);
                labels[en] = out.size();
                log += "; " + en + "\n";
                return;
            }
            case Stmt::For: {
                if (s->init) stmt(s->init);
                std::string lp = "for_" + std::to_string(out.size());
                std::string en = "for_end_" + std::to_string(out.size());
                labels[lp] = out.size();
                int c = s->cond ? eval_cond(s->cond) : 1;
                if (c == 2) {
                    report_error("dynamic for-loop conditions are not supported by the ROP chain backend", "E105");
                    return;
                }
                if (c != 0) {
                    for (auto& x : s->body) stmt(x);
                    if (s->step) stmt(s->step);
                    if (body_has_blocking_key(s->body))
                        emit_restore_to(labels[lp]);
                    else
                        jump_label(lp, "goto " + lp);
                }
                labels[en] = out.size();
                return;
            }
            case Stmt::Goto: jump_label(s->name, "goto " + s->name); return;
            case Stmt::Label:
                if (!explicit_labels.insert(s->name).second) {
                    report_error("duplicate label '" + s->name + "'", "E107");
                    return;
                }
                labels[s->name] = out.size();
                log += "; " + s->name + "\n";
                return;
            case Stmt::Asm:
                for (auto& l : s->asm_lines) {
                    log += "  ; asm " + l + "\n";
                    std::string k = lower(l);
                    // A raw asm getkey also leaves a key word in ER0, so a
                    // following keytable() should not warn W004.
                    if (k.find("getkey") != std::string::npos ||
                        k.find("getkeycode") != std::string::npos)
                        has_key_slot = true;
                    uint32_t a = 0; std::string f;
                    if (find_addr(k, a, f)) { call(k); continue; }
                    if (k.rfind("0x", 0) == 0 || k.rfind("hex ", 0) == 0) {
                        std::string h = k.rfind("hex ", 0) == 0 ? k.substr(4) : k.substr(2);
                        h.erase(std::remove_if(h.begin(), h.end(), [](unsigned char c) { return !std::isxdigit(c); }), h.end());
                        for (size_t i = 0; i + 1 < h.size(); i += 2)
                            out.push_back((uint8_t)std::strtoul(h.substr(i, 2).c_str(), nullptr, 16));
                    }
                }
                return;
            case Stmt::Raw: {
                std::string k = lower(s->raw);
                uint32_t a = 0; std::string f;
                if (find_addr(k, a, f)) { call(k); return; }
                if (k.rfind("0x", 0) == 0 || k.rfind("hex ", 0) == 0) {
                    std::string h = k.rfind("hex ", 0) == 0 ? k.substr(4) : k.substr(2);
                    h.erase(std::remove_if(h.begin(), h.end(), [](unsigned char c) {
                        return !std::isxdigit(c);
                    }), h.end());
                    for (size_t i = 0; i + 1 < h.size(); i += 2)
                        out.push_back((uint8_t)std::strtoul(h.substr(i, 2).c_str(), nullptr, 16));
                    return;
                }
                call(k);
                return;
            }
            case Stmt::Return: log += "  ; return\n"; call("rt"); return;
        }
    }
    static std::string hex4(uint32_t v) { char b[8]; std::snprintf(b, sizeof b, "%04X", v); return b; }
    static std::string hex2(uint32_t v) { char b[8]; std::snprintf(b, sizeof b, "%02X", v & 0xFF); return b; }
    static std::string hex5(uint32_t v) { char b[8]; std::snprintf(b, sizeof b, "%05X", v); return b; }
    static std::string lhex4(uint32_t v) {
        std::string s = hex4(v);
        for (auto& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    }
    static std::string byte_hex(uint8_t v) {
        char b[4]; std::snprintf(b, sizeof b, "%02x", v); return b;
    }
    // The raw KI/KO word of a key table entry, spelled the way the hand
    // written sources spell it.
    static std::string key_name(uint32_t key) {
        switch (key) {
            case 0x0480: return "KEY_UP";
            case 0x0840: return "KEY_DOWN";
            case 0x0440: return "KEY_LEFT";
            case 0x0880: return "KEY_RIGHT";
            default: break;
        }
        return std::string();
    }

    // ------------------------------------------------------------ asm listing
    // The .asm listing is written in the community "wiz rop dsl" source style:
    //
    //   section.main
    //   org 0xd730
    //   backup 0xe9e0
    //
    //   lbl main
    //       setlr
    //       setsfr
    //       pop xr0
    //       hex 01 30
    //       eval(adr(str_1)+dist.main)
    //       printline
    //       render
    //   ...
    //   lbl keytable_1
    //       KEY_UP
    //       adr(up) - 2
    //
    // Gadget words keep their mnemonic, data stays `hex`, and a data word that
    // is a known address is printed as `adr(label)` / `adr(label) - 2` (code
    // targets) or `eval(adr(label)+dist.main)` (string-pool pointers), which
    // is the spelling the hand written ROP sources use.
    std::string asm_listing() const {
        // Best label name for each payload offset.
        auto is_generated = [](const std::string& n) {
            return n.rfind("loop_", 0) == 0 || n.rfind("end_", 0) == 0 ||
                   n.rfind("for_", 0) == 0;
        };
        std::map<size_t, std::string> at;
        for (const auto& kv : labels) {
            auto it = at.find(kv.second);
            if (it == at.end()) { at[kv.second] = kv.first; continue; }
            const bool gen_new = is_generated(kv.first), gen_old = is_generated(it->second);
            if (gen_new != gen_old ? gen_old : kv.first.size() < it->second.size())
                it->second = kv.first;
        }
        for (const auto& kv : data_labels) {
            if (!at.count(kv.first)) at[kv.first] = kv.second;
        }

        // Values whose data word is an address of a label.  Code lives at
        // home; the string pool is referenced through the injected copy.
        std::map<uint32_t, std::string> expr;
        auto add_expr = [&](uint32_t v, const std::string& e) { expr.emplace(v, e); };
        for (const auto& kv : at) {
            const size_t off = kv.first;
            const std::string& name = kv.second;
            if (off < str_start) {
                add_expr(home + (uint32_t)off, "adr(" + name + ")");
                if (off >= 2) add_expr(home + (uint32_t)off - 2, "eval(adr(" + name + ") - 2)");
            } else {
                add_expr(data_home + (uint32_t)off, "eval(adr(" + name + ")+dist.main)");
            }
        }
        auto word_at = [&](size_t p) -> uint32_t {
            return (uint32_t)out[p] | ((uint32_t)out[p + 1] << 8);
        };

        // Chain words by offset, for the walk below.
        std::map<size_t, const ChainRow*> row_at;
        for (const auto& r : rows) row_at[r.offset] = &r;

        std::string s;
        s += "# wiz rop asm listing\n";
        s += "# payload " + std::to_string(out.size()) + " bytes, injected @ " + hex4(data_home) +
             ", executed @ " + hex4(home) + " (dist.main = " + hex4(data_home - home) + ")\n";
        s += "@section.main at 0x" + lhex4(home) + " backup 0x" + lhex4(data_home) + "\n\n";

        auto line = [&](const std::string& text, const std::string& comment) {
            std::string l = "    " + text;
            if (!comment.empty()) {
                while (l.size() < 28) l += ' ';
                l += " # " + comment;
            }
            return l + "\n";
        };

        size_t i = 0;
        while (i < out.size()) {
            if (pad_size > 0 && i == pad_start) {
                s += "lbl pad\n";
                // Every byte has to be written out: the listing is meant to be
                // fed back into the assembler, and the null buffer is part of
                // the payload.
                for (size_t k = 0; k < (size_t)pad_size; k += 8) {
                    s += "    hex";
                    for (size_t m = k; m < std::min<size_t>(k + 8, (size_t)pad_size); ++m)
                        s += " 00";
                    if (k + 8 >= (size_t)pad_size)
                        s += "   # " + std::to_string(pad_size) + " zero bytes";
                    s += "\n";
                }
                break;
            }
            auto la = at.find(i);
            if (la != at.end()) {
                s += "lbl " + la->second + "\n";
                auto cm = data_comments.find(i);
                if (cm != data_comments.end() && !cm->second.empty())
                    s += "    #" + cm->second + "\n";
            }
            auto ra = row_at.find(i);
            if (ra != row_at.end()) {
                const ChainRow& g = *ra->second;
                std::string mn;
                switch (g.kind) {
                    case GKind::Pop: mn = "pop " + g.name; break;
                    case GKind::SetlrPc: mn = "setlr_pc"; break;
                    default: mn = g.name; break;
                }
                if (mn.empty()) mn = "call 0x" + hex5(g.addr);
                s += line(mn, hex5(g.addr));
                i += 4;
                continue;
            }
            // Plain data: stop at the next gadget or label.
            size_t limit = out.size();
            if (pad_size > 0 && pad_start > i) limit = std::min(limit, pad_start);
            auto nr = row_at.upper_bound(i);
            if (nr != row_at.end()) limit = std::min(limit, nr->first);
            auto nl = at.upper_bound(i);
            if (nl != at.end()) limit = std::min(limit, nl->first);
            if (limit > i + 2 && limit - i > 8) limit = i + 8;
            // A key table entry's KI/KO word: raw bytes, with the community
            // key name as a comment.  The hex keeps the listing byte exact
            // even when the assembler's KEY_xx values are unknown.
            auto kw = key_words.find(i);
            if (kw != key_words.end() && i + 2 <= limit) {
                const std::string kn = key_name(kw->second);
                if (!kn.empty()) {
                    s += line("hex " + byte_hex(out[i]) + " " + byte_hex(out[i + 1]), kn);
                    i += 2;
                    continue;
                }
            }
            // A whole annotated address word.
            if (i + 2 <= limit) {
                auto e = expr.find(word_at(i));
                if (e != expr.end()) {
                    s += line(e->second, hex4(word_at(i)));
                    i += 2;
                    continue;
                }
            }
            size_t n = 1;
            while (n < limit - i) {
                if (n % 2 == 0 && n + 2 <= limit - i && expr.count(word_at(i + n))) break;
                n++;
            }
            s += "    hex";
            for (size_t k = 0; k < n; k++) s += " " + byte_hex(out[i + k]);
            s += "\n";
            i += n;
        }
        // Labels that point at the end of the payload.
        for (auto it = at.lower_bound(i); it != at.end(); ++it)
            s += "lbl " + it->second + "\n";
        return s;
    }

    RopResult run(const Program& prog) {
        RopResult r;
        home = prog.has_org ? prog.org : 0xE9E0;
        bool has_lr_setup = false;
        bool has_sfr_setup = false;
        for (const auto& f : prog.funcs) {
            for (const auto& s : f.body) {
                if (s->k != Stmt::Call) continue;
                const std::string n = lower(s->name);
                has_lr_setup = has_lr_setup || n == "setlr_pc" || n == "setlr";
                has_sfr_setup = has_sfr_setup || n == "setsfr";
            }
        }
        // Names must be unique: a second global would silently share the first
        // one's address, and a second function would shadow the first body.
        {
            std::set<std::string> seen_globals;
            for (const auto& g : prog.globals)
                if (!seen_globals.insert(g.name).second)
                    report_error("duplicate global '" + g.name + "'", "E109");
            std::set<std::string> seen_funcs;
            for (const auto& f : prog.funcs)
                if (!f.name.empty() && !seen_funcs.insert(f.name).second)
                    report_error("duplicate function '" + f.name + "'", "E110");
        }
        // This is the exact hdcompiler/RAC preamble.  setlr_pc is a different
        // gadget and does not reproduce the working RAC chain's startup.
        // The first function starts at offset 0, so its label goes before the
        // injected preamble and the listing shows `lbl main` at the section
        // start, like the community sources.
        if (!prog.funcs.empty() && !labels.count(prog.funcs.front().name))
            labels[prog.funcs.front().name] = out.size();
        if (!has_lr_setup) call("setlr");
        if (!has_sfr_setup) call("setsfr");
        for (auto& g : prog.globals) {
            uint32_t a = g.has_addr ? g.addr : alloc_var(g.name);
            alloc[g.name] = a;
            const uint32_t initial = g.has_init ? g.init : 0;
            log += "  ; global " + g.name + " @ " + hex4(a) + " = " + std::to_string(initial) + "\n";
            emit_word_store(a, initial);
        }
        for (auto& f : prog.funcs) {
            log += "; func " + f.name + "\n";
            if (!labels.count(f.name)) labels[f.name] = out.size();
            for (auto& s : f.body) stmt(s);
        }
        call("brk"); // halt after main: without it the chain runs into the
                     // string pool and the calculator resets.
        // Append cmp_ea tables.  They are part of the payload and the launcher
        // copies them together with the code, so their addresses use the
        // execution address (home), just like the community `adr_of table`.
        for (size_t ti = 0; ti < key_tables.size(); ++ti) {
            auto& t = key_tables[ti];
            const uint32_t base = home + (uint32_t)out.size();
            out[t.addr_pos] = (uint8_t)(base & 0xFF);
            out[t.addr_pos + 1] = (uint8_t)((base >> 8) & 0xFF);
            log += "  ; keytable @ [" + hex4(base) + "]\n";
            data_labels[out.size()] = "keytable_" + std::to_string(ti + 1);
            rsc_item(RopRscItem::Kind::Word, t.addr_pos,
                     "adr(keytable_" + std::to_string(ti + 1) + ")");
            for (const auto& e : t.entries) {
                key_words[out.size()] = e.key;
                emit_le(e.key, 2);
                if (t.wide || e.wide) {
                    // 4-word (key, marker, param, target) community ABI.
                    emit_le(e.marker, 2);
                    emit_le(e.param, 2);
                }
                size_t pos = out.size();
                out.push_back(0);
                out.push_back(0);
                patches.push_back({pos, e.label, t.wide ? (int32_t)-62 : (int32_t)-2});
            }
        }
        // append string pool
        str_start = out.size();
        for (size_t si = 0; si < str_pool.size(); ++si) {
            auto& sp = str_pool[si];
            size_t off = out.size();
            out.insert(out.end(), sp.second.begin(), sp.second.end());
            uint32_t target = data_home + (uint32_t)off;
            out[sp.first] = (uint8_t)(target & 0xFF);
            out[sp.first + 1] = (uint8_t)((target >> 8) & 0xFF);
            log += "  ; str pool -> [" + hex4(target) + "] " + std::to_string(sp.second.size()) + " bytes\n";
            data_labels[off] = "str_" + std::to_string(si + 1);
            rsc_item(RopRscItem::Kind::Word, sp.first,
                     "eval(adr(str_" + std::to_string(si + 1) + ")+dist.main)");
            auto txt = str_text.find(sp.first);
            if (txt != str_text.end()) {
                data_comments[off] = " \"" + txt->second + "\"";
                // The trailing NUL is a separate `hex 00`; `length` is the
                // encoded text length, not including it.
                if (rsc_literal_ok(txt->second))
                    rsc_item(RopRscItem::Kind::Literal, off, txt->second,
                             sp.second.size() - 1);
            }
        }
        // patch gotos
        for (auto& p : patches) {
            auto it = labels.find(p.label);
            if (it == labels.end()) {
                report_error("undefined label '" + p.label + "' (used by goto or keytable)",
                             "E108");
                continue;
            }
            uint32_t target = home + (uint32_t)it->second;
            // Legacy 2-word tables and goto use -2 (sp=er6,pop er8).
            // The 4-word community keytable ABI (sp=er4,+32h,pop xr4,qr8)
            // needs -62 because LEAVE pops 12 registers/words.
            target = (uint32_t)((int64_t)target + p.bias);
            out[p.pos] = (uint8_t)(target & 0xFF);
            out[p.pos + 1] = (uint8_t)((target >> 8) & 0xFF);
            rsc_item(RopRscItem::Kind::Word, p.pos,
                     "eval(adr(" + lower(p.label) + ") - " + std::to_string(-p.bias) + ")");
            log += "  ; patch " + p.label + " -> [" + hex4(target) + "]\n";
        }
        if (!key_call_sites.empty()) {
            Assembler as("nX-U16/100");
            auto img = as.assemble(std::string("ORG 0\n") + kRopKeyAsm);
            key_routine_offset = (int)out.size();
            uint32_t routine_size = 0;
            for (const auto& kv : img)
                if (kv.first + 1 > routine_size) routine_size = kv.first + 1;
            for (uint32_t a = 0; a < routine_size; a++)
                out.push_back(img.count(a) ? img[a] : 0);
            uint32_t addr = home + (uint32_t)key_routine_offset;
            for (size_t pos : key_call_sites) {
                out[pos] = (uint8_t)(addr & 0xFF);
                out[pos + 1] = (uint8_t)((addr >> 8) & 0xFF);
                out[pos + 2] = chain_segment(addr);
                out[pos + 3] = kChainVariantCall;
                rsc_item(RopRscItem::Kind::Word, pos, "adr(__rop_key)");
            }
            rsc_item(RopRscItem::Kind::Label, (size_t)key_routine_offset, "__rop_key");
            log += "  ; __rop_key matrix scan @ " + hex4(addr) + "\n";
        }
        if (prog.funcs.empty()) report_error("no function found in ROP source", "E106");
        // A ROP payload always ends with a null buffer.  The community
        // programs rely on it: the copy performed by the launcher moves a
        // fixed number of bytes, and the trailing zeros keep the chain from
        // running into whatever the calculator has in RAM after the program.
        // 256 bytes is the default; `#pad N` sets another size and `#nopad`
        // turns the buffer off.
        if (pad_size > 0) {
            pad_start = out.size();
            out.insert(out.end(), (size_t)pad_size, (uint8_t)0);
            log += "  ; null buffer: " + std::to_string(pad_size) + " bytes\n";
        }
        {
            const uint32_t restore_code = out.size() <= 0x1FEu ? 1u
                : (out.size() <= 0x2FEu ? 2u : 3u);
            for (size_t pos : restore_len_pos)
                if (pos + 1 < out.size()) out[pos + 1] = (uint8_t)restore_code;
        }
        r.ok = !failed;
        if (failed) r.error = first_error.empty() ? "ROP compilation failed" : first_error;
        // Labels for the RAC source.  Every known label is emitted (RAC labels
        // do not add bytes), so a hand-edited .rsc keeps the same names.
        {
            std::set<std::string> seen;
            for (const auto& it : rsc_items)
                if (it.kind == RopRscItem::Kind::Label) seen.insert(it.text);
            auto add_label = [&](size_t off, const std::string& name) {
                const std::string n = lower(name);
                if (off > out.size() || n.empty() || !seen.insert(n).second) return;
                rsc_item(RopRscItem::Kind::Label, off, n);
            };
            for (const auto& kv : labels) add_label(kv.second, kv.first);
            for (const auto& kv : data_labels) add_label(kv.first, kv.second);
        }
        std::stable_sort(rsc_items.begin(), rsc_items.end(),
                         [](const RopRscItem& a, const RopRscItem& b) {
                             if (a.offset != b.offset) return a.offset < b.offset;
                             return (int)a.kind < (int)b.kind;
                         });
        // The source-style listing comes first, the notes follow.  It has to
        // be built before `out` is moved into the result.
        const std::string listing = asm_listing();
        r.bytes = std::move(out);
        r.base = home;
        r.exec = home;
        r.rsc = std::move(rsc_items);
        r.log = listing;
        if (!log.empty()) {
            // The notes are comments in the same source: `#`, not `;`.
            std::string notes;
            std::istringstream in(log);
            std::string line;
            while (std::getline(in, line)) {
                const size_t k = line.find_first_not_of(" \t");
                if (k != std::string::npos && line[k] == ';') line[k] = '#';
                notes += line + "\n";
            }
            r.log += "\n# ---- notes ----\n" + notes;
        }
        return r;
    }
};

enum class LauncherKind { Common, Simple };

struct LauncherOpts {
    LauncherKind kind = LauncherKind::Common;
    uint32_t base = 0x8154;     // where the launcher bytes are placed
    bool has_base = false;
    uint32_t length = 2;        // RAC 580 launcher size code: 1 short, 2 medium, 3 long
    uint32_t backup = 0;        // 0 = use the payload base (#org)
    uint32_t main = 0xD730;     // 580 address the payload is copied to
    bool has_length = false;
    bool has_backup = false;
    bool has_main = false;
};

[[noreturn]] void directive_error(int line_no, const std::string& name,
                                  const std::string& msg, const std::string& code) {
    throw std::runtime_error(fmt("line %d: #%s: %s [%s]", line_no, name.c_str(), msg.c_str(),
                                 code.c_str()));
}

uint32_t directive_u32(int line_no, const std::string& name, const std::string& text,
                       bool allow_bare_hex) {
    unsigned long v = 0;
    std::string err;
    if (!parse_directive_number(text, v, err, allow_bare_hex))
        directive_error(line_no, name, err, "preproc.directive-argument");
    if (v > 0xFFFFu)
        directive_error(line_no, name, "value does not fit in 16 bits",
                        "preproc.directive-argument");
    return (uint32_t)v;
}

uint32_t parse_length(int line_no, const std::string& a) {
    const std::string l = lower(a);
    if (l == "short" || l == "small") return 1;
    if (l == "medium" || l == "mid") return 2;
    if (l == "long" || l == "large") return 3;
    uint32_t v = directive_u32(line_no, "launcher", a, false);
    if (v < 1 || v > 3)
        directive_error(line_no, "launcher", "length must be short, medium, long, 1, 2 or 3",
                        "preproc.directive-argument");
    return v;
}

std::string strip_directives(std::string src, std::string& model, uint32_t& org, bool& has_org,
                             LauncherOpts& lopts, int& pad, const Target& tg) {
    std::string out;
    std::istringstream in(src);
    std::string line;
    int lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        size_t i = line.find_first_not_of(" \t");
        if (i != std::string::npos && line[i] == '#') {
            std::string text = line.substr(i + 1);
            const size_t comment = text.find("//");
            if (comment != std::string::npos) text = text.substr(0, comment);
            std::istringstream ls(text);
            std::string d;
            ls >> d;
            const std::string dlow = lower(d);
            const DirectiveInfo* info = find_directive(dlow, DirectiveContext::Rop);
            if (!info) {
                std::string hit = closest_match(dlow, directive_names(DirectiveContext::Rop));
                std::string hint =
                    hit.empty() ? std::string() : " (did you mean '#" + hit + "'?)";
                directive_error(lineno, d,
                                "unknown ROP directive '#" + d + "'" + hint,
                                "preproc.unknown-directive");
            }
            if (dlow == "for") {
                std::string m;
                if (!(ls >> m))
                    directive_error(lineno, d,
                                    "expected a model (e.g. 580, 880, cy23d, 991cnx_vf)",
                                    "preproc.directive-argument");
                std::string canon;
                if (!canonical_target_name(m, canon)) {
                    canon = rop_model::canonical_id(m);
                    if (canon.empty())
                        directive_error(lineno, d,
                                        "unknown model '" + m +
                                            "' (add tools/rac-compiler/<model>/config.json)",
                                        "preproc.directive-argument");
                }
                std::string extra;
                if (ls >> extra)
                    directive_error(lineno, d, "only one target is allowed in a ROP source",
                                    "preproc.directive-argument");
                model = canon;
            } else if (dlow == "org") {
                std::string a;
                if (!(ls >> a))
                    directive_error(lineno, d, "expected an address",
                                    "preproc.directive-argument");
                org = directive_u32(lineno, d, a, true);
                std::string why;
                if (!rop_placement_ok(org, 0, tg, &why))
                    directive_error(lineno, d, fmt("#org %04X: %s", org, why.c_str()),
                                    "rop.placement-forbidden");
                has_org = true;
                std::string extra;
                if (ls >> extra)
                    directive_error(lineno, d, "unexpected text after the address",
                                    "preproc.directive-argument");
            } else if (dlow == "pad" || dlow == "nopad") {
                if (dlow == "nopad") {
                    std::string extra;
                    if (ls >> extra)
                        directive_error(lineno, d, "#nopad takes no argument",
                                        "preproc.directive-argument");
                    pad = 0;
                } else {
                    std::string a;
                    if (!(ls >> a))
                        directive_error(lineno, d, "expected a size",
                                        "preproc.directive-argument");
                    pad = (int)directive_u32(lineno, d, a, false);
                    std::string extra;
                    if (ls >> extra)
                        directive_error(lineno, d, "unexpected text after the size",
                                        "preproc.directive-argument");
                }
            } else if (dlow == "launcher") {
                std::string a;
                if (!(ls >> a)) {
                    lopts.kind = LauncherKind::Common;
                } else {
                    const std::string al = lower(a);
                    if (al == "common" || al == "shared" || al == "chung") {
                        lopts.kind = LauncherKind::Common;
                    } else if (al == "simple" || al == "stub") {
                        lopts.kind = LauncherKind::Simple;
                    } else {
                        // Legacy: `#launcher 8154` places the simple stub.
                        lopts.kind = LauncherKind::Simple;
                        lopts.base = directive_u32(lineno, d, a, true);
                        lopts.has_base = true;
                    }
                }
                if (lopts.kind == LauncherKind::Common) {
                    std::string v;
                    if (ls >> v) { lopts.length = parse_length(lineno, v); lopts.has_length = true; }
                    if (ls >> v) { lopts.backup = directive_u32(lineno, d, v, true); lopts.has_backup = true; }
                    if (ls >> v) { lopts.main = directive_u32(lineno, d, v, true); lopts.has_main = true; }
                } else {
                    std::string v;
                    if (ls >> v) { lopts.base = directive_u32(lineno, d, v, true); lopts.has_base = true; }
                }
                std::string why;
                const uint32_t copy_len = lopts.length == 1 ? 0x1FEu
                                        : lopts.length == 2 ? 0x2FEu : 0x3FEu;
                if (lopts.has_base && !rop_launcher_ok(lopts.base, 36, tg, &why))
                    directive_error(lineno, d, fmt("#launcher %04X: %s", lopts.base, why.c_str()),
                                    "rop.placement-forbidden");
                if (lopts.has_backup && !rop_placement_ok(lopts.backup, copy_len, tg, &why))
                    directive_error(lineno, d, fmt("backup %04X: %s", lopts.backup, why.c_str()),
                                    "rop.placement-forbidden");
                if (lopts.has_main && !rop_placement_ok(lopts.main, copy_len, tg, &why))
                    directive_error(lineno, d, fmt("main %04X: %s", lopts.main, why.c_str()),
                                    "rop.placement-forbidden");
                std::string extra;
                if (ls >> extra)
                    directive_error(lineno, d, "unexpected text after the launcher options",
                                    "preproc.directive-argument");
            } else if (dlow == "rop") {
                std::string extra;
                if (ls >> extra)
                    directive_error(lineno, d, "#rop takes no argument",
                                    "preproc.directive-argument");
            }
            out += "\n";
            continue;
        }
        out += line + "\n";
    }
    return out;
}

// The ROP backend shares the CWiz gadget emitter, but the editor/CLI also lets
// users choose Wiz's indentation-based syntax. Translate that small statement
// subset into the parser's C-like syntax instead of silently treating `.wz` as
// CWiz. The generated form is intentionally simple; unsupported dynamic flow
// is rejected later by the emitter rather than producing a misleading chain.
std::string wiz_rop_to_cwiz(const std::string& source) {
    std::string out;
    std::vector<int> blocks;
    auto trim = [](std::string s) {
        const size_t first = s.find_first_not_of(" \t\r");
        if (first == std::string::npos) return std::string();
        const size_t last = s.find_last_not_of(" \t\r");
        return s.substr(first, last - first + 1);
    };
    auto spaces = [](const std::string& s) {
        int n = 0;
        for (char c : s) {
            if (c == ' ') n++;
            else if (c == '\t') n += 4;
            else break;
        }
        return n;
    };
    auto convert_expr = [](std::string s) {
        s = replace_all(s, " and ", " && ");
        s = replace_all(s, " or ", " || ");
        s = replace_all(s, "not ", "!");
        s = replace_all(s, "True", "1");
        s = replace_all(s, "False", "0");
        return s;
    };
    auto close_to = [&](int indent, bool include_equal) {
        while (!blocks.empty() && (include_equal ? blocks.back() >= indent : blocks.back() > indent)) {
            out += "}\n";
            blocks.pop_back();
        }
    };
    auto split_args = [&trim](const std::string& s) {
        std::vector<std::string> args;
        int depth = 0;
        size_t start = 0;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '(') depth++;
            else if (s[i] == ')') depth--;
            else if (s[i] == ',' && depth == 0) {
                args.push_back(s.substr(start, i - start));
                start = i + 1;
            }
        }
        args.push_back(s.substr(start));
        for (auto& a : args) a = trim(a);
        return args;
    };

    for (const std::string& raw : split(replace_all(source, "\r", ""), '\n')) {
        const int indent = spaces(raw);
        std::string line = trim(raw);
        if (line.empty()) continue;

        // Preserve ROP/backend directives, but drop ordinary Wiz comments.
        if (line[0] == '#') {
            const std::string d = lower(line);
            if (d == "#rop" || d.rfind("#for ", 0) == 0 || d.rfind("#org ", 0) == 0 ||
                d.rfind("#launcher", 0) == 0 || d.rfind("#pad", 0) == 0 || d == "#nopad")
                out += line + "\n";
            continue;
        }
        const size_t comment = line.find('#');
        if (comment != std::string::npos) line = trim(line.substr(0, comment));
        if (line.empty()) continue;

        if (line == "else:" || line.rfind("elif ", 0) == 0) {
            if (blocks.empty() || blocks.back() != indent)
                fail("Wiz ROP indentation: else/elif without matching if");
            out += "}\n";
            blocks.pop_back();
            if (line == "else:") out += "else {\n";
            else out += "else if (" + convert_expr(trim(line.substr(5, line.size() - 6))) + ") {\n";
            blocks.push_back(indent);
            continue;
        }
        close_to(indent, true);

        if (line.rfind("def ", 0) == 0 && line.back() == ':') {
            std::string sig = trim(line.substr(4, line.size() - 5));
            const size_t lp = sig.find('(');
            const size_t rp = sig.rfind(')');
            if (lp == std::string::npos || rp == std::string::npos || rp < lp)
                fail("Wiz ROP syntax: expected def name(...):");
            out += "void " + trim(sig.substr(0, lp)) + "(" + sig.substr(lp + 1, rp - lp - 1) + ") {\n";
            blocks.push_back(indent);
            continue;
        }
        if ((line.rfind("if ", 0) == 0 || line.rfind("while ", 0) == 0) && line.back() == ':') {
            const bool is_if = line.rfind("if ", 0) == 0;
            out += std::string(is_if ? "if (" : "while (") +
                   convert_expr(trim(line.substr(is_if ? 3 : 6, line.size() - (is_if ? 4 : 7)))) + ") {\n";
            blocks.push_back(indent);
            continue;
        }
        if (line.rfind("for ", 0) == 0 && line.back() == ':') {
            std::string spec = trim(line.substr(4, line.size() - 5));
            const size_t in = spec.find(" in range(");
            const size_t rp = spec.rfind(')');
            if (in == std::string::npos || rp == std::string::npos || rp < in)
                fail("Wiz ROP syntax: for-loops must use range(start, stop[, step])");
            const std::string var = trim(spec.substr(0, in));
            const auto args = split_args(spec.substr(in + 10, rp - (in + 10)));
            if (args.size() < 1 || args.size() > 3)
                fail("Wiz ROP syntax: range() expects one to three arguments");
            const std::string start = args.size() == 1 ? "0" : convert_expr(args[0]);
            const std::string stop = convert_expr(args.size() == 1 ? args[0] : args[1]);
            const std::string step = args.size() == 3 ? convert_expr(args[2]) : "1";
            const bool down = !step.empty() && step[0] == '-';
            out += "for (" + var + " = " + start + "; " + var + (down ? " > " : " < ") + stop + "; " +
                   var + (down ? " -= " : " += ") + (down ? step.substr(1) : step) + ") {\n";
            blocks.push_back(indent);
            continue;
        }
        if (line == "pass" || line.rfind("global ", 0) == 0) continue;
        if (line.back() == ':' && line.find_first_of(" \t") == std::string::npos) {
            out += line + "\n";  // ROP labels (e.g. `loop:`)
            continue;
        }
        out += convert_expr(line);
        if (out.back() != ';' && out.back() != '}' && out.back() != ':') out += ';';
        out += '\n';
    }
    close_to(-1, true);
    return out;
}

std::string hex_bytes(const std::vector<uint8_t>& bytes) {
    static const char* kDigits = "0123456789ABCDEF";
    std::string out;
    out.reserve(bytes.size() * 3);
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i) out.push_back(' ');
        out.push_back(kDigits[bytes[i] >> 4]);
        out.push_back(kDigits[bytes[i] & 0x0F]);
    }
    return out;
}

} // namespace

std::string rop_key_routine_asm() { return kRopKeyAsm; }

bool source_is_rop(const std::string& source) {
    std::istringstream in(source);
    std::string line;
    int depth = 0;
    bool active = true;
    bool found = false;
    while (std::getline(in, line)) {
        std::string t = strip(line);
        if (t.rfind("#if", 0) == 0) {
            bool cond = true;
            std::string rest = strip(t.substr(3));
            if (rest == "0") cond = false;
            active = active && cond;
            depth++;
            continue;
        }
        if (t.rfind("#else", 0) == 0) { active = !active; continue; }
        if (t.rfind("#elif", 0) == 0) { active = true; continue; }
        if (t.rfind("#endif", 0) == 0) {
            if (depth > 0) depth--;
            active = true;
            continue;
        }
        if (!active) continue;
        if (t == "#rop" || t.rfind("#rop ", 0) == 0 || t.rfind("#rop\t", 0) == 0) {
            // Exact directive token: "#rop is not a thing" is not a marker.
            std::string tail = strip(t.substr(4));
            if (tail.empty() || tail.rfind("//", 0) == 0) found = true;
        }
    }
    return found;
}

RopResult build_rop(const std::string& source, const std::string& model,
                    const std::string& language, const std::string& target) {
    RopResult r;
    r.model = rop_canonical_model(model);
    try {
        // C-RAM-37: resolve the RAM map from --target when supplied.  Section
        // selection stays MODEL-based (580 -> cw) for shipped #for sources.
        // Newly discovered models fall back to their family's target.
        const Target& tg = rop_target_for(model, target);
        std::string m = r.model;
        uint32_t org = rop_default_org(r.model);
        bool has_org = false;
        LauncherOpts lopts;
        int pad = 256;  // null buffer appended to the payload
        const std::string selected =
            select_sections(normalize_section_headers(source), rop_target_for(m, std::string()));
        const std::string normalized = lower(language) == "wiz" ? wiz_rop_to_cwiz(selected) : selected;
        std::string body = strip_directives(normalized, m, org, has_org, lopts, pad, tg);
        r.model = m;
        Program prog = Parser(lex(body)).parse();
        if (prog.model.empty()) prog.model = m;
        if (!prog.model.empty()) {
            std::string pm = lower(prog.model);
            if (pm.find("880") != std::string::npos) r.model = "880";
            else if (pm.find("580") != std::string::npos) r.model = "580";
        }
        if (!has_org) org = rop_default_org(m);

        // C-RAM-37: check the SELECTED defaults as well as explicit #org pins.
        // For non-cwapp targets the guards are inert, so payload bytes are
        // unchanged; cwapp violations become hard errors before emission.
        std::string why;
        if (!rop_placement_ok(org, 0, tg, &why))
            throw std::runtime_error(fmt("line 0: #org %04X: %s [rop.placement-forbidden]",
                                         org, why.c_str()));

        // The 580 common launcher copies the injected payload before it lets
        // the chain run.  Absolute addresses emitted into the chain therefore
        // have to be based on the copy destination, not on the temporary
        // injection address.  880 common and the simple stub execute in place.
        const auto& model_desc = rop_desc(r.model);
        const uint32_t backup = lopts.has_backup ? lopts.backup : org;
        const uint32_t main = lopts.has_main ? lopts.main : model_desc.exec_main;
        const bool common = lopts.kind == LauncherKind::Common;
        // backup/main are copy-window addresses used by the common launcher
        // only; the simple stub executes in place and never touches them.
        if (common && !rop_placement_ok(backup, 0, tg, &why))
            throw std::runtime_error(fmt("line 0: backup %04X: %s [rop.placement-forbidden]",
                                         backup, why.c_str()));
        if (common && !rop_placement_ok(main, 0, tg, &why))
            throw std::runtime_error(fmt("line 0: main %04X: %s [rop.placement-forbidden]",
                                         main, why.c_str()));
        const bool common_copies = common && model_desc.exec_at_main;
        const uint32_t execution_org = common_copies ? main : (common ? backup : org);
        prog.org = execution_org;
        prog.has_org = true;
        Db db;
        load_model_db(db, r.model);
        Emitter em(db);
        em.data_home = common ? backup : org;
        em.pad_size = pad;
        r = em.run(prog);
        r.model = r.model.empty() ? m : r.model;
        // `base` is where the debugger writes the payload.  It is not
        // necessarily the address used for absolute pointers inside it.
        r.base = common ? backup : org;
        r.exec = execution_org;

        auto emit16 = [](std::vector<uint8_t>& out, uint32_t v) {
            out.push_back((uint8_t)(v & 0xFF));
            out.push_back((uint8_t)((v >> 8) & 0xFF));
        };

        // The common launcher is entered through the calculator's program
        // input area; the simple stub defaults to the historical 8154 entry.
        if (lopts.has_base)
            r.launcher_base = lopts.base;
        else
            r.launcher_base = rop_default_launcher_base(r.model);
        r.launcher_simple = lopts.kind == LauncherKind::Simple;
        const uint32_t length = lopts.length;
        // RAC length codes: 01 -> 0x01FE (510) bytes, 02 -> 0x02FE (766),
        // 03 -> 0x03FE (1022) bytes.
        const uint32_t code = length == 1 ? 1u : (length == 2 ? 2u : 3u);
        const uint32_t copy_len = (code << 8) | 0xFEu;

        // Every launcher address comes from the model descriptor or from the
        // model's gadget database.  The canonical 880 common launcher is
        //   FD 26 | backup - 2 | <translated `mov sp,er14; pop er14; pop pc`>
        // where the last word is `model_desc.pivot_addr` (880: 0x275C0, found
        // by disassembly signature in every other model).  The 580 family uses
        // the longer community "launcher chung" with role-based gadgets.
        std::string missing_gadget;
        auto launcher_gadget = [&](const char* name, uint32_t fallback) -> uint32_t {
            const uint32_t a = db.find_gadget(name);
            if (a == 0xFFFFFFFFu) {
                if (fallback == 0) {
                    if (missing_gadget.empty()) missing_gadget = name;
                    return 0;
                }
                return fallback;
            }
            return a;
        };

        if (lopts.kind == LauncherKind::Common) {
            for (uint8_t b : model_desc.trigger) r.launcher.push_back(b);
            if (!model_desc.exec_at_main) {
                // 880 family: in-place chain, the only gadget word is the
                // translated pivot (segment byte comes from emit_gadget).
                emit16(r.launcher, (backup - 2) & 0xFFFF);
                emit_gadget(r.launcher, model_desc.pivot_addr);
            } else {
                // 580 "launcher chung", byte for byte the community guide:
                //   FD 24 30 30 | pop qr0 | FE <code> | <src> | <dst> |
                //   <dst-2> | memcpy_indr | 30 30 | sp=er6,pop er8 (branch).
                emit_gadget(r.launcher, launcher_gadget("pop qr0", 0));
                r.launcher.push_back(0xFE);                       // length marker
                r.launcher.push_back((uint8_t)(code & 0xFF));     // 01/02/03
                emit16(r.launcher, backup);                       // source
                emit16(r.launcher, main);                         // destination
                emit16(r.launcher, (main - 2) & 0xFFFF);          // jump target
                emit_gadget(r.launcher, launcher_gadget("launcher_copy", 0));
                r.launcher.push_back(0x30);                       // filler
                r.launcher.push_back(0x30);
                emit_gadget(r.launcher, launcher_gadget("sp = er6,pop er8", 0),
                            kChainVariantBranch);
                if (r.bytes.size() > copy_len)
                    r.log += "  ; warning [W002]: payload too large for launcher length code (" +
                             std::to_string(copy_len) + " bytes, payload is " +
                             std::to_string(r.bytes.size()) + " bytes)\n";
            }
            r.log += "  # launcher (" + model_desc.family + " common) " +
                     std::to_string(r.launcher.size()) + " bytes\n";
        } else {
            // Simple stub: pop er14 / payload-2 / sp = er14, pop er14.  The
            // gadget names are resolved from the model DB; the family fallbacks
            // are the documented community addresses for the two known shapes.
            const bool m880 = model_desc.family == "880";
            const uint32_t pop_er14 = launcher_gadget("pop er14", m880 ? 0x1086Cu : 0x15C78u);
            const uint32_t set_sp = launcher_gadget("sp = er14,pop er14",
                                                    m880 ? 0x29852u : 0x20D60u);
            emit_gadget(r.launcher, pop_er14);
            emit16(r.launcher, (r.base >= 2 ? r.base - 2 : r.base) & 0xFFFF);
            emit_gadget(r.launcher, set_sp);
            r.log += "  # launcher (simple) " + std::to_string(r.launcher.size()) + " bytes\n";
        }
        if (!missing_gadget.empty()) {
            r.ok = false;
            r.error = "launcher gadget '" + missing_gadget + "' not found in the gadget database";
            return r;
        }
        r.launcher_hex = hex_bytes(r.launcher);
        char hb[16];
        std::snprintf(hb, sizeof hb, "%04X", r.launcher_base);
        char pb[16];
        std::snprintf(pb, sizeof pb, "%04X", r.base);
        r.log += std::string("  # launcher @ ") + hb + " -> [" + pb + "]\n";
        return r;
    } catch (const std::exception& e) {
        RopResult bad;
        bad.ok = false;
        bad.error = e.what();
        bad.model = r.model;
        return bad;
    }
}


// ---------------------------------------------------------------- RAC generator
// The high-level CWiz ROP emitter.  It writes RAC source in the style of the
// community examples (arrow_keys.rsc, key_switch.rsc): `lbl start`,
// `setlr_pc`/`setsfr`, `er0 = adr(key); getscancode; setlr_pc`, an
// `ea = adr(table); pop er0` dispatch with the inline `lbl key / hex 00 00`
// slot, handlers that pivot through a shared `restore` block, explicitly
// terminated strings, key tables and a final `lbl end / hex 00 00 00 00`.
namespace {
std::string lowercase_ascii(std::string s);
}
namespace {

struct RacGenerator {
    const Program& prog;
    std::string model;
    uint32_t main_org = 0xD730;
    uint32_t backup = 0xE9E0;
    uint32_t launcher_base = 0xD180;
    bool simple_launcher = false;
    int pad = 4;
    unsigned copy_code = 1;
    const Db& db;

    std::ostringstream out;
    std::vector<std::pair<std::string, std::string>> strings;   // label, text
    std::vector<std::pair<std::string, std::vector<uint8_t>>> blobs;  // label, bytes
    std::vector<std::string> tables;
    std::map<std::string, uint32_t> globals;
    uint32_t next_global = 0xE800;
    size_t str_count = 0;
    size_t blob_count = 0;
    size_t table_count = 0;
    size_t key_count = 0;
    std::string key_label;
    std::map<std::string, std::string> key_alias;
    bool key_slot_defined = false;
    std::string last_label;
    std::string read_label;
    bool restore_used = false;
    bool failed = false;
    std::string error;

    RacGenerator(const Program& p, const Db& d) : prog(p), db(d) {}

    void line(const std::string& text) { out << "    " << text << "\n"; }
    void label(const std::string& name) {
        out << "lbl " << lowercase_ascii(name) << "\n";
        last_label = lowercase_ascii(name);
    }
    void fail(const std::string& message) {
        if (!failed) error = message;
        failed = true;
    }

    static std::string h2(uint32_t v) {
        char b[8];
        std::snprintf(b, sizeof b, "%02x", v & 0xFF);
        return b;
    }
    static std::string h4(uint32_t v) {
        char b[8];
        std::snprintf(b, sizeof b, "%04x", v & 0xFFFF);
        return b;
    }
    static std::string hex_bytes(const std::vector<uint8_t>& bytes) {
        std::string s;
        for (uint8_t b : bytes) s += " " + h2(b);
        return s;
    }
    static std::string literal_text(const std::string& text) {
        std::string s;
        for (char c : text) s.push_back(c == ' ' ? '~' : c);
        return s;
    }
    static bool literal_safe(const std::string& text) {
        if (text.empty()) return false;
        for (char c : text) {
            const unsigned char u = (unsigned char)c;
            if (u < 0x20 || u > 0x7E || c == '"' || c == '\\') return false;
            if (c == ' ') continue;
            std::vector<uint8_t> bytes;
            std::string err;
            if (!charmap().encode(std::string(1, c), bytes, err)) return false;
            if (bytes.size() != 1 || bytes[0] != u) return false;
        }
        return true;
    }

    bool const_value(const ExprP& e, uint32_t& value) {
        if (!e) return false;
        switch (e->k) {
            case Expr::Num:
            case Expr::Addr: value = e->n; return true;
            case Expr::Var: {
                auto it = globals.find(e->s);
                if (it == globals.end()) return false;
                value = it->second;
                return true;
            }
            case Expr::Unary: {
                uint32_t a = 0;
                if (!const_value(e->a, a)) return false;
                value = e->s == "!" ? (a == 0 ? 1u : 0u) : a;
                return true;
            }
            case Expr::Bin: {
                uint32_t a = 0, b = 0;
                if (!const_value(e->a, a) || !const_value(e->b, b)) return false;
                const std::string& o = e->s;
                if (o == "+") value = a + b; else if (o == "-") value = a - b;
                else if (o == "*") value = a * b; else if (o == "/") value = b ? a / b : 0;
                else if (o == "%") value = b ? a % b : 0; else if (o == "&") value = a & b;
                else if (o == "|") value = a | b; else if (o == "^") value = a ^ b;
                else if (o == "<<") value = a << (b & 31); else if (o == ">>") value = a >> (b & 31);
                else if (o == "==") value = a == b; else if (o == "!=") value = a != b;
                else if (o == "<") value = a < b; else if (o == ">") value = a > b;
                else if (o == "<=") value = a <= b; else if (o == ">=") value = a >= b;
                else if (o == "&&") value = a && b; else if (o == "||") value = a || b;
                else return false;
                return true;
            }
            default: return false;
        }
    }
    std::string expr_text(const ExprP& e) {
        if (!e) return "0";
        switch (e->k) {
            case Expr::Num: return "0x" + h4(e->n);
            case Expr::Addr: return "0x" + h4(e->n);
            case Expr::Str: return "\"" + e->s + "\"";
            case Expr::Var: {
                if (e->s.find('.') != std::string::npos) return e->s;
                auto ka = key_alias.find(lowercase_ascii(e->s));
                if (ka != key_alias.end()) return "adr(" + ka->second + ")";
                auto it = globals.find(e->s);
                if (it != globals.end()) return "0x" + h4(it->second);
                return "adr(" + lowercase_ascii(e->s) + ")";
            }
            case Expr::Bin:
                return "(" + expr_text(e->a) + " " + e->s + " " + expr_text(e->b) + ")";
            case Expr::Unary: return std::string(e->s == "!" ? "!" : "") + "(" + expr_text(e->a) + ")";
            case Expr::Call: {
                std::string out = e->s + "(";
                for (size_t i = 0; i < e->args.size(); ++i) {
                    if (i) out += ", ";
                    if (e->s == "adr" && i == 0 && e->args[i]->k == Expr::Var)
                        out += e->args[i]->s;
                    else
                        out += expr_text(e->args[i]);
                }
                return out + ")";
            }
            default: return "0";
        }
    }
    std::string word_expr(const ExprP& e) {
        uint32_t v = 0;
        if (const_value(e, v)) return "eval(" + std::to_string(v) + ")";
        return "eval(" + expr_text(e) + ")";
    }
    std::string reg_assignment(const std::string& lhs, const ExprP& rhs) {
        const std::string reg = lowercase_ascii(lhs);
        const int size = reg_size(reg);
        uint32_t v = 0;
        if (const_value(rhs, v)) {
            if (size == 1) return reg + " = 0x" + h2(v);
            if (size == 2) return reg + " = eval(" + std::to_string(v) + ")";
            std::string bytes;
            for (int i = 0; i < size; ++i) bytes += " " + h2(v >> (i * 8));
            return reg + " = hex" + bytes;
        }
        if (size <= 2) return reg + " = " + expr_text(rhs);
        if (rhs->k == Expr::Var) return reg + " = adr(" + lowercase_ascii(rhs->s) + ")";
        return reg + " = eval(" + expr_text(rhs) + ")";
    }

    std::string string_label(const std::string& text) {
        for (auto& s : strings)
            if (s.second == text) return s.first;
        const std::string name = "str_" + std::to_string(++str_count);
        strings.push_back({name, text});
        return name;
    }
    std::string blob_label(const std::vector<uint8_t>& bytes) {
        for (auto& b : blobs)
            if (b.second == bytes) return b.first;
        const std::string name = "data_" + std::to_string(++blob_count);
        blobs.push_back({name, bytes});
        return name;
    }
    static std::string key_name(uint32_t key) {
        switch (key) {
            case 0x0480: return "key_up";
            case 0x0840: return "key_down";
            case 0x0440: return "key_left";
            case 0x0880: return "key_right";
            case 0x1004: return "key_ac";
            default: return std::string();
        }
    }

    bool body_has_key(const std::vector<StmtP>& body) {
        for (const auto& s : body) {
            if (s->k == Stmt::Call &&
                (lowercase_ascii(s->name) == "getkey" ||
                 lowercase_ascii(s->name) == "getkeycode" ||
                 lowercase_ascii(s->name) == "getscancode" ||
                 lowercase_ascii(s->name) == "getscankey"))
                return true;
            if (s->k == Stmt::Assign && s->key_assign) return true;
            if (body_has_key(s->body) || body_has_key(s->then_b) || body_has_key(s->else_b))
                return true;
        }
        return false;
    }

    void emit_key_read(const StmtP& s) {
        if (key_label.empty()) key_label = (key_count == 0) ? "key" : "key_" + std::to_string(key_count + 1);
        ++key_count;
        line("er0 = adr(" + key_label + ")");
        const std::string gc = lowercase_ascii(s->name);
        line((gc == "getscancode" || gc == "getscankey") ? "getscancode" : "getkey");
        line("setlr_pc");
        read_label = last_label;
    }

    bool emit_switch_call(const StmtP& s) {
        const std::string key = lowercase_ascii(s->name);
        if (key == "pr_org" || key == "pr_backup" || key == "pr_length" ||
            key == "memcpy_auto_jump" || key == "sizeof") {
            line(key + "()");
            return true;
        }
        if (key == "eval" || key == "adr") {
            std::string text = key + "(";
            for (size_t i = 0; i < s->args.size(); ++i) {
                if (i) text += ", ";
                text += expr_text(s->args[i]);
            }
            line(text + ")");
            return true;
        }
        auto arg = [&](size_t i) -> uint32_t {
            uint32_t v = 0;
            if (i < s->args.size() && const_value(s->args[i], v)) return v;
            fail("non-constant argument to " + s->name);
            return 0;
        };
        if (key == "setlr" || key == "setsfr" || key == "setlr_pc") {
            line(key);
            return true;
        }
        if (key == "screen_del" || key == "screen_clear" || key == "cls") {
            line(rop_is_880(model) ? "buffer_clear.ca54" : "buffer_clear");
            return true;
        }
        if (key == "render" || key == "flush" || key == "flip") {
            line(rop_is_880(model) ? "render.ca54" : "render.ddd4");
            return true;
        }
        if (key == "print" || key == "print_line") {
            int ti = -1;
            for (size_t i = 0; i < s->args.size(); ++i)
                if (s->args[i]->k == Expr::Str) ti = (int)i;
            if (ti < 0 || s->args.size() != 3) {
                fail("print expects (pad, line, \"text\")");
                return true;
            }
            const ExprP& a = s->args[(ti + 1) % 3];
            const ExprP& b = s->args[(ti + 2) % 3];
            uint32_t pad_v = 0, line_v = 0;
            if (!const_value(a, pad_v) || !const_value(b, line_v)) {
                fail("print coordinates must be constant");
                return true;
            }
            line("xr0 = hex " + h2(pad_v) + " " + h2(line_v) + ", adr(" +
                 string_label(s->args[ti]->s) + ")");
            line("line_print");
            return true;
        }
        if (key == "print_small") {
            int ti = -1;
            for (size_t i = 0; i < s->args.size(); ++i)
                if (s->args[i]->k == Expr::Str) ti = (int)i;
            if (ti < 0 || s->args.size() != 3) {
                fail("print_small expects (font, line, \"text\")");
                return true;
            }
            const ExprP& a = s->args[(ti + 1) % 3];
            const ExprP& b = s->args[(ti + 2) % 3];
            uint32_t font = 0, line_v = 0;
            if (!const_value(a, font) || !const_value(b, line_v)) {
                fail("print_small coordinates must be constant");
                return true;
            }
            line("xr0 = hex " + h2(font) + " " + h2(line_v) + ", adr(" +
                 string_label(s->args[ti]->s) + ")");
            line("smallprint");
            return true;
        }
        if (key == "print_addr" || key == "line_print") {
            if (s->args.size() != 3) {
                fail("print_addr expects (x, y, address)");
                return true;
            }
            line("xr0 = hex " + h2(arg(0)) + " " + h2(arg(1)) + ", 0x" + h4(arg(2)));
            line("line_print");
            return true;
        }
        if (key == "line" || key == "draw_line") {
            if (s->args.size() != 4) { fail("line expects four coordinates"); return true; }
            line("xr0 = hex " + h2(arg(0)) + " " + h2(arg(1)) + " " + h2(arg(2)) + " " +
                 h2(arg(3)));
            line("line_draw");
            return true;
        }
        if (key == "rect" || key == "draw_rect") {
            if (s->args.size() != 4) { fail("rect expects x, y, w, h"); return true; }
            const uint32_t x = arg(0), y = arg(1), w = arg(2), h = arg(3);
            const std::string edges[4][4] = {
                {h2(x), h2(y), h2(x + w), h2(y)},
                {h2(x), h2(y + h), h2(x + w), h2(y + h)},
                {h2(x), h2(y), h2(x), h2(y + h)},
                {h2(x + w), h2(y), h2(x + w), h2(y + h)},
            };
            for (const auto& e : edges) {
                line("xr0 = hex " + e[0] + " " + e[1] + " " + e[2] + " " + e[3]);
                line("line_draw");
            }
            return true;
        }
        if (key == "pixel" || key == "draw_pixel") {
            if (s->args.size() != 3) { fail("pixel expects x, y, color"); return true; }
            line("xr0 = hex " + h2(arg(0)) + " " + h2(arg(1)) + " " + h2(arg(2)) + " 00");
            line("pixel_draw");
            return true;
        }
        if (key == "bitmap" || key == "draw_bitmap") {
            if (s->args.size() != 5 || s->args[4]->k != Expr::Str) {
                fail("bitmap expects x, y, w, h, \"hex\"");
                return true;
            }
            std::vector<uint8_t> data;
            const std::string& text = s->args[4]->s;
            for (size_t i = 0; i + 1 < text.size(); i += 2) {
                if (!std::isxdigit((unsigned char)text[i]) ||
                    !std::isxdigit((unsigned char)text[i + 1]))
                    continue;
                data.push_back((uint8_t)std::strtoul(text.substr(i, 2).c_str(), nullptr, 16));
            }
            line("xr0 = hex " + h2(arg(0)) + " " + h2(arg(1)) + " " + h2(arg(2)) + " " +
                 h2(arg(3)));
            line("render_bitmap");
            line("er0 = adr(" + blob_label(data) + ")");
            line("render.ddd4");
            return true;
        }
        if (key == "getkey" || key == "getkeycode" || key == "getscancode" ||
            key == "getscankey" || key == "getscancode_nodelay") {
            Stmt copy;
            copy.name = s->name;
            emit_key_read(std::make_shared<Stmt>(copy));
            return true;
        }
        if (key == "delay" || key == "sleep") {
            if (s->args.size() != 1) { fail("delay expects one tick count"); return true; }
            line("er0 = " + word_expr(s->args[0]));
            line("delay");
            return true;
        }
        if (key == "brk" || key == "halt") {
            line("brk");
            return true;
        }
        if (key == "restore_payload") {
            // Refresh the execution copy from the backup at the current point
            // in the chain.  `call 09451` pops the length word with POP ER0
            // and then POP PC continues with the following chain word, so this
            // builtin can be used inline at the head of an input loop.
            line("xr0 = pr_org(main), pr_backup(main)");
            line("call " + rac_memcpy_wrapper(model));
            line("hex fe 0" + std::to_string(copy_code));
            return true;
        }
        if (key == "loop_restore") {
            restore_used = true;
            // `restore()` intentionally stays byte-identical to the community
            // reference (`di, rt`).  `di, rt` returns through LR, which is
            // stale after a key handler in this emulator, so a looping program
            // uses `loop_restore`: `setlr` (BL 0A058 = EI;RT, LR = POP PC
            // trampoline) repairs LR before the copy and loop-back.
            line("setlr");
            line("xr0 = pr_org(main), pr_backup(main)");
            line("call " + rac_memcpy_wrapper(model));
            line("hex fe 0" + std::to_string(copy_code));
            line("er14 = eval(adr(" + (read_label.empty() ? "start" : read_label) + ") - 0x2)");
            line("sp = er14, pop er14");
            return true;
        }
        if (key == "restore") {
            restore_used = true;
            line("di, rt");
            line("xr0 = pr_org(main), pr_backup(main)");
            line("call " + rac_memcpy_wrapper(model));
            line("hex fe 0" + std::to_string(copy_code));
            line("er14 = eval(adr(" + (read_label.empty() ? "start" : read_label) + ") - 0x2)");
            line("sp = er14, pop er14");
            return true;
        }
        if (key == "strcpy" || key == "str_copy") {
            if (s->args.size() != 2) { fail("strcpy expects dst, src"); return true; }
            line("xr0 = 0x" + h4(arg(0)) + ", 0x" + h4(arg(1)));
            line("BL strcpy");
            return true;
        }
        if (key == "strcat" || key == "str_cat") {
            if (s->args.size() != 2) { fail("strcat expects dst, src"); return true; }
            line("xr0 = 0x" + h4(arg(0)) + ", 0x" + h4(arg(1)));
            line("BL strcat");
            return true;
        }
        if (key == "strlen" || key == "str_len") {
            if (s->args.size() != 1) { fail("strlen expects a string address"); return true; }
            line("setlr");
            line("er0 = 0x" + h4(arg(0)));
            line("strlen");
            return true;
        }
        if (key == "memcpy" || key == "mem_copy") {
            if (s->args.size() != 3) { fail("memcpy expects dst, src, len"); return true; }
            line("qr8 = 0x" + h4(arg(0)) + ", 0x" + h4(arg(1)) + ", " +
                 word_expr(s->args[2]) + ", eval(0)");
            line("call 10f20");
            return true;
        }
        if (key == "set_byte" || key == "poke") {
            if (s->args.size() != 2) { fail("set_byte expects address, value"); return true; }
            line("xr0 = 0x" + h4(arg(0)) + ", 0x" + h2(arg(1)));
            line("call 203d2");
            return true;
        }
        if (key == "set_word" || key == "poke_word") {
            if (s->args.size() != 2) { fail("set_word expects address, value"); return true; }
            line("setlr");
            line("xr0 = 0x" + h4(arg(0)) + ", " + word_expr(s->args[1]));
            line("[er0]=er2,rt");
            return true;
        }
        if (key == "add_word" || key == "add16") {
            if (s->args.size() != 2) { fail("add_word expects address, delta"); return true; }
            line("er2 = " + word_expr(s->args[1]));
            line("er8 = 0x" + h4(arg(0)));
            line("[er8] += er2,pop xr8");
            line("hex 00 00 00 00");
            return true;
        }
        if (key == "calc_func" || key == "calc") {
            if (s->args.size() != 2) { fail("calc_func expects pointer, result"); return true; }
            line("xr0 = 0x" + h4(arg(0)) + ", 0x" + h4(arg(1)));
            line("calc_func");
            return true;
        }
        if (key == "num_to_str") {
            if (s->args.size() != 2) { fail("num_to_str expects num, text"); return true; }
            line("xr0 = " + expr_text(s->args[0]) + ", " + expr_text(s->args[1]));
            line("num_to_str");
            return true;
        }
        if (key == "key" || key == "key_scan" || key == "read_key") {
            fail("key() has no RAC source spelling; use getscankey() + keytable()");
            return true;
        }
        // Unknown call: use the gadget database address, which RAC accepts as
        // `call <hex>`, so user asm/gadget calls still work.
        uint32_t addr = 0;
        std::string found;
        if (db.find_gadget(key) != 0xFFFFFFFFu) addr = db.find_gadget(key);
        else {
            for (const auto& candidate : stdlib_candidates(key)) {
                const std::string k = Db::key(candidate);
                auto g = db.labels.find(k);
                if (g != db.labels.end()) { addr = g->second; found = candidate; break; }
                auto d = db.data.find(k);
                if (d != db.data.end()) { addr = d->second; found = candidate; break; }
            }
        }
        if (addr == 0 && (key == "eval" || key == "adr")) {
            std::string text = key + "(";
            for (size_t i = 0; i < s->args.size(); ++i) {
                if (i) text += ", ";
                text += expr_text(s->args[i]);
            }
            line(text + ")");
            return true;
        }
        if (addr == 0) { fail("function '" + s->name + "' has no RAC spelling"); return true; }
        line("call " + h4(addr));
        return true;
    }

    void emit_keytable4(const StmtP& s) {
        if (s->args.size() < 4 || s->args.size() % 4 != 0) {
            fail("keytable4 needs (key, marker, param, label) groups");
            return;
        }
        const std::string table = (table_count == 0) ? "table"
                                                      : "table_" + std::to_string(table_count + 1);
        ++table_count;
        if (key_label.empty()) key_label = "key";
        line("ea = adr(" + table + ")");
        line("pop er0");
        line("lbl " + key_label);
        line("hex 00 00");
        key_slot_defined = true;
        line("call 09C20");
        line("call 1C2C0");
        // Establish ER4 as the execution/table base before the pivot, like the
        // community `pop xr4` launcher preamble.  The -62 target bias assumes
        // this base: POP PC reads [ER4 + 0x32 + 4 + 8] = [ER4 + 62].
        line("er4 = eval(adr(main) + dist.main)");
        line("setlr_pc");
        line("sp = er4, sp+=32h, pop xr4, pop qr8");
        std::ostringstream t;
        for (size_t i = 0; i < s->args.size(); i += 4) {
            if (i) t << "\n";
            uint32_t kv = 0, mv = 0, pv = 0;
            if (!const_value(s->args[i], kv) || !const_value(s->args[i+1], mv) ||
                !const_value(s->args[i+2], pv)) {
                fail("keytable4 key/marker/param must be constant");
                return;
            }
            t << "  hex " << h4((uint16_t)kv) << " " << h4((uint16_t)mv) << " "
              << h4((uint16_t)pv) << "\n";
            t << "  adr_of [-62] " << (s->args[i+3]->k == Expr::Var ? s->args[i+3]->s : expr_text(s->args[i+3]));
        }
        line("lbl " + table);
        line(t.str());
    }

    void emit_keytable(const StmtP& s) {
        if (s->args.size() < 2 || s->args.size() % 2 != 0) {
            fail("keytable needs (key, label) pairs");
            return;
        }
        const std::string table = (table_count == 0) ? "table"
                                                      : "table_" + std::to_string(table_count + 1);
        ++table_count;
        if (key_label.empty()) key_label = "key";
        line("ea = adr(" + table + ")");
        line("pop er0");
        line("lbl " + key_label);
        line("hex 00 00");
        key_slot_defined = true;
        line("call 09C20");
        line("call 1C64A");
        line("sp = er6, pop er8");
        std::ostringstream t;
        t << "lbl " << table << "\n";
        for (size_t i = 0; i < s->args.size(); i += 2) {
            uint32_t key = 0;
            if (!const_value(s->args[i], key)) {
                fail("keytable key is not constant");
                return;
            }
            if (s->args[i + 1]->k != Expr::Var) {
                fail("keytable target must be a label");
                return;
            }
            const std::string target = lowercase_ascii(s->args[i + 1]->s);
            const std::string name = key_name(key);
            t << "    " << (name.empty() ? "hex " + h2(key) + " " + h2(key >> 8) : name)
              << "\n";
            t << "    eval(adr(" << target << ") - 0x2)\n";
        }
        tables.push_back(t.str());
    }

    void stmt(const StmtP& s) {
        switch (s->k) {
            case Stmt::Assign: {
                if (s->key_assign) {
                    Stmt copy;
                    copy.name = s->name;
                    emit_key_read(std::make_shared<Stmt>(copy));
                    key_alias[lowercase_ascii(s->lhs)] = key_label;
                    return;
                }
                const std::string lhs = lowercase_ascii(s->lhs);
                if (lhs == "ea" && s->rhs && (s->rhs->k == Expr::Var || s->rhs->k == Expr::Addr)) {
                    line("ea = " + expr_text(s->rhs));
                    return;
                }
                if (is_register(lhs)) {
                    line(reg_assignment(lhs, s->rhs));
                    return;
                }
                uint32_t value = 0;
                if (!const_value(s->rhs, value)) {
                    fail("global initializer must be constant");
                    return;
                }
                auto it = globals.find(lhs);
                const uint32_t addr = it == globals.end() ? next_global : it->second;
                if (it == globals.end()) { globals[lhs] = addr; next_global += 2; }
                line("setlr");
                line("xr0 = 0x" + h4(addr) + ", " + word_expr(s->rhs));
                line("[er0]=er2,rt");
                return;
            }
            case Stmt::Call: {
                const std::string key = lowercase_ascii(s->name);
                if (key == "keytable" || key == "table") emit_keytable(s);
                else if (key == "keytable4") emit_keytable4(s);
                else emit_switch_call(s);
                return;
            }
            case Stmt::EmitExpr:
                line(expr_text(s->rhs));
                return;
            case Stmt::Goto: {
                line("er14 = eval(adr(" + lowercase_ascii(s->name) + ") - 0x2)");
                line("sp = er14, pop er14");
                return;
            }
            case Stmt::Label:
                label(s->name);
                return;
            case Stmt::Asm:
                for (const auto& raw : s->asm_lines) {
                    std::string text = strip(raw);
                    if (text.empty()) continue;
                    line(text);
                }
                return;
            case Stmt::Raw:
                line(normalize_rop_text(strip(s->raw)));
                return;
            case Stmt::Return:
                line("rt");
                return;
            case Stmt::If: {
                uint32_t c = 0;
                const bool known = const_value(s->cond, c);
                if (!known) { fail("dynamic if is not supported by the ROP backend"); return; }
                if (c) for (const auto& x : s->then_b) stmt(x);
                else for (const auto& x : s->else_b) stmt(x);
                return;
            }
            case Stmt::While: {
                const std::string loop = "loop_" + std::to_string(++table_count);
                label(loop);
                uint32_t c = 1;
                if (s->cond && const_value(s->cond, c) && !c) return;
                for (const auto& x : s->body) stmt(x);
                line("er14 = eval(adr(" + loop + ") - 0x2)");
                line("sp = er14, pop er14");
                return;
            }
            case Stmt::For: {
                if (s->init) stmt(s->init);
                const std::string loop = "loop_" + std::to_string(++table_count);
                label(loop);
                uint32_t c = 1;
                if (s->cond && const_value(s->cond, c) && !c) return;
                for (const auto& x : s->body) stmt(x);
                if (s->step) stmt(s->step);
                line("er14 = eval(adr(" + loop + ") - 0x2)");
                line("sp = er14, pop er14");
                return;
            }
        }
    }

    std::string run(unsigned code) {
        copy_code = code;
        const Func* custom_launcher = nullptr;
        for (const auto& f : prog.funcs)
            if (lowercase_ascii(f.name) == "launcher") custom_launcher = &f;
        for (const auto& g : prog.globals) {
            const uint32_t addr = g.has_addr ? g.addr : next_global;
            globals[g.name] = addr;
            if (!g.has_addr) next_global += 2;
        }
        out << "# RAC source emitted by wizc.\n";
        out << "# RAC-Compiler is a separate GPL-3.0 program (not linked into wizc);\n";
        out << "# it is required for #rop sources.\n\n";
        out << "@section.main at 0x" << h4(main_org) << " backup 0x" << h4(backup)
            << "\n\n";
        for (const auto& g : prog.globals) {
            if (!g.has_init) continue;
            const uint32_t addr = globals[g.name];
            line("setlr");
            line("xr0 = 0x" + h4(addr) + ", eval(" + std::to_string(g.init) + ")");
            line("[er0]=er2,rt");
        }
        for (const auto& f : prog.funcs) {
            if (lowercase_ascii(f.name) == "launcher") continue;
            // A custom launcher mode is used by full RSC ports. Their inline
            // asm carries the original labels and must not receive an
            // additional synthetic `lbl main` at the front of the section.
            if (!custom_launcher)
                label(f.name.empty() ? "main" : f.name);
            for (const auto& s : f.body) stmt(s);
        }
        // String pool (first-use order), then bitmap blobs, then the key
        // tables.  This is the community layout: handlers, restore, text,
        // table, end.
        for (const auto& s : strings) {
            out << "lbl " << s.first << "\n";
            if (literal_safe(s.second)) {
                out << "    \"" << literal_text(s.second) << "\"\n";
                std::vector<uint8_t> bytes;
                std::string err;
                charmap().encode(s.second, bytes, err);
                const size_t total = ((bytes.size() + 1) + 1) & ~static_cast<size_t>(1);
                std::string pad_bytes;
                for (size_t i = bytes.size(); i < total; ++i) pad_bytes += " 00";
                out << "    hex" << pad_bytes << "\n";
            } else {
                std::vector<uint8_t> bytes;
                std::string err;
                charmap().encode(s.second, bytes, err);
                bytes.push_back(0);
                while (bytes.size() % 2 != 0) bytes.push_back(0);
                out << "    hex" << hex_bytes(bytes) << "\n";
            }
        }
        for (const auto& b : blobs) {
            out << "lbl " << b.first << "\n";
            for (size_t i = 0; i < b.second.size(); i += 8) {
                std::vector<uint8_t> chunk(b.second.begin() + i,
                                           b.second.begin() + std::min(i + 8, b.second.size()));
                out << "    hex" << hex_bytes(chunk) << "\n";
            }
        }
        for (const auto& t : tables) out << t;
        if (!key_label.empty() && !key_slot_defined) {
            out << "lbl " << key_label << "\n";
            out << "    hex 00 00\n";
            key_slot_defined = true;
        }
        if (!custom_launcher)
            out << "lbl end\n";
        if (pad > 0) {
            for (int i = 0; i < pad; i += 8) {
                out << "    hex";
                for (int k = 0; k < std::min(8, pad - i); ++k)
                    out << " 00";
                out << "\n";
            }
        }
        out << "\n@section.launcher at 0x" << h4(launcher_base) << "\n\n";
        if (custom_launcher) {
            for (const auto& s : custom_launcher->body) stmt(s);
            return out.str();
        }
        // Historical quirk: the 880 emitter ignores `#launcher simple` and
        // always emits the 8-byte common stub.  Keep that byte-for-byte.
        out << render_launcher_rsc(rop_desc(model), simple_launcher && model != "880",
                                    rac_memcpy_wrapper(model), code);
        return out.str();
    }
};

} // namespace


// ---------------------------------------------------------------- RAC source
namespace {

std::string rsc_hex4(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "%04x", v & 0xFFFF);
    return b;
}

std::string rsc_bytes(const uint8_t* data, size_t count) {
    static const char* kDigits = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < count; ++i) {
        out.push_back(' ');
        out.push_back(kDigits[data[i] >> 4]);
        out.push_back(kDigits[data[i] & 0x0F]);
    }
    return out;
}

std::string rsc_literal_text(const std::string& text) {
    std::string out;
    for (char c : text) out.push_back(c == ' ' ? '~' : c);
    return out;
}

std::string lowercase_ascii(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// Preferred RAC spelling for a gadget we know.  RAC resolves these names from
// the model's labels/gadgets tables (`line_print` includes the +2 entry fixup,
// which is exactly what the community sources rely on).  An empty result means
// "emit `call <address>` instead".
std::string rac_mnemonic(const std::string& gadget, const std::string& model) {
    const std::string k = lowercase_ascii(gadget);
    const bool m880 = rop_is_880(model);
    if (k == "render" || k == "render.ddd4" || k == "render.ca54")
        return m880 ? "render.ca54" : "render.ddd4";
    if (k.rfind("buffer_clear", 0) == 0 || k == "screen_del" || k == "cls")
        return m880 ? "buffer_clear.ca54" : "buffer_clear";
    if (k == "printline" || k == "print_line" || k == "line_print")
        return k == "line_print" ? "line_print" : (m880 ? "print_line" : "printline");
    static const std::map<std::string, std::string> names = {
        {"setlr", "setlr"},
        {"setlr_pc", "setlr_pc"},
        {"setsfr", "setsfr"},
        {"buffer_clear", "buffer_clear"},
        {"printline", "printline"},
        {"smallprint", "smallprint"},
        {"line_print", "line_print"},
        {"render", "render.ddd4"},
        {"render.ddd4", "render.ddd4"},
        {"line_draw", "line_draw"},
        {"pixel_draw", "pixel_draw"},
        {"render_bitmap", "render_bitmap"},
        {"delay", "delay"},
        {"getkey", "getkey"},
        {"getkeycode", "getkeycode"},
        {"getscancode", "getscancode"},
        {"cmp_ea", "cmp_ea"},
        {"ea_switchcase", "cmp_ea"},
        {"er6 = [ea]", "er6 = [ea]"},
        {"er6 = [ea+]", "er6 = [ea+]"},
        {"sp=er6,pop er8", "sp = er6,pop er8"},
        {"sp = er6, pop er8", "sp = er6,pop er8"},
        {"sp = er6,pop er8", "sp = er6,pop er8"},
        {"bl_strcpy", "BL strcpy"},
        {"bl_strcat", "BL strcat"},
        {"bl_strlen", "BL strlen"},
        {"[er0]=er2,rt", "[er0]=er2,rt"},
        {"[er0] = er2,rt", "[er0]=er2,rt"},
    };
    auto it = names.find(k);
    if (it != names.end()) return it->second;
    // Plain register pops: `pop er0`, `pop xr0`, `pop qr8`, `pop ea`, ...
    if (k.rfind("pop ", 0) == 0 && k.find(',') == std::string::npos) return k;
    return std::string();
}

} // namespace

std::string rop_to_rsc(const RopResult& rop, std::string& error) {
    error.clear();
    if (!rop.ok) {
        error = "cannot emit RAC source for a failed ROP build";
        return std::string();
    }
    const uint32_t exec = rop.exec ? rop.exec : rop.base;
    const std::string model_dir = rac_model_dir(rop.model);

    // Annotated items by offset.
    std::map<size_t, std::vector<std::string>> labels;
    std::map<size_t, std::string> words, literals;
    std::map<size_t, const RopRscItem*> calls;
    std::map<size_t, size_t> literal_len;
    for (const auto& item : rop.rsc) {
        switch (item.kind) {
            case RopRscItem::Kind::Label:
                labels[item.offset].push_back(lowercase_ascii(item.text));
                break;
            case RopRscItem::Kind::Word: words[item.offset] = item.text; break;
            case RopRscItem::Kind::Call: calls[item.offset] = &item; break;
            case RopRscItem::Kind::Literal:
                literals[item.offset] = item.text;
                literal_len[item.offset] = item.length;
                break;
        }
    }

    std::ostringstream s;
    s << "# RAC source emitted by wizc.\n";
    s << "# RAC-Compiler is a separate GPL-3.0 program (not linked into wizc);\n";
    s << "# it is required for #rop sources.  Build with:\n";
    s << "#     python3 rac.py " << model_dir << " this-file.rsc\n";
    s << "# payload " << rop.bytes.size() << " bytes, injected @ 0x" << rsc_hex4(rop.base)
      << ", executed @ 0x" << rsc_hex4(exec) << "\n\n";
    s << "@section.main at 0x" << rsc_hex4(exec) << " backup 0x" << rsc_hex4(rop.base)
      << "\n\n";

    const std::vector<uint8_t>& bytes = rop.bytes;
    size_t i = 0;
    while (i < bytes.size()) {
        auto la = labels.find(i);
        if (la != labels.end()) {
            for (const std::string& name : la->second) s << "lbl " << name << "\n";
        }
        auto wi = words.find(i);
        if (wi != words.end()) {
            s << "    " << wi->second << "   # " << rsc_hex4((uint32_t)i) << "\n";
            i += 2;
            continue;
        }
        auto ci = calls.find(i);
        if (ci != calls.end()) {
            const std::string mnemonic =
                ci->second ? rac_mnemonic(ci->second->name, rop.model) : std::string();
            if (!mnemonic.empty())
                s << "    " << mnemonic << "   # " << rsc_hex4((uint32_t)i) << "\n";
            else
                s << "    call " << lowercase_ascii(ci->second ? ci->second->text : "") << "\n";
            i += 4;
            continue;
        }
        auto li = literals.find(i);
        if (li != literals.end()) {
            s << "    \"" << rsc_literal_text(li->second) << "\"\n";
            i += std::max<size_t>(1, literal_len[i]);
            continue;
        }
        // A hex run, stopped by the next annotated item or label and capped at
        // eight bytes per line.
        size_t end = std::min(i + 8, bytes.size());
        auto nw = words.lower_bound(i + 1);
        if (nw != words.end()) end = std::min(end, nw->first);
        auto nc = calls.lower_bound(i + 1);
        if (nc != calls.end()) end = std::min(end, nc->first);
        auto nl = literals.lower_bound(i + 1);
        if (nl != literals.end()) end = std::min(end, nl->first);
        auto lb = labels.upper_bound(i);
        if (lb != labels.end()) end = std::min(end, lb->first);
        if (end <= i) end = i + 1;
        s << "    hex" << rsc_bytes(bytes.data() + i, end - i) << "\n";
        i = end;
    }
    // Labels that point one past the last payload byte.
    for (auto it = labels.lower_bound(i); it != labels.end(); ++it)
        for (const std::string& name : it->second) s << "lbl " << name << "\n";

    // The launcher always comes from RAC.  `#launcher common` is the community
    // "launcher chung" shape: trigger, setlr/setsfr, xr0 = main/backup, the
    // 0x09451 memcpy, the RAC length code, then `sp = er14, pop er14` into the
    // payload.  `#launcher simple` (or an explicit stub address) is the
    // pop-er14 stub.  The addresses are section symbols, so RAC resolves them.
    const size_t payload = rop.bytes.size();
    const unsigned code = payload <= 0x1FE ? 1u : (payload <= 0x2FE ? 2u : 3u);
    s << "\n@section.launcher at 0x" << rsc_hex4(rop.launcher_base) << "\n\n";
    s << render_launcher_rsc(rop_desc(rop.model),
                             rop.launcher_simple && rop.model != "880",
                             rac_memcpy_wrapper(rop.model), code);
    return s.str();
}

std::string default_rac_path() {
    if (const char* env = std::getenv("RAC_COMPILER"); env && *env) return env;
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<fs::path> candidates;
    candidates.push_back("tools/rac-compiler/rac.py");
    fs::path cwd = fs::current_path(ec);
    if (!ec) {
        candidates.push_back(cwd / "tools" / "rac-compiler" / "rac.py");
        candidates.push_back(cwd / ".." / "tools" / "rac-compiler" / "rac.py");
        candidates.push_back(cwd / ".." / ".." / "tools" / "rac-compiler" / "rac.py");
    }
    if (!data_dir().empty()) {
        const fs::path data = fs::path(data_dir());
        // compiler/ and CasioEmuMsvc/third_party/wiz/data are both a few
        // levels below the repository root.
        candidates.push_back(data / "tools" / "rac-compiler" / "rac.py");
        candidates.push_back(data / ".." / "tools" / "rac-compiler" / "rac.py");
        candidates.push_back(data / ".." / ".." / ".." / "tools" / "rac-compiler" / "rac.py");
        candidates.push_back(data / ".." / ".." / ".." / ".." / "tools" / "rac-compiler" / "rac.py");
    }
    if (const char* root = std::getenv("WIZ_ROOT"); root && *root) {
        candidates.push_back(fs::path(root) / "tools" / "rac-compiler" / "rac.py");
    }
    for (const auto& candidate : candidates) {
        if (fs::is_regular_file(candidate, ec)) return candidate.string();
    }
    return "tools/rac-compiler/rac.py";
}

bool rac_available(const std::string& path) {
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

namespace {

std::string shell_quote(const std::string& text) {
    std::string out = "'";
    for (char c : text) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out += "'";
    return out;
}

// Run a command and capture stdout+stderr.  Returns the process exit status
// (0 = success) or -1 when the shell could not be started.
int run_capture(const std::string& command, std::string& output) {
    output.clear();
    FILE* pipe = nullptr;
#ifdef _WIN32
    pipe = _popen(command.c_str(), "r");
#else
    pipe = popen(command.c_str(), "r");
#endif
    if (!pipe) return -1;
    char buffer[4096];
    while (std::fgets(buffer, sizeof buffer, pipe)) output += buffer;
#ifdef _WIN32
    const int status = _pclose(pipe);
#else
    const int status = pclose(pipe);
#endif
    if (status == -1) return -1;
#ifdef _WIN32
    return status;
#else
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return status;
#endif
}

struct RacSection {
    std::string name;
    uint32_t org = 0;
    uint32_t backup = 0;
    bool has_backup = false;
    std::vector<uint8_t> bytes;
};

// Parse the RAC compiler's `=== section @name ===` / `=== 0x... ===` report.
std::vector<RacSection> parse_rac_output(const std::string& text) {
    std::vector<RacSection> sections;
    std::istringstream in(text);
    std::string line;
    std::string pending;
    RacSection* current = nullptr;
    auto read_hex = [](const std::string& l, std::vector<uint8_t>& out) {
        std::istringstream hs(l);
        std::string token;
        while (hs >> token) {
            if (token.size() != 2) return;
            char* end = nullptr;
            const long v = std::strtol(token.c_str(), &end, 16);
            if (!end || *end) return;
            out.push_back((uint8_t)v);
        }
    };
    while (std::getline(in, line)) {
        size_t first = line.find_first_not_of(" \t");
        if (first == std::string::npos) continue;
        std::string t = line.substr(first);
        if (t.rfind("=== section @", 0) == 0) {
            pending = t.substr(13);
            while (!pending.empty() && (pending.back() == ' ' || pending.back() == '='))
                pending.pop_back();
            current = nullptr;
            continue;
        }
        if (t.rfind("=== 0x", 0) == 0) {
            // === 0xd730 -> 0xd7ea (0xe9e0 -> 0xea9a) (186 bytes) ===
            unsigned long org = 0, backup = 0;
            int have = std::sscanf(t.c_str(), "=== 0x%lx -> 0x%*x (0x%lx -> 0x%*x)",
                                   &org, &backup);
            RacSection section;
            section.name = pending;
            section.org = (uint32_t)org;
            section.has_backup = have == 2;
            section.backup = have == 2 ? (uint32_t)backup : (uint32_t)org;
            sections.push_back(std::move(section));
            current = &sections.back();
            continue;
        }
        if (t.rfind("======", 0) == 0) {
            current = nullptr;
            pending.clear();
            continue;
        }
        if (current) read_hex(t, current->bytes);
    }
    return sections;
}

} // namespace

bool extract_raw_rsc(const std::string& source, std::string& out, std::string& error) {
    out.clear();
    error.clear();
    std::istringstream in(source);
    std::string line;
    std::ostringstream body;
    bool inside = false;
    while (std::getline(in, line)) {
        const std::string t = strip(line);
        if (!inside) {
            if (t.rfind("#raw-rsc", 0) == 0) {
                const std::string rest = strip(t.substr(8));
                if (rest.empty() || rest[0] != '{') {
                    error = "#raw-rsc must be followed by '{'";
                    return false;
                }
                inside = true;
            }
            continue;
        }
        if (t == "}") {
            inside = false;
            continue;
        }
        body << line << "\n";
    }
    if (inside) {
        error = "#raw-rsc block is not closed with '}'";
        return false;
    }
    out = body.str();
    return !out.empty();
}

namespace {

// Remove the #raw-rsc block (if any) from `source`, leaving blank lines so the
// line numbers of the remaining directives stay useful.
std::string strip_raw_rsc_block(const std::string& source) {
    std::istringstream in(source);
    std::ostringstream out;
    std::string line;
    bool inside = false;
    while (std::getline(in, line)) {
        const std::string t = strip(line);
        if (!inside) {
            if (t.rfind("#raw-rsc", 0) == 0) {
                inside = true;
                out << "\n";
                continue;
            }
            out << line << "\n";
            continue;
        }
        if (t == "}") inside = false;
        out << "\n";
    }
    return out.str();
}

bool rsc_has_launcher_at(const std::string& rsc, uint32_t base) {
    const std::string text = lowercase_ascii(rsc);
    const std::string needle = "@section.launcher at";
    size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        pos += needle.size();
        while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) ++pos;
        if (pos + 2 < text.size() && text[pos] == '0' && text[pos + 1] == 'x') {
            size_t end = pos + 2;
            while (end < text.size() && std::isxdigit((unsigned char)text[end])) ++end;
            const unsigned long value =
                std::strtoul(text.substr(pos + 2, end - pos - 2).c_str(), nullptr, 16);
            if ((uint32_t)value == base) return true;
        }
    }
    return false;
}

bool rsc_has_main_backup(const std::string& rsc, uint32_t backup) {
    const std::string text = lowercase_ascii(rsc);
    const std::string needle = "@section.main";
    const size_t pos = text.find(needle);
    if (pos == std::string::npos) return false;
    // Some community chains are executed in place and therefore omit the
    // optional `backup` field.  They are still valid exact RSC counterparts;
    // in that form the section's load address is the requested #org.
    const size_t line_end = text.find('\n', pos);
    const size_t at = text.find(" at", pos);
    if (at != std::string::npos && (line_end == std::string::npos || at < line_end)) {
        size_t i = at + 3;
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        if (i + 2 < text.size() && text[i] == '0' && text[i + 1] == 'x') {
            size_t end = i + 2;
            while (end < text.size() && std::isxdigit((unsigned char)text[end])) ++end;
            const unsigned long value =
                std::strtoul(text.substr(i + 2, end - i - 2).c_str(), nullptr, 16);
            if ((uint32_t)value == backup &&
                (line_end == std::string::npos || text.find("backup", pos) == std::string::npos))
                return true;
        }
    }
    static const std::string kBackup = "backup";
    const size_t b = text.find(kBackup, pos);
    if (b == std::string::npos) return false;
    size_t i = b + kBackup.size();
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
    if (i + 2 >= text.size() || text[i] != '0' || text[i + 1] != 'x') return false;
    size_t end = i + 2;
    while (end < text.size() && std::isxdigit((unsigned char)text[end])) ++end;
    const unsigned long value =
        std::strtoul(text.substr(i + 2, end - i - 2).c_str(), nullptr, 16);
    return (uint32_t)value == backup;
}


std::string generate_rsc_impl(const std::string& selected, const std::string& m,
                              const std::string& language, unsigned copy_code,
                              std::string& error, const Target& tg) {
    error.clear();
    uint32_t org = 0;
    bool has_org = false;
    LauncherOpts lopts;
    int pad = 256;
    std::string directive_model = m;
    const std::string normalized =
        lower(language) == "wiz" ? wiz_rop_to_cwiz(selected) : selected;
    std::string body;
    try {
        body = strip_directives(normalized, directive_model, org, has_org, lopts, pad, tg);
    } catch (const std::exception& e) {
        error = e.what();
        return std::string();
    }
    if (!has_org) org = rop_default_org(m);
    // C-RAM-37: the RSC path enforces the same cwapp placement map as build_rop.
    {
        std::string why;
        if (!rop_placement_ok(org, 0, tg, &why)) {
            error = fmt("#org %04X: %s [rop.placement-forbidden]", org, why.c_str());
            return std::string();
        }
    }
    Program prog;
    try {
        prog = Parser(lex(body)).parse();
    } catch (const std::exception& e) {
        error = e.what();
        return std::string();
    }
    if (prog.model.empty()) prog.model = m;
    const auto& model_desc = rop_desc(m);
    const uint32_t backup = lopts.has_backup ? lopts.backup : org;
    const uint32_t main = lopts.has_main ? lopts.main : model_desc.exec_main;
    const bool common = lopts.kind == LauncherKind::Common;
    if (common) {  // backup/main are common-launcher copy-window addresses only
        std::string why;
        if (!rop_placement_ok(backup, 0, tg, &why) ||
            !rop_placement_ok(main, 0, tg, &why)) {
            error = fmt("launcher copy window outside the target RAM map: %s "
                        "[rop.placement-forbidden]", why.c_str());
            return std::string();
        }
    }
    // Families that copy the payload (580 and its siblings, incl. CY-23D)
    // execute at `main`; 880-family models execute the injected copy in place.
    const uint32_t exec = (common && model_desc.exec_at_main) ? main : (common ? backup : org);
    prog.org = exec;
    prog.has_org = true;

    Db db;
    load_model_db(db, m);
    RacGenerator gen(prog, db);
    gen.model = m;
    gen.main_org = exec;
    gen.backup = backup;
    gen.launcher_base = lopts.has_base ? lopts.base : rop_default_launcher_base(m);
    gen.simple_launcher = lopts.kind == LauncherKind::Simple;
    gen.pad = pad;
    const std::string rsc = gen.run(copy_code);
    if (gen.failed) {
        error = gen.error.empty() ? "ROP source emission failed" : gen.error;
        return std::string();
    }
    return rsc;
}

}

std::string rop_source_to_rsc(const std::string& source, const std::string& model,
                             const std::string& language, std::string& error,
                             const std::string& target);
static std::string make_rsc(const std::string& source, const std::string& model,
                            const std::string& language, unsigned copy_code,
                            std::string& error, const Target& tg) {
    error.clear();
    const std::string m = rop_canonical_model(model);
    // Direct RSC/RAC IDE mode supplies a complete RAC source file. Preserve
    // its sections and addresses verbatim instead of sending @section syntax
    // through the CWiz parser.
    if (lower(language) == "rsc")
        return source;
    std::string selected;
    try {
        selected =
            select_sections(normalize_section_headers(source), rop_target_for(m, std::string()));
    } catch (const std::exception& e) {
        error = e.what();
        return std::string();
    }

    std::string raw, raw_error;
    if (extract_raw_rsc(selected, raw, raw_error)) {
        uint32_t org = 0;
        bool has_org = false;
        LauncherOpts lopts;
        int pad = 256;
        std::string directive_model = m;
        const std::string without_raw = strip_raw_rsc_block(selected);
        try {
            strip_directives(without_raw, directive_model, org, has_org, lopts, pad, tg);
        } catch (const std::exception& e) {
            error = e.what();
            return std::string();
        }
        const uint32_t expected =
            lopts.has_base ? lopts.base : rop_default_launcher_base(m);
        const uint32_t expected_org = has_org ? org : rop_default_org(m);
        // C-RAM-37: a verbatim #raw-rsc block carries its own addresses; they
        // still have to obey the cwapp RAM map (inert for other targets).
        {
            std::string why;
            if (!rop_placement_ok(expected_org, 490, tg, &why) ||
                !rop_launcher_ok(expected, 36, tg, &why)) {
                error = fmt("#raw-rsc placement violates the target RAM map: %s "
                            "[rop.placement-forbidden]", why.c_str());
                return std::string();
            }
        }
        if (raw.find("@section.main") == std::string::npos) {
            error = "#raw-rsc must contain an @section.main section";
            return std::string();
        }
        if (!rsc_has_main_backup(raw, expected_org)) {
            error = fmt("#raw-rsc must declare '@section.main at ... backup 0x%04X' "
                        "for #org 0x%04X",
                        expected_org, expected_org);
            return std::string();
        }
        if (!rsc_has_launcher_at(raw, expected)) {
            error = fmt("#raw-rsc must contain '@section.launcher at 0x%04X' for "
                        "#launcher%s",
                        expected, lopts.kind == LauncherKind::Simple ? " simple" : " common");
            return std::string();
        }
        return raw;
    }
    if (!raw_error.empty()) {
        error = raw_error;
        return std::string();
    }

    return generate_rsc_impl(selected, m, language, copy_code, error, tg);
}

std::string rop_source_to_rsc(const std::string& source, const std::string& model,
                             const std::string& language, std::string& error,
                             const std::string& target) {
    return make_rsc(source, model, language, 1, error, rop_target_for(model, target));
}

RacRopResult build_rop_rac(const std::string& source, const std::string& model,
                           const std::string& language, const std::string& rsc_path,
                           const std::string& rac_path, const std::string& target) {
    RacRopResult rr;
    const std::string m = rop_canonical_model(model);
    const Target& tg = rop_target_for(model, target);
    const std::string chosen = rac_path.empty() ? default_rac_path() : rac_path;
    rr.rac_path = chosen;
    if (!rac_available(chosen)) {
        rr.error = "RAC compiler not found at " + chosen +
                   " (run tools/fetch_rac.sh or set RAC_COMPILER / --rac PATH)";
        return rr;
    }

    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path rac_file = fs::absolute(chosen, ec);
    const fs::path rac_dir = rac_file.parent_path();
    const std::string model_dir = rac_model_dir(m);
    const char* python = std::getenv("RAC_PYTHON");
    const std::string py = (python && *python) ? python : "python3";

    // The launcher copy length codes are 510/766/1022 bytes.  Try the smallest
    // code first and recompile if the RAC main section does not fit; this also
    // keeps the emitted source stable for small payloads (FE 01).
    for (unsigned code = 1; code <= 3; ++code) {
        std::string rsc_error;
        const std::string rsc = make_rsc(source, m, language, code, rsc_error, tg);
        if (rsc.empty()) {
            rr.error = rsc_error.empty() ? "cannot emit RAC source" : rsc_error;
            return rr;
        }
        rr.rsc_text = rsc;
        rr.rsc_path = rsc_path;
        if (rsc_path.empty() || !write_text_file(rsc_path, rsc)) {
            rr.error = "cannot write the RAC source: " + rsc_path;
            return rr;
        }

        const fs::path rsc_file = fs::absolute(rsc_path, ec);
        const std::string command = "cd " + shell_quote(rac_dir.string()) + " && " +
                                    shell_quote(py) + " " +
                                    shell_quote(rac_file.filename().string()) + " " +
                                    shell_quote(model_dir) + " " +
                                    shell_quote(rsc_file.string()) + " 2>&1";
        std::string output;
        const int status = run_capture(command, output);
        rr.log = output;
        if (status != 0) {
            rr.error = "the RAC compiler failed (exit " + std::to_string(status) + ")";
            if (!output.empty()) rr.error += ": " + output;
            return rr;
        }
        const std::vector<RacSection> sections = parse_rac_output(output);
        const RacSection* main = nullptr;
        const RacSection* launcher = nullptr;
        for (const auto& section : sections) {
            const std::string name = lowercase_ascii(section.name);
            if ((name == "main" || name.empty()) && !main) main = &section;
            if (name == "launcher" && !launcher) launcher = &section;
        }
        if (!main || main->bytes.empty()) {
            rr.error = "the RAC compiler produced no main section";
            return rr;
        }
        const size_t limit = code == 1 ? 0x1FEu : (code == 2 ? 0x2FEu : 0x3FEu);
        if (main->bytes.size() > limit && code < 3) continue;
        if (!launcher || launcher->bytes.empty()) {
            rr.error = "the RAC compiler produced no @section.launcher; ROP needs one";
            return rr;
        }
        rr.ran = true;
        rr.payload = main->bytes;
        rr.payload_base = main->has_backup ? main->backup : main->org;
        rr.launcher = launcher->bytes;
        rr.launcher_base = launcher->org;
        rr.ok = true;
        return rr;
    }
    rr.error = "the RAC compiler produced no usable sections";
    return rr;
}

} // namespace wiz
