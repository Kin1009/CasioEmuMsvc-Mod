# Wiz / CWiz editor revamp + dedicated RSC (RAC) editor

Date: 2026-12-12. Scope: GUI editor windows only; no compiler or build-output
changes, no Shell.cpp / Ui.cpp / `/Volumes/Code/Wiz/**` edits, no commits.

## Files changed (exact paths)

| File | Change |
| --- | --- |
| `/Volumes/Code/CasioEmuMsvc-Mod/CasioEmuMsvc/src/Gui/WizToolchain.cpp` | Revamped the Wiz/CWiz IDE UI; kept the build pipeline untouched. |
| `/Volumes/Code/CasioEmuMsvc-Mod/CasioEmuMsvc/src/Gui/WizToolchain.h` | Header comments updated to describe both IDE windows (no API break). |
| `/Volumes/Code/CasioEmuMsvc-Mod/CasioEmuMsvc/src/Gui/WizEditorPanel.hpp` | **New.** Shared RSC language, diagnostics palette, RSC template, RAC model table, RAC root discovery, ModelCatalog adapter. |
| `/Volumes/Code/CasioEmuMsvc-Mod/CasioEmuMsvc/src/Gui/RscEditor.h` | **New.** `CreateRscEditorWindow()` + registration notes. |
| `/Volumes/Code/CasioEmuMsvc-Mod/CasioEmuMsvc/src/Gui/RscEditor.cpp` | **New.** Full `.rsc` IDE: RAC syntax, model chooser, build/inject, chain + gadget/disassembly preview, diagnostics, examples. |
| `/Volumes/Code/CasioEmuMsvc-Mod/CasioEmuMsvc/src/Gui/Editors.cpp` | Registered the RSC editor through the existing `GetEditors()` editor list. |

## 1. Wiz / CWiz editor revamp

`ToolchainWindow` ("Wiz Compiler") now has:

* **Document tab strip / title area** — one tab labelled `<file>[*]` plus
  right-aligned badges `Language | Target model` (`CWiz | 580 fx-580VN X`,
  `RSC / RAC | 880 ROP`, …). The asterisk is a real dirty marker, not a
  decoration: `TextEditor::IsTextChanged()` is latched after each render, and a
  saved-text snapshot makes the state stable across frames.
* **Consistent toolbar** — grouped with separators, wrapping before the action
  row when the window is narrow, uniform shortcut tooltips via
  `UIHelpers::ButtonWithShortcut` conventions, and a green/red Build button
  driven by the last build result.
* **Model selector from ModelCatalog** — when `Gui/ModelCatalog.hpp` is
  available (`__has_include` guard), a `Model` combo lists
  `ModelCatalog::Instance().Models()`; picking one maps it to the nearest
  `cw`/`cwii` build target and logs the mapping. Without the catalog the old
  `Target` combo remains the model chooser. Selecting a target explicitly
  clears the catalog choice.
* **Better diagnostics** — `All / Problems / Errors` filter chips with coloured
  E/W/N counts, a `Clear` action, and clickable `file:line:col` links that move
  the editor cursor. `Ctrl+Shift+E` clears diagnostics.
* **Shortcuts** — F5 build, Ctrl/⌘+F5 build & run, Ctrl/⌘+B build,
  Ctrl/⌘+L lint, Ctrl/⌘+S save, Ctrl/⌘+O load, Ctrl/⌘+N new CWiz sample.
* **File-aware status line** — `Ln/Col`, line count, language; second line
  shows `modified|saved` and either `chain N bytes @ … | launcher …` for ROP
  builds or `image N bytes | target` for ROM builds, and `no build result yet`
  before the first build.

**Build safety:** no function in the build path (`DoBuild`, `DoBuildLink`,
`DoRopBuild`, `Compile`, `PatchCurrentROM`, `InjectRop`, `LoadIntoEmulator`,
artifact writing) was modified. The only functional changes are UI state,
language definition selection, examples/menu labels and shortcuts. Existing
CWiz/Wiz outputs remain byte-for-byte identical.

## 2. Dedicated `.rsc` editor

`CreateRscEditorWindow()` creates `UIWindow("RSC Compiler")` with:

* **File menu** — New RSC program, Open, Save, Save As, recursive Examples.
  Examples are taken from `rsc_ropchain/` under the discovered RAC root and
  from `WizExamplesDirectory()` (bundled Wiz examples), de-duplicated by name.
* **Build menu / toolbar** — Build (F5/Ctrl+B), Build & Run (Ctrl+F5), Inject
  chain (Ctrl+I), Copy launcher, Lint RSC, "Show RAC input" (the exact source
  sent to RAC). `Ctrl+N/O/S/L` mirror the file actions.
* **RAC model chooser** — the five directories shipped by RAC
  (`580vnx`, `880btg`, `cy23d`, `570vnp2`, `991cnx_vf`), plus any additional
  `rop_supported` entries from ModelCatalog. Tooltips show the launcher
  convention and backend limitations.
* **Build** — calls the unchanged API
  `wiz::build_rop_rac(source, api_model, "rsc", rsc_path, rac_path)`;
  RAC location comes from `RAC_COMPILER` / `CASIOEMU_RAC_DIR` / `WIZ_ROOT`,
  ModelCatalog's discovered root, the model's grandparent `tools/rac-compiler`,
  or `wiz::default_rac_path()`. Artifacts: `<stem>.rsc` (written by wiz),
  `<stem>.bin` (payload), `<stem>.asm` (listing with launcher hex and RAC log).
  Build & Run injects payload + launcher into RAM, verifies each byte, and sets
  PC only for free-RAM launchers (input-area launchers are started with EXE).
* **Chain / launcher preview** — payload hex (16 bytes/line), launcher hex,
  and "disassembly if available": 16-bit chain words are looked up in the
  selected model's `gadgets.txt` and `disas.txt` (both parsed locally) and the
  matching gadget mnemonic / instruction is printed with its chain address.
  A separate Gadgets tab has a searchable, address-sorted table.
* **Diagnostics** — RAC errors (including `error`/`traceback` lines from the
  RAC log) plus static RSC lint (missing `@section.main`, missing
  `@section.launcher`, unbalanced `@build` braces, no labels), with line links.
* **Overlay hooks** — implements `OpenEditorDocument`, `SetEditorTarget`,
  `SetEditorLanguage`, `BuildEditorDocument`, `PreprocessEditorDocument`,
  `LintEditorDocument`, and `CopyBuildLauncher` so the shell's file editor can
  route `.rsc` documents to it without further changes in this patch.

### Registration

`GetEditors()` in `Editors.cpp` is the shell's shared editor-window list (used
by `Ui.cpp` for the initial tool strip and by `Shell.cpp` when rebuilding
tools). It now appends `CreateRscEditorWindow()` once for CW/CWII sessions; a
guard against the global `windows` vector prevents duplicate tabs when the list
is rebuilt. `Shell.cpp` and `Ui.cpp` were not edited. If a separate tool
registration is preferred, the one-line alternative is documented in
`RscEditor.h`: add `#include "RscEditor.h"` and
`windows.push_back(CreateRscEditorWindow());` next to
`CreateToolchainWindow()` in `Ui.cpp`.

## 3. RSC language and template

`WizEditorPanel.hpp::MakeRscLanguage()` replaces the old 12-keyword definition
(which never matched, because `mCaseSensitive=false` makes TextEditor look up
upper-case keywords). The new definition has:

* directives/keywords: `section`, `set`, `build`, `at`, `backup`, `as`, `org`,
  `def`, `var`, `reg`, `func`, `return`, `lbl`, `hex`, `adr`, `eval`, `call`,
  `dist`, `sizeof`, `pr_length`, `str`, `emu.inj*`, `line.bytes`,
  `line.gadgets`, `output.file*` — plus the Wiz-side equivalents `#for`,
  `#org`, `#launcher` highlighted as preprocessor comments;
* known identifiers from the corpus: `main`, `launcher`, `setlr`,
  `setlr_pc`, `setsfr`, `getkeycode`, `getscancode`, `ea_switchcase`,
  `load_table`, `calc_func`, `render.ddd4`, `line_print`, `buffer_clear`,
  `memcpy_auto_jump`, `memzero`, `brk`, `di`, `ei`, `rt`, `nop`, registers, …
* regex colours for `@section.*`/`@set.*`/`@build`, `str"…"`/quoted strings,
  `0x…`/decimal/upper-case hex bytes; `/* */` block comments and `#` line
  comments.

`kRscProgramTemplate` contains the requested `#for`, `#org`, `#launcher`
annotations as comments explaining the RAC equivalents, followed by a working
RAC program with `@section.main at 0xd730 backup 0xe9e0`, a minimal chain
(`setlr`, `setsfr`, `buffer_clear`, `line_print`, `render.ddd4`, `brk`,
`str"HELLO ROP"`), and `@section.launcher at 0xd180`. The "New RSC program"
menu in both windows uses this template.

## 4. Model / language matrix

| Source | Editor window | Build entry point | Models / targets |
| --- | --- | --- | --- |
| `.wz` | Wiz Compiler | `wiz::build_source` | cw (580), cwii (880) |
| `.cwiz` | Wiz Compiler | `wiz::build_cwiz` | cw, cwii, cwapp, cwrop, cwiirop, `#patch` |
| `.cwapplink` | Wiz Compiler | `wiz::build_cwapplink` | cwapp (580) |
| `.rsc` (legacy mode) | Wiz Compiler | `wiz::build_rop_rac(..., "rsc", …)` | 580 / 880 / cy23d via `HardwareTarget()` |
| `.rsc` (new) | **RSC Compiler** | `wiz::build_rop_rac(..., "rsc", …)` (same signature) | RAC dirs: 580vnx→580, 880btg→880, cy23d→cy23d, 570vnp2→580*, 991cnx_vf→580* |
| Any ModelCatalog model | both selectors | mapped to cw/cwii target | `hardwareTarget`/`hardwareId` drive the mapping; ROP-only entries are ignored with a warning |

`*` The current `wiz::build_rop_rac` maps only 880btg and cy23d specially; the
two other RAC gadget databases are shown as available for previews but use the
580 backend. This is a backend limitation, not hidden in the UI.

## 5. Verification (exact)

1. **Touched translation units compile cleanly.** Commands were taken verbatim
   from `/Volumes/Code/CasioEmuMsvc-Mod/build/build.ninja`
   (`CXX_COMPILER__CasioEmuMsvc_unscanned_Release`, Release, `-std=gnu++20`),
   replacing `-MD … -o … -c` with `-fsyntax-only`:
   * `src/Gui/WizToolchain.cpp` — exit 0, 0 errors
   * `src/Gui/RscEditor.cpp` — exit 0, 0 errors
   * `src/Gui/Editors.cpp` — exit 0, 0 errors (only pre-existing
     `sprintf` deprecation warnings from `Gui/hex.hpp`)
2. **Template compiles with real RAC.** The exact template string was extracted
   from `WizEditorPanel.hpp` and run as
   `python3 rac.py 580vnx /tmp/wizrsc_template.rsc` from
   `/Volumes/Code/Wiz/tools/rac-compiler`: RAC emitted `@main` 42 bytes at
   `0xd730` (`0xe9e0` backup) and `@launcher` 32 bytes at `0xd180`.
3. **Full GUI target build: blocked.** `ninja -C .../build <WizToolchain.o>`
   first regenerates `build.ninja`; CMake fails with
   `Could not find asmjit/CMakeLists.txt at .../third_party/asmjit`
   (the submodule checkout is missing; only `asmjit.localdir` is present).
   The same regeneration happens in `build-ui3`. No source file was changed to
   work around this. The existing `.app` binaries are older than this patch, so
   **no screenshot verification was possible** — none is claimed.

## 6. Honest blockers / remaining work

* `Shell.cpp` is owned by another agent (model chooser). The in-shell file
  editor's own tab strip could not be restyled here; the revamp applies to the
  Wiz tool window and the new RSC window. `.rsc` documents are not yet
  auto-routed from the shell file editor to `RSC Compiler`; the hooks exist and
  only the lookup/routing line in `TransferDocumentToToolchain` is needed.
* ModelCatalog's namespace is `casioemu::shell` (not `casioemu::` as stated in
  the task brief); the adapter uses the actual header and degrades gracefully
  when `__has_include` fails.
* `build_rop_rac`'s descriptor overload mentioned in the brief was not needed:
  the existing five-argument signature was preserved, so the new editor keeps
  working whether or not the other agent adds an overload.
* Chain "disassembly" is an address lookup against the RAC model's
  `gadgets.txt` / `disas.txt`; it is not a new disassembler. If those files are
  absent, the panel says so.
* No commit / push was made.
