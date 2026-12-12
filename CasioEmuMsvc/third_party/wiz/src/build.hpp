// build.hpp - the shared build pipeline: source text -> ROM image + assembly listing.
//
// This is the common back end used by the `wizc` / `wizrun` drivers for both
// source languages:
//
//     Wiz   (.wz)    ->  wiz.hpp   (the original Wiz front end + codegen)
//     CWiz  (.cwiz)  ->  cwiz.hpp  (the independent CWiz compiler)
//
// Both front ends hand back assembly text plus the variable map; this module wraps
// it with the boot template and the runtime, assembles it, and returns the image.
//
// Naming: one calculator is selected per build (see targets.hpp):
//     580  -> cw   (ML620906, nX-U16/100, 192x63, 1 bitplane)
//     880  -> cwii (ML620909, nX-U8/100,  192x64, 2 bitplanes)
//     cwapp       a 580 program patched into fx-580VN X firmware (patch_menu)
#pragma once

#include <map>
#include <string>
#include <vector>

#include "common.hpp"
#include "targets.hpp"

namespace wiz {
// cwapp #preserve: fixed runtime registration capacity and snapshot bytes.
// The hidden state block is allocated through the compiler RAM allocator:
//   0      count (uint8)
//   1      used snapshot bytes (uint8)
//   2..33  8 descriptors of 4 bytes: addr lo/hi, len lo/hi
//   34..   128 snapshot bytes
constexpr int kCwappPreserveRanges = 8;
constexpr int kCwappPreserveBytes = 128;
constexpr int kCwappPreserveStateBytes =
    2 + 4 * kCwappPreserveRanges + kCwappPreserveBytes;


// Which slice of runtime.asm to emit.  With a shared runtime the pure helper
// library is emitted once by the linker; the per-app wrappers (key/menu exit,
// heap init, preserve state and the return path) stay next to the app code.
enum class RuntimePart { Full, Shared, PerApp };

// The one shared copy of the cwapp runtime, built by cwapplink.  App builds use
// `symbols` to emit four-byte branch stubs, so every call in the app still uses
// the original runtime symbol names but lands in this single copy.
struct SharedRuntimeInfo {
    bool active = false;
    uint32_t base = 0;
    uint32_t size = 0;
    std::map<std::string, int> symbols;
};

struct BuildResult {
    std::vector<uint8_t> rom;
    std::string full_asm;
    std::map<std::string, int> variables;  // name -> RAM address
    std::map<std::string, int> syms;       // assembler symbol table
    bool cwapp = false;                    // built for the fx-580VN X menu
    int slot = 2;                          // #slot n (1..12); 2 when absent
    // Extra app form: `#cwapp <slot> <text> <unselected> <selected>`.
    // `cwapp_extra` is false for the legacy bare `#cwapp` form.
    bool cwapp_extra = false;
    int cwapp_slot = 0;
    std::string cwapp_text;
    std::string cwapp_icon;
    std::string cwapp_icon_selected;
    // `#cwapp-replace SLOT`: replace the built-in app in this menu slot
    // instead of appending a new mode (0 when the directive is absent).
    int cwapp_replace_slot = 0;
    // `#patch <target>`: empty for an ordinary build.  cwreloc1 compiles an
    // origin-0 blob that the driver relocates into a discovered ROM cave and
    // installs in the menu slot.
    std::string patch_target;
    bool patch_add_f4_table = false;
};

// Where runtime.asm and the boot templates live. The drivers call set_data_dir()
// once at start-up (auto-detected from the executable's location); the default
// is "./compiler".
void set_data_dir(const std::string& dir);
const std::string& data_dir();

// Boot template for `target`, with the linker-only directives removed.
// `org` overrides the template's ORG (used to place each app of a .cwapplink
// project at its own code block); 0 keeps the template's own origin.
std::string make_boot(const Target& target, uint32_t org = 0);

// runtime.asm with the lines tagged for the other LCD type removed.  `part`
// selects the shared helper library, the per-app wrappers, or both.
std::string runtime_for(const Target& target, bool extra_app = false,
                        bool preserve_runtime = false, RuntimePart part = RuntimePart::Full);

// Assemble the single shared cwapp runtime at `base`.  The returned `rom`
// starts at address 0 and covers 0..base+size; take `symbols` for the stubs.
BuildResult build_cwapp_shared_runtime(uint32_t base, bool extra_app, bool preserve_runtime,
                                       SharedRuntimeInfo& info);

BuildResult build_source(const std::string& src, const std::string& target,
                         const std::string& path = "", uint32_t org = 0);

// `path` is the file `src` came from; it is only used to resolve #include and to
// label diagnostics. Pass "" when the source has no file.
BuildResult build_cwiz(const std::string& src, const std::string& target,
                       const std::string& path = "", uint32_t org = 0,
                       const SharedRuntimeInfo* shared = nullptr);

// Compile a CWiz `#patch <target>` source and return a COMPLETE, patched ROM.
//
// build_cwiz() only emits the origin-0 relocation blob (and records the target
// in BuildResult::patch_target).  This wrapper performs the whole patch path so
// the wizc CLI and in-process embedders (CasioEmuMsvc's WizToolchain) share one
// implementation:
//   * pre-select the target from `#patch` (cwiz_patch_target) and compile at
//     origin 0 with it, so rom_seg=1 emits DSRI #1 for cwreloc1;
//   * derive the blob entry from the `_START` symbol or the reset vector;
//   * take the slot from `#cwapp N` / `#cwapp-replace N` / `#slot N`;
//   * call patch_cwx_reloc() with `base_rom` and replace `rom` with the full
//     256 KiB patched image.  All firmware addresses are discovered from the
//     ROM; none are hardcoded here.
//
// `patch_target` is cleared on success: the returned `rom` is already patched
// and must not be patched a second time.  This function does NO file I/O and
// has no CLI dependency: the caller writes the outputs.  `descriptor_json`
// receives the .patch.json text, `notes` one line per modified region, and
// `warnings` the patcher's warnings.  Throws CompileError when the source has
// no `#patch` target, has no entry, or when patching fails.
BuildResult build_patched_cwiz(const std::string& src, const std::string& path,
                               const std::vector<uint8_t>& base_rom,
                               std::string& descriptor_json,
                               std::vector<std::string>& notes,
                               std::vector<std::string>& warnings);

// Compile a file; `target` may be empty for the pipeline default, `forced_lang`
// may be "wiz" / "cwiz" / "" (by extension).
struct PathBuild {
    BuildResult r;
    std::string lang;
};
PathBuild build_path(const std::string& path, const std::string& target,
                     const std::string& forced_lang = "", uint32_t org = 0,
                     const SharedRuntimeInfo* shared = nullptr);

// "wiz" or "cwiz" for `path` (forced overrides the extension).
std::string language_of(const std::string& path, const std::string& forced = "");

}  // namespace wiz
