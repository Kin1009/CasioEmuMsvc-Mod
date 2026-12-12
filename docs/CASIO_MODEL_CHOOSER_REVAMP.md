# CasioEmuMsvc — data-driven model chooser revamp

Date: 2026-12-12  
Scope: emulator model chooser only. The generalized CWiz ROP compiler and
`WizToolchain.cpp/.h` are owned by another agent and were **not** edited.
No commit / push was made.

## What changed

| Path | Change |
|---|---|
| `CasioEmuMsvc/src/Gui/ModelCatalog.hpp` | NEW. Public, documented catalog API. |
| `CasioEmuMsvc/src/Gui/ModelCatalog.cpp` | NEW. Discovery, metadata parsing, pairing, sorting, lookups. |
| `CasioEmuMsvc/src/Gui/Shell/Shell.cpp` | Model list / welcome list / Open Model sections only. |

`Shell.h` needed no change (no chooser API is public there).

## Design

The old chooser walked only the configured `models/` folder, used the folder
name until `LoadModelInfoFromFolder` succeeded, sorted by a bare string, and
had no concept of a ROP-capable target. The new `ModelCatalog` is the single
inventory for **both** sources:

1. **Emulator models** — every subdirectory of the models root that has
   `config.bin`/`config.json`. Metadata comes from `ModelInfo`
   (`model_name`, `hardware_id`, `rom_path`, `u16_mode`, `extra`). Nothing is
   hardcoded per model; `LoadModelInfoFromFolder` remains the parser.
2. **ROP models** — every `<RAC root>/<model>/config.json` with `gadgets.txt`
   and `labels.txt` (both required for `ropSupported`). The RAC root is found
   from `CASIOEMU_RAC_DIR`, `WIZ_RAC_DIR`, `RAC_COMPILER`, `WIZ_ROOT`, from up
   to four ancestors of the models folder / cwd / executable / compiled-in
   `CASIOEMU_WIZ_DATA_DIR`, and optionally from the compiler's own
   `wiz::default_rac_path()`. A tiny depth-aware reader pulls only top-level
   scalar keys from RAC `config.json` (`display_name`, `hardware_id`,
   `hardware_target`, `target`, `core`, `emulator_model`, `rom_path`,
   `overflow_initial_sp`); the nested `char_to_hex` maps are ignored.

The two inventories are merged by a scored, name-based pairing rule (explicit
`emulator_model` metadata > exact normalised name > RAC name as suffix of
emulator name > substring). `fx-580VN X`↔`580vnx`, `fx-880BTG`↔`880btg`,
`CY-23D`↔`cy23d` pair automatically. Unpaired RAC directories remain visible
as `ROP target only` rows. ROP-only directories inherit their hardware class
from a paired model sharing the same RAC `overflow_initial_sp` — a generic
metadata hint, not an address table. Hardware class → compiler target mapping
is by class only (`HW_CLASSWIZ`→`cw`, `HW_CLASSWIZ_II`→`cwii`), and model
configs can override it via `extra.hardware_target` / `extra.wiz_target`.

The compiler's optional generic registry is consumed under `__has_include`:

- `rop.hpp` → `wiz::default_rac_path()` (used when present),
- `targets.hpp` → `wiz::canonical()` for target metadata,
- `rop_model.hpp` → SFINAE probes for `wiz::rop_model_dir()` /
  `wiz::rop_model_root()`; missing/different APIs simply fall through to
  filesystem discovery. No `rop_model.hpp` exists in the current vendored
  snapshot, so the fallback path is what ran in verification.

### Chooser behaviour

- Welcome and Open Model now render one catalog-ordered list (openable rows
  first, then disabled ROP-only / broken rows).
- Search covers display name, hardware label, hardware name, ROP model name
  and metadata source — `cwii`, `U8`, `ROP`, `580vnx` all match.
- A `ROP` badge is drawn only when the RAC model really has gadgets + labels;
  Open Model also shows the short hardware tag (`CWX`, `CWII`, `CG100`).
- Deterministic sorting: source priority (`both`, emulator, ROP-only), then
  case-insensitive display name, key, path.
- Broken/missing dirs are never opened; they are listed disabled with the
  parse error in a tooltip. Directory iteration uses `error_code` +
  `skip_permission_denied`.
- `Open Model...`, "Choose Models Folder...", `Import Package...` and the two
  session selftests are unchanged in behaviour; `RefreshModelChoices()` now
  also invalidates the catalog so an imported model appears immediately.

## Public API (`casioemu::shell::ModelCatalog`)

```cpp
auto& catalog = casioemu::shell::ModelCatalog::Instance();
const auto& all = catalog.Refresh(modelsRoot);   // or .Models() (lazy)
const auto* e = catalog.FindByRomPath(romPath);
const auto* e = catalog.FindByModelDir(dir);
const auto* e = catalog.FindByRopModel("580vnx"); // also "580"/"880"
const auto* e = catalog.FindByHardwareTarget("cwii");
std::string target = catalog.ResolveHardwareTarget(nameOrRopModel);
catalog.RacRoot(); catalog.LastError(); catalog.Invalidate();
```

`CatalogEntry` exposes `displayName`, `modelDir`, `romPath`, `hardwareId`,
`hardwareName`, `hardwareTarget`, `coreName`, `ropModel`, `ropSupported`,
`ropModelDir`, `openable`, `broken`, `source`, `metadataSource`, `error`.
Helpers: `ModelSourceLabel(source)`, `ModelHardwareLabel(entry)`.
`FindByRopModel("580")` / `("880")` resolve legacy toolchain names.

### Suggested WizToolchain adoption (not applied — other agent's file)

Replace the hardcoded line in `DoRopBuild()`:

```cpp
const std::string model = std::string(HardwareTarget()) == "cwii" ? "880" : "580";
```

with a catalog lookup, e.g.:

```cpp
const auto* entry = ModelCatalog::Instance()
    .FindByHardwareTarget(std::string(HardwareTarget()));
const std::string model = entry && !entry->ropModel.empty()
    ? entry->ropModel : std::string();
```

and use `entry->displayName` / `entry->hardwareTarget` for the log/UI. This
lets the build target `570vnp2`, `991cnx_vf`, `cy23d`, and a future `fx92b`
without another `?:` chain. `WizToolchain.cpp` was left untouched.

## Model inventory discovered (runtime smoke test)

RAC root found: `/Volumes/Code/Wiz/tools/rac-compiler`

| Display name | Emulator dir | HW | Core | Openable | ROP model | ROP OK | Source |
|---|---|---|---|---|---|---|---|
| CY-23D | models/CY-23D | CWX (4) | U16 | yes | `cy23d` | yes | Emulator + ROP |
| fx-580VN X | models/fx-580VN X | CWX (4) | U16 | yes | `580vnx` | yes | Emulator + ROP |
| fx-880BTG | models/fx-880BTG | CWII (5) | U8 | yes | `880btg` | yes | Emulator + ROP |
| fx-CG100 | models/fx-CG100 | CG100 (HW_ARCH) | CG100 | yes | — | no | Emulator model |
| Graph Light | models/Graph Light | CWII (5) | U8 | yes | — | no | Emulator model |
| 570vnp2 | — | CWX (4)* | U16* | no | `570vnp2` | yes | ROP target only |
| 991cnx_vf | — | CWX (4)* | U16* | no | `991cnx_vf` | yes | ROP target only |

\* Inherited from the shared RAC `overflow_initial_sp` (59872) with `580vnx`.

Lookups verified: `580vnx`, `880`, `580`, `cy23d`, `991cnx_vf`, `570vnp2`
all resolve; `FindByRomPath(".../fx-580VN X/rom.bin")` → `fx-580VN X`.
`fx92b` is not present in the checkout yet; when the other agent adds it the
catalog will pick it up automatically as a ROP-only row (hardware inherited if
its RAC stack-pointer value matches a known family).

## Verification — exact results

1. **Touched translation units compile.** Both were compiled to real object
   files with the project's Ninja flags (`-O3 -DNDEBUG -std=gnu++20 -fPIE`,
   all include paths/defines):

   ```
   ModelCatalog.cpp.o OK   (147 KB)
   Shell.cpp.o OK          (648 KB)
   ```

   `Shell.cpp` compiles without the shim too **except** for three pre-existing
   errors caused by truncated plugin headers at `HEAD` (see blockers); those
   errors are unrelated to the chooser edits. For object compilation only, a
   private temp include dir outside the repo supplied the pre-HEAD versions
   of `Plugin/PluginRegistry.h` and `Plugin/PluginMan.h`. No repo file was
   changed for this.

2. **Catalog smoke test passed.** A standalone harness linked the new
   `ModelCatalog.cpp.o` with the *real* `ModelConfig.cpp.o`,
   `SvgBoardModelLoader.cpp.o`, SDL and tinyxml2 and printed the inventory and
   lookups shown above. No crash, no discovery error, deterministic order.

3. **Full GUI build is blocked before compiling any source.** Exact command:

   ```
   cmake --build /Volumes/Code/CasioEmuMsvc-Mod/build --target CasioEmuMsvc -j8
   ```

   Ninja first tries to regenerate `build.ninja` and CMake fails:

   ```
   CMake Error at CasioEmuMsvc/CMakeLists.txt:211 (message):
     Could not find asmjit/CMakeLists.txt at
     /Volumes/Code/CasioEmuMsvc-Mod/CasioEmuMsvc/third_party/asmjit
   ninja: error: rebuilding 'build.ninja': subcommand failed
   ```

   `CasioEmuMsvc/third_party/asmjit` is a dangling symlink to
   `/Users/kin/Desktop/CasioEmuMsvc-Mac-stable/CasioEmuMsvc/third_party/asmjit`.
   This is pre-existing and unrelated to the chooser.

4. **Screenshots: not feasible.** The GUI cannot currently be rebuilt/linked
   (blocker 3), so there is no runnable binary with this change to capture.

## Honest blockers / caveats

- Dangling `asmjit` submodule/symlink prevents CMake regeneration and any full
  GUI build in this checkout. Object-level verification + runtime catalog
  smoke test were used instead.
- `HEAD` (9db70ea) contains truncated `Plugin/PluginRegistry.h` (8 lines) and
  `Plugin/PluginMan.h` (11 lines) while several TUs still call
  `PluginRegistry::Instance()` / `g_PluginLoadLog`. Any clean source build
  will fail there until that commit is repaired. Not owned by this task.
- `rop_model.hpp` does not exist in the vendored compiler snapshot yet. The
  `__has_include` hooks are in place; until the other agent's registry lands
  (and is synced to `third_party/wiz/src`), filesystem discovery is the active
  path. The SFINAE probes tolerate any future API shape and simply fall back.
- `WizToolchain.cpp` still has the `"880"/"580"` choice. The API above is
  ready for its owner to adopt; I did not edit that file.
- `ModelCatalog.cpp` is picked up by the `file(GLOB .../Gui/*.cpp)` in
  `CasioEmuMsvc/CMakeLists.txt` only after a successful CMake reconfigure
  (the glob for Gui sources is not `CONFIGURE_DEPENDS`). No CMake file was
  edited because of the ownership constraint.
- The working tree also contains the other agent's in-progress
  `WizToolchain.cpp` / `WizEditorPanel.hpp` changes. They were not touched.
