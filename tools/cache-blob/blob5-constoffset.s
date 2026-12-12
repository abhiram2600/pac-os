.text
.globl _getMetalPluginClassForService
.p2align 2
// libobjc_slide = Metal_slide + 0x38c000 (measured-constant inter-subcache offset).
// Metal_slide = runtime(entry) - 0x1942b3b20 (entry unslid). No stub/GOT/PAC.
_getMetalPluginClassForService:
    pacibsp
    stp     x29, x30, [sp, #-48]!
    mov     x29, sp
    stp     x19, x20, [sp, #16]
    adr     x9, _getMetalPluginClassForService   // x9 = entry runtime
    movz    x10, #0x3b20
    movk    x10, #0x942b, lsl #16
    movk    x10, #0x0001, lsl #32                // x10 = 0x1942b3b20 (entry unslid)
    sub     x11, x9, x10                         // x11 = Metal_slide
    movz    x12, #0xc000
    movk    x12, #0x0038, lsl #16                // x12 = 0x38c000
    add     x20, x11, x12                        // x20 = libobjc_slide
    adr     x0, Lname_gpu
    movz    x16, #0x39c4
    movk    x16, #0x800b, lsl #16
    movk    x16, #0x0001, lsl #32                // 0x1800b39c4 getRequiredClass
    add     x16, x16, x20
    blr     x16
    adr     x1, Lname_pac
    mov     x2, #0
    movz    x16, #0x9af4
    movk    x16, #0x8008, lsl #16
    movk    x16, #0x0001, lsl #32                // 0x180089af4 allocateClassPair
    add     x16, x16, x20
    blr     x16
    mov     x19, x0
    cbz     x19, Lret_base
    mov     x0, x19
    movz    x16, #0x526c
    movk    x16, #0x8008, lsl #16
    movk    x16, #0x0001, lsl #32                // 0x18008526c registerClassPair
    add     x16, x16, x20
    blr     x16
    mov     x0, x19
    b       Lout
Lret_base:
    adr     x0, Lname_gpu
    movz    x16, #0x39c4
    movk    x16, #0x800b, lsl #16
    movk    x16, #0x0001, lsl #32
    add     x16, x16, x20
    blr     x16
Lout:
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #48
    retab
Lname_gpu:
    .asciz "IOGPUMetalDevice"
Lname_pac:
    .asciz "PacPrincipalDevice"
