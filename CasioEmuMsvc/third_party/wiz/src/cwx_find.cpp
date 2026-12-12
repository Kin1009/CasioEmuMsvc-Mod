// cwx_find.cpp - C++ port of the generalized CWX ROM analyzer and relocator.
//
// Source of the algorithms (kept as documentation/validation helpers):
//   /private/var/folders/.../opencode/cwx_analyzer.py
//   /Volumes/Code/Wiz/cwiz_os/tools/relocate_blob.py
// Instruction boundaries and branches use the exact nX-U16/100 opcode table
// generated from the CasioEmuMsvc emulator (nxu16_ops.hpp).  No address is a
// constant: every value reported here is found by signature/structural scans.
#include "cwx_find.hpp"

#include <algorithm>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <set>

#include "common.hpp"
#include "nxu16_ops.hpp"

namespace wiz {
namespace {

constexpr uint32_t kRomSize = 0x40000;

uint16_t rd16(const std::vector<uint8_t>& r, uint32_t o) {
    if (o + 1 >= r.size()) return 0;
    return (uint16_t)(r[o] | (r[o + 1] << 8));
}

std::string cstr_at(const std::vector<uint8_t>& r, uint32_t a, size_t limit = 48) {
    std::string s;
    while (a < r.size() && r[a] && s.size() < limit) {
        s += (char)r[a];
        a++;
    }
    return s;
}

bool printable(const std::string& s) {
    if (s.size() < 3) return false;
    for (unsigned char c : s)
        if (c < 32 || c >= 127) return false;
    return true;
}

std::vector<int> sig_bytes(const char* text) {
    std::vector<int> out;
    std::string s;
    for (const char* p = text; *p; ++p) {
        if (*p == ' ') {
            if (!s.empty()) {
                out.push_back(s == "??" ? -1 : (int)std::strtol(s.c_str(), nullptr, 16));
                s.clear();
            }
        } else {
            s += *p;
        }
    }
    if (!s.empty()) out.push_back(s == "??" ? -1 : (int)std::strtol(s.c_str(), nullptr, 16));
    return out;
}

int find_sig(const std::vector<uint8_t>& r, const std::vector<int>& pat, uint32_t start = 0) {
    if (pat.empty() || start > r.size()) return -1;
    for (uint32_t i = start; i + pat.size() <= r.size(); i++) {
        bool hit = true;
        for (size_t k = 0; k < pat.size(); k++)
            if (pat[k] >= 0 && r[i + k] != (uint8_t)pat[k]) { hit = false; break; }
        if (hit) return (int)i;
    }
    return -1;
}

// ------------------------------------------------------------- minimal decoder
struct Insn {
    uint32_t addr = 0, next = 0, target = 0;
    uint16_t op = 0, imm = 0;
    int size = 2;
    std::string handler, mnem;
    int hint = 0, cond = -1, r0 = -1, r1 = -1, val1 = 0, size0 = 0, size1 = 0;
    bool has_target = false, fallthrough = true, has_imm = false;
};

Insn decode(const std::vector<uint8_t>& r, uint32_t addr) {
    Insn d;
    d.addr = addr;
    d.op = rd16(r, addr);
    const nxu16::OpEntry* e = nullptr;
    for (const auto& o : nxu16::kOps)
        if ((d.op & o.fixed) == (o.base & o.fixed)) { e = &o; break; }
    if (!e) {
        d.handler = "UNKNOWN";
        d.mnem = "DW";
        d.fallthrough = false;
        d.next = addr + 2;
        return d;
    }
    d.handler = e->handler;
    d.hint = e->hint;
    // s0/s1 say whether an operand is a register; the bit fields are decoded
    // either way (an immediate operand has s==0 but still carries bits).
    int v0 = (int)((d.op >> e->sh0) & e->m0);
    int v1 = (int)((d.op >> e->sh1) & e->m1);
    d.r0 = e->s0 ? v0 : -1;
    d.r1 = e->s1 ? v1 : -1;
    d.val1 = v1;  // immediate operand value even when operand 1 is an immediate
    d.size0 = e->s0;
    d.size1 = e->s1;
    d.size = 2 + ((e->hint & nxu16::H_TI) ? 2 : 0);
    if (e->hint & nxu16::H_TI) {
        d.imm = rd16(r, addr + 2);
        d.has_imm = true;
    }
    d.next = addr + d.size;

    if (e->handler == "SUB" || e->handler == "SUBC") {
        d.mnem = (e->hint & nxu16::H_WB) ? e->handler : "CMP";
    } else if (e->handler == "MOV16") {
        d.mnem = "MOV";
    } else {
        d.mnem = e->handler;
    }

    if (e->handler == "B" || e->handler == "BL") {
        if (e->hint & nxu16::H_TI) {
            d.has_target = true;
            d.target = (((d.op >> 8) & 0xF) << 16) | d.imm;
            d.fallthrough = (e->handler == "BL");
        } else {
            d.fallthrough = false;  // register-indirect branch
        }
    } else if (e->handler == "BC") {
        d.cond = (d.op >> 8) & 0xF;
        int8_t disp = (int8_t)(d.op & 0xFF);
        d.has_target = true;
        d.target = (addr & 0xFFFF0000u) | ((addr + 2 + 2 * disp) & 0xFFFFu);
        d.fallthrough = (d.cond != 14);  // BAL is unconditional
        static const char* names[16] = {"BGE", "BLT", "BGT", "BLE", "BGES", "BLTS",
                                        "BGTS", "BLES", "BNE",  "BEQ", "BNV", "BOV",
                                        "BPS", "BNS", "BAL", "BF"};
        d.mnem = names[d.cond];
    } else if (e->handler == "RT" || e->handler == "RTI" || e->handler == "BRK") {
        d.fallthrough = false;
    }
    return d;
}

bool is_cmp_reg_imm(const Insn& i, int reg, int& imm) {
    if (i.mnem != "CMP" || i.size0 != 1 || i.size1 != 0 || i.r0 != reg) return false;
    imm = i.val1;
    return true;
}

bool is_abs_branch(const Insn& i) {
    return i.size == 4 && (i.handler == "B" || i.handler == "BL") && i.has_target;
}

bool is_rel_branch(const Insn& i, int cond) {
    return i.handler == "BC" && i.cond == cond;
}

// ------------------------------------------------------------------- analyzer
const char* kModeCountSigs[] = {
    "ce f8 01 ?? ?? ?? 10 90 ?? ?? 04 70 02 c0 01 10 01 ce",
    "ce f8 01 ?? ?? ?? 10 90 ?? ?? 04 70 ?? c0 01 10 01 ce",
    "10 90 ?? ?? 04 70 02 c0 01 10 01 ce",
};
const char* kMenuSig =
    "00 70 01 c8 04 06 00 e4 0d ce 45 f0 06 e2 01 ?? ?? ?? 08 90 ?? ??";

bool valid_record(const std::vector<uint8_t>& r, uint32_t o) {
    if (o + 6 > r.size()) return false;
    uint32_t ip = rd16(r, o), dp = rd16(r, o + 4);
    if (!(ip >= 0x100 && ip <= r.size() - 138)) return false;
    if (r[o + 3] != 0 || dp + 4 > r.size()) return false;
    if (r[dp] != 2 && r[dp] != 4) return false;
    if (r[dp + 2] || r[dp + 3]) return false;
    return r[dp + 1] >= 2 && r[dp + 1] <= 40;
}

struct Dispatch {
    uint32_t loop = 0, cont = 0, default_addr = 0, default_entry = 0;
    std::map<uint8_t, CwxCase> cases;
};

Dispatch discover_dispatch(const std::vector<uint8_t>& r) {
    static const uint8_t pat[4] = {0x10, 0x90, 0x11, 0xD1};  // L R0, [D111]
    Dispatch best;
    for (uint32_t off = 0; off + 4 <= r.size(); off++) {
        if (std::memcmp(&r[off], pat, 4) != 0) continue;
        uint32_t a = off + 4;
        std::map<uint8_t, uint32_t> raw;
        int code = -1;
        uint32_t def_addr = 0, def_entry = 0, cont = 0;
        for (int step = 0; step < 64; step++) {
            Insn i = decode(r, a);
            int imm = 0;
            if (is_cmp_reg_imm(i, 0, imm)) { code = imm; a = i.next; continue; }
            if (i.handler == "BC" && (i.cond == 9 || i.cond == 8)) {
                uint32_t case_addr = i.target;
                if (i.cond == 8) {  // BNE next / B case
                    Insn b = decode(r, i.next);
                    if (is_rel_branch(b, 14)) { case_addr = b.target; a = b.next; }
                }
                if (code >= 0 && case_addr > a) raw[(uint8_t)code] = case_addr;
                a = i.next;
                continue;
            }
            if (is_abs_branch(i)) {
                def_addr = a;
                def_entry = i.target;
                Insn back = decode(r, i.next);
                if (is_rel_branch(back, 14) && back.target == off) cont = i.next;
                break;
            }
            break;
        }
        if (!cont) continue;
        std::map<uint8_t, CwxCase> resolved;
        for (const auto& kv : raw) {
            Insn j = decode(r, kv.second);
            if (!is_abs_branch(j)) continue;
            Insn k = decode(r, j.next);
            if (is_rel_branch(k, 14) && k.target == cont)
                resolved[kv.first] = CwxCase{kv.second, j.target,
                                             j.handler == "BL" ? "BL" : "B"};
        }
        if (resolved.size() >= 2 && resolved.size() > best.cases.size()) {
            best.loop = off;
            best.cont = cont;
            best.default_addr = def_addr;
            best.default_entry = def_entry;
            best.cases = std::move(resolved);
        }
    }
    return best;
}

std::pair<uint32_t, uint32_t> discover_set_mode(const std::vector<uint8_t>& r) {
    static const uint8_t pat[4] = {0x11, 0x98, 0x11, 0xD1};  // ST R8, [D111]
    for (uint32_t off = 0; off + 4 <= r.size(); off++) {
        if (std::memcmp(&r[off], pat, 4) != 0) continue;
        uint32_t a = off + 4;
        for (int k = 0; k < 12; k++) {
            Insn i = decode(r, a);
            int imm = 0;
            if (is_cmp_reg_imm(i, 8, imm)) {
                Insn j = decode(r, i.next);
                if (is_rel_branch(j, 9) || is_rel_branch(j, 8) || is_rel_branch(j, 14))
                    return {i.addr, off};
                break;
            }
            a = i.next;
        }
    }
    return {0, 0};
}

std::set<uint32_t> printable_pointer_offsets(const std::vector<uint8_t>& r) {
    std::set<uint32_t> good;
    for (uint32_t o = 0x100; o + 2 < r.size(); o += 2) {
        uint32_t p = rd16(r, o);
        if (p < 0x100 || p >= r.size()) continue;
        std::string s = cstr_at(r, p, 24);
        if (printable(s)) good.insert(o);
    }
    return good;
}

}  // namespace

CwxAnalysis analyze_cwx(const std::vector<uint8_t>& rom) {
    CwxAnalysis a;
    a.size = (uint32_t)rom.size();
    if (rom.size() != kRomSize) {
        a.error = fmt("ROM is %zu bytes; a CWX image is %u", rom.size(), kRomSize);
        return a;
    }
    // Family: 256 KiB + a 'CY-<id>' tag found by scanning the header tail.
    for (uint32_t o = kRomSize - 0x100; o + 8 <= kRomSize; o++) {
        if (rom[o] == 'C' && rom[o + 1] == 'Y' && rom[o + 2] == '-' &&
            rom[o + 3] >= '0' && rom[o + 3] <= '9') {
            a.family = "CWX";
            a.tag = std::string((const char*)&rom[o], 8);
            break;
        }
    }
    if (a.family.empty()) a.family = "CWX?";

    for (const char* sig : kModeCountSigs) {
        std::vector<int> pat = sig_bytes(sig);
        int off = find_sig(rom, pat);
        if (off < 0) continue;
        for (size_t k = 0; k + 4 <= pat.size(); k++) {
            if (pat[k] == 0x10 && pat[k + 1] == 0x90) {
                uint32_t addr = rd16(rom, (uint32_t)off + k + 2);
                if (addr > 0 && addr < kRomSize - 1 && rom[addr] > 0 && rom[addr] <= 24) {
                    a.mode_count_addr = addr;
                    a.mode_count = rom[addr];
                    a.mode_count_sig = (uint32_t)off;
                    break;
                }
            }
        }
        if (a.mode_count_addr) break;
    }

    std::vector<int> msig = sig_bytes(kMenuSig);
    int h1 = find_sig(rom, msig);
    if (h1 >= 0) {
        uint32_t base = rd16(rom, (uint32_t)h1 + 20);
        base = base >= 2 ? base - 2 : 0;
        int n = 0;
        while (valid_record(rom, base + 6 * n)) n++;
        if (n >= 2) {
            a.menu_base = base;
            a.records = n;
            a.menu_how = "signature";
        }
    }
    if (!a.menu_base) {
        uint32_t best_base = 0;
        int best_n = 0;
        for (uint32_t base = 0x100; base + 6 < rom.size(); base += 2) {
            if (!valid_record(rom, base)) continue;
            int n = 1;
            while (valid_record(rom, base + 6 * n)) n++;
            if (n > best_n) { best_n = n; best_base = base; }
        }
        if (best_n >= 2) {
            a.menu_base = best_base;
            a.records = best_n;
            a.menu_how = "structural";
        }
    }
    if (!a.menu_base) { a.error = "menu table not found"; return a; }

    Dispatch disp = discover_dispatch(rom);
    if (disp.cases.empty()) { a.error = "main dispatch not found"; return a; }
    a.dispatch_loop = disp.loop;
    a.dispatch_cont = disp.cont;
    a.default_addr = disp.default_addr;
    a.default_entry = disp.default_entry;
    a.cases = disp.cases;
    auto sm = discover_set_mode(rom);
    a.set_mode_cmp = sm.first;
    a.set_mode_store = sm.second;

    auto good = printable_pointer_offsets(rom);
    std::set<int> idxs;
    for (int k = 0; k < a.records; k++) {
        uint32_t dp = rd16(rom, a.menu_base + 6 * k + 4);
        if (dp + 2 < rom.size()) idxs.insert(rom[dp + 1]);
    }
    if (!idxs.empty()) {
        int max_idx = *idxs.rbegin();
        uint32_t hi = 2 * (max_idx >= 2 ? max_idx - 2 : 0);
        uint32_t need = std::max(3, (int)idxs.size() - 2);
        std::vector<uint32_t> cands;
        for (uint32_t base : good) {
            if (base + hi + 2 > rom.size()) continue;
            int score = 0;
            for (int i = 2; i <= max_idx; i++)
                if (good.count(base + 2 * (i - 2))) score++;
            if (score < need) continue;
            uint32_t s = base;
            while (s >= 2 && good.count(s - 2)) s -= 2;
            if (s == base - 2) cands.push_back(base);
        }
        std::sort(cands.begin(), cands.end());
        if (!cands.empty()) a.name_base = cands[0];
    }

    for (int k = 0; k < a.records; k++) {
        uint32_t o = a.menu_base + 6 * k;
        uint8_t code = rom[o + 2];
        CwxSlot s;
        s.slot = k + 1;
        s.rec = o;
        s.code = code;
        auto it = a.cases.find(code);
        if (it != a.cases.end()) {
            s.case_addr = it->second.addr;
            s.entry = it->second.entry;
        } else {
            s.entry = a.default_entry;
        }
        if (a.name_base) {
            uint32_t dp = rd16(rom, o + 4);
            if (dp + 2 < rom.size() && rom[dp + 1] >= 2) {
                uint32_t np = rd16(rom, a.name_base + 2 * (rom[dp + 1] - 2));
                if (np < rom.size()) s.name = cstr_at(rom, np, 16);
            }
        }
        a.slots.push_back(s);
    }

    // Critical regions the patch must never overwrite.
    a.critical.push_back(CwxRegion{0, 0x40});
    if (a.mode_count_addr) a.critical.push_back({a.mode_count_addr, a.mode_count_addr + 1});
    a.critical.push_back({a.menu_base, a.menu_base + 6 * (uint32_t)a.records});
    if (a.name_base) a.critical.push_back({a.name_base, a.name_base + 2 * 40});
    a.critical.push_back({a.dispatch_loop, a.dispatch_cont + 4});
    a.critical.push_back({a.default_addr, a.default_addr + 4});
    if (a.set_mode_cmp) a.critical.push_back({a.set_mode_cmp - 16, a.set_mode_cmp + 64});
    for (const auto& kv : a.cases) a.critical.push_back({kv.second.addr, kv.second.addr + 4});

    a.ok = true;
    return a;
}

// ------------------------------------------------------------------- relocator
namespace {

std::map<uint32_t, Insn> decode_image(const std::vector<uint8_t>& blob, std::string& err) {
    std::map<uint32_t, Insn> insns;
    uint32_t addr = 0;
    while (addr < blob.size()) {
        Insn i = decode(blob, addr);
        if (addr + i.size > blob.size()) {
            err = fmt("incomplete instruction at 0x%X", addr);
            return {};
        }
        insns[addr] = i;
        addr += i.size;
    }
    return insns;
}

bool mov_imm(const Insn& i, int& reg, int& imm) {
    if (i.handler != "MOV" || i.size != 2 || i.size0 != 1 || i.size1 != 0) return false;
    reg = i.r0;
    imm = i.val1;
    return true;
}

uint32_t detect_data_start(const std::vector<uint8_t>& blob,
                           const std::map<uint32_t, Insn>& insns, std::string& err) {
    std::set<uint32_t> values;
    for (const auto& kv : insns) {
        uint32_t a = kv.first;
        const Insn& i = kv.second;
        if (a + i.size >= blob.size()) continue;
        auto it = insns.find(a + i.size);
        if (it == insns.end()) continue;
        int r0 = -1, lo = 0, r1 = -1, hi = 0;
        if (!mov_imm(i, r0, lo) || !mov_imm(it->second, r1, hi)) continue;
        if (r1 != r0 + 1 || (r0 & 1)) continue;
        uint32_t v = (uint32_t)lo | ((uint32_t)hi << 8);
        if (v < blob.size()) values.insert(v);
    }
    if (values.size() < 2) {
        err = "cannot auto-detect ROM data start (no MOV immediate pairs)";
        return 0;
    }
    uint32_t best_gap = 0, boundary = *values.rbegin();
    uint32_t prev = *values.begin();
    for (uint32_t v : values) {
        if (v == prev) continue;
        if (v - prev > best_gap) { best_gap = v - prev; boundary = v; }
        prev = v;
    }
    if (boundary < blob.size() / 2) {
        err = fmt("auto-detected data start 0x%X is below half the blob", boundary);
        return 0;
    }
    return boundary;
}

}  // namespace

RelocResult relocate_blob(const std::vector<uint8_t>& blob, uint32_t base) {
    RelocResult out;
    out.blob = blob;
    if (blob.size() < 4) { out.error = "blob is too small to be a compiled CWiz image"; return out; }
    uint32_t bank = (base >> 16) & 0xF;
    uint32_t delta = base & 0xFFFF;
    if (!bank && !delta) { out.error = "blob base 0:0000 needs no relocation"; return out; }
    std::string err;
    auto insns = decode_image(blob, err);
    if (!err.empty()) { out.error = err; return out; }
    std::set<uint32_t> boundaries;
    for (const auto& kv : insns) boundaries.insert(kv.first);
    uint32_t data_start = detect_data_start(blob, insns, err);
    if (!err.empty()) { out.error = err; return out; }
    if ((uint64_t)delta + blob.size() - 1 > 0xFFFF) {
        out.error = fmt("blob base 0x%X pushes offset 0x%zX past 0xFFFF", base, blob.size() - 1);
        return out;
    }
    out.stats.data_start = data_start;

    for (const auto& kv : insns) {
        uint32_t a = kv.first;
        const Insn& i = kv.second;
        // Absolute B/BL encoded as 0xF000/0xF001 + one long-immediate word.
        if (!is_abs_branch(i)) continue;
        if (!(blob[a] == 0x00 || blob[a] == 0x01) || blob[a + 1] < 0xF0) {
            out.stats.skipped_data_patterns++;
            continue;
        }
        uint32_t old_bank = blob[a + 1] & 0x0F;
        uint32_t old_off = rd16(blob, a + 2);
        if (old_bank != 0) { out.stats.skipped_data_patterns++; continue; }
        if (old_off >= blob.size()) { out.stats.skipped_external++; continue; }
        if (!boundaries.count(old_off)) {
            out.error = fmt("0x%X: branch target 0x%X is not an instruction boundary", a, old_off);
            return out;
        }
        uint32_t new_off = old_off + delta;
        out.blob[a + 1] = (uint8_t)(0xF0 | bank);
        out.blob[a + 2] = (uint8_t)(new_off & 0xFF);
        out.blob[a + 3] = (uint8_t)((new_off >> 8) & 0xFF);
        if (blob[a] == 0x01) out.stats.bl++;
        else out.stats.b++;
    }
    for (const auto& kv : insns) {
        uint32_t a = kv.first;
        const Insn& i = kv.second;
        auto it = insns.find(a + i.size);
        if (it == insns.end()) continue;
        int r0 = -1, lo = 0, r1 = -1, hi = 0;
        if (!mov_imm(i, r0, lo) || !mov_imm(it->second, r1, hi)) continue;
        if (r1 != r0 + 1 || (r0 & 1)) continue;
        uint32_t old = (uint32_t)lo | ((uint32_t)hi << 8);
        if (old < data_start || old >= blob.size()) continue;
        uint32_t fresh = old + delta;
        if (fresh < data_start + delta || fresh >= blob.size() + delta) {
            out.error = fmt("0x%X: relocated data address 0x%X is invalid", a, fresh);
            return out;
        }
        out.blob[a] = (uint8_t)(fresh & 0xFF);
        out.blob[a + i.size] = (uint8_t)((fresh >> 8) & 0xFF);
        out.stats.data_refs++;
    }
    out.ok = true;
    return out;
}

// ---------------------------------------------------------------- safe region
namespace {

// Find a code cave in `bank` by structural scanning: no hardcoded address.
// Reachable instructions (CFG from the vector table) and discovered firmware
// tables score as blockers; all-free 0xFF flash scores as a bonus.
uint32_t find_safe_region(const CwxAnalysis& a, const std::vector<uint8_t>& rom,
                          uint32_t bank, uint32_t size, std::vector<std::string>& warnings) {
    const uint32_t lo = bank * 0x10000, hi = lo + 0x10000;
    if (size > 0x10000) { warnings.push_back("blob is larger than a bank"); return 0; }
    std::vector<int> block(0x10000, 0), ff(0x10000, 0);
    for (uint32_t x = 0; x < 0x10000; x++) ff[x] = (rom[lo + x] == 0xFF) ? 1 : 0;
    for (const CwxRegion& r : a.critical) {
        uint32_t s = std::max(r.lo, lo), e = std::min(r.hi, hi);
        for (uint32_t x = s; x < e; x++) block[x - lo] += 16;
    }
    // CFG from the reset/interrupt vectors.
    std::map<uint32_t, Insn> insns;
    uint32_t pc = 0;
    while (pc + 2 <= rom.size()) {
        Insn i = decode(rom, pc);
        insns[pc] = i;
        pc += i.size;
    }
    std::vector<uint8_t> seen(rom.size(), 0);
    std::deque<uint32_t> q;
    for (uint32_t o = 0; o < 0x40; o += 2) q.push_back(rd16(rom, o));
    while (!q.empty()) {
        uint32_t x = q.front();
        q.pop_front();
        if (x >= rom.size() || seen[x]) continue;
        seen[x] = 1;
        auto it = insns.find(x);
        if (it == insns.end()) continue;
        const Insn& i = it->second;
        if (i.has_target) q.push_back(i.target);
        if (i.fallthrough) q.push_back(i.next);
    }
    for (uint32_t x = lo; x < hi; x++)
        if (seen[x]) block[x - lo] += 1;
    // A function whose first instruction we overwrite is far worse than code
    // in the middle of a routine: its callers jump straight into the blob.
    // Count incoming absolute/relative branch targets (structural, no table):
    // the first one into bank 1 is a boot-critical BL, so it must be avoided.
    std::vector<int> targets(0x10000, 0);
    for (const auto& kv : insns) {
        const Insn& i = kv.second;
        if (!i.has_target || i.target < lo || i.target >= hi) continue;
        int weight = (i.handler == "B" || i.handler == "BL") ? 32 : 4;
        targets[i.target - lo] += weight;
    }
    for (uint32_t x = 0; x < 0x10000; x++) block[x] += targets[x];

    std::vector<uint32_t> bp(0x10001, 0), fp(0x10001, 0);
    for (uint32_t x = 0; x < 0x10000; x++) {
        bp[x + 1] = bp[x] + block[x];
        fp[x + 1] = fp[x] + ff[x];
    }
    // Score lexicographically: (1) no called entry point in the blob's first
    // 0x100 bytes, (2) maximum clearance to the nearest called entry on either
    // side (the natural "cave" between functions), (3) fewest other references,
    // (4) most free flash.  Rule (1) is essential: a bank-1 entry called from
    // bank-0 boot code is overwritten by the blob otherwise and the firmware
    // never reaches its menu.
    std::vector<uint32_t> entries;
    for (uint32_t x = 0; x < 0x10000; x++)
        if (targets[x] >= 32) entries.push_back(lo + x);
    uint32_t best_start = lo, best_clearance = 0, best_blocked = 0, best_ff = 0;
    uint64_t best_score = ~0ULL;
    for (uint32_t off = 0; off + size <= 0x10000; off += 2) {
        uint32_t head_entries = 0;
        for (uint32_t x = off; x < std::min(off + 0x100, 0x10000u); x++)
            if (targets[x] >= 32) head_entries++;
        auto it = std::lower_bound(entries.begin(), entries.end(), lo + off);
        uint32_t prev = it == entries.begin() ? lo : *std::prev(it);
        uint32_t next = it == entries.end() ? lo + 0x10000 : *it;
        uint32_t clearance = std::min((lo + off) - prev, next - (lo + off));
        uint32_t blocked = bp[off + size] - bp[off];
        uint32_t free = fp[off + size] - fp[off];
        uint64_t score = ((uint64_t)(head_entries ? 1 : 0) << 60) |
                         ((uint64_t)(0xFFFFFFFFu - clearance) << 32) | blocked;
        if (score < best_score || (score == best_score && free > best_ff)) {
            best_score = score;
            best_clearance = clearance;
            best_blocked = blocked;
            best_ff = free;
            best_start = lo + off;
        }
    }
    if (best_blocked)
        warnings.push_back(fmt("no fully free %u-byte cave in bank %u; using the "
                               "widest entry-free window at 0x%X (%u referenced bytes; "
                               "%u bytes to the nearest discovered call entry)",
                               size, bank, best_start, best_blocked, best_clearance));
    return best_start;
}

std::string json_escape(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += (char)c;
    }
    return out;
}

}  // namespace

PatchResult patch_cwx_reloc(const std::vector<uint8_t>& rom,
                            const std::vector<uint8_t>& blob, uint32_t blob_entry,
                            uint32_t bank, int slot) {
    PatchResult p;
    p.analysis = analyze_cwx(rom);
    p.bank = bank;
    p.blob_size = (uint32_t)blob.size();
    p.blob_entry = blob_entry;
    p.slot = slot;
    if (!p.analysis.ok) { p.error = p.analysis.error; return p; }
    p.menu_base = p.analysis.menu_base;
    p.mode_count_addr = p.analysis.mode_count_addr;
    p.dispatch_loop = p.analysis.dispatch_loop;

    if (blob_entry >= blob.size() || blob_entry < 4) {
        p.error = fmt("blob entry 0x%X is outside the %zu-byte blob", blob_entry, blob.size());
        return p;
    }
    if (!(1 <= slot && slot <= p.analysis.records)) {
        p.error = fmt("slot must be 1..%d for this ROM (found %d)", p.analysis.records, slot);
        return p;
    }
    const CwxSlot& s = p.analysis.slots[slot - 1];
    p.mode_code = s.code;
    if (!s.case_addr) {
        p.error = fmt("slot %d uses the default dispatch case; #patch needs an explicit "
                      "case to redirect", slot);
        return p;
    }
    Insn case_insn = decode(rom, s.case_addr);
    if (!is_abs_branch(case_insn)) {
        p.error = fmt("slot %d case at 0x%X is %s, not an absolute B/BL; #patch cannot "
                      "fit a bank-1 target there", slot, s.case_addr, case_insn.mnem.c_str());
        return p;
    }
    uint32_t base = find_safe_region(p.analysis, rom, bank, (uint32_t)blob.size(), p.warnings);
    if (!base) { p.error = "no safe code region found in bank " + std::to_string(bank); return p; }
    p.base = base;
    p.entry = base + blob_entry;

    RelocResult rr = relocate_blob(blob, base);
    if (!rr.ok) { p.error = "relocation failed: " + rr.error; return p; }
    p.reloc = rr.stats;
    p.rom = rom;
    for (uint32_t i = 0; i < rr.blob.size(); i++) p.rom[base + i] = rr.blob[i];
    p.changes.push_back(fmt("0x%X  relocated %zu-byte blob (DSRI #%u data bank)",
                            base, blob.size(), bank));
    p.changes.push_back(fmt("0x%X  branches B=%u BL=%u, ROM data refs=%u, data start 0x%X",
                            base, rr.stats.b, rr.stats.bl, rr.stats.data_refs,
                            rr.stats.data_start));

    // Redirect the discovered dispatch case to the relocated reset entry.
    uint8_t opcode = (uint8_t)(case_insn.handler == "BL" ? 0x01 : 0x00);
    p.case_addr = s.case_addr;
    p.old_entry = case_insn.target;
    p.rom[s.case_addr] = opcode;
    p.rom[s.case_addr + 1] = (uint8_t)(0xF0 | bank);
    p.rom[s.case_addr + 2] = (uint8_t)(p.entry & 0xFF);
    p.rom[s.case_addr + 3] = (uint8_t)((p.entry >> 8) & 0xFF);
    p.changes.push_back(fmt("0x%X  slot %d (%s) mode %02X: %s 0x%X -> BL 0x%X",
                            s.case_addr, slot, s.name.c_str(), s.code,
                            case_insn.mnem.c_str(), p.old_entry, p.entry));

    // Clean return-to-firmware. Codegen emits `B __wiz_halt` as a self-branch
    // immediately after `BL f_main`. Redirect it to the instruction following
    // the discovered dispatch case, so a source-level `return` from main (for
    // example on MENU) resumes the firmware loop. Found structurally: the
    // first absolute B whose target is its own address in the relocated blob.
    uint32_t halt_off = 0;
    for (uint32_t o = 0; o + 4 <= rr.blob.size();) {
        Insn i = decode(rr.blob, o);
        if (is_abs_branch(i) && i.handler == "B" && i.target == base + o) {
            halt_off = o;
            break;
        }
        if (i.next <= o) break;
        o = i.next;
    }
    if (halt_off) {
        // Discover where the stock app of this slot goes when it finishes:
        // its entry typically begins with an absolute B to the mode's home
        // routine (e.g. Complex -> Calculate). That is the clean exit target.
        // Fall back to the instruction after the dispatch case.
        uint32_t home = s.case_addr + (uint32_t)case_insn.size;
        Insn stock = decode(rom, p.old_entry);
        if (is_abs_branch(stock) && stock.has_target) home = stock.target;

        // Emit the exit trampoline just past the relocated blob. The cave
        // scanner guarantees clearance to the nearest called entry; 38 bytes
        // is far below that margin. It restores the home-mode state and idle
        // key-scan registers, then branches to the discovered home routine.
        const uint32_t stub = (base + (uint32_t)blob.size() + 8u) & ~1u;
        auto put = [&](uint32_t at, std::initializer_list<uint8_t> bs) {
            uint32_t a = at;
            for (uint8_t v : bs) p.rom[a++] = v;
            return a;
        };
        uint8_t mode = p.analysis.slots.empty() ? 1 : p.analysis.slots[0].code;
        uint32_t a = stub;
        a = put(a, {(uint8_t)mode, 0x00, 0x11, 0x90, 0x11, 0xD1});  // D111 = mode
        a = put(a, {0x00, 0x00, 0x11, 0x90, 0x12, 0xD1});          // D112 = 0
        a = put(a, {0x00, 0x00, 0x11, 0x90, 0x13, 0xD1});          // D113 = 0
        a = put(a, {0xFF, 0x00, 0x11, 0x90, 0x42, 0xF0});          // F042 = FF
        a = put(a, {0x80, 0x00, 0x11, 0x90, 0x44, 0xF0});          // F044 = 80
        a = put(a, {0x7F, 0x00, 0x11, 0x90, 0x46, 0xF0});          // F046 = 7F
        a = put(a, {0x00, (uint8_t)(0xF0 | ((home >> 16) & 0xF)),
                    (uint8_t)(home & 0xFF), (uint8_t)((home >> 8) & 0xFF)});
        p.stub_addr = stub;
        p.stub_size = (uint32_t)(a - stub);

        uint32_t halt_addr = base + halt_off;
        p.rom[halt_addr + 0] = 0x00;
        p.rom[halt_addr + 1] = (uint8_t)(0xF0 | ((stub >> 16) & 0xF));
        p.rom[halt_addr + 2] = (uint8_t)(stub & 0xFF);
        p.rom[halt_addr + 3] = (uint8_t)((stub >> 8) & 0xFF);
        p.halt_addr = halt_addr;
        p.return_addr = home;
        p.changes.push_back(fmt("0x%X  __wiz_halt -> B 0x%X (clean exit trampoline)",
                                halt_addr, stub));
        p.changes.push_back(fmt("0x%X  exit stub: mode %02X, key idle, B 0x%X (stock "
                                "entry home)", stub, mode, home));
    } else {
        p.warnings.push_back("no __wiz_halt self-branch found; MENU exit unavailable");
    }

    std::string desc;
    desc += "{\n";
    desc += fmt("  \"tool\": \"wizc #patch\",\n");
    desc += fmt("  \"dispatch_case\": 0x%X,\n", p.case_addr);
    desc += fmt("  \"old_entry\": 0x%X,\n", p.old_entry);
    desc += fmt("  \"new_entry\": 0x%X,\n", p.entry);
    desc += fmt("  \"halt_addr\": 0x%X,\n  \"return_addr\": 0x%X,\n",
                p.halt_addr, p.return_addr);
    desc += fmt("  \"exit_stub\": 0x%X,\n  \"exit_stub_size\": 0x%X,\n",
                p.stub_addr, p.stub_size);
    desc += fmt("  \"blob_base\": 0x%X,\n", base);
    desc += fmt("  \"blob_size\": 0x%X,\n", (unsigned)blob.size());
    desc += fmt("  \"blob_entry\": 0x%X,\n", blob_entry);
    desc += fmt("  \"slot\": %d,\n", slot);
    desc += fmt("  \"mode_code\": \"%02X\",\n", s.code);
    desc += fmt("  \"menu_base\": 0x%X,\n", p.menu_base);
    desc += fmt("  \"mode_count_addr\": 0x%X,\n", p.mode_count_addr);
    desc += fmt("  \"dispatch_loop\": 0x%X,\n", p.dispatch_loop);
    desc += fmt("  \"relocations\": {\"B\": %u, \"BL\": %u, \"data\": %u, "
                "\"data_start\": 0x%X},\n",
                rr.stats.b, rr.stats.bl, rr.stats.data_refs, rr.stats.data_start);
    desc += fmt("  \"menu_name\": \"%s\",\n", json_escape(s.name).c_str());
    desc += fmt("  \"family\": \"%s\", \"tag\": \"%s\"\n",
                p.analysis.family.c_str(), json_escape(p.analysis.tag).c_str());
    desc += "}\n";
    p.descriptor = desc;
    p.ok = true;
    return p;
}

}  // namespace wiz
