// blob_swizzle.s - getMetalPluginClassForService overlay (.05 @0x1942b3b20).
// FIX: AGXPrincipalDevice is ABSTRACT ("not supported") -> use CONCRETE AGXG19PDevice.
// Announces via IOServiceOpen(service/port, task, TYPE) (patch 0036 logs raw type, safe):
//   45233 = gmp ran ; 45234 = AGXG19PDevice class resolved ; 45232 = pac_init (swizzle caught init).
// base = adr(_gmp). target = base - K (below) / base + D (above).
// K: getClass 0x13ea31ec, selReg 0x13ea0b24, replaceMethod 0x13e954b8, getMethodImpl 0x13ea1c04,
//    IOServiceOpen 0xf3f5fac ; D: mach_task_self_ 0x5964ee00.
// ptrauth: raw addrs blr; our IMP paciza(IA/0); retrieved IMP blraaz.
    .text
    .align 2
    .globl _gmp
_gmp:
    pacibsp
    stp x29, x30, [sp, #-0x40]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    stp x21, x22, [sp, #0x20]
    // [sp,#0x30] = conn

    adr x19, _gmp
    mov x22, x0                         // save service (io_service_t) for announces

    // ANNOUNCE 45233: gmp ran -> IOServiceOpen(service, task, 0xB0B1)
    mov x0, x22
    movz x9, #0xee00
    movk x9, #0x5964, lsl #16
    add x16, x19, x9
    ldr w1, [x16]
    movz x2, #0xb0b1
    add x3, sp, #0x30
    movz x9, #0x5fac
    movk x9, #0x0f3f, lsl #16
    sub x16, x19, x9
    blr x16

    adr x0, Lagx                        // objc_getClass("AGXG19PDevice")
    movz x9, #0x31ec
    movk x9, #0x13ea, lsl #16
    sub x16, x19, x9
    blr x16
    mov x20, x0
    cbz x20, Lout                       // class not resolved -> return nil

    // ANNOUNCE 45234: class resolved -> IOServiceOpen(service, task, 0xB0B2)
    mov x0, x22
    movz x9, #0xee00
    movk x9, #0x5964, lsl #16
    add x16, x19, x9
    ldr w1, [x16]
    movz x2, #0xb0b2
    add x3, sp, #0x30
    movz x9, #0x5fac
    movk x9, #0x0f3f, lsl #16
    sub x16, x19, x9
    blr x16

    adr x0, Lsel                        // sel_registerName("initWithAcceleratorPort:options:")
    movz x9, #0x0b24
    movk x9, #0x13ea, lsl #16
    sub x16, x19, x9
    blr x16
    mov x21, x0

    mov x0, x20                         // class_replaceMethod(AGXG19PDevice, sel, SIGN(&_pac_init), "@@:I@")
    mov x1, x21
    adr x2, _pac_init
    paciza x2
    adr x3, Ltypes
    movz x9, #0x54b8
    movk x9, #0x13e9, lsl #16
    sub x16, x19, x9
    blr x16

    mov x0, x20                         // return the concrete class
Lout:
    ldp x21, x22, [sp, #0x20]
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x40
    retab

    .align 2
    .globl _pac_init
_pac_init:
    pacibsp
    stp x29, x30, [sp, #-0x50]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    stp x21, x22, [sp, #0x20]
    stp x23, x24, [sp, #0x30]
    // [sp,#0x40] = conn

    mov x19, x0
    mov x20, x1
    mov x21, x2                         // port
    mov x22, x3

    adr x23, _gmp

    // ANNOUNCE 45232: pac_init ran -> IOServiceOpen(port, task, 0xB0B0)
    mov x0, x21
    movz x9, #0xee00
    movk x9, #0x5964, lsl #16
    add x16, x23, x9
    ldr w1, [x16]
    movz x2, #0xb0b0
    add x3, sp, #0x40
    movz x9, #0x5fac
    movk x9, #0x0f3f, lsl #16
    sub x16, x23, x9
    blr x16

    adr x0, Liogpu                      // objc_getClass("IOGPUMetalDevice")
    movz x9, #0x31ec
    movk x9, #0x13ea, lsl #16
    sub x16, x23, x9
    blr x16
    mov x24, x0

    mov x0, x24                         // class_getMethodImplementation(IOGPUMetalDevice, _cmd)
    mov x1, x20
    movz x9, #0x1c04
    movk x9, #0x13ea, lsl #16
    sub x16, x23, x9
    blr x16
    mov x16, x0

    mov x0, x19                         // imp(self,_cmd,port,opts)
    mov x1, x20
    mov x2, x21
    mov x3, x22
    blraaz x16

    ldp x23, x24, [sp, #0x30]
    ldp x21, x22, [sp, #0x20]
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x50
    retab

    .align 3
Lagx:   .asciz "AGXG19PDevice"
Lsel:   .asciz "initWithAcceleratorPort:options:"
Ltypes: .asciz "@@:I@"
Liogpu: .asciz "IOGPUMetalDevice"
