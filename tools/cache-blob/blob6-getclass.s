.text
.globl _getMetalPluginClassForService
.p2align 2
// Minimal: objc_getClass("IOGPUMetalDevice") via const-offset slide, return it.
// Tests whether a libobjc lookup runs clean in our injected gate context.
_getMetalPluginClassForService:
    pacibsp
    stp     x29, x30, [sp, #-16]!
    mov     x29, sp
    adr     x9, _getMetalPluginClassForService
    movz    x10, #0x3b20
    movk    x10, #0x942b, lsl #16
    movk    x10, #0x0001, lsl #32        // 0x1942b3b20 entry unslid
    sub     x11, x9, x10                 // Metal_slide
    movz    x12, #0xc000
    movk    x12, #0x0038, lsl #16        // 0x38c000 (libobjc offset)
    add     x11, x11, x12                // libobjc_slide
    adr     x0, Lname_gpu
    movz    x16, #0x6018
    movk    x16, #0x8008, lsl #16
    movk    x16, #0x0001, lsl #32        // 0x180086018 objc_getClass
    add     x16, x16, x11
    blr     x16                          // x0 = IOGPUMetalDevice class (or nil)
    ldp     x29, x30, [sp], #16
    retab
Lname_gpu:
    .asciz "IOGPUMetalDevice"
