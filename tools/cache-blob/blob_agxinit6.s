// blob_agxinit6.s - overlay -[AGXG19PDevice initWithAcceleratorPort:] (.48 0x426cf00, unslid 0x25466cf00)
// DIAGNOSTIC: as agxinit5 (calloc _impl + IOGPUDeviceCreateWithOptions(port,0) -> _deviceRef), PLUS
// announce whether the creator returned null: IOServiceOpen(port, task, 0xB0D0 if null else 0xB0D1).
// (self=x0,_cmd=x1,port=x2). base 0x25466cf00: calloc K=0xd27d45d4, IOGPUDeviceCreateWithOptions
//   K=0xc05a1b48, IOServiceOpen K=0xcf7af38c, mach_task_self_ K=0x66d6a5e0 (all sub from base).
    .text
    .align 2
    .globl _agxinit6
_agxinit6:
    pacibsp
    stp x29, x30, [sp, #-0x40]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    stp x21, x22, [sp, #0x20]
    // [sp,#0x30] = conn
    mov x19, x0                 // self
    mov x20, x2                 // port
    adr x21, _agxinit6          // base
    // calloc _impl
    mov x0, #1
    movz x1, #0
    movk x1, #0x10, lsl #16
    movz x9, #0x45d4
    movk x9, #0xd27d, lsl #16
    sub x16, x21, x9
    blr x16
    str x0, [x19, #0x428]
    // dev = IOGPUDeviceCreateWithOptions(port, 0)
    mov x0, x20
    mov x1, #0
    movz x9, #0x1b48
    movk x9, #0xc05a, lsl #16
    sub x16, x21, x9
    blr x16
    mov x22, x0                 // save dev
    str x0, [x19, #0x2c8]       // _deviceRef = dev (null or not)
    // announce: type = 0xB0D1 if dev!=0 else 0xB0D0
    mov x0, x20                 // port
    movz x9, #0xa5e0
    movk x9, #0x66d6, lsl #16
    sub x16, x21, x9
    ldr w1, [x16]              // mach_task_self_
    movz x2, #0xb0d0
    cbz x22, 1f
    movz x2, #0xb0d1
1:
    add x3, sp, #0x30
    movz x9, #0xf38c
    movk x9, #0xcf7a, lsl #16
    sub x16, x21, x9
    blr x16                     // IOServiceOpen(port, task, type, &conn)
    mov x0, x19                 // return self
    ldp x21, x22, [sp, #0x20]
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x40
    retab
