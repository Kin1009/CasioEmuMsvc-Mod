# fx-92B Secondaire — genuine `#cwapp` firmware app with verified exit to the native menu

Date: 2026-12-13. Author: subagent (compiler/cwapplink ownership).

Status: **SOLVED for the cwmode-installed firmware-app form.** A `cwapp_cwii`
target compiles `#for 880 #cwapp` source with real cwapp semantics (own stack,
`exit()`/`preserve()` builtins, DSRI #5 ROM data), the cwapplink builder installs
it into a stock fx-92B ROM as a firmware mode discovered entirely by signature,
and a live emulator trace proves `exit()` returns through the dispatcher into the
firmware main loop with the native menu on the LCD. **No ROM under `/Applications`
was modified** (hash re-verified at the end).

This is explicitly NOT the flat `#for 880` program or the earlier "hybrid"
workaround. The flat image replaces `rom.bin` and has no firmware to return to
(`docs/DEV92B_EXIT_TO_MENU.md`); the hybrid patched `__wiz_halt` of a plain
program. Here the program is built as a cwapp and installed as a mode whose
`_APP` entry saves the firmware state and uses its own stack.

---

## 1. Authority and artifact hashes (SHA-256)

```
3c5b26a5518326db72882d2f7cb9c394f33b3ee5b9a23b9aff71a33112b20e06
    /Applications/CasioEmuMsvc.app/Contents/MacOS/models/fx-92B Secondaire/rom.bin
    (unchanged; version string EY-007A)

0d11c086359e13b63fee7ea880d20288bafa6fa4e8a25fae912ff06c6bb9d1d3
    /Volumes/System (USB)/tmp/dev92b/cwapp_work/cwapp92b.bin
    (built ROM: stock + one cwapp + one appended mode)

6e327bc4d90dd34f38980911d29fd86729142869b643a55b00827dafb3d2c6c1
    docs/examples/cwapp_cwii/menu_exit.cwiz
```

All work artifacts live in
`/Volumes/System (USB)/tmp/dev92b/cwapp_work/` (below `WORK/`).
`WORK/model/` is a disposable copy of the stock model directory
(`config.bin`, `config.json`, `interface.png`, `rom.bin`); the patched ROM was
installed **only there**.

---

## 2. Design

### 2.1 The `cwapp_cwii` target (`compiler/src/targets.cpp`, `targets.hpp`)

```
name cwapp_cwii, chip ML620909, core nX-U8/100, template_cwapp_880.asm
planes 2, rows 64, rom_seg 5, ram_lo 0x9000
alloc window 0xA800..0xC9FF (globals + heap)
reserved: 0x9000..0x91FF firmware variables
          0x9200..0x97FF cwapp save area
          0x9800..0xA7FF cwapp stack
          0xCA54..0xE253 SB2 (two-plane shadow buffer)
          0xE254..0xEFFF firmware data and stack
          0xF000..0xF04F, 0xF220..0xF224 SFRs, 0xF800..0xFFFF SB1
          plus the immutable singletons F0C3/F0D1/F310
```

`rom_seg = 5` is required for two reasons: ROM tables in the installed code
window (0x5xxxx) need `DSRI #5`, and `rom_seg != 0` is the compiler's gate for
`exit()`, `preserve()` and `restore_preserved()` (`cwiz.cpp:4310`). The template
defines `_ROMSEG EQU 5`; `cwiz.cpp` no longer emits a duplicate EQU for cwapp
targets.

Evidence for the RAM map (all read from the stock EY-007A image, never guessed):

* `0x91A1` holds the current mode id — the main dispatcher at `0x34ACE` loads
  `R0, 0x91A1` and compares 03/0D/0E/45/4A/4F/88. `0x91A3` and `0x91D1` are
  written by `0x25232` and `0x37BD8`. So `0x9000..0x91FF` is firmware-owned.
* Live RAM at `0x9200`, `0x9600`, `0x9800`, `0xA000`, `0xA800`, `0xB100`,
  `0xC600`, `0xC800`, `0xCA00`, `0xCA40` is all zero on the stock idle menu;
  the 24 KiB `ram.dmp` shows `0xD700..0xE200` is SB2 content and
  `0xE300..0xEFxx` is live firmware data/stack (observed `SP = 0xECB4` in the
  idle loop at `0x611A`). The save/stack/globals windows are therefore placed
  below SB2, in the verified-zero band `0x9200..0xCA53`.
* The app save area is 0x9200 (SP pointer, low then high byte) +
  0x9202..0x97FF (snapshot). `_APP` refuses to snapshot if entry SP < 0xEA02,
  because 0xF000 - 0xEA02 = 0x5FE exactly fits the remaining save space.

### 2.2 Signature-derived installation (`compiler/src/cwlink.cpp`)

`build_cwapplink()` now dispatches a CWII-sized base ROM with matching
`cwmode` signatures to `build_cwapplink_cwii()`. That function:

1. calls `cwmode::analyze(rom, Cw880)` — **all** firmware addresses come from
   signatures, none are hardcoded: `code_end` (first 16-byte 0xFF run),
   `main_hook`, `comp_func`, `menu_hook`, mode/string tables, mode count.
2. compiles every manifest source with `build_path(path, "cwapp_cwii", "",
   code_base)` where `code_base = a.code_end`, so `_APP` and `__cwapp_return`
   are absolute addresses in segment 5.
3. verifies the code blocks are erased (0xFF) before writing them.
4. calls `cwmode::patch()` on the **pristine** base ROM with the app's `_APP` as
   the mode entry and a 64x16 icon + two 64x13 rendered labels
   (`FONT6X8`), then copies the app blocks into the result. (Patching after the
   code copy would hide the 0xFF run from cwmode's own re-analysis.)
5. uses mode id `0xE1`, the one verified in the earlier hybrid work; it is not
   among the stock dispatcher comparisons at `0x34ACE`.

Discovered addresses on this ROM (from `cwmode --model 880 ... --info`,
independently confirmed by `casioctl disasm`):

| Item | Address |
|---|---|
| mode count byte | `0x1F34` (07 → 08) |
| mode table | `0x4C32` |
| string table | `0x4F14` |
| menu hook | `0xD2E2` |
| main entry | `0x63BA` → `0x34A32` |
| main hook | `0x34AEE` (patched to dispatcher `0x51254`) |
| dispatcher resume | `0x34AF2` |
| firmware idle loop | `0x611A` |
| first free flash | `0x503BA` |
| app code | `0x503BA..0x51044` (3266 bytes) |
| `_APP` | `0x503C2` |
| `__cwapp_return` | `0x51036` |

Live dispatcher (`casioctl disasm 0x51254 16`):

```
0x51254  CMP R0, E1
0x51256  BEQ 0x51260
0x51258  BL 0x3EFBC          ; stock comp func
0x5125C  B 0x34AF2           ; resume firmware loop -> menu
0x51260  BL 0x503C2          ; OUR _APP
0x51264  B 0x5125C
```

This is how the firmware invokes the app: a cwmode-appended mode calls
`BL _APP`; the return address is the dispatcher's `B 0x34AF2`.

### 2.3 Why the existing `kCwappReturnExtra` is wrong for EY-007A

The pre-existing 880-flavoured trampoline (`build.cpp:222-262`) is the 580
trampoline with U8 syntax. Three of its firmware dependencies do not exist on
the 92B:

* `bl 2AD4CH` — on the 580 this is the mode-menu dispatcher
  (`nxu16.py`: `PUSH LR; PUSH ER4; BL 0x2D902; ...`). Disassembling the stock
  EY-007A ROM at `0x2AD4C` with `casioctl disasm` gives:
  ```
  0x2AD4C  MOV ER6, ER8
  0x2AD4E  MOV ER0, ER8
  0x2AD50  BL f_a640
  0x2AD54  MOV ER8, ER0
  0x2AD56  L R0, [ER0]
  0x2AD58  BNE f_2ad3e
  ```
  an unrelated linked-list walk (`f_a640` advances a pointer). Calling it with
  cwapp register state would corrupt firmware RAM, not show a menu.
* `st r0,0D111H` / `st r0,0D113H` are 580 mode bookkeeping. On the 92B the
  current mode lives at `0x91A1`, and the verified hybrid/handoff needs no
  pokes at all.
* `[0xE5D3]/[0xE5D4]` is the 580 save pointer. `ram.dmp` shows non-zero live
  data at `0xE5D0..` on the 92B, so using it would overwrite firmware state.

There is also no separate 92B "menu routine" to call: the firmware main loop
at `0x34AF2` calls `0x25232`, which repaints and returns to the dispatcher; the
verified handoff is therefore simply to restore the saved state and `POP PC`
into the dispatcher. The new `kCwappReturnCwii` does exactly that:

```
__cwapp_return:
    L R0, 9200 ; L R1, 9201   ; saved SP pointer
    ... copy 0x9202.. back to the saved stack up to 0xF000 ...
    MOV SP, ER8; POP ER14..ER0; POP PSW
    BL __restore_preserved
    POP PC                     ; -> dispatcher 0x51264 -> B 0x34AF2
```

Disassembled from the built ROM at `0x51036`, this matches byte-for-byte.
The fallback `__cwapp_reset` jumps to the signature-discovered firmware main
entry `0x63BA`.

---

## 3. Build commands

```sh
# From a scratch copy of the model; nothing under /Applications is written.
W=/Volumes/System\ \(USB\)/tmp/dev92b/cwapp_work
APP=/Volumes/Code/CasioEmuMsvc-Mod/build/CasioEmuMsvc/CasioEmuMsvc.app
BASE="/Applications/CasioEmuMsvc.app/Contents/MacOS/models/fx-92B Secondaire"
mkdir -p "$W/model"; cp "$BASE"/{config.bin,config.json,interface.png,rom.bin} "$W/model/"
open -n -a "$APP" --args "$W/model"

# Build (no --force):
cmake --build /Volumes/Code/Wiz/build --target wizc wiztests -j8
cd "$W"
cp /Volumes/Code/Wiz/docs/examples/cwapp_cwii/{menu_exit.cwiz,project.cwapplink} .
/Volumes/Code/Wiz/build/wizc --target cwapp_cwii \
    --rom "$BASE/rom.bin" project.cwapplink -o cwapp92b.bin
#   __cwapp_return  51036 (breakpoint for exit proof)
#   slot 1  92BAPP   entry 503C2  3266 bytes  menu_exit.cwiz
shasum -a 256 cwapp92b.bin

# Install in the disposable model and hot-reload:
cp cwapp92b.bin "$W/model/rom.bin"
CTL=/Volumes/Code/CasioEmuMsvc-Mod/build/tools/casioctl/casioctl
$CTL -s <pid> hw reload-rom
$CTL -s <pid> reset
```

The example source is `docs/examples/cwapp_cwii/menu_exit.cwiz`; it is kept
under `docs/` because `examples/**` is owned by the parent session.

---

## 4. Live verification (CasioEmuMsvc, CWII / hardware id 5)

Session used a scratch model dir; no stock ROM was modified.

### 4.1 The app really is installed and uses its own stack

After `reset`, the native mode menu (`Calculate / Statistics / Spreadsheet /
Table / Equation / Ratio / Algorithm / Math Box`) showed an eighth mode
`92BAPP`, highlighted:

* `WORK/boot-menu.png`, `WORK/boot-menu-lcd.png` — stock-looking menu after
  flashing the patched ROM.
* `WORK/menu-pagedown.png`, `WORK/menu-pagedown-lcd.png` — native menu with
  `92BAPP` selected.

Launching it with EXE produced the app's own text and a different stack:

* `WORK/app-running.png`, `WORK/app-running-lcd.png` — `CWAPP OK` / `HOME=EXIT`
  on the LCD. (The `-lcd.png` files are 4x nearest-neighbour crops of the LCD
  region `(34,100,236,166)` from the full 284x562 screenshots.)
* `status`: `pc 0x50F82, sp 0xA7EC, lr 0x51010` — SP is inside the cwapp
  stack window `0x9800..0xA7FF`, proving `_APP` switched away from the
  firmware stack.

### 4.2 Breakpoint proof of exit-to-menu

```
bp set 0x51036                 # __cwapp_return
key press Home                 # host Home -> K_HOME (scan 0x30)
status: paused, pc 0x51036, sp 0xA7FA, lr 0x50794, r0 0x30

bp set 0x5107A; resume          # POP PC in the trampoline
status: paused, pc 0x5107A, sp 0xF000   # firmware SP restored

step   -> pc 0x51264            # dispatcher, after BL _APP
step   -> pc 0x5125C            # B 0x34AF2
step   -> pc 0x34AF2            # firmware loop
step   -> pc 0x25232            # firmware menu refresh
resume -> pc 0x611A, sp 0xECB4  # firmware idle loop
screenshot WORK/exit-to-menu.png (+ WORK/exit-to-menu-lcd.png)
                                 # native menu with 92BAPP selected, no app text
```

`sp 0xF000` at the handoff also confirms the saved stack was restored exactly
(the firmware entered `_APP` with SP at the top of its RAM).

---

## 5. Tests and regressions

```
cmake --build /Volumes/Code/Wiz/build --target wizc wiztests -j8
cd /Volumes/Code/Wiz/build && ./wiztests
```

Before: **954 checks, 0 failure(s)** (HEAD, my changes stashed).
After: **970 checks, 0 failure(s)**. Delta = +16 new checks from `test_cwapp_cwii`;
all pre-existing checks — including the byte-identical 580/880/cy23d hashes —
still pass. No regressions.

The built ROM is deterministic: rebuilding at the end reproduced hash
`0d11c086…06c6bb9d1d3`, and the stock ROM under `/Applications` still hashes to
`3c5b26a5…33112b20e06`.
The delta is the new `test_cwapp_cwii` suite (target metadata, aliases,
section selection, trampoline bytes, absence of the 580 menu call, and a full
non-`--force` 92B link against the stock ROM when available). All pre-existing
checks — including the byte-identical 580/880/cy23d hashes — still pass.

---

## 6. Honest blockers / limits

1. **No dedicated "app slot" was proven on the 92B.** The 580 has a concrete
   app contract: `set_mode` hook with mode id in `R8`, a save area at `0xE5D3`,
   a fixed 12-slot menu table at `0x7FF8`, and a menu routine at `2:AD4C`.
   None of that exists in EY-007A: the mode dispatcher at `0x34ACE` reads the
   mode id from RAM `0x91A1`, and there is no `R8`-based `set_mode` hook and no
   dedicated app-install table. The proven invocation path is a **cwmode
   appended mode** (mode count byte, icon/string tables, main-hook dispatcher),
   which is the same mechanism that generated the already-verified hybrid.
   What is missing for a true 580-style slot is a signature for (a) a 92B
   `set_mode`-equivalent hook with a register-passed mode id, (b) a firmware-
   reserved save area distinct from live RAM, and (c) a callable menu routine
   analogous to `2:AD4C`. Without those, the mode-table installation is the
   only evidence-backed mechanism; this report does not claim otherwise.
2. The build is emulator-verified only; no physical fx-92B was available.
3. `wizc` prints `[cwapplink 580]` for any project (pre-existing hard-coded log
   label in `main_wizc.cpp`); the 92B link itself is selected by ROM signatures.
4. The linked app uses one mode id (`0xE1` for the first app); multi-app 92B
   projects increment it (`0xE1+i`) but were not live-tested.
5. `#preserve` is supported by the new target but was not exercised live.
6. The mode label is rendered with the original 6x8 Wiz font into the 64x13
   image the 880/92B menu requires; no translation/localisation was attempted.
