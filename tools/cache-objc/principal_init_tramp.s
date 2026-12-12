.text
.globl _pac_principal_init
.p2align 2
// AGXPrincipalDevice -initWithAcceleratorPort:simultaneousInstances: trampoline.
// Placed in FREE space in subcache .48 at unslid vmaddr S (set S_* below once free
// space is chosen); the method-list impOff slot at 0x254d9d378 is repointed to S
// (int32: *(int32*)0x254d9d378 = S - 0x254d9d378). Relative method list => no PAC.
// Baseline: pure passthrough -- compute the cache slide from our own runtime PC,
// call the ORIGINAL init (unslid 0x25465b7e8) with args (x0=self,x1=_cmd,x2=port,
// x3=instances) intact, return its device in x0. WS must get an identical, working
// device (proves the .48 overlay+repoint+reseal mechanism end-to-end). The Mali
// render/present hook goes AFTER the blr (x0 = the real device) in later revisions.
_pac_principal_init:
    pacibsp
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp
    adr     x9, _pac_principal_init          // x9 = our runtime VA
    // x10 = S (our unslid placement VA) -- PLACEHOLDER, patched when free space chosen:
    movz    x10, #0x0000
    movk    x10, #0x0000, lsl #16
    movk    x10, #0x0000, lsl #32
    sub     x11, x9, x10                      // x11 = cache slide
    movz    x16, #0xb7e8
    movk    x16, #0x5465, lsl #16
    movk    x16, #0x0002, lsl #32             // x16 = 0x25465b7e8 (orig init, unslid)
    add     x16, x16, x11                     // + slide
    blr     x16                               // device = orig init(self,_cmd,port,instances)
    // --- Mali render/present setup hooks go here (x0 = real device) ---
    ldp     x29, x30, [sp], #16
    retab
