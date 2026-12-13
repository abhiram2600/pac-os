// blob_swizzle.s - slide-aware swizzle overlay for getMetalPluginClassForService
// Overlaid at unslid vmaddr 0x1942b3b20 in subcache .05 (Metal). Max 0x2a4 bytes.
// Uniform cache slide: fn_runtime = blob_PC + (fn_unslid - 0x1942b3b20).
//   target = base - K, where base = runtime PC of _gmp, K = 0x1942b3b20 - fn_unslid.
// Correct unslid objc addrs (ipsw-extracted, 26C5035r):
//   objc_getClass=0x180410934 K=0x13ea31ec
//   sel_registerName=0x180412ffc K=0x13ea0b24
//   class_replaceMethod=0x18041e668 K=0x13e954b8
//   class_getMethodImplementation=0x180411f1c K=0x13ea1c04
// ptrauth: libobjc calls use RAW computed addrs -> plain blr.
//   Our IMP handed to class_replaceMethod is signed (paciza, IA/0).
//   The IMP from class_getMethodImplementation is IA/0-signed -> blraaz.
    .text
    .align 2
    .globl _gmp
_gmp:
    pacibsp
    stp x29, x30, [sp, #-0x30]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    str x21, [sp, #0x20]

    adr x19, _gmp                       // x19 = runtime base

    // cls = objc_getClass("AGXPrincipalDevice")
    adr x0, Lagx
    movz x9, #0x31ec
    movk x9, #0x13ea, lsl #16
    sub x16, x19, x9
    blr x16
    mov x20, x0                         // x20 = cls
    cbz x20, Lout

    // sel = sel_registerName("initWithAcceleratorPort:options:")
    adr x0, Lsel
    movz x9, #0x0b24
    movk x9, #0x13ea, lsl #16
    sub x16, x19, x9
    blr x16
    mov x21, x0                         // x21 = sel

    // class_replaceMethod(cls, sel, SIGN(&_pac_init), "@@:I@")
    mov x0, x20
    mov x1, x21
    adr x2, _pac_init
    paciza x2                           // sign our IMP (IA, zero disc)
    adr x3, Ltypes
    movz x9, #0x54b8
    movk x9, #0x13e9, lsl #16
    sub x16, x19, x9
    blr x16

    mov x0, x20                         // return cls
Lout:
    ldr x21, [sp, #0x20]
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x30
    retab

    .align 2
    .globl _pac_init
_pac_init:
    // (self=x0, _cmd=x1, port=x2, opts=x3) -> id
    pacibsp
    stp x29, x30, [sp, #-0x40]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    stp x21, x22, [sp, #0x20]
    stp x23, x24, [sp, #0x30]

    mov x19, x0                         // self
    mov x20, x1                         // _cmd
    mov x21, x2                         // port
    mov x22, x3                         // opts

    adr x23, _gmp                       // base

    // cls = objc_getClass("IOGPUMetalDevice")
    adr x0, Liogpu
    movz x9, #0x31ec
    movk x9, #0x13ea, lsl #16
    sub x16, x23, x9
    blr x16
    mov x24, x0

    // imp = class_getMethodImplementation(cls, _cmd)
    mov x0, x24
    mov x1, x20
    movz x9, #0x1c04
    movk x9, #0x13ea, lsl #16
    sub x16, x23, x9
    blr x16
    mov x16, x0                         // imp (IA/0 signed)

    // return imp(self, _cmd, port, opts)
    mov x0, x19
    mov x1, x20
    mov x2, x21
    mov x3, x22
    blraaz x16

    ldp x23, x24, [sp, #0x30]
    ldp x21, x22, [sp, #0x20]
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x40
    retab

    .align 3
Lagx:   .asciz "AGXPrincipalDevice"
Lsel:   .asciz "initWithAcceleratorPort:options:"
Ltypes: .asciz "@@:I@"
Liogpu: .asciz "IOGPUMetalDevice"
