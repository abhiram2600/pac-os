.text
.globl _getMetalPluginClassForService
.p2align 2
// blob5 (const-offset slide subclass) + force RAW ISA on the new class so its
// instances skip objc's nonpointer-isa -> objc_indexed_classes ptrauth path
// (that autia disc 0x3af1 at libobjc+0x3b9c8 is what crashed WindowServer when
// it did object_getClass on an instance of our runtime class).
// RW_REQUIRES_RAW_ISA = 1<<15 in class_rw_t.flags; FAST_CACHE_REQUIRES_RAW_ISA =
// 1<<13 in cache._flags @ cls+0x18. bits @ cls+0x20, FAST_DATA_MASK 0x7ffffffffff8.
_getMetalPluginClassForService:
    pacibsp
    stp     x29, x30, [sp, #-48]!
    mov     x29, sp
    stp     x19, x20, [sp, #16]
    adr     x9, _getMetalPluginClassForService
    movz    x10, #0x3b20
    movk    x10, #0x942b, lsl #16
    movk    x10, #0x0001, lsl #32
    sub     x11, x9, x10
    movz    x12, #0xc000
    movk    x12, #0x0038, lsl #16
    add     x20, x11, x12                // x20 = libobjc_slide
    adr     x0, Lname_gpu
    movz    x16, #0x39c4
    movk    x16, #0x800b, lsl #16
    movk    x16, #0x0001, lsl #32        // getRequiredClass
    add     x16, x16, x20
    blr     x16
    adr     x1, Lname_pac
    mov     x2, #0
    movz    x16, #0x9af4
    movk    x16, #0x8008, lsl #16
    movk    x16, #0x0001, lsl #32        // allocateClassPair
    add     x16, x16, x20
    blr     x16
    mov     x19, x0
    cbz     x19, Lret_base
    mov     x0, x19
    movz    x16, #0x526c
    movk    x16, #0x8008, lsl #16
    movk    x16, #0x0001, lsl #32        // registerClassPair
    add     x16, x16, x20
    blr     x16
    // --- force raw isa on our class (x19) ---
    ldr     x8, [x19, #0x20]             // bits
    movz    x10, #0xfff8
    movk    x10, #0xffff, lsl #16
    movk    x10, #0x7fff, lsl #32        // x10 = FAST_DATA_MASK 0x7ffffffffff8
    and     x8, x8, x10                  // x8 = class_rw_t*
    ldr     w9, [x8]
    orr     w9, w9, #0x8000              // RW_REQUIRES_RAW_ISA
    str     w9, [x8]
    ldrh    w9, [x19, #0x18]             // cache._flags
    orr     w9, w9, #0x2000              // FAST_CACHE_REQUIRES_RAW_ISA
    strh    w9, [x19, #0x18]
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
