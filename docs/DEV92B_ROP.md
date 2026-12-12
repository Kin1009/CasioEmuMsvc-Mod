# fx-92B Secondaire ROP support — implementation report

Date: 2026-12-12. All work is read-only with respect to ROMs under `/Applications`;
no compiler source was edited and nothing was committed/pushed.

## 0. Deliverables / exact paths

| Item | Path |
|---|---|
| New RAC model | `/Volumes/Code/Wiz/tools/rac-compiler/fx92b/` |
| Gadget map (evidence JSON) | `/Volumes/System (USB)/tmp/dev92b/gadget_map.json` |
| Label map (evidence JSON) | `/Volumes/System (USB)/tmp/dev92b/label_map.json` |
| Human-readable evidence | `/Volumes/Code/Wiz/tools/rac-compiler/fx92b/label_map.md` |
| Translation engine | `/Volumes/System (USB)/tmp/dev92b/translate_gadgets.py` |
| Model regenerator | `/Volumes/Code/Wiz/tools/rac-compiler/fx92b/derive.py` |
| 880 launcher analysis | `/Volumes/System (USB)/tmp/dev92b/880-launcher-analysis.{md,json}` |
| 92B launcher descriptor | `/Volumes/System (USB)/tmp/dev92b/fx92b-launcher.json` and `fx92b/launcher.json` |
| Launcher renderer | `/Volumes/System (USB)/tmp/dev92b/render_launcher.py` |
| Chain source | `/Volumes/System (USB)/tmp/dev92b/hiworld.rsc` |
| Chain build log | `/Volumes/System (USB)/tmp/dev92b/hiworld-build.txt` |
| Static verification | `/Volumes/System (USB)/tmp/dev92b/hiworld-verify.txt` (`python3 verify_chain.py`) |
| Live screenshots | `/Volumes/System (USB)/tmp/dev92b/live/rop-*.png` |

Commands (all from the rac-compiler root unless noted):

```sh
# 1. translate 880 -> 92B (reads the two ROM copies in dev92b)
cd "/Volumes/System (USB)/tmp/dev92b" && python3 translate_gadgets.py

# 2. regenerate the model files
cd /Volumes/Code/Wiz/tools/rac-compiler/fx92b && python3 derive.py

# 3. analyse + render the launcher
cd "/Volumes/System (USB)/tmp/dev92b" && python3 render_launcher.py

# 4. compile the test chain with the new model
cd /Volumes/Code/Wiz/tools/rac-compiler
python3 rac.py fx92b "/Volumes/System (USB)/tmp/dev92b/hiworld.rsc" \
    > "/Volumes/System (USB)/tmp/dev92b/hiworld-build.txt" 2>&1

# 5. verify statically
cd "/Volumes/System (USB)/tmp/dev92b" && python3 verify_chain.py
```

ROM copies (read from `/Applications`, never written):

```
880: /Volumes/System (USB)/tmp/dev92b/880-original.bin
     sha256 39dd1984fef9338e8e482eeabd10408f510806604c5e88e0b178d126ae3e3c53
92B: /Volumes/System (USB)/tmp/dev92b/92b-original.bin
     sha256 3c5b26a5518326db72882d2f7cb9c394f33b3ee5b9a23b9aff71a33112b20e06
```

## 1. Model layout

`fx92b/` follows the `cy23d/` template:

* `config.json` — copied from `880btg/config.json` (same CWII instruction set and
  charset), with `overflow_initial_sp = 0xE300` (880's scratch window; inherited,
  see limitations) and a `_note` describing the derivation.
* `gadgets.txt` — 77 translated 880 gadgets + one `launcher_pivot` entry.  The
  7 unmatched 880 gadgets are present as `# OMITTED` comments (never invented).
* `labels.txt` — 53 translated function labels; `d_…` RAM labels are
  model-independent.  The one unmatched label is a comment.
* `disas.txt` — 524,288 instructions: a linear sweep of the whole 1 MiB 92B ROM
  in RAC's `\t<insn> ; <ADDR:05X> | <bytes>` layout, using the exact `nxu16.py`
  decoder that produced `880btg/disas.txt`.  RAC's `loader.py:96-101` parses this
  file and uses `push lr`/`pop pc`/`rt` prefixes for its prologue tag detection.
* `extensions.txt` — identical to `880btg` (language macros, no addresses).
* `label_map.md` — every 880→92B mapping with both disassemblies, match method,
  context score and byte prefix.
* `launcher.json` — rendered launcher byte table and descriptor.
* `derive.py` — regenerates config, tables, disassembly, evidence and launcher
  deterministically from the read-only sources.

`rac.py fx92b <source.rsc>` resolves the model directory, so no compiler source
change was needed.

## 2. Gadget/label translation (signature-based, not address swapping)

`translate_gadgets.py` decodes both ROMs with
`/Volumes/Code/Wiz/firmware-re/fx580/tools/nxu16.py` and then:

1. **Byte-exact signature**: raw bytes of the 880 gadget's instructions from its
   entry through its first return (capped at 10 bytes).  `bytes.find` over the
   92B ROM.  A unique hit is accepted directly; multiple hits are disambiguated
   by a context score (matching bytes immediately before and after the body,
   nearest weighted more) plus full instruction-sequence verification.
2. **Instruction-normalized fallback** (when no byte-exact hit): an index of
   `normalize(ins.text)` for every even 92B address, where `0xNNNN`/`$NNNN`
   branch/call targets become `@`.  The whole decoded sequence must match; hits
   are ranked by byte prefix length and context score.
3. No-evidence mappings are reported as `NONE` and omitted from the tables.

Result: **77/84 gadgets and 53/54 labels** translated; full evidence (880
address, 92B address, both disassemblies) is in `fx92b/label_map.md` and the two
JSON files.  Examples:

| 880 src | 92B target | name | method | evidence |
|---|---|---|---|---|
| `17B7E` | `16C66` | `pop qr0` | byte-exact | `POP QR0; POP PC` ↔ `POP QR0; POP PC` |
| `29852` | `24A06` | `sp=er14,pop er14` | byte-exact (bp=16, ctx=24) | `MOV SP,R0; POP ER14; POP PC` in both |
| `14DE8` | `13EA6` | `BL memcpy,pop er4` | normalized | `BL memcpy; POP ER4; POP PC` ↔ `BL memcpy; ADD SP,+2; POP ER4; POP PC` |
| `06E2E` | `06148` | `setlr` | normalized | `BL …; POP PC` in both |

Only 7 gadgets had no evidence (`pop r1`, the `090CA` stack gadget, two ADD16
variants, `07D26`, and the two `sp=er6` gadgets); they are documented as omitted.
Where several candidates shared a semantic (e.g. 49 `sp=er14,pop er14` bodies,
864 `pop pc` bodies) the choice is backed by the context score and recorded in
the evidence; those generic gadgets are semantically interchangeable anyway.

## 3. Original 880 launcher — disassembly and analysis

Source: `compiler/src/rop.cpp:2805-2815`.  Bytes (default `backup = org = 0xE330`):

```
FD 26 | 2E E3 | C0 75 32 30
```

RAC gadget-word encoding (`rop.cpp:909-918`):
`[addr_lo, addr_hi, 0x30 | (addr>>16), 0x30]`.

| Offset | Bytes | Decode | Role |
|---|---|---|---|
| 0x00 | `FD 26` | value `0x26FD` | trigger token for the program-input-area interpreter; **not** a ROM gadget (`0x26FD` lies in an erased region of the 880 ROM) |
| 0x02 | `2E E3` | `0xE32E` | data word = `backup - 2` |
| 0x04 | `C0 75 32 30` | `call 0x275C0`, segment 2, token class `0x30` | pivot gadget |

Pivot disassembly at `880:0x275C0`:

```
mov sp, r0          ; 275C0 | EA A1
pop er14            ; 275C2 | 1E FE
pop pc              ; 275C4 | 8E F2
l r0, +0008h[er8]   ; 275C6 | 88 90 08 00
cmp r0, r7          ; 275CA | 77 80
beq 0x275d2         ; 275CC | 02 C9
```

Registers/stack assumptions: `r0` holds the pointer placed by the trigger/data
word; `mov sp,r0` replaces the ROP stack pointer (the caller's stack is not
restored); `pop er14` consumes the data word; `pop pc` redirects into the first
gadget word at `0xE330`.  The 880 common launcher **does not copy** the payload —
it executes in place at `0xE330`.  (The 580 common launcher instead copies
`E9E0 → D730` with the `call 09451` BL-memcpy wrapper; that wrapper's 92B
equivalent is the `0x13EA6` `BL memcpy; ADD SP,+2; POP ER4; POP PC` gadget.)

## 4. Rendered 92B launcher

The exact 12-byte pivot signature `EA A1 1E FE 8E F2 88 90 08 00 77 80` occurs
**once** in each ROM: `880:0x275C0` and `92B:0x22856`.  `92B:0x22856` disassembles
identically to the 880 pivot (`mov sp,r0; pop er14; pop pc; …`).  Its segment is
still 2, so the call word becomes `56 28 32 30`.

Input area is `0x9268` on both models: both ROMs contain `ST R0,9268`
(`11 90 68 92`) at `880:0xAE58` / `92B:0xA3D4`.

**92B launcher bytes: `FD 26 2E E3 56 28 32 30`** (8 bytes, placed at `0x9268`).

| Offset | Byte | Role |
|---|---|---|
| 0 | FD | trigger token (unchanged; CWII input-area interpreter) |
| 1 | 26 | trigger parameter (Left key code on 92B) |
| 2–3 | 2E E3 | data word `0xE32E` = `0xE330 - 2` |
| 4–7 | 56 28 32 30 | `call 0x22856`, segment 2, class `0x30` |

Descriptor: `fx92b-launcher.json` / `fx92b/launcher.json`.

## 5. Test chain and static verification

`hiworld.rsc` prints `hi world` via `setlr`, `setsfr`, `pop xr0`, `line_print`,
`render.ca54`, `brk`, with the string at `0xE34C`.  Compiling with the new model:

```
python3 rac.py fx92b hiworld.rsc
```

Payload at `0xE330` (38 bytes):

```
48 61 30 30   call 06148  (setlr)
E6 91 30 30   call 091E6  (setsfr)
E6 54 31 30   pop xr0
01 01 4C E3   xr0 = 01 01, adr(text)=E34C
78 4B 33 30   call 34B78  (line_print; RAC skips the `push lr` at 34B76)
82 41 34 30   call 44182  (render.ca54)
CA 4D 30 30   call 04DCA  (brk)
68 69 20 77 6F 72 6C 64 00 00   "hi world\0\0"
```

Launcher at `0x9268`: `FD 26 2E E3 56 28 32 30`.

`verify_chain.py` decodes every gadget word back through `nxu16.py` against the
92B ROM and checks it resolves to the command that emitted it (including RAC's
`push lr` prologue-skip rule at `loader.py:78-80`), confirms the ASCII text, the
launcher bytes and the uniqueness of the pivot signature.  Result:

```
STATIC VERIFICATION: PASS
```

Full log: `/Volumes/System (USB)/tmp/dev92b/hiworld-verify.txt`.

## 6. Live emulator attempt — honest blockers

A live `fx-92B Secondaire` session exists via
`/Volumes/Code/CasioEmuMsvc-Mod/build/tools/casioctl/casioctl` (PID 53971,
model from `dev92b/exit_work/stock-model`, RAM `0x9000..0xF000`).

* Staging succeeded: `casioctl pause`, `write 0xe330 <payload>`,
  `write 0x9268 fd262ee356283230`, `resume`, then `read` verified both blocks
  byte-for-byte.  Screenshots: `live/rop-staged-calc.png`, `live/rop-staged-final.png`.
* Key injection via `casioctl key press` was unreliable: only some digits
  registered, and later attempts registered none; the session had to be `reset`
  to wake it from a blank/asleep LCD (`live/rop-reset.png` → main menu).
* With the calculator in Calculate mode and the launcher staged, `key press Return`
  (EXE) cleared the input buffer and changed SP from `0xECB4` to `0x924A`, but PC
  returned to the idle loop `0x611A`; **"hi world" was not rendered**
  (`live/rop-final-exe.png`).  The pivot did not occur.

Interpretation: writing the 8 bytes into `0x9268` is the same operation the Wiz
Injector performs (`Injector.cpp:793-794`), and `WizToolchain.cpp:1115-1125`
confirms EXE is the trigger.  The missing piece is the exact input-area token
format/overflow preconditions that make the firmware interpret `FD 26` as the
trigger — the injector's own "An input" helper uses a long run of dummy keys
followed by `FD 20`, indicating the trigger depends on buffer state that raw
byte writes alone do not reproduce.  Therefore the chain is **statically
verified but not live-verified** on this model.  No ROM under `/Applications`
was modified during these attempts.

## 7. Limitations

* `overflow_initial_sp = 0xE300` is inherited from 880btg, not independently
  proven safe on 92B; validate before relying on deep chains.
* The 7 unmatched gadgets and 1 unmatched label are omitted, not faked.
* Generic gadgets with many byte-identical bodies (`pop pc`, `pop er14`, `brk`)
  were chosen by context score; they are semantically interchangeable, but the
  specific community address may differ.
* Several label mappings rely on normalized-instruction matching with a short
  byte prefix (e.g. `render`, `getscancode`); `label_map.md` records the evidence
  and the weaker confidence.
* The 92B common launcher's trigger token is reused from the 880 because both
  share input area `0x9268` and the CWII interpreter; live execution was not
  achieved, so this remains the main open item.
