// blob_agxinit4.s - overlay -[AGXG19PDevice initWithAcceleratorPort:] (.48 0x426cf00, unslid 0x25466cf00)
// STEP 3: register + survive initLimits + survive compositor command-queue creation.
//   calloc(1,0x100000) -> self->_impl (self+0x428)   [so initLimits capability reads don't null-deref]
//   self->_deviceRef (self+0x2c8) = self              [so [device deviceRef] returns a retainable obj;
//                                                       CFRetain in IOGPUCommandQueueCreate survives]
//   return self.
// (self=x0,_cmd=x1,port=x2) -> self.  calloc K=0xd27d45d4 (base 0x25466cf00). ivars: _impl 0x428, _deviceRef 0x2c8.
    .text
    .align 2
    .globl _agxinit4
_agxinit4:
    pacibsp
    stp x29, x30, [sp, #-0x20]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    mov x19, x0                 // self
    adr x20, _agxinit4          // runtime base
    mov x0, #1
    movz x1, #0
    movk x1, #0x10, lsl #16     // 0x100000
    movz x9, #0x45d4
    movk x9, #0xd27d, lsl #16   // K_calloc
    sub x16, x20, x9
    blr x16                     // calloc -> x0
    str x0, [x19, #0x428]       // self->_impl = buf
    str x19, [x19, #0x2c8]      // self->_deviceRef = self
    mov x0, x19                 // return self
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x20
    retab
