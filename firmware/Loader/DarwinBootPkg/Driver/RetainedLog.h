// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// The kernel's console log, recovered one boot later.
//
// The kernel keeps its output in a buffer inside its own image, because
// this board has no serial port and the kernel owns the display long
// before it owns a driver for it. That buffer is readable only while the
// kernel is running, and the kernel is exactly what we cannot observe.
//
// A warm reset does not clear DRAM, so the text is still there on the next
// boot. This file's job is only to say where: it records the buffer's
// address where the first phase of the next boot will look for it.
//
// Reading it back is not done here. The window the kernel is loaded into
// is memory this firmware also hands to its own driver phase as heap, and
// that phase has written over it long before a loader runs. By the time
// this code executes the log is already gone, so the copy is made in the
// first function of the boot instead.
//
// The address is recorded rather than recomputed because the kernel is not
// loaded at a fixed place. It is written to the end of the same memory zone
// the firmware log lives in, past the bytes the log can reach, which is the
// only storage this early that survives a reset.
//
#ifndef DARWIN_RETAINED_LOG_H
#define DARWIN_RETAINED_LOG_H

// Must match the writer in the board's kernel hooks.
#define RETAINED_MAGIC    "STLLOG01"
#define RETAINED_HEADER   128U
#define RETAINED_PREFIX   8192U
#define RETAINED_TAIL     24576U
#define RETAINED_BYTES    (RETAINED_HEADER + RETAINED_PREFIX + RETAINED_TAIL)

// Must match PAC_TRACE_BASE and PAC_TRACE_MAX in the chip's SEC phase.
#define RETAINED_TRACE_BASE  0xFD5FF000ULL
#define RETAINED_TRACE_SIG   0x43474244U
#define RETAINED_TRACE_MAX   0x001F0000U

// The last 64 KiB of the zone, which the log itself never reaches.
#define RETAINED_NOTE_BASE   (RETAINED_TRACE_BASE + 0x001F1000ULL)
#define RETAINED_NOTE_SIG    0x474C5253U  // "SRLG"

#pragma pack(1)
typedef struct {
  UINT32  Signature;
  UINT32  Version;
  UINT64  Address;
  UINT32  Bytes;
  UINT32  Checksum;
} RETAINED_NOTE;
#pragma pack()

STATIC
UINT32
RetainedNoteChecksum (CONST RETAINED_NOTE *Note)
{
  //
  // Enough to tell a record this firmware wrote from whatever the memory
  // happened to contain. It is not protecting against an attacker, only
  // against believing an uninitialised page.
  //
  return (UINT32)(Note->Signature ^ Note->Version ^ (UINT32)Note->Address ^
                  (UINT32)(Note->Address >> 32) ^ Note->Bytes ^ 0xA5A5A5A5U);
}

//
// Append one line to the firmware log, in the layout the pstore RAM backend
// expects. This is the same writer the chip's first boot phase uses; it is
// repeated here because that phase has already finished by the time a
// loader runs.
//
STATIC
VOID
RetainedTraceLine (
  IN CONST CHAR8  *Text
  )
{
  volatile UINT32  *Header = (volatile UINT32 *)(UINTN)RETAINED_TRACE_BASE;
  volatile UINT8   *Data   = (volatile UINT8 *)(UINTN)(RETAINED_TRACE_BASE + 12);
  UINT32            Offset;
  UINTN             Index;

  if (Header[0] != RETAINED_TRACE_SIG) {
    return;
  }

  Offset = Header[2];
  if (Offset > RETAINED_TRACE_MAX) {
    return;
  }

  for (Index = 0; Text[Index] != '\0'; Index++) {
    if (Offset >= RETAINED_TRACE_MAX - 1) {
      break;
    }
    Data[Offset++] = (UINT8)Text[Index];
  }
  Data[Offset++] = '\n';

  Header[1] = 0;
  Header[2] = Offset;
  WriteBackDataCacheRange ((VOID *)(UINTN)RETAINED_TRACE_BASE, 12 + Offset);
}

//
// Record where this boot's kernel keeps its log, for the boot after it.
//
// The buffer is found by looking for it rather than by name. The kernel
// that this firmware loads has no symbol table left in it: the step that
// links Apple's own drivers into the image drops one. So the writer puts a
// recognisable eight-byte mark at the start of the buffer, with its own
// sizes behind it, and this walks the loaded image looking for that. The
// buffer is aligned to a 16 KiB page, so only one address in every four
// thousand has to be read, and the four sizes behind the mark make a false
// match something that would have to be constructed on purpose.
//
STATIC
VOID
RetainedLogArm (
  IN UINT64  Address,
  IN UINT64  Span
  )
{
  volatile VOID  *Stored = (volatile VOID *)(UINTN)RETAINED_NOTE_BASE;
  RETAINED_NOTE   Note;
  UINT64          Cursor;
  UINT64          Found;
  CHAR8           Line[160];

  Found = 0;
  for (Cursor = ALIGN_VALUE (Address, SIZE_16KB); Cursor + RETAINED_BYTES <= Address + Span; Cursor += SIZE_16KB) {
    CONST UINT8  *Candidate = (CONST UINT8 *)(UINTN)Cursor;

    if ((CompareMem (Candidate, RETAINED_MAGIC, 8) != 0) ||
        (U32 (Candidate + 8) != 1) ||
        (U32 (Candidate + 12) != RETAINED_HEADER) ||
        (U32 (Candidate + 16) != RETAINED_PREFIX) ||
        (U32 (Candidate + 20) != RETAINED_TAIL)) {
      continue;
    }
    if (Found != 0) {
      RetainedTraceLine ("KERNELLOG: more than one log buffer in the image, not watching any");
      return;
    }
    Found = Cursor;
  }

  if (Found == 0) {
    RetainedTraceLine ("KERNELLOG: this kernel has no log buffer to watch");
    return;
  }

  ZeroMem (&Note, sizeof (Note));
  Note.Signature = RETAINED_NOTE_SIG;
  Note.Version   = 1;
  Note.Address   = Found;
  Note.Bytes     = RETAINED_BYTES;
  Note.Checksum  = RetainedNoteChecksum (&Note);

  CopyMem ((VOID *)Stored, &Note, sizeof (Note));
  WriteBackDataCacheRange ((VOID *)(UINTN)RETAINED_NOTE_BASE, sizeof (Note));

  AsciiSPrint (
    Line, sizeof (Line),
    "KERNELLOG: watching 0x%lx for the next boot to read", Note.Address
    );
  RetainedTraceLine (Line);
}

//
// The state of the disk controller the kernel is about to inherit.
//
// The kernel is waiting for a volume to appear and this board has no disk
// driver of its own yet. Writing one is the next large piece of work, and
// how large depends on something this firmware can simply be asked: whether
// the controller is still running when the kernel takes over.
//
// This firmware brings the controller up itself, and reads the kernel off it
// a moment before the handoff. If it is left enabled and linked, a driver in
// the kernel can adopt it and never has to touch the clocks, the power
// domains or the physical layer, which is the part of a storage driver that
// is specific to this chip and the part there is no reference for. If it is
// not, all of that has to be written as well.
//
// These are the standard controller registers, at the address this chip's
// own support library documents. Nothing is written: the firmware still
// needs the controller for a few instructions yet.
//
#define UFS_HCI_BASE  0x13200000ULL

STATIC
VOID
ReportStorageControllerState (
  VOID
  )
{
  volatile UINT32  *Hci = (volatile UINT32 *)(UINTN)UFS_HCI_BASE;
  UINT32            Capabilities;
  UINT32            Version;
  UINT32            Status;
  UINT32            Enable;
  UINT32            Doorbell;
  UINT32            RunStop;
  UINT32            ListLow;
  UINT32            ListHigh;
  CHAR8             Line[220];

  Capabilities = Hci[0x00 / 4];
  Version      = Hci[0x08 / 4];
  Status       = Hci[0x30 / 4];
  Enable       = Hci[0x34 / 4];
  ListLow      = Hci[0x50 / 4];
  ListHigh     = Hci[0x54 / 4];
  Doorbell     = Hci[0x58 / 4];
  RunStop      = Hci[0x60 / 4];

  AsciiSPrint (
    Line, sizeof (Line),
    "UFS: version %x.%x, %u command slots, enable %u, device %a, list ready %a, commands %a",
    (Version >> 8) & 0xFF, (Version >> 4) & 0xF,
    (Capabilities & 0x1F) + 1,
    Enable & 1,
    (Status & 1) ? "present" : "absent",
    (Status & 2) ? "yes" : "no",
    (RunStop & 1) ? "running" : "stopped"
    );
  RetainedTraceLine (Line);

  AsciiSPrint (
    Line, sizeof (Line),
    "UFS: CAP %08x HCS %08x HCE %08x UTRLBA %08x%08x UTRLDBR %08x UTRLRSR %08x",
    Capabilities, Status, Enable, ListHigh, ListLow, Doorbell, RunStop
    );
  RetainedTraceLine (Line);
}

//
// What the log buffer and a spare page of memory hold at the last possible
// moment before the kernel is entered.
//
// The buffer was found in this memory a moment ago, so if the mark is gone
// by the time the kernel is given control then something between the two
// has written over it, and that something is this firmware. If the mark is
// still there, whatever loses it comes later: the kernel, or the reset that
// ends the boot. The two cases need different fixes, and this is the line
// that tells them apart.
//
STATIC
VOID
RetainedLogCheckBeforeHandoff (
  VOID
  )
{
  volatile RETAINED_NOTE  *Stored = (volatile RETAINED_NOTE *)(UINTN)RETAINED_NOTE_BASE;
  CONST UINT8             *Record;
  volatile UINT32         *Probe = (volatile UINT32 *)(UINTN)0x8F0000000ULL;
  CHAR8                    Line[200];

  if (Stored->Signature != RETAINED_NOTE_SIG) {
    RetainedTraceLine ("KERNELLOG: nothing armed at the handoff");
    return;
  }

  Record = (CONST UINT8 *)(UINTN)Stored->Address;
  AsciiSPrint (
    Line, sizeof (Line),
    "KERNELLOG: at the handoff 0x%lx holds %02x%02x%02x%02x%02x%02x%02x%02x (%a), spare page holds %08x",
    Stored->Address,
    Record[0], Record[1], Record[2], Record[3],
    Record[4], Record[5], Record[6], Record[7],
    (CompareMem (Record, RETAINED_MAGIC, 8) == 0) ? "the mark is there" : "the mark is gone",
    Probe[0]
    );
  RetainedTraceLine (Line);
  ReportStorageControllerState ();
}

#endif
