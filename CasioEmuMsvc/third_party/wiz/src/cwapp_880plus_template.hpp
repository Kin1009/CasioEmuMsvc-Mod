// cwapp_880plus_template.hpp - boot/entry template for the genuine #cwapp
// firmware-app target of the fx-880BTG PLUS (FY-523A).
//
// Kept as a compiler header (not a data asset) so the new target can be built
// from the repository without changing the shared .asm assets owned by the
// parent session.  `make_boot()` substitutes the ORG with the signature-
// discovered first free flash address, as it does for cwapp_cwii.
//
// Derivation from the stock FY-523A ROM / live session:
//   * the cwmode-generated dispatcher calls the mode entry with BL, so LR on
//     entry is the dispatcher's return address; pushing LR first makes it the
//     last value popped by __cwapp_return's `pop pc`;
//   * the caller's stack is snapshotted to 0x9200 (SP pointer, low/high byte)
//     and 0x9202..0x97FF.  Entry SP >= 0xEA02 keeps the copy in range; the
//     observed firmware SP in the idle loop is 0xECB2 (0xF000-0xECB2=0x34E);
//   * the app uses its own stack at 0xA7FE growing down into 0x9800..0xA7FF;
//   * globals/heap are 0xA800..0xC9FF (below SB2 at 0xCA54);
//   * the fallback reset jumps to the signature-discovered firmware main
//     entry, which is 0x7480 on FY-523A (0x747A holds the `00 00 11 90
//     00 f0 00` main-entry marker; the BL at 0x7480 calls 0x3D800).
#pragma once

namespace wiz {

inline constexpr const char* kTemplateCwapp880Plus =
    "; cwapp_880plus: genuine #cwapp firmware app for fx-880BTG PLUS (FY-523A).\n"
    "; ML620909 / nX-U16/100 core (config.json u16_mode=true), 512 KiB ROM.\n"
    "; The cwmode dispatcher calls _APP with BL and resumes at main_hook+4.\n"
    "\n"
    "type(ML620909)\n"
    "model large\n"
    "\n"
    "_ROMSEG EQU 5\n"
    "\n"
    "    ORG 5C812h\n"
    "\n"
    "_TRAMP:\n"
    "    b _APP\n"
    "\n"
    "_BOOT_DISPATCH:\n"
    "    b _APP\n"
    "\n"
    "_APP:\n"
    "    push lr\n"
    "    push psw\n"
    "    push er0\n"
    "    push er2\n"
    "    push er4\n"
    "    push er6\n"
    "    push er8\n"
    "    push er10\n"
    "    push er12\n"
    "    push er14\n"
    "    mov er0, sp\n"
    "    st r0, 9200h\n"
    "    st r1, 9201h\n"
    "    mov r4, #002h\n"
    "    mov r5, #0EAh\n"
    "    cmp er0, er4\n"
    "    blts _save_fail\n"
    "    mov r2, #002h\n"
    "    mov r3, #092h\n"
    "    mov r4, #0\n"
    "    mov r5, #0F0h\n"
    "_save_loop:\n"
    "    cmp er0, er4\n"
    "    beq _save_done\n"
    "    l r6, [er0]\n"
    "    st r6, [er2]\n"
    "    add er0, #1\n"
    "    add er2, #1\n"
    "    b _save_loop\n"
    "_save_fail:\n"
    "    mov r0, #0\n"
    "    st r0, 9200h\n"
    "    st r0, 9201h\n"
    "_save_done:\n"
    "    di\n"
    "    mov r0, #0FEh\n"
    "    mov r1, #0A7h\n"
    "    mov sp, er0\n"
    "    bl __cwapp_preserve_init\n"
    "    b _main\n"
    "\n"
    "__exit:\n"
    "    b __cwapp_return\n"
    "\n"
    "__cwapp_reset:\n"
    "    mov r0, #0\n"
    "    st r0, 9200h\n"
    "    st r0, 9201h\n"
    "    di\n"
    "    b 7480h\n";

}  // namespace wiz
