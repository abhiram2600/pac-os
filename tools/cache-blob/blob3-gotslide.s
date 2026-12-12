.text
.globl _getMetalPluginClassForService
.p2align 2
// Overlay of _getMetalPluginClassForService(x0=service) -> Class.
// Derives libobjc's subcache slide from Metal's auth_got slot for objc_release,
// then calls objc_getRequiredClass/allocateClassPair/registerClassPair at the
// correct runtime addresses (unslid + libobjc_slide). Builds+registers PacPrincipalDevice.
.set SLOT_OBJC_RELEASE, 0x1ef5c6850   // Metal auth_got slot (Metal slide group)
_getMetalPluginClassForService:
    pacibsp
    stp     x29, x30, [sp, #-48]!
    mov     x29, sp
    stp     x19, x20, [sp, #16]
    stp     x21, x22, [sp, #32]
    // x20 = libobjc_slide = xpaci(*SLOT_OBJC_RELEASE) - 0x180080018
    adrp    x8, SLOT_OBJC_RELEASE@PAGE
    add     x8, x8, SLOT_OBJC_RELEASE@PAGEOFF
    ldr     x9, [x8]
    xpaci   x9                       // strip data-ptr auth -> objc_release runtime
    movz    x10, #0x0018
    movk    x10, #0x8008, lsl #16    // x10 = 0x80080018
    movk    x10, #0x0001, lsl #32    // x10 = 0x180080018 (objc_release unslid)
    sub     x20, x9, x10             // x20 = libobjc_slide
    // x0 = objc_getRequiredClass(&"IOGPUMetalDevice")
    adrp    x0, Lname_gpu@PAGE
    add     x0, x0, Lname_gpu@PAGEOFF
    movz    x16, #0x39c4
    movk    x16, #0x800b, lsl #16    // 0x800b39c4
    movk    x16, #0x0001, lsl #32    // 0x1800b39c4 getRequiredClass unslid
    add     x16, x16, x20            // + slide
    blr     x16                      // x0 = base class (IOGPUMetalDevice)
    // x0 = objc_allocateClassPair(base, &"PacPrincipalDevice", 0)
    adrp    x1, Lname_pac@PAGE
    add     x1, x1, Lname_pac@PAGEOFF
    mov     x2, #0
    movz    x16, #0x9af4
    movk    x16, #0x8008, lsl #16    // 0x80089af4
    movk    x16, #0x0001, lsl #32    // 0x180089af4 allocateClassPair unslid
    add     x16, x16, x20
    blr     x16                      // x0 = new class or nil
    mov     x19, x0
    cbz     x19, Lret_base
    // objc_registerClassPair(x19)
    mov     x0, x19
    movz    x16, #0x526c
    movk    x16, #0x8008, lsl #16    // 0x8008526c
    movk    x16, #0x0001, lsl #32    // 0x18008526c registerClassPair unslid
    add     x16, x16, x20
    blr     x16
    mov     x0, x19                  // return our class
    b       Lout
Lret_base:
    // allocate failed: return base (re-fetch getRequiredClass)
    adrp    x0, Lname_gpu@PAGE
    add     x0, x0, Lname_gpu@PAGEOFF
    movz    x16, #0x39c4
    movk    x16, #0x800b, lsl #16
    movk    x16, #0x0001, lsl #32
    add     x16, x16, x20
    blr     x16
Lout:
    ldp     x21, x22, [sp, #32]
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #48
    retab
Lname_gpu:
    .asciz "IOGPUMetalDevice"
Lname_pac:
    .asciz "PacPrincipalDevice"
