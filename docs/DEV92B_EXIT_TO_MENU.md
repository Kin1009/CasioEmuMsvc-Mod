# fx-92B Secondaire — exit a `#for 880` CWII program to the NATIVE MENU

Date: 2026-12-12. Author: subagent investigation.
**Status: SOLVED — via a firmware-patched ("hybrid") ROM. A plain flat `#for 880`
image alone cannot do this; proof and the exact reason are below.**

No ROM under `/Applications` was modified. Final authority hash unchanged:
`3c5b26a5518326db72882d2f7cb9c394f33b3ee5b9a23b9aff71a33112b20e06`.

---

## 1. Definitive conclusion

| Question | Answer |
|---|---|
| Can a *plain* flat `#for 880` program return to the native fx-92B menu? | **No.** The flat `.bin` **is the entire `rom.bin`** of the model; the stock firmware (and therefore its menu) is not loaded at all. |
| Is there a firmware `exit()`/`MENU` builtin on this target? | **No.** `exit()`, `preserve()`, `restore_preserved()` are **compile errors** on `--target 880`. |
| What does a plain program do on `return` from `main()`? | Returns to `__wiz_halt`, a self-branch at `0x01DC` — CPU halts there forever. The "Bye" text is drawn *by the source program before* `return`, not by the boot template. |
| Does `reset()` help? | **No.** It is `B 0xA1CE`, a **580** reset stub; in an 880 flat image that address is zero-filled. Live result: blank LCD, PC wandered to `0x70`. |
| Can a hybrid ROM make it work? | **Yes, verified live.** `cwmode --model 880` adds the program as a menu mode; patching `__wiz_halt` to `B 0x34AF2` resumes the firmware after the mode's `BL entry`, repainting the native menu. No "Bye". |

**The native menu** (fx-92B EY-007A stock ROM) is the mode grid:
`screenshot` → crop `(34,100,236,166)` → `/Volumes/System (USB)/tmp/dev92b/exit_work/stock-boot-lcd.png`
(Table / Equation / Ratio / Algorithm / Math Box; and after scrolling, Calculate /
Statistics / Spreadsheet / the added mode). Second capture:
`…/exit_work/hybrid-back2-lcd.png`.

---

## 2. Evidence inventory (exact paths)

All work files are under `/Volumes/System (USB)/tmp/dev92b/exit_work/` (abbreviated
`WORK/` below). ROM authority (read-only):
`/Applications/CasioEmuMsvc.app/Contents/MacOS/models/fx-92B Secondaire/rom.bin`.

| Item | Path |
|---|---|
| Report | `/Volumes/System (USB)/tmp/DEV92B_EXIT_TO_MENU.md` |
| Build script | `/Volumes/Code/Wiz/examples/dev92b/build_hybrid_92b.sh` |
| Patched sources | `/Volumes/Code/Wiz/examples/dev92b/{keytest,hex_editor}_92b_dev.cwiz` |
| Rebuilt flat images | `/Volumes/Code/Wiz/examples/dev92b/{keytest,hex_editor}_92b_dev.bin/.asm` |
| Hybrid ROMs | `/Volumes/Code/Wiz/examples/dev92b/*.hybrid.bin` |
| Working copies | `WORK/{92b-stock.bin,hybrid-mode-pre.bin,hybrid-hexedit.bin,hybrid-keytest.bin,hybrid-keywait.bin,hybrid-probe.bin,cwmode-test.bin}` |
| Live LCD captures | `WORK/*-lcd.png` (see §5) |
| Source ROM | `/Volumes/System (USB)/tmp/dev92b/92b-original.bin` (SHA-256 as above) |

### Hashes (SHA-256)

```
7fa492f117e03d4a0c66b73cae53aa77f87fa70d93a759ddf61aa9ed493c18cd  examples/dev92b/hex_editor_92b_dev.cwiz
978f060f9478d2dddde1c764e9b50199487025de4fb4db49e2b51eb89e52964b  examples/dev92b/keytest_92b_dev.cwiz
39a5bc3cf865a5dbe5e8e5230c481bca244a08b1eac1d1260bc895dd22e96d6c  examples/dev92b/hex_editor_92b_dev.bin
ca1b23fa7d2650da06fbc58ab046ea13cc056302f110d3405d6a7579bd50e217  examples/dev92b/keytest_92b_dev.bin
ea14bb817b694ac0889a5c44c78a6cd55ea7e7ee5e069f69ba19dc4381d15db6  examples/dev92b/hex_editor_92b_dev.hybrid.bin
fdf17dcc98c8a22778a8795defee61f4ccb798b8f924d230a124a248ab8694c2  examples/dev92b/keytest_92b_dev.hybrid.bin
6944fc4a429c7019352bf56e711bc34efb5dc8fba7aeb17179bfcd4347492e5b  WORK/hybrid-mode-pre.bin
800ddabdbac346c5ec4fd1fe48a6f7c7060672eabfbb92af553924624fa560d9  WORK/hybrid-hexedit.bin   (earlier icon variant)
fa45f7b93466c7ac712e838a46ff6c77b97a7e371b60adb517b8c03c9d3aac0c  WORK/hybrid-keytest.bin   (earlier icon variant)
3c5b26a5518326db72882d2f7cb9c394f33b3ee5b9a23b9aff71a33112b20e06  stock ROM (unchanged)
```

---

## 3. Approaches tried, in order (every failure documented)

### 3.1 `exit()` on `--target 880` — FAIL (compile error)

```sh
cd WORK
cat > probe_exit.cwiz <<'EOF'
#for 880
void main() { exit(); }
EOF
/Volumes/Code/Wiz/build/wizc --target 880 -o probe_exit.bin probe_exit.cwiz
```
Output:
```
probe_exit.cwiz:3:5: error: exit() exists only for the cwapp target [sema.builtin-target]
   help: use it only in a #cwapp program
wizc: 1 error generated.
```
Compiler evidence: `/Volumes/Code/Wiz/compiler/src/cwiz.cpp:4310-4314`:
```cpp
if ((name == "exit" || name == "preserve" || name == "restore_preserved") &&
    target.rom_seg == 0)
    err(name + "() exists only for the cwapp target", ...);
```
`--target 880` (`cwii`) has `rom_seg == 0`. `__exit` exists only in
`compiler/template_cwapp.asm:98`, which is not used for flat 880 images.

### 3.2 `preserve()` / `restore_preserved()` — FAIL (same compile error)

Same probe with `preserve(0x9000,4); restore_preserved();` produced:
```
probe_preserve.cwiz:3:5: error: preserve() exists only for the cwapp target
```
So the CY-23D `restoreMenuState()` + `exit()` pattern has **no 880 equivalent**.

### 3.3 `reset()` — FAIL (compiles, runs into zeros)

```sh
/Volumes/Code/Wiz/build/wizc --target 880 -o probe_reset.bin probe_reset.cwiz
# CC probe_reset.cwiz -> probe_reset.bin
#     [880 ML620909 nX-U8/100] 0 variables, 1604 bytes ROM
```
`compiler/runtime.asm:657-661` implements it as `_RESET_ADDR EQU 0A1CEH; __reset: B _RESET_ADDR`.
`0xA1CE` is a **580/CY-23D** firmware reset stub. Live:
```
casioctl -s <reset-session> status  ->  pc 0x70, sp 0xEF70, state running
casioctl -s <reset-session> read-rom 0xA1C0 32 -> all 00
screenshot -> WORK/reset-probe-lcd.png  (blank LCD)
```
A flat image is only `0x644` bytes; the emulator maps a `0x70000` ROM buffer
zero-filled past the file, so `0xA1CE` contains `00 00 ...`. Not a menu.

### 3.4 Jump/call candidate firmware addresses from signature scan — FAIL (code absent)

Signature scan (prior work, `cwii_rom_tool.py`) found in the **stock** ROM:
`enter 0x869C`, `exit 0x86A4`, `menu 0x22FCA`, `sleep 0x6170`, `delay 0x60DA`,
`ki_mask_0 0x424F2`, `ko_0 0x61B8`. A flat image is 1.5–13 KB, so those
addresses are past EOF. Live check:
```
casioctl -s <session> read-code 0x86A0 6
0x86A0 0000 / 0x86A2 0000 / 0x86A4 0000 / 0x86A6 0000
```
I live-patched `__wiz_halt` (`B self` at `0x1DC`) to `B 0x86A4` and to `B 0x0000`,
reloaded with `hw reload-rom`, pressed HOME:
```
WORK/patch_halt.py, WORK/jump_test.py
WORK/jump-86a4-exit-after-lcd.png, WORK/jump-0000-reset-after-lcd.png
```
Screenshots still showed "Bye" — correct, because "Bye" is rendered *before*
the halt branch is taken; the CPU then wanders through zeros. No menu appeared.
**Decisive static evidence**: `read-code` shows the target words are `0x0000`.

### 3.5 Poking menu-state bytes — NOT APPLICABLE

CY-23D restores `poke(0xD0CE,0x26); poke(0xD0D3,0x00); poke(0xD121,0x00)` then
`exit()` (`examples/cwapplink/keytest_exitfix.cwiz:29-45`). Those bytes are
interpreted by **580 firmware** on exit. In a flat 880 image there is no
firmware to interpret them, so poking them cannot produce a menu. (The 92B RAM
map is `0x9000..0xF000`, so the addresses are writable, but inert.)

### 3.6 Boot template return ABI — evidence

`compiler/template_ML620909.asm` reset vector:
```
dw _$$SP        ; 0xF000
dw $$start_up   ; 0x00A8
```
`examples/dev92b/keytest_92b_dev.asm:193-199`:
```
_entry:
    B __wiz_entry
__wiz_entry:
    BL __rt_init
    BL __init
    BL f_main
__wiz_halt:
    B __wiz_halt
```
Disassembly of the compiled flat image (`nxu16.py`):
```
01DC: B 0x001DC        <-- __wiz_halt self-branch (CPU settles here)
```
`f_main__ret: POP PC` returns here. So "Bye" in the source plus `return` is the
entire exit path; the boot template has no firmware handoff.

### 3.7 Emulator source — no program-exit hook for CWII

`CasioEmuMsvc/src/Emulator.cpp:1571-1593`:
```cpp
void Emulator::ResetToMainMenu() {
    ...
    chipset.Reset();   // reboots the emulated calculator, i.e. re-runs the flat image
}
```
The GUI "Reboot" button (`Gui/Theme.cpp:899`) calls it with hint "Returns to the
power-on menu" — for a *stock* ROM that is the calculator's power-on screen, but
for a custom flat image it just re-runs the program. There is no CWII-specific
"program returned → show menu" path in the emulator.
`Gui/WizToolchain.cpp:809,1461` also use `ResetToMainMenu()` after loading a
session image / restoring the stock ROM. `casioctl` has no `menu` command.

### 3.8 THE WORKING PATH — `cwmode --model 880` firmware patch

Key discovery: the 880 `cwmode` signatures **match the fx-92B stock ROM**:
```sh
/Volumes/Code/Wiz/build/cwmode --model 880 \
  "/Applications/CasioEmuMsvc.app/Contents/MacOS/models/fx-92B Secondaire/rom.bin" --info
# model 880 / rom 1048576 bytes (window 60000)
# mode count 7 at 1F34
# main entry 0:63BA -> 34A32
# main hook 3:4AEE (comp 3EFBC)
# menu hook 0:D2E2 ; mode hooks 3:B95E, 3:E142
# mode table 4C32 ; string table 4F14
# code end 5:03BA (64582 bytes free)
```
`cwmode` generates a main dispatcher. After patching with `--entry 0xA8`:
```
34AEE: B 0x50592              (main hook redirected)
50592: CMP R0, #E1H
50594: BEQ 0x5059E
50596: BL 0x3EFBC              (old comp func)
5059A: B 0x34AF2               (resume firmware loop)
5059E: BL 0x000A8              (OUR program's $$start_up)
505A2: BAL 0x5059A             (-> 0x34AF2)
```
So a clean return-to-menu exists: patch the program's `__wiz_halt` to
`B 0x34AF2`, i.e. file bytes `00 F3 F2 4A` at offset `0x1DC`.

**Why the program must be installed in the stock ROM:** the dispatcher's `BL`
needs firmware code around it. A plain flat image has none.

**Overlay mechanics / two gotchas:**
1. `cwmode` must run **before** the overlay: the flat image's early bytes contain
   `00 00 11 90 00 F0 00 ..` which mimics `kSigMainEntry`
   (`compiler/src/cwmode.cpp:256`), so `cwmode` otherwise reports
   `signature not found: main hook`.
2. The image is copied from file offset `0x6` so the stock 6-byte reset vector
   (`00 F0 5A 63 5C 63`) is preserved. The program's absolute code addresses
   are already based at `0x0`, so no relocation pass is needed.
3. The 13 KB hex editor overwrites the firmware mode-count byte at `0x1F34`
   (stock/patched value `0x08`, program byte `0x20`); the build script restores
   it to `0x08`. (keytest is only `0xDD4` bytes and does not reach `0x1F34`.)

---

## 4. Source changes and rebuild commands

Two source edits (no functional change to the programs' own logic, only removal
of the "Bye" frame and a documentation comment):

* `keytest_92b_dev.cwiz`: header comment now documents the hybrid requirement;
  HOME branch is now just `return;` (was `clear(); print_ram(0,0,"Bye"); render(); return;`).
* `hex_editor_92b_dev.cwiz`: same header note; exit branch is now just `return;`.

```sh
cd /Volumes/Code/Wiz/examples/dev92b
/Volumes/Code/Wiz/build/wizc --target 880 -o hex_editor_92b_dev.bin hex_editor_92b_dev.cwiz
/Volumes/Code/Wiz/build/wizc --target 880 -o keytest_92b_dev.bin    keytest_92b_dev.cwiz
./build_hybrid_92b.sh keytest_92b_dev
./build_hybrid_92b.sh hex_editor_92b_dev
```
`build_hybrid_92b.sh` prints each changed span from `cwmode`, the halt address
and final SHA-256.

---

## 5. Live verification (CasioEmuMsvc, CWII / hardware id 5)

Setup (single session; note `casioctl shutdown` quits the *whole* app):
```sh
BASE="/Applications/CasioEmuMsvc.app/Contents/MacOS/models/fx-92B Secondaire"
W="/Volumes/System (USB)/tmp/dev92b/exit_work"
mkdir -p "$W/stock-model"; cp "$BASE"/{config.bin,config.json,interface.png,rom.bin} "$W/stock-model/"
APP=/Volumes/Code/CasioEmuMsvc-Mod/build/CasioEmuMsvc/CasioEmuMsvc.app
open -n -a "$APP" --args "$W/stock-model"
CTL=/Volumes/Code/CasioEmuMsvc-Mod/build/tools/casioctl/casioctl
# install hybrid image then hot-reload:
cp /Volumes/Code/Wiz/examples/dev92b/keytest_92b_dev.hybrid.bin "$W/stock-model/rom.bin"
$CTL -s <pid> hw reload-rom
```
LCD crop used throughout: `(34,100,236,166)` from the 284×562 screenshot,
upscaled 4× with NEAREST.

### Screenshots (all under `WORK/`)

| File | What it proves |
|---|---|
| `stock-boot-lcd.png` | Native fx-92B menu (Table/Equation/Ratio/Algorithm/Math Box) |
| `live-withrambye-lcd.png` | Baseline flat program: "Bye" on HOME (the behaviour being replaced) |
| `reset-probe-lcd.png` | `reset()` → blank LCD |
| `cwmode-menu-lcd.png`, `hybrid-menu-lcd.png` | Patched stock ROM still boots to the native menu |
| `hybrid-navR6-lcd.png`, `hybrid-sel-exit-lcd.png` | Added `EXITTEST` mode appears (slot 8) and is selectable |
| `hybrid-exit-menu-lcd.png`, `hybrid-final-menu-lcd.png` | `menu_exit_probe` ran and returned to the menu, no "Bye" |
| `hexhybrid-menu3-lcd.png` | Hex editor hybrid boots and runs its own UI |
| `hexhybrid-final-menu-lcd.png` | Hex editor: HOME → native menu, no "Bye" |
| `keytest-hybrid-final3-lcd.png` | keytest: HOME → native menu, no "Bye" |
| `script-final-menu-lcd.png` | Script-generated keytest hybrid → native menu, no "Bye" |

### Breakpoint proof that exit really happens

```
$CTL -s <pid> bp set 0x1DC
$CTL -s <pid> key hold Home 200      # via host "Home"; "Keypad +" = scan 0x30 also works in keytest
state paused, pc 0x1DC, sp 0xF000, lr 0x54A
$CTL -s <pid> disasm 0x1DC 2
0x01DC  F300 4AF2    B   f_34af2
$CTL -s <pid> step
stepped 1 instruction(s), pc=0x34AF2     # firmware dispatcher resume
$CTL -s <pid> step
pc=0x25232  lr=0x34AF6                   # executing stock firmware
$CTL -s <pid> bp clearall; $CTL -s <pid> resume
pc 0x611A, sp 0xECB4                     # firmware idle loop; menu on LCD
```
The same breakpoint hit for the hex editor hybrid (`lr 0x282C`) and for the
script-built keytest hybrid (`lr 0x54A`).

### Key-code note (corrects an earlier doc)

`casioctl key list` maps host **"Home"** to emulator code `0x17`, and host
**"Keypad +"** to calculator scan code `0x30` (`K_HOME`). The prior
`DEV92B_PORT.md` claim "HOME (host Home) = scan 0x30" is inaccurate as stated;
both keys were observed to trigger HOME exits in the hybrid programs, but the
reliable host key in these tests was `Home`.

---

## 6. Honest blockers / caveats

1. **A plain flat `#for 880` image cannot exit to the menu.** That is a hard
   architectural fact of this workflow (the image replaces `rom.bin`), not a
   missing compiler flag. The parent should not expect a source-only fix to
   work in the original `customromrun`-style flat-image setup.
2. The working solution requires **patching the stock ROM** and running a
   *firmware-patched image*; the program is still plain `#for 880` source, but
   its installed form is a cwmode mode. No physical calculator was available;
   verification is emulator-only.
3. The hex editor's overlay changes the one firmware byte at `0x1F34` from the
   program's `0x20` back to `0x08`. Live tests showed normal program behaviour,
   but this is a byte-restore hack rather than a relocation; a future,
   larger program could overwrite other firmware state and need a proper
   relocation pass (`patch_menu` is 580-only; no 880 relocator exists in-tree).
4. `exit()`/`preserve()`/`restore_preserved()` remain unavailable on 880; the
   exit is a raw `B 0x34AF2` trampoline derived from the cwmode dispatcher.
5. The emulator's `hw reload-rom` does **not** reset the CPU; call `reset` and
   `resume` deliberately when iterating. `casioctl shutdown` exits the whole
   app (all sessions).
6. No ROM under `/Applications` was modified; hash re-verified at the end.
   The scratch model dirs under `WORK/` are disposable; the deliverables are
   the `.cwiz`, rebuilt `.bin/.asm`, `*.hybrid.bin`, the build script, and this
   report.

---

## 7. Sources consulted

* `/Volumes/Code/Wiz/compiler/src/cwiz.cpp:3050,4310-4314,4446` (builtin gating, `__wiz_halt`)
* `/Volumes/Code/Wiz/compiler/src/cwmode.cpp` + `main_cwmode.cpp` (880 signatures, dispatcher)
* `/Volumes/Code/Wiz/compiler/src/cwx_find.cpp:700-770` (580 exit trampoline pattern)
* `/Volumes/Code/Wiz/compiler/src/runtime.asm:657-661` (`reset()`)
* `/Volumes/Code/Wiz/compiler/template_ML620909.asm`, `template_cwapp.asm`
* `/Volumes/Code/Wiz/docs/{CWMODE,RUNNING,DEV92B_PORT}.md`
* `/Volumes/Code/CasioEmuMsvc-Mod/CasioEmuMsvc/src/Emulator.cpp:1571`,
  `Peripheral/Keyboard.cpp`, `Gui/WizToolchain.cpp`
* `/Volumes/Code/Wiz/firmware-re/fx580/tools/nxu16.py` (exact decoder)
* `https://t.20142022.xyz/main.js` (CWII signatures, prior work)
