// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <AsmMacroLib.h>

ASM_FUNC(DarwinCurrentEl)
  mrs x0, CurrentEL
  ret

// x0=PA, x1=size: write back and drop the data cache lines of a mapped range.
ASM_FUNC(DarwinFlush)
  cbz x1, 2f
  add x1, x0, x1
  mrs x2, ctr_el0
  ubfx x2, x2, #16, #4
  mov x3, #4
  lsl x2, x3, x2
  sub x3, x2, #1
  bic x0, x0, x3
1:
  dc civac, x0
  add x0, x0, x2
  cmp x0, x1
  b.lo 1b
  dsb sy
2:
  ret

// x0=boot_args PA, x1=entry PA, x2=owned PA, x3=owned size, x4=frame buffer
// PA (0 for none), x5=its size in bytes. EL1 only.
ASM_FUNC(DarwinEnter)
  msr daifset, #15
  // Paint the top 1/16 of the framebuffer green (BGRA 0xFF00FF00)
  // before cache maintenance, MMU shutdown and the branch to the kernel.
  cbz x4, 2f
  lsr x9, x5, #4
  bic x9, x9, #7
  mov w10, #0xFF00
  movk w10, #0xFF00, lsl #16
  mov x11, x4
3:
  stp w10, w10, [x11], #8
  subs x9, x9, #8
  b.hi 3b
  dsb sy
2:
  add x5, x2, x3
  mrs x6, ctr_el0
  ubfx x6, x6, #16, #4
  mov x7, #4
  lsl x6, x7, x6
  sub x7, x6, #1
  bic x4, x2, x7
  dsb sy
1:
  dc civac, x4
  add x4, x4, x6
  cmp x4, x5
  b.lo 1b
  dsb sy
  ic iallu
  dsb sy
  isb
  mrs x4, sctlr_el1
  bic x4, x4, #1
  bic x4, x4, #4
  bic x4, x4, #0x1000
  msr sctlr_el1, x4
  isb
  // Leave through EL2 when that is where the firmware runs.
  mrs x8, CurrentEL
  ubfx x8, x8, #2, #2
  cmp x8, #2
  b.eq DarwinEnterFromEl2
  tlbi vmalle1
  dsb sy
  isb
  br x1

// Called at EL2: set EL1 up for the kernel and leave EL2 behind.
//
// The permissions the kernel needs are granted here rather than earlier in
// startup, because granting them early is not enough: the kernel's first
// read of the physical counter is trapped even though the firmware can read
// the same counter on the same core at the instant before the branch.
// Doing it as the last act before entering the kernel leaves no interval in
// which anything can take them away.
ASM_FUNC(DarwinEnterFromEl2)
  mrs x4, hcr_el2
  orr x4, x4, #(1 << 31)          // EL1 runs 64-bit code
  movz x5, #0x0300, lsl #32
  orr x4, x4, x5                  // EL1 may use the authentication keys
  bic x4, x4, #(1 << 3)           // aborts and interrupts go to EL1
  bic x4, x4, #(1 << 4)
  bic x4, x4, #(1 << 5)
  bic x4, x4, #(1 << 27)          // EL2 is not the host
  bic x4, x4, #(1 << 34)
  msr hcr_el2, x4
  isb
  mrs x4, cnthctl_el2
  // Permit the counter and timers under either meaning of this register.
  // Which bits grant EL1 access depends on whether EL2 is configured as a
  // host, and the two layouts put them in different places: bits 0 and 1
  // in one, bits 10 and 11 in the other. Setting all four is correct under
  // both and costs nothing, rather than depending on a setting that has
  // already been cleared a few instructions earlier.
  movz x5, #0xC03
  orr x4, x4, x5
  // and stop trapping the virtual counter and timer.
  //
  // The bootloader leaves this phone trapping EL1 reads of the virtual
  // counter, which is the first thing the kernel reads. The physical
  // counter is permitted, which is why the firmware could read one and the
  // kernel could not read the other, and why the two looked like the same
  // register for a long time.
  bic x4, x4, #0x6000
  msr cnthctl_el2, x4
  msr cntvoff_el2, xzr            // no offset between the two counters
  mov x4, #(3 << 20)
  msr cpacr_el1, x4               // EL1 may use floating point
  movz x4, #0x0800
  movk x4, #0x30D0, lsl #16
  msr sctlr_el1, x4               // EL1 starts with translation off
  isb
  // The firmware's own translation is deliberately left on. The kernel runs
  // at EL1 with its own, and EL2's has no bearing on it; turning it off only
  // means that if anything does trap back to EL2, the handler there cannot
  // read its own code or stack and dies while reporting, which hides the
  // very thing worth seeing.
  tlbi vmalle1
  dsb sy
  isb
  mov x4, sp
  msr sp_el1, x4
  // Catch anything the kernel traps back with, in a handler that can
  // survive reporting it.
  adr x4, ASM_PFX(DarwinTrapVectors)
  msr vbar_el2, x4
  isb
  // Report what EL2 was actually left holding, rather than what it was
  // told to hold. x0 and x1 carry the kernel's arguments and entry and
  // must survive, so they are parked while the call is made.
  mov x19, x0
  mov x20, x1
  mrs x0, hcr_el2
  mrs x1, cnthctl_el2
  bl  ASM_PFX(DarwinReportEl2State)
  mov x0, x19
  mov x1, x20
  msr elr_el2, x1                 // resume at the kernel's entry point
  movz x4, #0x03C5                // at EL1, with interrupts masked
  msr spsr_el2, x4
  isb
  eret

// A trap handler for the moment after the kernel is entered.
//
// Anything the kernel does that traps back to EL2 arrives here. The
// firmware's own handler cannot be used for this: it reports a fault by
// reading the instruction at the faulting address, and when that address
// belongs to the kernel the firmware cannot reach it, so the handler faults
// inside itself and reports its own crash instead of the kernel's.
//
// This one reads only registers and hands them to a function that writes
// them to the log, then stops. Every entry behaves the same way, because at
// this point any exception at all is the end of the boot and the only
// question is what it was.
.macro DARWIN_TRAP_ENTRY
  b    DarwinTrapCommon
.balign 0x80
.endm

.balign 0x800
ASM_FUNC(DarwinTrapVectors)
  .rept 16
  DARWIN_TRAP_ENTRY
  .endr

// Write the registers straight into the log region, in the layout the
// Android side expects: a signature, a read cursor held at zero so the log
// stays linear, a length, then the text.
//
// This used to call a C function that printed them. That was a mistake: by
// the time a trap can happen here, boot services have been shut down, and a
// print goes through machinery that may no longer be there. A handler that
// cannot report is indistinguishable from an exception that never happened,
// and the difference between those two is the whole question. So this
// touches nothing but the region itself.
//
// x9 to x16 are used. Nothing is preserved and nothing returns: any
// exception arriving here is the end of the boot.
DarwinTrapCommon:
  adr  x15, DarwinTrapBanner
  bl   DarwinTrapString
  mrs  x8, esr_el2
  bl   DarwinTrapHex
  mrs  x8, far_el2
  bl   DarwinTrapHex
  mrs  x8, elr_el2
  bl   DarwinTrapHex
  mrs  x8, spsr_el2
  bl   DarwinTrapHex
  mrs  x8, hcr_el2
  bl   DarwinTrapHex
DarwinTrapStop:
  b    DarwinTrapStop

DarwinTrapBanner:
  .asciz "kernel: TRAPPED TO EL2, then ESR FAR ELR SPSR and HCR\n"
  .balign 4

// x15 points at a nul-terminated string. Appends it.
DarwinTrapString:
  movz x9, #0xFD5F, lsl #16
  movk x9, #0xF000
  ldr  w10, [x9]
  movz w11, #0x4244
  movk w11, #0x4347, lsl #16
  cmp  w10, w11
  b.ne 3f
  ldr  w12, [x9, #8]
  movz w13, #0x001F, lsl #16
  sub  w13, w13, #64
  cmp  w12, w13
  b.hs 3f
  add  x14, x9, #12
  add  x14, x14, x12
1:
  ldrb w16, [x15], #1
  cbz  w16, 2f
  strb w16, [x14], #1
  add  w12, w12, #1
  b    1b
2:
  str  wzr, [x9, #4]
  str  w12, [x9, #8]
  dsb  sy
  // Push it out of the caches: the next thing that happens is a reset, and
  // anything still in a dirty line is lost. A report that never reaches
  // memory is indistinguishable from an exception that never happened.
  dc   civac, x9
  sub  x10, x14, #128
  bic  x10, x10, #63
5:
  dc   civac, x10
  add  x10, x10, #64
  cmp  x10, x14
  b.ls 5b
  dsb  sy
3:
  ret

// x8 holds the value. Appends sixteen hex digits and a newline.
DarwinTrapHex:
  movz x9, #0xFD5F, lsl #16
  movk x9, #0xF000
  ldr  w10, [x9]
  movz w11, #0x4244
  movk w11, #0x4347, lsl #16
  cmp  w10, w11
  b.ne 3f
  ldr  w12, [x9, #8]
  movz w13, #0x001F, lsl #16
  sub  w13, w13, #64
  cmp  w12, w13
  b.hs 3f
  add  x14, x9, #12
  add  x14, x14, x12
  mov  x15, x8
  mov  w16, #16
1:
  lsr  x17, x15, #60
  cmp  w17, #10
  b.lo 2f
  add  w17, w17, #87
  b    4f
2:
  add  w17, w17, #48
4:
  strb w17, [x14], #1
  add  w12, w12, #1
  lsl  x15, x15, #4
  subs w16, w16, #1
  b.ne 1b
  mov  w17, #10
  strb w17, [x14], #1
  add  w12, w12, #1
  str  wzr, [x9, #4]
  str  w12, [x9, #8]
  dsb  sy
  // Push it out of the caches: the next thing that happens is a reset, and
  // anything still in a dirty line is lost. A report that never reaches
  // memory is indistinguishable from an exception that never happened.
  dc   civac, x9
  sub  x10, x14, #128
  bic  x10, x10, #63
5:
  dc   civac, x10
  add  x10, x10, #64
  cmp  x10, x14
  b.ls 5b
  dsb  sy
3:
  ret
