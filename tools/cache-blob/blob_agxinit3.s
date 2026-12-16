// blob_agxinit3.s - overlay -[AGXG19PDevice initWithAcceleratorPort:] (.48 0x426cf00, unslid 0x25466cf00)
// STEP 2: return self AND give it a zeroed _impl backing struct so _MTLDevice initLimits capability
// reads (e.g. indirectArgumentBufferCapabilities -> _impl+0x4364) don't null-deref.
//   calloc(1, 0x100000) -> self->_impl (self+0x428) = buf -> return self.
// (self=x0,_cmd=x1,port=x2) -> self.  slide-aware sub from base 0x25466cf00:
//   calloc K=0xa2cd65d4.  _impl ivar offset = 0x428 (OBJC_IVAR_$_AGXG19FamilyDevice._impl).
    .text
    .align 2
    .globl _agxinit3
_agxinit3:
    pacibsp
    stp x29, x30, [sp, #-0x20]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    mov x19, x0                 // self
    adr x20, _agxinit3          // runtime base
    // calloc(1, 0x100000)
    mov x0, #1
    movz x1, #0
    movk x1, #0x10, lsl #16     // 0x100000 (1 MiB)
    movz x9, #0x45d4
    movk x9, #0xd27d, lsl #16   // K_calloc = 0xd27d45d4
    sub x16, x20, x9            // calloc
    blr x16
    // self->_impl = buf   (self + 0x428)
    str x0, [x19, #0x428]
    mov x0, x19                 // return self
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x20
    retab
