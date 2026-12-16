// blob_devinit.s - overlay for -[IOGPUMetalDevice initWithAcceleratorPort:options:]
// unslid 0x1940b8c58, sc05 file offset 0x3cb8c58. Replaces the init that fails on non-AGX hw.
// PROBE v1: announce (IOServiceOpen(port, mach_task_self_, 0xB0C8)) + RETURN SELF (skip Apple's
// AGX-hardware init). Tests: (a) our overlay at the init fires (type 46280 in log), (b) a non-nil
// device kills WSSystemCanCompositeWithMetal's 30s "No suitable Metal devices" abort.
// (self=x0, _cmd=x1, port=x2 io_service, options=x3) -> id (return self)
// slide-aware const-offset from base 0x1940b8c58: IOServiceOpen K=0xf1fb0e4 (sub),
//   mach_task_self_ D=0x59849cc8 (add). raw addr -> blr. Overlay-safe (no writable globals).
    .text
    .align 2
    .globl _devinit
_devinit:
    pacibsp
    stp x29, x30, [sp, #-0x30]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    // [sp,#0x20] = conn (io_connect_t out)
    mov x19, x0                 // preserve self
    adr x20, _devinit           // runtime base

    // IOServiceOpen(port, mach_task_self_, 0xB0C8, &conn)
    mov x0, x2                  // port (io_service_t)
    movz x9, #0x9cc8
    movk x9, #0x5984, lsl #16
    add x16, x20, x9
    ldr w1, [x16]              // mach_task_self_
    movz x2, #0xb0c8           // sentinel type 46280
    add x3, sp, #0x20          // &conn
    movz x9, #0xb0e4
    movk x9, #0x0f1f, lsl #16
    sub x16, x20, x9           // IOServiceOpen
    blr x16

    mov x0, x19                // return self (non-nil device)
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x30
    retab
