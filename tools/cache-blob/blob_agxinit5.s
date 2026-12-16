// blob_agxinit5.s - overlay -[AGXG19PDevice initWithAcceleratorPort:] (.48 0x426cf00, unslid 0x25466cf00)
// REAL deviceRef: IOGPUDeviceCreateWithOptions(port,0) over our kernel IOGPU (no purge).
//   calloc(1,0x100000)->self->_impl(0x428); dev=IOGPUDeviceCreateWithOptions(port,0)->self->_deviceRef(0x2c8); return self.
// base 0x25466cf00: calloc K=0xd27d45d4, IOGPUDeviceCreateWithOptions K=0xc05a1b48.
    .text
    .align 2
    .globl _agxinit5
_agxinit5:
    pacibsp
    stp x29, x30, [sp, #-0x30]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    stp x21, x22, [sp, #0x20]
    mov x19, x0                 // self
    mov x20, x2                 // port
    adr x21, _agxinit5          // base
    mov x0, #1
    movz x1, #0
    movk x1, #0x10, lsl #16
    movz x9, #0x45d4
    movk x9, #0xd27d, lsl #16
    sub x16, x21, x9
    blr x16
    str x0, [x19, #0x428]
    mov x0, x20
    mov x1, #0
    movz x9, #0x1b48
    movk x9, #0xc05a, lsl #16
    sub x16, x21, x9
    blr x16
    str x0, [x19, #0x2c8]
    mov x0, x19
    ldp x21, x22, [sp, #0x20]
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x30
    retab
