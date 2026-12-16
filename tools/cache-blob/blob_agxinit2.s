// blob_agxinit2.s - overlay -[AGXG19PDevice initWithAcceleratorPort:] (.48 0x426cf00, unslid 0x25466cf00)
// PROBE: announce (type 0xB0CA=45258) + RETURN SELF directly -- skip base :options: AND the AGX
// family init/heap entirely. Tests whether a guaranteed-non-nil minimal device REGISTERS in
// MTLCopyAllDevices (kills the "No suitable Metal devices" abort) or whether registration needs the
// resource setup. (self=x0,_cmd=x1,port=x2) -> return self.
// slide-aware sub from base 0x25466cf00: mach_task_self_ K=0x66d6a5e0, IOServiceOpen K=0xcf7af38c.
    .text
    .align 2
    .globl _agxinit2
_agxinit2:
    pacibsp
    stp x29, x30, [sp, #-0x30]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    // [sp,#0x20] = conn
    mov x19, x0                 // self
    adr x20, _agxinit2          // base
    mov x0, x2                  // port (io_service_t) for announce
    movz x9, #0xa5e0
    movk x9, #0x66d6, lsl #16
    sub x16, x20, x9
    ldr w1, [x16]              // mach_task_self_
    movz x2, #0xb0ca           // sentinel 45258
    add x3, sp, #0x20
    movz x9, #0xf38c
    movk x9, #0xcf7a, lsl #16
    sub x16, x20, x9           // IOServiceOpen
    blr x16
    mov x0, x19                // return self
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x30
    retab
