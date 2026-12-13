# `cwapp_880plus` — genuine `#cwapp` firmware apps for the fx-880BTG PLUS

The `cwapp_880plus` target compiles a `#for 880` / `#cwapp` source into a real
firmware app for the **fx-880BTG PLUS** (version `FY-523A`, hardware_id 5,
ML620909, 512 KiB ROM, `u16_mode: true`), and installs it as an appended mode
in a stock ROM using `cwmode`-style patching:

```
wizc --target cwapp_880plus --rom <stock 880PLUS rom.bin> \
     project.cwapplink -o app.bin
```

Aliases: `cwapp880plus`, `880plusapp`. Use a disposable copy of the model
directory; never install the patched ROM into `/Applications`.

A complete, live-verified example is in `docs/examples/cwapp_880plus/`. It draws
two text lines and exits on HOME; `exit()` restores the saved firmware stack and
jumps back through the generated dispatcher into the native menu.

## Key properties

* core `nX-U16/100` (the 92B's `cwapp_cwii` remains `nX-U8/100`), `rom_seg = 5`
  so `exit()`, `#preserve` and DSRI #5 ROM tables work;
* RAM: app save area `0x9200..0x97FF`, app stack `0x9800..0xA7FF`, globals and
  heap `0xA800..0xC9FF`, SB2 `0xCA54..0xE253` — derived from FY-523A evidence
  in `ram_policy_880plus.hpp`, not copied blindly from the 92B;
* all patch addresses (mode count `0x230C`, mode table `0x655E`, string table
  `0x6938`, menu hook `0xEBF8`, mode hooks `0x49E92`/`0x4A10A`, main hook
  `0x3D8FC`, first free flash `0x5C812`) are discovered by signature from the
  supplied ROM — no addresses are hardcoded in the linker;
* HOME is remapped to the FY-523A MENU scan (ki=7, ko=1); the stock cwapp
  runtime's default scan 24 is the host `Z` key on this hardware.

Full evidence, hashes, breakpoint trace, screenshots and honest limits:
`/Volumes/System (USB)/tmp/DEV880PLUS_CWAPP.md`.
