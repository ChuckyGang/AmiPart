/*
 * mbr.h - PC Master Boot Record support for AmiPart.
 *
 * Allows a disk to carry both an MBR at block 0 (for PC-compatible
 * partition tables, e.g. for PiStorm / bridgeboard shared disks) and
 * an RDB at block 1 (the Amiga driver scans blocks 0-15, so it still
 * finds the RDB).
 */

#ifndef MBR_H
#define MBR_H

#include <exec/types.h>
#include "rdb.h"

/* Maximum MBR partition slots (fixed by the PC MBR format). */
#define MBR_MAX_PARTS   4

/* Status byte values */
#define MBR_ACTIVE      0x80

/* Common MBR partition type bytes */
#define MBRT_EMPTY      0x00
#define MBRT_FAT16      0x06
#define MBRT_FAT32      0x0B
#define MBRT_FAT32LBA   0x0C
#define MBRT_LINSWAP    0x82
#define MBRT_LINUX      0x83

struct MBRPart {
    BOOL  present;       /* slot in use (type != MBRT_EMPTY) */
    UBYTE type;          /* partition type byte */
    BOOL  active;        /* boot flag (0x80) set */
    ULONG lba_start;     /* LBA start sector */
    ULONG lba_size;      /* size in sectors */
    char  name[8];       /* "MBR1".."MBR4" */
    BOOL  past_end;      /* entry runs past the end of the device (read) */
};

struct MBRInfo {
    BOOL           valid;        /* block 0 holds a SANE partition table   */
    BOOL           superfloppy;  /* block 0 is a FAT boot sector (BPB) -
                                    a partition-table-less "superfloppy"
                                    FAT disk, common on CF cards.  valid
                                    is FALSE in that case.                */
    struct MBRPart parts[MBR_MAX_PARTS];
};

/* Read + classify block 0.  Returns FALSE only on read failure.
   valid=TRUE only when the 0x55AA signature is present AND the four
   entries are sane (boot flag 0x00/0x80, in-disk LBA ranges, no
   overlaps) - a FAT boot sector also ends in 0x55AA, and its boot code
   would otherwise parse as garbage partitions.  Such a sector with a
   plausible BPB sets superfloppy instead. */
BOOL MBR_Read      (struct BlockDev *bd, struct MBRInfo *mbr);

/* Write the current MBRInfo back to block 0, preserving bytes 0-445
   (boot code area) if a previous block 0 can be read. */
BOOL MBR_Write     (struct BlockDev *bd, struct MBRInfo *mbr);

/* Write a blank (all-zero entries, 0x55AA signature) MBR to block 0. */
BOOL MBR_WriteEmpty(struct BlockDev *bd);

/* Fill buf (>= 12 bytes) with a human-readable type name, e.g. "FAT32"
   or "0x83" if the type is not in the known table. */
void MBR_TypeName  (UBYTE type, char *buf);

/* Parse a partition type name string (case-insensitive: FAT32, FAT32LBA,
   FAT16, LINUX, LINUXSWAP).  Returns MBRT_EMPTY (0x00) if not recognised. */
UBYTE MBR_ParseType(const char *name);

/* TRUE if cylinders lo..hi for an MBR partition would collide with the RDB
 * reserved area (cyl 0 .. lo_cyl-1), any RDB partition, or another MBR slot
 * (own_slot is skipped; pass 0xFF when adding).  The single rule set behind
 * the GUI dialog, CLI ADDMBR and script ADDMBR. */
struct RDBInfo;
BOOL  MBR_RangeConflicts(ULONG lo, ULONG hi, const struct RDBInfo *rdb,
                         const struct MBRInfo *mbr, UBYTE own_slot);

/* TRUE if an MBR partition ending at cylinder hi (heads x sectors geometry)
 * would run past the end of the device - disk_blocks 512-byte blocks, 0 =
 * unknown - or past the 32-bit LBA an MBR entry can hold.  Emu68's SD/eMMC
 * drivers turn a type 0x76 entry into a unit of exactly the entry's size,
 * unchecked, so an oversized entry makes a unit larger than the card. */
BOOL  MBR_RangePastEnd(ULONG hi, ULONG heads, ULONG sectors, UQUAD disk_blocks);
/* Last whole cylinder of a device of disk_blocks blocks (0 if none fits). */
ULONG MBR_LastCyl(ULONG heads, ULONG sectors, UQUAD disk_blocks);

/* Stale MBR entries.  A disk that was a PC disk and then got an RDB put
 * beside the old partition table (block 0 left alone, RDSK at block 1+)
 * still lists the PC partition, on the very blocks an Amiga partition now
 * uses: a PC mounts the old FAT and writes into the Amiga partition.
 * MBR_PartOverlapsRDB returns the index of the first RDB partition whose
 * device blocks the entry shares, or -1.  MBR_OverlapMask returns one bit
 * per MBR slot (bit 0 = MBR1) for every such entry; 0 = nothing wrong.
 * MBR_RemoveEntries clears the slots in mask and writes block 0 back (boot
 * code kept); when no entry is left the 0x55AA signature goes too, so the
 * disk is no longer taken for a PC disk.  mbr is updated to match. */
WORD  MBR_PartOverlapsRDB(const struct MBRPart *mp, const struct RDBInfo *rdb);
UBYTE MBR_OverlapMask(const struct MBRInfo *mbr, const struct RDBInfo *rdb);
BOOL  MBR_RemoveEntries(struct BlockDev *bd, struct MBRInfo *mbr, UBYTE mask);

/* Number of present (non-empty) entries in the MBR. */
UBYTE MBR_Count    (const struct MBRInfo *mbr);

/* Cylinder <-> LBA conversion using disk geometry. */
ULONG MBR_CylToLBA (ULONG cyl,  ULONG heads, ULONG sectors);
ULONG MBR_LBAToCyl (ULONG lba,  ULONG heads, ULONG sectors);

#endif /* MBR_H */
