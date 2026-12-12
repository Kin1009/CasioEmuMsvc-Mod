// cwx_find.hpp - signature/structural CWX firmware analysis and ROM patching.
//
// This is the C++ port of the generalized CWX analyzer (cwx_analyzer.py) and
// of cwiz_os/tools/relocate_blob.py.  Every address used by the patch is
// DERIVED FROM THE ROM IMAGE: menu records, mode count, name pointers,
// set_mode chain, main dispatch loop, each slot's case/entry, the safe code
// region and the patched entry.  There are no per-model address constants.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace wiz {

struct CwxCase {
    uint32_t addr = 0;     // address of the BL/B instruction in the dispatch chain
    uint32_t entry = 0;    // its current target
    std::string kind;      // "BL" or "B"
};

struct CwxSlot {
    int slot = 0;          // 1-based
    uint32_t rec = 0;      // menu record address
    uint8_t code = 0;      // firmware mode id
    uint32_t case_addr = 0;  // 0 when this slot uses the default case
    uint32_t entry = 0;
    std::string name;
};

struct CwxRegion {
    uint32_t lo = 0;
    uint32_t hi = 0;       // exclusive
};

struct CwxAnalysis {
    bool ok = false;
    std::string error;
    uint32_t size = 0;
    std::string family, tag;
    uint32_t mode_count_addr = 0;
    int mode_count = 0;
    uint32_t mode_count_sig = 0;
    uint32_t menu_base = 0;
    int records = 0;
    std::string menu_how;
    uint32_t name_base = 0;
    uint32_t set_mode_cmp = 0;
    uint32_t set_mode_store = 0;
    uint32_t dispatch_loop = 0;
    uint32_t dispatch_cont = 0;
    uint32_t default_addr = 0;
    uint32_t default_entry = 0;
    std::map<uint8_t, CwxCase> cases;
    std::vector<CwxSlot> slots;
    std::vector<CwxRegion> critical;  // regions the patch must not overwrite
};

// Analyse a 256 KiB nX-U16/100 (hardware_id 4) CWX image.  No model table.
CwxAnalysis analyze_cwx(const std::vector<uint8_t>& rom);

struct RelocStats {
    uint32_t b = 0, bl = 0, data_refs = 0;
    uint32_t skipped_data_patterns = 0, skipped_external = 0;
    uint32_t data_start = 0;
};

struct RelocResult {
    bool ok = false;
    std::string error;
    std::vector<uint8_t> blob;  // same size as the input
    RelocStats stats;
};

// Rewrite an origin-0 blob for linear load address `base` (bank<<16 | offset).
// Absolute B/BL targets inside the blob gain the bank nibble and the offset
// delta; 16-bit ROM data addresses built from MOV-immediate pairs gain the
// delta.  DSRI prefixes are emitted by the compiler and need no rewriting.
RelocResult relocate_blob(const std::vector<uint8_t>& blob, uint32_t base);

struct PatchResult {
    bool ok = false;
    std::string error;
    std::vector<uint8_t> rom;         // a complete patched image
    std::vector<std::string> changes; // one line per modified region (evidence)
    std::vector<std::string> warnings;
    uint32_t bank = 0, base = 0, blob_size = 0, blob_entry = 0, entry = 0;
    uint32_t menu_base = 0, mode_count_addr = 0, dispatch_loop = 0;
    uint32_t case_addr = 0, old_entry = 0;
    uint32_t halt_addr = 0, return_addr = 0;  // app __wiz_halt -> exit stub -> home
    uint32_t stub_addr = 0, stub_size = 0;
    int slot = 0;
    uint8_t mode_code = 0;
    std::string descriptor;           // JSON patch descriptor for the output dir
    CwxAnalysis analysis;
    RelocStats reloc;
};

// Compile `blob` at origin 0 (cwreloc target), then patch it into `rom`.
// `blob_entry` is the blob's reset vector / _START symbol (an origin-0 offset).
// `bank` comes from the target's rom_seg (1 for cwreloc1).  `slot` is 1-based
// from #cwapp N / #slot N.  All firmware addresses are discovered by
// analyze_cwx(); the code cave is discovered by a structural scan.
PatchResult patch_cwx_reloc(const std::vector<uint8_t>& rom,
                            const std::vector<uint8_t>& blob, uint32_t blob_entry,
                            uint32_t bank, int slot);

}  // namespace wiz
