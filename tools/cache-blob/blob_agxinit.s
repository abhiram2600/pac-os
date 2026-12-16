// blob_agxinit.s - overlay for -[AGXG19PDevice initWithAcceleratorPort:] (1-arg)
// unslid 0x25466cf00, .48 file offset 0x426cf00. The 1-arg init normally calls
// AGXG19FamilyDevice initWithAcceleratorPort:simultaneousInstances: -> AGX::Heap/IOGPUResourceCreate
// -> SIGSEGV (Apple AGX GPU-memory, impossible on Mali). We REPLACE it: announce, do the SAFE base
// init (call IOGPUMetalDevice initWithAcceleratorPort:options: IMP directly), return -- SKIP the AGX
// family setup. Keeps a base-initialized device in MTLCopyAllDevices without the heap crash.
// (self=x0,_cmd=x1,port=x2) -> id.  slide-aware sub from base 0x25466cf00:
//   mach_task_self_ K=0x66d6a5e0, IOServiceOpen K=0xcf7af38c, :options: IMP K=0xc05b42a8.
    .text
    .align 2
    .globl _agxinit
_agxinit:
    pacibsp
    stp x29, x30, [sp, #-0x40]!
    mov x29, sp
    stp x19, x20, [sp, #0x10]
    stp x21, x22, [sp, #0x20]
    // [sp,#0x30] = conn
    mov x19, x0                 // self
    mov x20, x1                 // _cmd
    mov x21, x2                 // port
    adr x22, _agxinit           // runtime base

    // announce IOServiceOpen(port, mach_task_self_, 0xB0C9, &conn)
    mov x0, x21
    movz x9, #0xa5e0
    movk x9, #0x66d6, lsl #16
    sub x16, x22, x9
    ldr w1, [x16]               // mach_task_self_
    movz x2, #0xb0c9            // sentinel type 45257
    add x3, sp, #0x30
    movz x9, #0xf38c
    movk x9, #0xcf7a, lsl #16
    sub x16, x22, x9            // IOServiceOpen
    blr x16

    // safe base init: [IOGPUMetalDevice initWithAcceleratorPort:options:](self,_cmd,port,nil)
    mov x0, x19
    mov x1, x20
    mov x2, x21
    mov x3, #0
    movz x9, #0x42a8
    movk x9, #0xc05b, lsl #16
    sub x16, x22, x9            // :options: IMP (0x1940b8c58)
    blr x16                     // x0 = base-initialized device

    ldp x21, x22, [sp, #0x20]
    ldp x19, x20, [sp, #0x10]
    ldp x29, x30, [sp], #0x40
    retab
