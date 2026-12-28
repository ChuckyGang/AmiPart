/*
 * rdb.h - Block device handle and RDB structures for AmiPart.
 */

#ifndef RDB_H
#define RDB_H

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/io.h>
#include <exec/ports.h>
#include <devices/trackdisk.h>
#include <devices/hardblocks.h>
#include <dos/dos.h>
#include <dos/filehandler.h>

#ifndef UQUAD
typedef unsigned long long UQUAD;
#endif

#define RDB_SCAN_LIMIT   16
#define RDB_END_MARK     0xFFFFFFFFUL

#ifndef IDNAME_RIGIDDISK
#define IDNAME_RIGIDDISK 0x5244534BUL   /* "RDSK" */
#endif
#ifndef IDNAME_PARTITION
#define IDNAME_PARTITION 0x50415254UL   /* "PART" */
#endif
#ifndef IDNAME_FSHEADER
#define IDNAME_FSHEADER  0x46534844UL   /* "FSHD" */
#endif
#ifndef IDNAME_LOADSEG
#define IDNAME_LOADSEG   0x4C534547UL   /* "LSEG" */
#endif

#define MAX_PARTITIONS   64
#define MAX_FILESYSTEMS  32

/* Maximum size of a filesystem handler binary (LSEG code) that AmiPart will
   accept when adding an FS and can read back without truncation.  All add
   paths (GUI/CLI/script) enforce this, and MAX_LSEG_BLOCKS in rdb.c is sized
   to round-trip it. */
#define MAX_FS_CODE_SIZE (1024UL * 1024UL)

/* Extended RDB backup file format (used by backup/restore/verify) */
#define ERDB_MAGIC   0x45524442UL   /* 'ERDB' */
#define ERDB_VERSION 1UL
#define ERDB_HDR_SZ  32             /* 8 longwords */

/* ------------------------------------------------------------------ */
/* Open block device handle                                            */
/* ------------------------------------------------------------------ */

/* Backend kind for BlockDev - selects between exec.device I/O
 * (uaehf.device, scsi.device, ...) and dos.library file I/O for image files. */
#define BD_DEVICE   0
#define BD_FILE     1

struct MBRInfo;
struct BlockDev {
    struct MsgPort  *port;          /* NULL when backend == BD_FILE */
    struct IOExtTD   iotd;          /* unused when backend == BD_FILE */
    BOOL             open;
    ULONG            block_size;    /* bytes per block, usually 512   */
    UQUAD            total_bytes;   /* total disk capacity            */
    char             devname[64];
    ULONG            unit;
    BYTE             last_io_err;         /* io_Error from last WriteBlock call  */
    ULONG            last_verify_block;   /* block that failed to write or verify*/
    ULONG            last_verify_off;     /* byte offset of first mismatch       */
    UBYTE            last_wrote[4];       /* bytes at mismatch offset, written   */
    UBYTE            last_read[4];        /* bytes at mismatch offset, on disk   */
    UBYTE            last_verify_fail;    /* RDB_Write read-back: 0 none, 1 read failed, 2 mismatch */
    char             disk_brand[36];      /* vendor+product from SCSI INQUIRY    */
    ULONG            last_overflow_need;  /* blocks needed  (set on overflow)    */
    ULONG            last_overflow_avail; /* blocks available (set on overflow)  */
    UBYTE            last_overflow_mbr;   /* overflow into a PC partition: its
                                             MBR slot 1-4 (avail = its first
                                             block), 0 = not the reason      */
    ULONG            rdb_block_bytes_bad; /* RDB_Read found an RDSK whose
                                             rdb_BlockBytes is not 512 (it is
                                             read as 512 all the same): the
                                             value (0 on disk is stored as
                                             $FFFFFFFF); 0 = the field is 512 */
    ULONG            rdb_block_bytes_blk; /* the block that RDSK is in       */
    ULONG            last_write_badb_lost;/* RDB_Write OK, but the bad-block
                                             list at this block lay where the
                                             new table needed room and is no
                                             longer referenced; 0 = kept    */
    BOOL             last_write_refused_trunc; /* RDB_Write refused: chain truncated, not acknowledged */
    UBYTE            last_write_fail;     /* RDBW_* reason of the last RDB_Write FALSE */
    UWORD            last_write_fail_part; /* partition index for RDBW_RANGE / RDBW_OVERLAP */
    UWORD            last_write_fail_part2;/* second partition for RDBW_OVERLAP */
    UBYTE            last_mirror_fail;    /* MBRM_* for RDBW_MIRROR            */
    /* The owner's in-memory copy of block 0's partition table (GUI, script
       engine), or NULL.  When it is valid RDB_Write works from it instead of
       reading block 0 again, and leaves the table it wrote in it - so the
       owner's copy never goes stale and entries it has queued (INIT NEW MBR
       + ADDMBR) are part of the same write. */
    struct MBRInfo  *mbr_stage;
    UBYTE            rd_pref;             /* read path that worked last: 0 none, 1 HD_SCSICMD, 2 TD_READ64, 3 CMD_READ */
    UBYTE            nsd_read64;          /* driver advertises NSCMD_TD_READ64  (0xC000): use it instead of TD_READ64  */
    UBYTE            nsd_write64;         /* driver advertises NSCMD_TD_WRITE64 (0xC001): use it instead of TD_WRITE64 */
    UBYTE            wr_legacy;           /* 64-bit write failed and CMD_WRITE then worked: go straight to CMD_WRITE below 4 GB */
    UQUAD            td_total_bytes;      /* capacity from TD_GETGEOMETRY        */
    ULONG            rc_total_blocks;     /* READ CAPACITY(10) total blocks (0=unavail) */
    ULONG            rc_block_size;       /* READ CAPACITY(10) bytes per block   */
    ULONG            probed_blocks;       /* last-readable-block probe result (0=not probed) */
    ULONG            device_type;         /* peripheral device type (DG_DIRECT_ACCESS/DG_CDROM/etc),
                                              from SCSI INQUIRY byte 0 if available, else TD_GETGEOMETRY */
    BOOL             device_type_known;   /* TRUE once either query above actually succeeded */
    UBYTE            backend;             /* BD_DEVICE or BD_FILE */
    BPTR             fh;                  /* file handle, BD_FILE only (0 otherwise) */
    char             filepath[108];       /* image path,  BD_FILE only */
    UBYTE            ata_via;             /* ATA_VIA_* pass-through CDB that worked (atacmd.c), 0 = not known */
};

/* Open/close a block device for probing or RDB I/O.
 *
 * BlockDev_Open: when devname starts with "FILE:" it forwards to
 * BlockDev_OpenFile(devname+5) and ignores the unit argument; otherwise it
 * opens the named exec.device unit. */
struct BlockDev *BlockDev_Open    (const char *devname, ULONG unit);
struct BlockDev *BlockDev_OpenFile(const char *path);

/* Create a new image file of exactly size_bytes (rounded up to a 512-byte
 * boundary) using MODE_NEWFILE + SetFileSize, then open it for I/O.
 * Geometry is derived as 16 heads x 63 sectors with cylinders = size/(512*16*63).
 * Returns NULL on failure (caller can check IoErr()). */
struct BlockDev *BlockDev_CreateFile(const char *path, UQUAD size_bytes);

void             BlockDev_Close(struct BlockDev *bd);

/* Read/write a single block. */
BOOL             BlockDev_ReadBlock(struct BlockDev *bd, ULONG blocknum, void *buf);
BOOL             BlockDev_WriteBlock(struct BlockDev *bd, ULONG blocknum, const void *buf);

/* Read/write `count` consecutive blocks in ONE transfer (TD_READ64/TD_WRITE64
 * with a multi-block length, CMD_READ/CMD_WRITE on pre-TD64 drivers, a single
 * positioned read/write on image files).  Falls back to per-block calls when
 * the driver rejects the multi-block request, so it never fails where the
 * single-block functions would succeed.  buf must hold count * block_size.
 * Use these for bulk copies: one DoIO per 64 KB instead of one per 512 bytes. */
BOOL             BlockDev_ReadBlocks(struct BlockDev *bd, ULONG start, ULONG count, void *buf);
BOOL             BlockDev_WriteBlocks(struct BlockDev *bd, ULONG start, ULONG count, const void *buf);

/*
 * Query geometry for RDB initialisation.  Prefers READ CAPACITY (10)
 * total block count (stored in bd->rc_total_blocks by BlockDev_Open)
 * over TD_GETGEOMETRY's often-capped cylinder count.  Falls back to
 * TD_GETGEOMETRY if READ CAPACITY is unavailable.  Returns FALSE only
 * when both sources report no usable data.
 */
BOOL             BlockDev_GetGeometry(struct BlockDev *bd,
                                      ULONG *cyls, ULONG *heads, ULONG *sectors);

/* Returns TRUE if block 0 has a PC MBR signature (0x55AA at offset 510). */
BOOL             BlockDev_HasMBR(struct BlockDev *bd);

/* Returns FALSE only if the device positively identifies itself as a
 * non-rewritable-disk peripheral type (CD-ROM, tape, printer, WORM, etc;
 * read from the SCSI INQUIRY response if the device answered HD_SCSICMD,
 * else from TD_GETGEOMETRY's dg_DeviceType).  Every other type is accepted
 * - including DG_OPTICAL_DISK, RBC (0x0E) and DG_UNKNOWN, which real
 * disk-like devices report through some driver emulations.  A NULL bd, a
 * BD_FILE (image) backend, or a device whose driver answered neither query
 * all count as unknown and return TRUE, so devices nothing could be
 * determined about aren't blocked. */
BOOL             BlockDev_IsHardDisk(struct BlockDev *bd);

/* Erase MBR partition table entries + boot signature from block 0.
   Leaves boot code area (bytes 0-445) intact. */
BOOL             BlockDev_EraseMBR(struct BlockDev *bd);

/* Every resize/move engine (ffsresize, pfsresize, sfsresize, partmove) writes
   its diagnostics into a caller-supplied err_buf that MUST hold at least this
   many bytes; the engines bound their snprintf() calls to it.  Localized
   success diagnostics run past 200 characters with 8-13 numbers in them. */
#define ENGINE_ERRBUF_SIZE 512

/* ------------------------------------------------------------------ */
/* In-memory partition / RDB info (filled by RDB_Read)                */
/* ------------------------------------------------------------------ */

struct PartInfo {
    ULONG block_num;
    ULONG next_part;
    ULONG flags;
    ULONG dev_flags;       /* pb_DevFlags: preferred flags for OpenDevice */
    char  drive_name[32];
    ULONG low_cyl;
    ULONG high_cyl;
    ULONG heads;
    ULONG sectors;
    ULONG block_size;
    ULONG sectors_per_block; /* DE_SECSPERBLK: device sectors per FS block (usually 1; 2 = 1024-byte FFS) */
    ULONG dos_type;
    LONG  boot_pri;
    ULONG reserved_blks;   /* DE_RESERVEDBLKS: unavailable blocks at start (usually 2) */
    ULONG interleave;      /* DE_INTERLEAVE: interleave (usually 0) */
    ULONG max_transfer;
    ULONG mask;
    ULONG num_buffer;
    ULONG buf_mem_type;
    ULONG boot_blocks;
    ULONG baud;            /* DE_BAUD: baud rate for serial handlers */
    ULONG control;         /* DE_CONTROL: control word for handler/filesystem */
    /* Transient (in-memory only; not stored in the RDB) - drive quick-format
       of a newly created partition after the table is written. */
    char  volume_name[32]; /* label to format with; empty = do not format */
    UBYTE want_format;     /* TRUE only for a new partition the user opted to format */
    UBYTE deldir_blocks;   /* PFS3 only: deldir blocks to enable after the format
                              (0 = leave disabled, max 32; 31 entries per block) */
    UBYTE fnsize;          /* PFS3 only: max filename size to format with,
                              30-107 (names up to fnsize-1 chars); 0 = 107 */
    UBYTE format_safe;     /* SAFE keyword: use the OS formatter (real handler)
                              instead of the internal one (nativefmt.c) */
    UBYTE keep_idx;        /* 1-based entry of RDBInfo.keep holding this
                              partition's PART block as it is on disk; 0 =
                              none (new partition, or one from another table) */
    UBYTE is_new;          /* created this session, never written yet: RDB_Write
                              clears a $FFFFFFFF boot-block ID (see
                              wipe_new_boot_blocks) and then resets this */
    UBYTE mbr_mirror;      /* the partition is ALSO listed in the PC partition
                              table (MBR) of block 0, on the same blocks:
                              0 = no, 1-4 = MBR slot, PART_MBR_NEW = wanted,
                              RDB_Write picks a free slot.  Set by RDB_Read
                              from block 0; RDB_Write keeps the entry in step
                              (see mbr.h MBR_PlanMirrors). */
    UBYTE mbr_type;        /* MBR type byte of that entry; 0 = derive it
                              from the DosType and size */
};
#define PART_MBR_NEW 0xFF

struct FSInfo {
    ULONG block_num;
    ULONG next_fshd;
    ULONG flags;
    ULONG dos_type;
    ULONG version;
    ULONG patch_flags;
    ULONG stack_size;
    LONG  priority;
    LONG  global_vec;
    ULONG seg_list_blk;   /* first LSEG block, or RDB_END_MARK */
    ULONG seg_last_blk;   /* highest LSEG block seen in the chain, or RDB_END_MARK */
    UBYTE *code;          /* AllocVec'd filesystem binary, NULL if none */
    ULONG  code_size;     /* bytes in code buffer */
    char   fs_name[84];   /* fhb_FileSysName: path to handler file (e.g. "L:pfs3aio") */
    UBYTE  keep_idx;      /* as PartInfo.keep_idx, for the FSHD block */
};

struct RDBInfo {
    BOOL  valid;
    ULONG block_num;
    ULONG flags;
    ULONG part_list;
    ULONG fshdr_list;
    ULONG cylinders;
    ULONG sectors;
    ULONG heads;
    ULONG rdb_block_lo;
    ULONG rdb_block_hi;  /* rdb_RDBBlocksHi: END of the reserved area, NOT the last block in use (see RDB_LastMetaBlock) */
    ULONG lo_cyl;
    ULONG hi_cyl;
    char  disk_vendor[9];
    char  disk_product[17];
    char  disk_revision[5];
    ULONG blk_size;      /* device block size at read time; 0 means unknown (treat as 512) */
    UWORD num_parts;
    UWORD num_fs;
    ULONG dbg_part_id;     /* pb_ID of first PART block read (debug) */
    BOOL  dbg_part_read;   /* TRUE if BlockDev_ReadBlock(part_list) succeeded */
    ULONG bad_block_list;  /* rdb_BadBlockList as read (RDB_END_MARK = none); RDB_Write keeps it */
    ULONG bad_block_last;  /* last block of that BADB chain (for HighRDSKBlock), or RDB_END_MARK */
    /* Chain damage.  RDB_Read stops walking the PART/FSHD list at the first
       block it cannot use (read error, bad ID, bad checksum, loop).  The
       entries behind it are then MISSING from parts[]/filesystems[], and a
       plain RDB_Write would drop them from the disk for good.  RDB_Write
       therefore refuses while chain_truncated is set, until the caller has
       warned the user and set allow_truncated_write. */
    BOOL  chain_truncated;
    ULONG chain_trunc_block;
    UBYTE chain_trunc_reason;      /* RDB_TRUNC_* */
    BOOL  allow_truncated_write;
    /* RDB_Read ran out of memory (the filesystem code in the LSEG blocks, or
       its block buffer), so what is in memory is not the whole table on the
       disk.  Not damage, and nothing to acknowledge: RDB_Write refuses such
       a table outright (RDBW_NOMEM), and the GUI does not open it at all. */
    BOOL  read_nomem;
    /* "Init with an MBR at block 0" has been chosen but not written yet.
       RDB_Write puts the empty MBR on block 0 together with the new table and
       clears this - nothing on the disk changes before the user's Write. */
    BOOL  mbr_init_pending;
    /* MBR slots (bit 0 = MBR1) that were the mirror of a partition when the
       table was read or last written.  A slot no partition claims any more
       (partition deleted, sharing switched off) is emptied by RDB_Write. */
    UBYTE mbr_mirror_slots;
    /* Round-trip fidelity for a table that was READ from a disk.  The first
       RDB_KEEP_BYTES of the RDSK and of every PART and FSHD block are kept
       as read; RDB_Write starts each block from that copy and changes only
       the fields whose value in memory differs from what the copy says -
       so everything AmiPart has no field for (host id, legacy drive
       parameters, reserved longs, DE_SECORG / DE_PREFAC, longer DosEnvecs,
       fhb_Type / Task / Lock / Handler / Startup, a GlobalVec of 0 ...)
       goes back unchanged.  A table made by RDB_InitFresh has none and gets
       AmiPart's defaults.  Owned memory: freed by RDB_FreeCode(). */
    UBYTE *keep;             /* keep_n entries of RDB_KEEP_BYTES, or NULL */
    UWORD  keep_n;
    UBYTE  rdsk_keep_idx;    /* 1-based entry of the RDSK block, 0 = none */
    ULONG  drive_init;       /* rdb_DriveInit as read (RDB_END_MARK = none) */
    struct PartInfo parts[MAX_PARTITIONS];
    struct FSInfo   filesystems[MAX_FILESYSTEMS];
};

#define RDB_TRUNC_READ    1   /* block unreadable */
#define RDB_TRUNC_ID      2   /* wrong block ID */
#define RDB_TRUNC_CHKSUM  3   /* checksum mismatch */
#define RDB_TRUNC_LOOP    4   /* chain loops back on itself */
#define RDB_TRUNC_SANITY  5   /* pointer to block 0 / the RDSK block */
#define RDB_TRUNC_DRIVEINIT 6 /* not damage: the RDSK has a drive-init code
                                 list (rdb_DriveInit).  AmiPart cannot carry
                                 it; a write removes it, so the same
                                 acknowledgement is asked for. */
#define RDB_IS_DRIVEINIT(rdb_) ((rdb_)->chain_truncated && \
        (rdb_)->chain_trunc_reason == RDB_TRUNC_DRIVEINIT)
#define RDB_KEEP_BYTES    256 /* sizeof the RDSK / PART / FSHD structures */
/* Localized one-line description of an RDB_TRUNC_* reason. */
const char *RDB_TruncReasonStr(UBYTE reason);
/* Localized explanation of the last RDB_Write FALSE (verify mismatch with the
   bytes written/read, device error + block, overflow, refusal reason), ending
   in a newline.  Used by the CLI and the script engine; the GUI builds its own
   requesters from the same BlockDev fields.  out[0] = 0 when nothing is known
   (e.g. the truncated-chain refusal, which callers report themselves). */
void RDB_WriteFailText(const struct BlockDev *bd, const struct RDBInfo *rdb,
                       char *out, ULONG outsz);
/* Highest block used by RDB metadata known in memory (RDSK, PART, FSHD, LSEG,
   BADB) - a floor for rdb_HighRDSKBlock, which some tools leave at 0. */
ULONG RDB_LastMetaBlock(const struct RDBInfo *rdb);
/* Last block RDB_Write would use for the table as it is in memory now
   (RDSK, PART, FSHD, then the LSEG chains, laid out from rdb_block_lo). */
ULONG RDB_LayoutLastBlock(const struct RDBInfo *rdb);

/* Why the last RDB_Write() returned FALSE (bd->last_write_fail). */
#define RDBW_NONE      0
#define RDBW_INVALID   1   /* no valid RDB in memory                     */
#define RDBW_COUNTS    2   /* num_parts / num_fs beyond the arrays       */
#define RDBW_TRUNC     3   /* damaged chain not acknowledged             */
#define RDBW_RANGE     4   /* a partition lies outside lo_cyl..hi_cyl (in blocks) */
#define RDBW_OVERLAP   5   /* two partitions overlap                     */
#define RDBW_OVERFLOW  6   /* metadata spills into the first partition, or
                              (last_overflow_mbr) into a PC partition    */
#define RDBW_NOMEM     7
#define RDBW_IO        8   /* a block write or verify failed             */
#define RDBW_MIRROR    9   /* a partition that is also listed in the MBR
                              cannot be written there: bd->last_mirror_fail
                              (MBRM_*), last_write_fail_part, and for a
                              conflict last_overflow_mbr = the PC partition */
/* Localized reason for RDBW_MIRROR, one sentence without a newline at the
   end.  Shared by RDB_WriteFailText and the GUI's Write requester. */
void RDB_MirrorFailText(const struct BlockDev *bd, const struct RDBInfo *rdb,
                        char *out, ULONG outsz);
/* Can the partitions that are to be listed in the MBR as well (PartInfo.
   mbr_mirror) be written there, as the table is in memory now?  The check
   RDB_Write makes, for use right after an edit; FALSE with the reason in
   why (as RDB_MirrorFailText). */
BOOL RDB_MirrorCheck(struct BlockDev *bd, const struct RDBInfo *rdb,
                     char *why, ULONG whysz);

/* Cylinder count the RDB would need to cover the whole device while
   keeping its own heads/sectors (the CLI NEWGEO rule).  Returns TRUE when
   that is MORE than the current count, i.e. an update would gain space;
   old_cyls / new_cyls are always filled. */
BOOL RDB_GrowToDevice(const struct RDBInfo *rdb, const struct BlockDev *bd,
                      ULONG *old_cyls, ULONG *new_cyls);

/* TRUE if the raw RDSK block `blk` describes the same physical disk as `cur`
   (cylinders/heads/sectors and product string match).  Used before restoring
   a backup onto a disk.  A `cur` that is not valid compares TRUE (unknown). */
BOOL RDB_SameDisk(const UBYTE *blk, const struct RDBInfo *cur);

/* TRUE when buf starts like an AmigaDOS load file (HUNK_HEADER, $000003F3)
   - the only thing a filesystem handler for the RDB can be.  A text file,
   an archive or an lha of the handler is not. */
BOOL RDB_IsLoadFile(const UBYTE *buf, ULONG size);
/* Index of the filesystem entry with this DosType, or -1. */
WORD RDB_FindFS(const struct RDBInfo *rdb, ULONG dos_type);

/* May a saved RDB be written to this disk?  `first` is the saved RDSK block
   (the whole file of a single-block backup, the first block of an extended
   one).  It must be an RDSK with a valid checksum.  The block it is written
   to is returned in *home.  Single block: the block where the disk's RDSK
   is now (as RDB_Read finds it); on a disk without one the saved
   rdb_RDBBlocksLo when the ROM scans that block (0..RDB_SCAN_LIMIT-1), but
   not block 0 when an MBR is there.  With ext: block_lo / num_blocks are
   from the backup file's header - block_lo must be a block the ROM scans
   (it need not equal the saved rdb_RDBBlocksLo: the RDSK is saved from
   where it was found) and the whole range must stay inside the saved RDB's
   reserved area (below its first partitionable cylinder) and on the
   device.  On FALSE `why` holds one
   localized line without a newline.  Not something FORCE may override: a
   file that fails this would put an RDSK or other blocks into partition
   data. */
BOOL RDB_RestoreCheck(struct BlockDev *bd, const UBYTE *first,
                      BOOL ext, ULONG block_lo, ULONG num_blocks,
                      ULONG *home, char *why, ULONG whysz);

/* TRUE when writing `rdb` over the table that is on the disk right now cannot
   cost any data: every partition on the disk is still in `rdb`, at the same
   place and with the same filesystem layout.  Flags (Last Disk / Last LUN,
   bootable), names, boot priority, buffers, mask / max transfer, the
   filesystem list and new partitions in free space do not count.  The disk is
   re-read for this; anything unclear (no table on the disk, a damaged chain,
   no memory) answers FALSE so the caller keeps its data-loss warning. */
BOOL RDB_WriteKeepsData(struct BlockDev *bd, const struct RDBInfo *rdb);

BOOL RDB_Read     (struct BlockDev *bd, struct RDBInfo *rdb);
BOOL RDB_Write    (struct BlockDev *bd, struct RDBInfo *rdb);
void RDB_InitFresh(struct RDBInfo *rdb,
                   ULONG cylinders, ULONG heads, ULONG sectors);
void RDB_FreeCode (struct RDBInfo *rdb);  /* free all FSInfo.code buffers */

/* Optional per-block progress hook for RDB_Write's write and verify passes.
   Most RDB_Write calls only touch a handful of blocks (RDSK/PART/FSHD) and
   finish instantly; this exists for the ADDFS case where filesystem code
   is embedded, which can add well over a hundred LSEG blocks written and
   read back one at a time. Set fn=NULL to disable (the default). The hook
   stays installed until explicitly cleared - callers that set it must
   clear it again (fn=NULL) once done, e.g. when their window closes. */
typedef void (*RDB_WriteProgressFn)(void *ud, ULONG done, ULONG total,
                                    const char *phase);
void RDB_SetWriteProgressHook(RDB_WriteProgressFn fn, void *ud);

typedef void (*RDB_CheckFn)(void *ud, const char *line);

/* First 512-byte block after partition pi on the device (its own heads /
   sectors / block size, falling back to the RDB's). */
UQUAD RDB_PartEndBlock(const struct RDBInfo *rdb, const struct PartInfo *pi);
/* First 512-byte device block of the partition (same units as above). */
UQUAD RDB_PartStartBlock(const struct RDBInfo *rdb, const struct PartInfo *pi);
/* The cylinders of the RDB (rdb->heads * rdb->sectors device blocks each)
   that partition pi has a block in: *lo the first, *hi the last, rounded
   outward.  These - not pi->low_cyl / high_cyl, which count in pi's own
   geometry and DE_SIZEBLOCK - are what a NEW partition's cylinders are
   compared with (ADDPART, the GUI's Add). */
void  RDB_PartRdbCyls(const struct RDBInfo *rdb, const struct PartInfo *pi,
                      ULONG *lo, ULONG *hi);
/* First block after the RDB's last usable cylinder (hi_cyl). */
UQUAD RDB_DiskEndBlock(const struct RDBInfo *rdb);
/* 512-byte device blocks in one cylinder of partition pi (its own heads /
   sectors / DE_SIZEBLOCK, falling back to the RDB's); 0 = geometry unknown.
   A partition's cylinder NUMBERS only mean something together with this:
   compare [RDB_PartStartBlock, RDB_PartEndBlock) ranges, never cylinders of
   two partitions (or of a partition and the RDB). */
UQUAD RDB_PartCylBlocks(const struct RDBInfo *rdb, const struct PartInfo *pi);
/* TRUE when device blocks [start, end) lie inside the RDB's usable cylinders
   (lo_cyl..hi_cyl) - the rule RDB_Write applies to every partition. */
BOOL  RDB_RangeUsable(const struct RDBInfo *rdb, UQUAD start, UQUAD end);
/* Index of the first partition that shares a block with [start, end), or -1.
   skip (may be NULL) is left out: the partition being edited / moved. */
WORD  RDB_FindOverlap(const struct RDBInfo *rdb, UQUAD start, UQUAD end,
                      const struct PartInfo *skip);
/* Highest end cylinder (in pi's OWN cylinders) a partition with pi's geometry
   starting at cylinder lo can have without running into the next partition
   or past the RDB's last usable cylinder.  Below lo = no room at all. */
ULONG RDB_PartMaxHighCyl(const struct RDBInfo *rdb, const struct PartInfo *pi,
                         ULONG lo);
/* TRUE on Kickstart 3.1 (V40) and older.  The Linux build cannot know where
   the disk will be used and answers TRUE, the careful answer. */
BOOL  RDB_OldKickstart(void);
/* Kickstart 3.1 and older may not boot from a partition that is not
   completely inside the first 4 GiB (FFS/OFS, SFS) or 7.87 GiB (PFS3) of the
   disk.  Returns that limit as text ("4 GiB") when bootable partition pi
   breaks it and this is such a Kickstart, else NULL.  A warning only:
   nothing is refused because of it. */
const char *RDB_BootLimit(const struct RDBInfo *rdb, const struct PartInfo *pi);
/* Would RDB_Write(bd, rdb) be refused before it writes anything (partition
   outside the usable area, overlap, metadata overflow, damaged chain...)?
   Writes nothing; reads block 0 when the RDSK is at block 1+ (PC partition
   table, see RDBW_OVERFLOW).  On FALSE the reason is in bd->last_write_fail etc.,
   exactly as after RDB_Write - RDB_WriteFailText() explains it.  Call it
   BEFORE changing anything on the disk that the table must follow. */
BOOL  RDB_WriteCheck(struct BlockDev *bd, const struct RDBInfo *rdb);
/* Returns number of errors found (0 = PASS). */
ULONG RDB_IntegrityCheck(struct BlockDev *bd, const struct RDBInfo *rdb,
                         RDB_CheckFn fn, void *ud);

void FormatDosType(ULONG dostype, char *buf);   /* buf >= 16 bytes */
void FormatSize   (UQUAD bytes,   char *buf);   /* buf >= 16 bytes */


#endif /* RDB_H */
