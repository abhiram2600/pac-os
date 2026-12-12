.text
.globl _getMetalPluginClassForService
.p2align 2
// Overlay of _getMetalPluginClassForService(x0=service) -> Class.
// Bootstrap libobjc_slide by reading Metal's objc_release stub's dyld-fixed-up adrp/add
// (stub @0x18BA0B21C in SAME subcache as us -> our adrp reaches it), decode -> GOT slot ->
// ldr -> xpaci -> objc_release runtime -> slide. Then build+register PacPrincipalDevice.
.set STUB_OBJC_RELEASE, 0x18BA0B214   // Metal objc_release stub (adrp x17;add;ldr x16;braa)
_getMetalPluginClassForService:
    pacibsp
    stp     x29, x30, [sp, #-48]!
    mov     x29, sp
    stp     x19, x20, [sp, #16]
    // x8 = stub runtime (same-subcache adrp, slide-invariant)
    adrp    x8, STUB_OBJC_RELEASE@PAGE
    add     x8, x8, STUB_OBJC_RELEASE@PAGEOFF
    ldr     w9, [x8]                 // adrp x17, PAGE
    ldr     w10, [x8, #4]            // add x17, x17, #OFF
    // decode adrp imm21 = (immhi<<2)|immlo ; immlo=w9[30:29], immhi=w9[23:5]
    ubfx    x11, x9, #29, #2
    ubfx    x12, x9, #5, #19
    orr     x13, x11, x12, lsl #2
    sbfx    x13, x13, #0, #21        // sign-extend 21 bits
    lsl     x13, x13, #12            // page_delta
    and     x14, x8, #0xfffffffffffff000
    add     x14, x14, x13            // adrp_result (GOT page, runtime)
    ubfx    x15, x10, #10, #12       // add imm12 = OFF
    add     x14, x14, x15            // GOT slot runtime
    ldr     x11, [x14]               // signed objc_release pointer
    xpaci   x11                      // objc_release runtime
    movz    x12, #0x0018
    movk    x12, #0x8008, lsl #16
    movk    x12, #0x0001, lsl #32    // 0x180080018 objc_release unslid
    sub     x20, x11, x12            // x20 = libobjc_slide
    // x0 = objc_getRequiredClass("IOGPUMetalDevice")
    adrp    x0, Lname_gpu@PAGE
    add     x0, x0, Lname_gpu@PAGEOFF
    movz    x16, #0x39c4
    movk    x16, #0x800b, lsl #16
    movk    x16, #0x0001, lsl #32    // 0x1800b39c4
    add     x16, x16, x20
    blr     x16
    // x0 = objc_allocateClassPair(base, "PacPrincipalDevice", 0)
    adrp    x1, Lname_pac@PAGE
    add     x1, x1, Lname_pac@PAGEOFF
    mov     x2, #0
    movz    x16, #0x9af4
    movk    x16, #0x8008, lsl #16
    movk    x16, #0x0001, lsl #32    // 0x180089af4
    add     x16, x16, x20
    blr     x16
    mov     x19, x0
    cbz     x19, Lret_base
    mov     x0, x19
    movz    x16, #0x526c
    movk    x16, #0x8008, lsl #16
    movk    x16, #0x0001, lsl #32    // 0x18008526c
    add     x16, x16, x20
    blr     x16                      // registerClassPair
    mov     x0, x19
    b       Lout
Lret_base:
    adrp    x0, Lname_gpu@PAGE
    add     x0, x0, Lname_gpu@PAGEOFF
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
