/**
  Copyright (c) 2012-2013, ARM Limited. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>

#include "Sec.h"

VOID
SecCommonExceptionEntry (
  IN UINT32 Type,
  IN UINTN  LR)
{
  CHAR8 Buffer[100];
  UINTN CharCount;

  // Set Exception Message
  switch (Type) {
    case EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS:
      //
      // The address alone says where execution stopped, not why. The syndrome
      // register says what kind of fault it was and the fault address says
      // which access caused it, and between them they distinguish a trapped
      // instruction from a bad memory access, which look identical here.
      //
      {
        UINT64  Esr;
        UINT64  Far;

        UINT64  Elr;
        UINT64  Spsr;

        __asm__ volatile ("mrs %0, esr_el1"  : "=r" (Esr));
        __asm__ volatile ("mrs %0, far_el1"  : "=r" (Far));
        __asm__ volatile ("mrs %0, elr_el1"  : "=r" (Elr));
        __asm__ volatile ("mrs %0, spsr_el1" : "=r" (Spsr));

        //
        // What is actually at the faulting address. An undefined instruction
        // can mean the processor does not implement it, or that execution
        // reached memory holding no code at all, and the two look identical
        // until the bytes are read. Zeroes mean the jump was the mistake,
        // not the instruction.
        //
        {
          UINT32  *At = (UINT32 *)(UINTN)Elr;
          CHAR8    Words[96];

          AsciiSPrint (
            Words,
            sizeof (Words),
            "code at fault: %08x %08x %08x %08x\n",
            At[0], At[1], At[2], At[3]
            );
          PacTrace (Words);
        }

        CharCount = AsciiSPrint (
                      Buffer,
                      sizeof (Buffer),
                      "Synchronous Exception LR 0x%llx ELR 0x%llx SPSR 0x%llx ESR 0x%llx EC 0x%x FAR 0x%llx\n",
                      LR,
                      Elr,
                      Spsr,
                      Esr,
                      (UINT32)((Esr >> 26) & 0x3F),
                      Far
                      );
      }

      break;

    case EXCEPT_AARCH64_IRQ:
      CharCount = AsciiSPrint (Buffer, sizeof (Buffer), "IRQ Exception at 0x%llx\n", LR);
      break;

    case EXCEPT_AARCH64_FIQ:
      CharCount = AsciiSPrint (Buffer, sizeof (Buffer), "FIQ Exception at 0x%llx\n", LR);
      break;

    case EXCEPT_AARCH64_SERROR:
      CharCount = AsciiSPrint (Buffer, sizeof (Buffer), "SError/Abort Exception at 0x%llx\n", LR);
      break;

    default:
      CharCount = AsciiSPrint (Buffer, sizeof (Buffer), "Unknown Exception at 0x%llx\n", LR);
      break;
  }

  // Show Exception Message
  SerialPortWrite ((UINT8 *)Buffer, CharCount);

  // This device has no usable serial port, so the SerialPortWrite above goes
  // nowhere and the original CpuDeadLoop() here turned every fault into a
  // permanent hang that needed the battery pulled. Record the fault in the
  // boot trace instead, then reset so the next attempt can run unattended.
  PacTrace ("sec: EXCEPTION ---");
  PacTrace (Buffer);
  PacReset ();
}
