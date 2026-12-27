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
#define MBRT_EMU68      0x76   /* Emu68: becomes a unit of the entry's size */
#define MBRT_GPT        0xEE   /* protective entry of a GPT disk */

struct MBRPart {
    BOOL  present;       /* slot in use (type != MBRT_EMPTY) */
    UBYTE type;          /* partition type byte */
    BOOL  active;        /* boot flag (0x80) set */
    ULONG lba_start;     /* LBA start sector */
    ULONG lba_size;      /* size in sectors */
    char  name[8];       /* "MBR1".."MBR4" */
    BOOL  past_end;      /* entry runs past the end of the device (read) */
    BOOL  mirror;        /* in memory only: the entry is the MBR side of an
                            Amiga partition that is listed in both tables
                            (PartInfo.mbr_mirror).  It follows that
                            partition - it is not a PC partition in the way
                            of anything, and RDB_Write keeps it in step. */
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
   (boot code area).  FALSE, nothing written, when block 0 cannot be read
   first or holds an RDSK. */
BOOL MBR_Write     (struct BlockDev *bd, struct MBRInfo *mbr);

/* Write a blank (all-zero entries, 0x55AA signature) MBR to block 0. */
BOOL MBR_WriteEmpty(struct BlockDev *bd);

/* Fill buf (>= 12 bytes) with a human-readable type name, e.g. "FAT32"
   or "0x83" if the type is not in the known table. */
void MBR_TypeName  (UBYTE type, char *buf);

/* Parse a partition type name string (case-insensitive: FAT32, FAT32LBA,
   FAT16, LINUX, LINUXSWAP, EMU68 or 0x76).  Returns MBRT_EMPTY (0x00) if not recognised. */
UBYTE MBR_ParseType(const char *name);

/* TRUE if cylinders lo..hi for an MBR partition would collide with the RDB
 * reserved area (cyl 0 .. lo_cyl-1), any RDB partition, or another MBR slot
 * (own_slot is skipped; pass 0xFF when adding).  The single rule set behind
 * the GUI dialog, CLI ADDMBR and script ADDMBR. */
struct RDBInfo;
BOOL  MBR_RangeConflicts(ULONG lo, ULONG hi, const struct RDBInfo *rdb,
                         const struct MBRInfo *mbr, UBYTE own_slot);

/* TRUE if the table has a GPT protective entry (type 0xEE): the real
 * partition table is the GPT in blocks 1-33, which AmiPart does not read. */
BOOL  MBR_HasGPT(const struct MBRInfo *mbr);

/* May the PC partition table of a disk WITHOUT a valid RDB be edited?
 * NULL = yes, else the reason why not (localized, no newline at the end):
 * a GPT disk, or an RDB that is there but could not be read - its
 * partitions are unknown, so a new entry could land on them. */
const char *MBR_NoRDBRefusal(struct BlockDev *bd, const struct MBRInfo *mbr);

/* A new RDB is about to replace what is on block 0.  TRUE, with a warning in
 * buf (localized, ends with a newline), when that is a PC partition table
 * with entries, a GPT or a FAT boot sector - read from the disk. */
BOOL  MBR_LossWarning(struct BlockDev *bd, char *buf, ULONG buflen);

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
 * per MBR slot (bit 0 = MBR1) for every such entry that is not a mirror (see
 * below), and for every entry that lies on the RDB's own blocks
 * (MBR_PartOnRDBBlocks); 0 = nothing wrong.
 * MBR_RemoveEntries clears the slots in mask and writes block 0 back (boot
 * code kept); when no entry is left the 0x55AA signature goes too, so the
 * disk is no longer taken for a PC disk.  mbr is updated to match.
 *
 * Not stale: one partition listed in BOTH tables on purpose (a FAT
 * partition the PC finds through the MBR and the Amiga mounts through the
 * RDB).  MBR_PartMirrorsRDB returns the index of the RDB partition that has
 * exactly the entry's blocks, or -1; an exact fit of a FAT/NTFS type on an
 * Amiga-only filesystem (DOS, PFS, SFS...) does not count.  MBR_PartIsStale
 * is the test behind MBR_OverlapMask: on the RDB's blocks, or sharing blocks
 * with an Amiga partition without being its mirror. */
WORD  MBR_PartOverlapsRDB(const struct MBRPart *mp, const struct RDBInfo *rdb);
WORD  MBR_PartMirrorsRDB(const struct MBRPart *mp, const struct RDBInfo *rdb);
BOOL  MBR_PartIsStale(const struct MBRPart *mp, const struct RDBInfo *rdb);
UBYTE MBR_OverlapMask(const struct MBRInfo *mbr, const struct RDBInfo *rdb);
BOOL  MBR_RemoveEntries(struct BlockDev *bd, struct MBRInfo *mbr, UBYTE mask);

/* One partition in both tables, kept in step.
 *
 * MBR_LinkMirrors: after block 0 and the RDB were read - every entry that
 * MBR_PartMirrorsRDB accepts is tied to its partition (PartInfo.mbr_mirror /
 * mbr_type, RDBInfo.mbr_mirror_slots) and flagged MBRPart.mirror.  mbr may
 * be const-less scratch; RDB_Read calls this itself.
 * MBR_MarkMirrors: flag the entries of a table read separately (the GUI's
 * and the script engine's copy) from the links the RDB already has.
 * MBR_UnlinkSlot: the entry in slot (0-3) is being deleted or changed by
 * hand - its partition is no longer shared.
 * MBR_DefaultType: MBR type byte for a partition that is to be listed and
 * has none yet (FAT DosTypes: FAT16 up to 2 GB, FAT32 LBA above; anything
 * else: Linux).
 * MBR_MirrorTypeOK: FALSE for a FAT/NTFS type on an Amiga-only filesystem.
 *
 * MBR_PlanMirrors: what block 0's table has to look like for the RDB as it
 * is in memory.  base is the table now (valid); out receives it with every
 * mirror entry moved / resized / added / removed; assign[MAX_PARTITIONS]
 * receives each partition's slot (0 = none, 1-4).  Returns MBRM_OK, or the
 * reason nothing may be written, with *bad_part (and *bad_slot, 0-3, for
 * MBRM_CONFLICT) set. */
#define MBRM_OK        0
#define MBRM_NO_MBR    1   /* no PC partition table to list it in        */
#define MBRM_NO_SLOT   2   /* all four entries are in use                */
#define MBRM_TOO_BIG   3   /* reaches past block 2^32 - 1                */
#define MBRM_CONFLICT  4   /* a PC partition uses some of its blocks     */
#define MBRM_TYPE      5   /* FAT/NTFS type on an Amiga-only filesystem  */
void  MBR_LinkMirrors(struct MBRInfo *mbr, struct RDBInfo *rdb);
void  MBR_MarkMirrors(struct MBRInfo *mbr, const struct RDBInfo *rdb);
void  MBR_UnlinkSlot(struct MBRInfo *mbr, struct RDBInfo *rdb, UBYTE slot);
UBYTE MBR_DefaultType(const struct RDBInfo *rdb, const struct PartInfo *pi);
BOOL  MBR_MirrorTypeOK(UBYTE type, ULONG dos_type);
BOOL  MBR_HasMirrorWork(const struct RDBInfo *rdb);
int   MBR_PlanMirrors(const struct MBRInfo *base, const struct RDBInfo *rdb,
                      struct MBRInfo *out, UBYTE *assign,
                      UWORD *bad_part, UBYTE *bad_slot);

/* PC partitions and Amiga partitions never share blocks (a mirror entry,
 * above, is not a PC partition in this sense and is skipped throughout).  All ranges are
 * 512-byte device blocks [start, end); PC partitions are usually NOT on
 * cylinder boundaries (LBA 63, 2048...), so these compare blocks.
 *
 * MBR_FindOverlap: slot (0-3) of the present entry with the lowest start
 * that shares a block with [start, end), or -1 (also when mbr is NULL / not
 * valid).  Entries that share a block with [old_start, old_end) are left
 * out: pass the CURRENT extent of a partition that is being resized or
 * moved, so an entry already lying on it (a stale entry, reported by
 * MBR_OverlapMask) does not block every edit; pass 0, 0 for a new range. */
WORD  MBR_FindOverlap(const struct MBRInfo *mbr, UQUAD start, UQUAD end,
                      UQUAD old_start, UQUAD old_end);
/* Cylinders (of cyl_blocks 512-byte blocks each) an entry touches: first,
 * last, and the first whole cylinder after it.  Any pointer may be NULL. */
void  MBR_PartCyls(const struct MBRPart *mp, UQUAD cyl_blocks,
                   ULONG *lo, ULONG *hi, ULONG *after);
/* Tighten the room around partition pi (in pi's OWN cylinders) for the PC
 * partitions: *left_end = lowest cylinder it may start at, *right_start =
 * first cylinder it may not use any more.  Only ever narrows the values
 * passed in; entries on pi's current blocks are left out (see above). */
void  MBR_PartBounds(const struct MBRInfo *mbr, const struct RDBInfo *rdb,
                     const struct PartInfo *pi, ULONG *left_end,
                     ULONG *right_start);
/* Placing a NEW Amiga partition, counted in the RDB's own cylinders (the
 * rule set behind ADDPART on the command line and in scripts):
 * MBR_FreeCylFrom - cyl itself, or the first cylinder after the PC
 *   partition(s) it lies on (LOW=START);
 * MBR_CylAfterAll - cyl, or the first cylinder after the last PC partition
 *   if that is higher (LOW=NEXT);
 * MBR_CylRangeHit - slot of the lowest PC partition that shares a block with
 *   cylinders lo..hi, or -1; *mlo / *mhi = the cylinders it touches. */
ULONG MBR_FreeCylFrom(const struct MBRInfo *mbr, const struct RDBInfo *rdb,
                      ULONG cyl);
ULONG MBR_CylAfterAll(const struct MBRInfo *mbr, const struct RDBInfo *rdb,
                      ULONG cyl);
WORD  MBR_CylRangeHit(const struct MBRInfo *mbr, const struct RDBInfo *rdb,
                      ULONG lo, ULONG hi, ULONG *mlo, ULONG *mhi);
/* RDB_PartMaxHighCyl(), also stopping before the next PC partition. */
ULONG MBR_PartMaxHighCyl(const struct MBRInfo *mbr, const struct RDBInfo *rdb,
                         const struct PartInfo *pi, ULONG lo);
/* TRUE when the entry covers a block the RDB itself uses (RDSK .. last
 * PART/FSHD/LSEG/BADB block): a PC that writes to it destroys the table. */
BOOL  MBR_PartOnRDBBlocks(const struct MBRPart *mp, const struct RDBInfo *rdb);

/* May the blocks of PC partition mp be zeroed?  MBR_ZR_OK, or why not: the
 * range would take block 0, runs past the device (disk_blocks, 0 = unknown),
 * holds a block of the RDB itself, or holds blocks of an Amiga partition
 * (*part = its index, when part is not NULL).  The range that may then be
 * zeroed is exactly [lba_start, lba_start + lba_size) - never whole
 * cylinders: a PC partition at LBA 63 or 2048 starts INSIDE cylinder 0. */
#define MBR_ZR_OK        0
#define MBR_ZR_BLOCK0    1
#define MBR_ZR_PAST_END  2
#define MBR_ZR_RDB       3
#define MBR_ZR_PART      4
int   MBR_ZeroRefusal(const struct MBRPart *mp, const struct RDBInfo *rdb,
                      UQUAD disk_blocks, WORD *part);

/* Number of present (non-empty) entries in the MBR. */
UBYTE MBR_Count    (const struct MBRInfo *mbr);

/* Cylinder <-> LBA conversion using disk geometry. */
ULONG MBR_CylToLBA (ULONG cyl,  ULONG heads, ULONG sectors);
ULONG MBR_LBAToCyl (ULONG lba,  ULONG heads, ULONG sectors);

#endif /* MBR_H */
