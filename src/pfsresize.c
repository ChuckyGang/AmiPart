/*
 * pfsresize.c - Experimental PFS3/PFS2 filesystem grow.
 *
 * STRATEGY (one atomic write):
 *   PFS3 auto-creates bitmap blocks on demand (NewBitmapBlock called from
 *   AllocateBlocksAC when a seqnr has no on-disk block yet).  The only
 *   on-disk change needed to grow the partition is in the rootblock:
 *
 *     1. disksize = the new size, and MODE_SIZEFIELD cleared.
 *        PFS3 checks at mount: if (MODE_SIZEFIELD && disksize != dg_TotalSectors)
 *        -> fail ("Uninitialized").  dg_TotalSectors comes from the in-memory
 *        DosEnvec de_HighCyl.  After a grow, de_HighCyl is still old until the
 *        user writes the RDB and reboots.  We clear MODE_SIZEFIELD so that PFS
 *        skips the disksize check entirely on the next reboot.
 *     2. blocksfree += (new size - old size).
 *        This is the user-data free count.  PFS3 trusts it from the
 *        rootblock; if we leave it at the old value Workbench shows the
 *        wrong free space.
 *
 *   All of these fields lie in the FIRST 512-byte sector of the rootblock
 *   cluster, so the whole change is one single-sector write: it either
 *   happens or it does not.
 *
 * VOLUME SIZE:
 *   The size of the volume is what the handler uses: the partition
 *   envelope from the DosEnvec (volume.c: numblocks = lastblock -
 *   firstblock + 1).  The rootblock's disksize field is only COMPARED with
 *   it, and only while MODE_SIZEFIELD is set; with the flag clear it may be
 *   0 or stale and the handler never looks at it.  So old and new size are
 *   always taken from the old and new envelope; a disksize that disagrees
 *   with the envelope while the flag is set means the volume would not
 *   mount, and the resize is refused.
 *
 * ORDER (grow and shrink):
 *   Inhibit(DOSTRUE) FIRST - pfs3 flushes everything, rootblock included
 *   (dd_InhibitOn -> SafeDiskRemoveSequence), and stops writing - THEN read
 *   the rootblock, check, change and write it, then Inhibit(DOSFALSE),
 *   which makes pfs3 read the rootblock again (newvolumepending).  Writing
 *   before the Inhibit, as this file used to, let a live handler flush its
 *   own older copy over ours.
 *
 *   Opening the confirmation dialog briefly causes Workbench to take a
 *   DosList write lock while scanning volumes.  PFS can't respond to
 *   ACTION_INHIBIT while waiting for the DosList read lock, so calling
 *   Inhibit immediately after the dialog closes can deadlock; hence the
 *   Delay(50) before it.
 *
 * COMMIT POINT:
 *   The rootblock sector write.  Before it nothing on the disk is changed;
 *   a failed or unverifiable write is an error (the saved sector is written
 *   back).  After it the functions return TRUE.
 *
 * BITMAP BLOCKS:
 *   PFS3 creates new bitmap blocks in the reserved area automatically when
 *   it first tries to allocate a block beyond the old coverage.  We verify
 *   that reserved_free >= number of new bitmap/index blocks that PFS3 will
 *   need so that this auto-creation cannot fail silently.
 *
 * REFERENCES (pfs3aio source):
 *   blocks.h  - rootblock_t, bitmapblock_t, cindexblock_t field layout
 *   allocation.c - InitAllocation, AllocReservedBlock, NewBitmapBlock
 *   volume.c  - GetCurrentRoot (MODE_SIZEFIELD check)
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <devices/trackdisk.h>
#ifndef TD_WRITE64
#define TD_WRITE64  (CMD_NONSTD + 16)
#endif
#include <dos/dos.h>
#include <proto/dos.h>

extern struct DosLibrary    *DOSBase;

#include "clib.h"

#include "rdb.h"
#include "ffsresize.h"
#include "pfsresize.h"
#include "shrinkinfo.h"
#include "locale_support.h"

#ifndef ERROR_OBJECT_IN_USE
#define ERROR_OBJECT_IN_USE 202
#endif

/* ------------------------------------------------------------------ */
/* PFS3 rootblock byte offsets (rootblock_t from blocks.h)            */
/* ------------------------------------------------------------------ */
#define PFS_RB_DISKTYPE         0   /* LONG  */
#define PFS_RB_OPTIONS          4   /* ULONG */
#define PFS_RB_DATESTAMP        8   /* ULONG */
/* bytes 12-51: creation date/time + protection + diskname[32]        */
#define PFS_RB_LASTRESERVED     52  /* ULONG */
#define PFS_RB_FIRSTRESERVED    56  /* ULONG */
#define PFS_RB_RESERVED_FREE    60  /* ULONG */
#define PFS_RB_RESERVED_BLKSIZE 64  /* UWORD (bytes 64-65) */
#define PFS_RB_RBLKCLUSTER      66  /* UWORD (bytes 66-67) */
#define PFS_RB_BLOCKSFREE       68  /* ULONG */
#define PFS_RB_ALWAYSFREE       72  /* ULONG */
/* bytes 76-83: roving_ptr, deldir                                    */
#define PFS_RB_DISKSIZE         84  /* ULONG */
/* bytes 88-95: extension, not_used                                   */
#define PFS_RB_BITMAPINDEX      96  /* ULONG[104] = idx.large.bitmapindex */

/* PFS3 mode flags (options field) */
#define PFS_MODE_SIZEFIELD      16
#define PFS_MODE_SUPERINDEX    128

/* PFS3 disktype IDs */
#define PFS_ID_PFS1  0x50465301UL   /* 'PFS\1' */
#define PFS_ID_PFS2  0x50465302UL   /* 'PFS\2' */

/* Maximum bitmap index entries in rootblock (MAXBITMAPINDEX+1 = 104) */
#define PFS_MAX_BITMAPINDEX    104

/* ------------------------------------------------------------------ */
/* Big-endian byte accessors (AmigaOS native, but explicit is safer)  */
/* ------------------------------------------------------------------ */
static ULONG pfs_getl(const UBYTE *b, ULONG o)
{
    return ((ULONG)b[o]<<24)|((ULONG)b[o+1]<<16)|((ULONG)b[o+2]<<8)|b[o+3];
}
static UWORD pfs_getw(const UBYTE *b, ULONG o)
{
    return (UWORD)(((UWORD)b[o]<<8)|b[o+1]);
}
static void pfs_setl(UBYTE *b, ULONG o, ULONG v)
{
    b[o]=(UBYTE)(v>>24); b[o+1]=(UBYTE)(v>>16);
    b[o+2]=(UBYTE)(v>>8); b[o+3]=(UBYTE)v;
}

/* ------------------------------------------------------------------ */

BOOL PFS_IsSupportedType(ULONG dostype)
{
    ULONG prefix = dostype >> 8;
    UBYTE ver    = (UBYTE)dostype;

    /* 'PFS\0'-'PFS\3' (0x50465300-0x50465303) */
    if (prefix == 0x504653UL && ver <= 3) return TRUE;
    /* 'PDS\0'-'PDS\3' (0x50445300-0x50445303) - most common for pfs3aio */
    if (prefix == 0x504453UL && ver <= 3) return TRUE;

    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Read / write helper: transfer 'count' consecutive 512-byte sectors  */
/* starting at absolute block 'start'.  Returns FALSE on first error.  */
/* ------------------------------------------------------------------ */
static BOOL pfs_read_cluster(struct BlockDev *bd, ULONG start,
                              UBYTE *buf, ULONG count)
{
    ULONG i;
    for (i = 0; i < count; i++) {
        if (!BlockDev_ReadBlock(bd, start + i, buf + i * 512))
            return FALSE;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* PFS_ReadFNSize - maximum filename size from the disk                */
/* ------------------------------------------------------------------ */
#define PFS_RB_EXTENSION        88  /* ULONG: rootblock extension block */
#define PFS_MODE_EXTENSION      32
#define PFS_EXT_ID          0x4558  /* 'EX' */
#define PFS_EXT_FNSIZE          56  /* UWORD in the extension block */

LONG PFS_ReadFNSize(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi)
{
    static ULONG blk_l[128];    /* static: called from deep in the GUI */
    UBYTE *blk = (UBYTE *)blk_l;
    ULONG  heads, sectors, ppl, ext, rb, disktype, options;
    UQUAD  first, nblocks;      /* logical blocks */

    if (!bd || !rdb || !pi) return 0;
    heads   = pi->heads   > 0 ? pi->heads   : rdb->heads;
    sectors = pi->sectors > 0 ? pi->sectors : rdb->sectors;
    if (heads == 0 || sectors == 0 || pi->high_cyl < pi->low_cyl) return 0;
    /* Logical blocks of block_size bytes; the device reads 512-byte sectors. */
    ppl     = (pi->block_size >= 1024) ? (pi->block_size / 512) : 1;
    first   = (UQUAD)pi->low_cyl * heads * sectors;
    nblocks = (UQUAD)(pi->high_cyl - pi->low_cyl + 1) * heads * sectors;
    rb      = pi->reserved_blks > 0 ? pi->reserved_blks : 2;

    if ((first + rb) * ppl > 0xFFFFFFFFUL) return 0;
    if (!BlockDev_ReadBlock(bd, (ULONG)((first + rb) * ppl), blk)) return 0;
    disktype = pfs_getl(blk, PFS_RB_DISKTYPE);
    if (disktype != PFS_ID_PFS1 && disktype != PFS_ID_PFS2) return 0;
    options = pfs_getl(blk, PFS_RB_OPTIONS);
    ext     = pfs_getl(blk, PFS_RB_EXTENSION);

    /* As the handler does on mount (init.c): no extension -> 32; values
       out of range are clamped the same way. */
    if ((options & PFS_MODE_EXTENSION) && ext > 0 && ext < nblocks &&
        (first + ext) * ppl <= 0xFFFFFFFFUL &&
        BlockDev_ReadBlock(bd, (ULONG)((first + ext) * ppl), blk) &&
        pfs_getw(blk, 0) == PFS_EXT_ID) {
        UWORD fs = pfs_getw(blk, PFS_EXT_FNSIZE);
        if (fs >= 108) return 107;
        if (fs >= 30)  return (LONG)fs;
    }
    return 32;
}

#ifdef AMIPART_HOST
/* Linux builds: nothing is ever mounted there, so only the value on disk.
   (Here rather than in host/amiga_shim.c, which the endian harness links
   without this file.) */
#include "quickformat.h"
void PFS3_QueryFNSize(struct BlockDev *bd, const struct RDBInfo *rdb,
                      const struct PartInfo *pi, struct PFS3FNState *st)
{
    memset(st, 0, sizeof(*st));
    if (pi) st->disk = PFS_ReadFNSize(bd, rdb, pi);
    st->state = PFS3FN_NOT_MOUNTED;
}
BOOL PFS3_SetFNSize(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi, LONG fnsize, LONG *err)
{
    (void)bd; (void)rdb; (void)pi; (void)fnsize;
    if (err) *err = 0;
    return FALSE;
}
#endif

/* Write the rootblock cluster using the already-open bd device handle.
   A fresh OpenDevice for writing reports a tiny virtual device size in
   UAE/Amiberry and every write returns "out of bounds".  Re-using the
   handle that BlockDev_Open already opened (the same one used for reads)
   avoids that problem. */
static BOOL pfs_write_cluster(struct BlockDev *bd, ULONG start,
                               const UBYTE *buf, ULONG count)
{
    ULONG i;
    for (i = 0; i < count; i++) {
        if (!BlockDev_WriteBlock(bd, start + i,
                                 (const void *)(buf + i * 512)))
            return FALSE;
    }
    return TRUE;
}

/* Partition envelope in logical blocks (what pfs3 calls dg_TotalSectors):
   cylinders low..high times heads times blocks per track.  FALSE when the
   range is empty or the count does not fit 32 bits. */
static BOOL pfs_env_blocks(ULONG low_cyl, ULONG high_cyl, ULONG heads,
                           ULONG sectors, ULONG *out)
{
    UQUAD n;
    if (high_cyl < low_cyl) return FALSE;
    n = (UQUAD)(high_cyl - low_cyl + 1) * heads * sectors;
    if (n == 0 || n > 0xFFFFFFFFUL) return FALSE;
    *out = (ULONG)n;
    return TRUE;
}

/* The volume's size is its partition envelope (see VOLUME SIZE at the top
   of this file).  The rootblock's disksize must agree with it while
   MODE_SIZEFIELD is set - pfs3 refuses to mount the volume otherwise - and
   means nothing when the flag is clear. */
static BOOL pfs_size_ok(ULONG options, ULONG disksize, ULONG env,
                        char *err_buf)
{
    if ((options & PFS_MODE_SIZEFIELD) && disksize != env) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                 "PFS3 disksize (%lu) does not match the partition (%lu blocks).\n"
                 "The volume and the partition table disagree.",
                 (unsigned long)disksize, (unsigned long)env);
        return FALSE;
    }
    return TRUE;
}

/* Quiesce the handler before the rootblock is read.  TRUE = go on:
   *did_inhibit says whether an Inhibit is active (it is not when nothing
   is mounted under that name).  FALSE = a live handler refused, so its
   cached rootblock would overwrite ours - the resize must not go on. */
static BOOL pfs_inhibit(const struct PartInfo *pi, char *inh_name,
                        ULONG inh_size, BOOL *did_inhibit, char *err_buf)
{
    *did_inhibit = FALSE;
    if (!pi->drive_name[0]) return TRUE;
    /* Let Workbench drop its DosList lock first (see ORDER above). */
    Delay(50);
    snprintf(inh_name, inh_size, "%s:", pi->drive_name);
    if (Inhibit((STRPTR)inh_name, DOSTRUE)) {
        *did_inhibit = TRUE;
        return TRUE;
    }
    if (IoErr() == ERROR_OBJECT_IN_USE) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                 "%s is in use and cannot be locked for the resize.",
                 inh_name);
        return FALSE;
    }
    return TRUE;
}

/* The one write of a resize: sector 0 of the rootblock cluster.  Read it
   back and compare; on any doubt put the saved sector back.  TRUE only
   when the new sector is verifiably on the disk. */
static BOOL pfs_commit_root(struct BlockDev *bd, ULONG part_abs,
                            const UBYTE *sec, const UBYTE *orig, UBYTE *scr)
{
    if (BlockDev_WriteBlock(bd, part_abs, (const void *)sec) &&
        BlockDev_ReadBlock(bd, part_abs, scr) &&
        memcmp(scr, sec, 512) == 0)
        return TRUE;
    (void)BlockDev_WriteBlock(bd, part_abs, (const void *)orig);
    return FALSE;
}

/* ------------------------------------------------------------------ */

BOOL PFS_GrowPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                       const struct PartInfo *pi, ULONG old_high_cyl,
                       char *err_buf,
                       FFS_ProgressFn progress_fn, void *progress_ud)
{
#define PFS_PROGRESS(msg) do { if (progress_fn) progress_fn(progress_ud,(msg)); } while(0)

    UBYTE *cluster_buf  = NULL;    /* 3 x 512: sector 0 of the rootblock
                                      (work copy), the original, scratch */
    UBYTE *original_buf, *verify_buf;
    BOOL   ok            = FALSE;
    BOOL   did_inhibit   = FALSE;
    char   inh_name[44];           /* "drivename:" */

    ULONG heads   = pi->heads   > 0 ? pi->heads   : rdb->heads;
    ULONG sectors = pi->sectors > 0 ? pi->sectors : rdb->sectors;

    if (heads == 0 || sectors == 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_INVALID_GEOMETRY),
                (unsigned long)heads, (unsigned long)sectors);
        return FALSE;
    }

    /* sectors (= de_BlocksPerTrack) is in LOGICAL blocks.
       BlockDev_ReadBlock addresses physical 512-byte sectors.
       When pi->block_size > 512 (e.g. 1024-byte logical blocks, de_SizeBlock=256),
       each logical block = block_size/512 physical sectors, so addresses must be
       scaled to physical sector addresses.
       disksize values are kept in logical blocks to match what PFS3 stores. */
    ULONG phys_per_lblock = (pi->block_size >= 1024) ? (pi->block_size / 512) : 1;

    /* PFS3 partition layout:
         Logical blocks 0 .. reserved_blks-1 : PFS bootblock
           (disktype='PFS\1', options=0 - NOT the rootblock)
         Logical block reserved_blks (typically 2) : PFS rootblock cluster
           (disktype='PFS\1', options != 0, rblkcluster != 0)
       The rootblock is at logical block de_ReservedBlks from the start of
       the partition.  pi->reserved_blks stores de_ReservedBlks (usually 2).
       disksize covers the WHOLE partition (including boot blocks) to match
       what PFS3 stores in the rootblock disksize field. */
    ULONG rb_lblock    = pi->reserved_blks > 0 ? pi->reserved_blks : 2;
    ULONG part_lbase   = pi->low_cyl * heads * sectors;
    ULONG part_abs     = (part_lbase + rb_lblock) * phys_per_lblock;

    /* Old and new size = old and new partition envelope, the size the
       handler itself uses (see VOLUME SIZE at the top of this file).  The
       new size can therefore never exceed the partition, whatever the
       rootblock says. */
    ULONG old_env = 0, new_env = 0;
    if (!pfs_env_blocks(pi->low_cyl, old_high_cyl, heads, sectors, &old_env) ||
        !pfs_env_blocks(pi->low_cyl, pi->high_cyl, heads, sectors, &new_env) ||
        new_env <= old_env) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                 "New size (%lu blocks) is not larger than the filesystem (%lu blocks).",
                 (unsigned long)new_env, (unsigned long)old_env);
        return FALSE;
    }

    cluster_buf = (UBYTE *)AllocVec(3 * 512, MEMF_PUBLIC);
    if (!cluster_buf) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_OUT_OF_MEMORY),
                (unsigned long)(3 * 512));
        return FALSE;
    }
    original_buf = cluster_buf + 512;
    verify_buf   = cluster_buf + 1024;

    /* ---------------------------------------------------------------- */
    /* Phase 1 - Inhibit FIRST (see ORDER at the top of this file), then */
    /* read the rootblock the handler has just flushed.                  */
    /* ---------------------------------------------------------------- */
    PFS_PROGRESS(GS(MSG_PFS_FLUSHING_CACHE));
    if (!pfs_inhibit(pi, inh_name, sizeof(inh_name), &did_inhibit, err_buf))
        goto done;

    PFS_PROGRESS(GS(MSG_PFS_READING_ROOTBLOCK));
    if (!BlockDev_ReadBlock(bd, part_abs, cluster_buf)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_CANNOT_READ_ROOTBLOCK),
                (unsigned long)part_abs);
        goto done;
    }
    memcpy(original_buf, cluster_buf, 512);

    /* ---------------------------------------------------------------- */
    /* Phase 2 - validate disktype, extract cluster geometry            */
    /* ---------------------------------------------------------------- */
    {
        ULONG disktype = pfs_getl(cluster_buf, PFS_RB_DISKTYPE);
        if (disktype != PFS_ID_PFS1 && disktype != PFS_ID_PFS2) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                    GS(MSG_PFS_NOT_ROOTBLOCK),
                    (unsigned long)disktype,
                    (unsigned long)PFS_ID_PFS1,
                    (unsigned long)PFS_ID_PFS2);
            goto done;
        }
    }

    UWORD rblkcluster    = pfs_getw(cluster_buf, PFS_RB_RBLKCLUSTER);
    UWORD reserved_blksize = pfs_getw(cluster_buf, PFS_RB_RESERVED_BLKSIZE);

    if (rblkcluster == 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                GS(MSG_PFS_RBLKCLUSTER_ZERO),
                (unsigned long)part_abs,
                (unsigned long)(pi->block_size),
                (unsigned long)phys_per_lblock,
                (unsigned long)pi->low_cyl,
                (unsigned long)heads,
                (unsigned long)sectors,
                cluster_buf[60], cluster_buf[61],
                cluster_buf[62], cluster_buf[63],
                cluster_buf[64], cluster_buf[65],
                cluster_buf[66], cluster_buf[67],
                (unsigned long)pfs_getl(cluster_buf, PFS_RB_DISKTYPE),
                (unsigned long)pfs_getl(cluster_buf, PFS_RB_OPTIONS));
        goto done;
    }
    if (reserved_blksize < 512 || (reserved_blksize & 3)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_UNEXPECTED_BLKSIZE),
                (unsigned)reserved_blksize);
        goto done;
    }

    /* ---------------------------------------------------------------- */
    /* Phase 4 - read fields, check, compute                            */
    /* ---------------------------------------------------------------- */
    PFS_PROGRESS(GS(MSG_PFS_READING_CLUSTER));
    {
        /* All locals declared up-front for C89 compatibility */
        ULONG options, lastreserved, reserved_free, blocksfree, cur_disksize;
        ULONG cyl_diff, bpc, delta_blocks, new_disksize;
        ULONG bitmapstart, longsperbmb, bm_coverage;
        ULONG old_user, new_user, old_num_bmb, new_num_bmb, num_new_bmb;
        ULONG idxperblk, old_num_idxb, new_num_idxb, num_new_idxb, reserved_needed;

        options       = pfs_getl(cluster_buf, PFS_RB_OPTIONS);
        lastreserved  = pfs_getl(cluster_buf, PFS_RB_LASTRESERVED);
        reserved_free = pfs_getl(cluster_buf, PFS_RB_RESERVED_FREE);
        blocksfree    = pfs_getl(cluster_buf, PFS_RB_BLOCKSFREE);
        cur_disksize  = pfs_getl(cluster_buf, PFS_RB_DISKSIZE);

        /* The current size is the OLD envelope, the new size the NEW one.
           disksize is only checked (it must agree while MODE_SIZEFIELD is
           set); it used to be the basis of the arithmetic, which went wrong
           when the field was 0 or stale and could put the new size past the
           end of the partition. */
        if (!pfs_size_ok(options, cur_disksize, old_env, err_buf))
            goto done;
        cur_disksize = old_env;
        cyl_diff     = pi->high_cyl - old_high_cyl;
        bpc          = heads * sectors;
        new_disksize = new_env;
        delta_blocks = new_env - old_env;

        /* bitmapstart: user data (and bitmap coverage) starts here */
        bitmapstart = lastreserved + 1;

        /* blocks per bitmap block coverage: (reserved_blksize/4 - 3) * 32  */
        longsperbmb = (ULONG)(reserved_blksize / 4) - 3;
        bm_coverage = longsperbmb * 32;

        /* Number of bitmap blocks needed for old and new sizes */
        old_user    = (cur_disksize > bitmapstart) ? cur_disksize - bitmapstart : 0;
        new_user    = (new_disksize > bitmapstart) ? new_disksize - bitmapstart : 0;
        old_num_bmb = (old_user + bm_coverage - 1) / bm_coverage;
        new_num_bmb = (new_user + bm_coverage - 1) / bm_coverage;
        num_new_bmb = (new_num_bmb > old_num_bmb) ? new_num_bmb - old_num_bmb : 0;

        /* Index blocks (each covers longsperbmb bitmap blocks) */
        idxperblk   = longsperbmb;
        old_num_idxb = (old_num_bmb == 0) ? 0 :
                       (old_num_bmb + idxperblk - 1) / idxperblk;
        new_num_idxb = (new_num_bmb == 0) ? 0 :
                       (new_num_bmb + idxperblk - 1) / idxperblk;
        num_new_idxb = (new_num_idxb > old_num_idxb) ?
                       new_num_idxb - old_num_idxb : 0;
        reserved_needed = num_new_bmb + num_new_idxb;

        /* MODE_SUPERINDEX (0x80) is part of the standard format mask on
           essentially every pfs3 hard-disk partition: it selects the
           104-entry idx.large.bitmapindex[] array (g->supermode in pfs3aio
           -> GetBitmapIndex uses MAXBITMAPINDEX).  PFS3 auto-extends that
           array on demand via NewBitmapIndexBlock(), pulling index/bitmap
           blocks from the reserved area, exactly like the small-index case.
           So growing WITHIN the large array needs no special handling here.

           The genuinely unsupported layout is the 3-level extension
           superindex (rootblockextension.superindex[], MAXSUPER+1 entries),
           which pfs3 only engages once the index exceeds MAXBITMAPINDEX
           (~109 GB at a 1K reserved block size).  We refuse that case:
           if the partition ALREADY needs more index blocks than the large
           array holds, idx.large.bitmapindex[] is not the real top level
           and the minimal-edit grow strategy would be invalid.  The
           new_num_idxb > PFS_MAX_BITMAPINDEX check below additionally
           refuses a grow that would cross that boundary. */
        /* Index slots in the rootblock: 104 with MODE_SUPERINDEX, only 5
           (idx.small.bitmapindex[MAXSMALLBITMAPINDEX+1]) without - the slots
           after those five hold other things (the anode index pointers). */
        ULONG max_idx = (options & PFS_MODE_SUPERINDEX)
                        ? (ULONG)PFS_MAX_BITMAPINDEX : 5UL;
        if (old_num_idxb > max_idx) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                    GS(MSG_PFS_SUPERINDEX),
                    (unsigned long)options);
            goto done;
        }

        if (reserved_needed > reserved_free) {
            /* Estimate the maximum safe high cylinder reachable with the
               free reserved blocks that are actually available.  Conservative
               (all reserved_free used for bitmaps, no index overhead), so the
               real limit may be a cylinder or two lower. */
            ULONG safe_new_bmb  = old_num_bmb + reserved_free;
            ULONG safe_disksize = bitmapstart + safe_new_bmb * bm_coverage;
            ULONG safe_cyls     = (bpc > 0) ? (safe_disksize / bpc) : 0;
            ULONG safe_high     = (safe_cyls > 0)
                                  ? (pi->low_cyl + safe_cyls - 1)
                                  : old_high_cyl;
            if (safe_high > pi->high_cyl) safe_high = pi->high_cyl;
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                    GS(MSG_PFS_RESERVED_TOO_SMALL),
                    (unsigned long)reserved_needed,
                    (unsigned long)reserved_free,
                    (unsigned long)safe_high,
                    (unsigned long)(safe_high > old_high_cyl
                                    ? safe_high - old_high_cyl : 0),
                    (unsigned long)cyl_diff);
            goto done;
        }

        if (new_num_idxb > max_idx) {
            /* PFS3 rootblock holds at most 104 (small index: 5) bitmap index
               pointers.  This is a hard limit of the PFS3 on-disk format. */
            ULONG blksz      = (pi->block_size >= 512) ? pi->block_size : 512;
            ULONG max_blocks = max_idx * idxperblk
                               * bm_coverage;
            /* max_blocks in logical blocks -> MB: divide by blocks-per-MB */
            ULONG max_mb     = max_blocks / (1048576UL / blksz);
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                    GS(MSG_PFS_TOO_LARGE),
                    (unsigned long)max_mb);
            goto done;
        }

        /* Sanity: blocksfree must be <= disksize.  A valid PFS3 filesystem
           can never have more free blocks than total blocks.  If this fires,
           the on-disk blocksfree was corrupted by a previous (buggy) grow
           attempt that computed an oversized delta.  The user must run
           PFSDoctor to rebuild blocksfree before growing again. */
        if (blocksfree > cur_disksize) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                    GS(MSG_PFS_METADATA_CORRUPT),
                    (unsigned long)blocksfree,
                    (unsigned long)cur_disksize,
                    pi->drive_name);
            goto done;
        }

        /* Overflow check: blocksfree + delta must not wrap a ULONG */
        if (delta_blocks > 0xFFFFFFFFUL - blocksfree) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                    GS(MSG_PFS_OVERFLOW),
                    (unsigned long)blocksfree, (unsigned long)delta_blocks,
                    (unsigned long)heads, (unsigned long)sectors,
                    (unsigned long)(pi->high_cyl - old_high_cyl));
            goto done;
        }

        /* ---------------------------------------------------------------- */
        /* Phase 5 - update the rootblock sector and write it ONCE          */
        /* ---------------------------------------------------------------- */
        /* disksize is written UNCONDITIONALLY (2026-07-20; used to be
           MODE_SIZEFIELD-gated), so the field stays meaningful for anyone
           who reads it.  The flag is cleared in the same write: the live
           handler's dg_TotalSectors is the OLD size until the reboot, and
           the mount-time check must not trip.  One sector, one write - it
           used to be two cluster writes, with a failure of the second one
           ignored. */
        pfs_setl(cluster_buf, PFS_RB_DISKSIZE, new_disksize);
        pfs_setl(cluster_buf, PFS_RB_BLOCKSFREE, blocksfree + delta_blocks);
        pfs_setl(cluster_buf, PFS_RB_OPTIONS,
                 options & ~(ULONG)PFS_MODE_SIZEFIELD);

        PFS_PROGRESS(GS(MSG_PFS_WRITING_CLUSTER));
        if (!pfs_commit_root(bd, part_abs, cluster_buf, original_buf,
                             verify_buf)) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                    GS(MSG_PFS_CANNOT_WRITE),
                    pi->drive_name);
            goto done;
        }

        /* ================= COMMITTED - best effort from here on ========= */

        /* ---------------------------------------------------------------- */
        /* Unseal pass (2026-07-20): free any allocated-marked bits in the  */
        /* OLD last bitmap block that now fall inside the grown size.       */
        /* Freshly formatted pfs3 leaves out-of-range bits FREE, but an     */
        /* earlier AmiPart SHRINK sealed them - without this, the re-grown */
        /* region up to that block's coverage end would stay unallocatable  */
        /* (bits read as used) while blocksfree claims it free.  Bits below */
        /* cur_disksize are NEVER touched (real allocation state).          */
        /* Non-fatal: any read/validation hiccup skips the unseal - volumes */
        /* never shrunk by AmiPart do not need it.  It runs after the       */
        /* rootblock write so that a grow that fails changes nothing.       */
        if (old_num_bmb > 0 && (reserved_blksize % 512) == 0) {
            ULONG useq = old_num_bmb - 1;
            ULONG uii  = useq / idxperblk;
            if (uii < max_idx) {
                ULONG un_phys = (ULONG)reserved_blksize / 512;
                UBYTE *scr = (UBYTE *)AllocVec(reserved_blksize, MEMF_PUBLIC);
                if (scr) {
                    ULONG inr = pfs_getl(cluster_buf,
                                         PFS_RB_BITMAPINDEX + 4 * uii);
                    if (inr != 0 && inr < cur_disksize &&
                        pfs_read_cluster(bd,
                            (part_lbase + inr) * phys_per_lblock,
                            scr, un_phys) &&
                        pfs_getw(scr, 0) == 0x4D49 /* 'MI' */) {
                        ULONG bmnr = pfs_getl(scr,
                                        12 + 4 * (useq % idxperblk));
                        if (bmnr != 0 && bmnr < cur_disksize &&
                            pfs_read_cluster(bd,
                                (part_lbase + bmnr) * phys_per_lblock,
                                scr, un_phys) &&
                            pfs_getw(scr, 0) == 0x424D /* 'BM' */ &&
                            pfs_getl(scr, 8) == useq) {
                            ULONG changed = 0;
                            for (ULONG m = 0; m < longsperbmb; m++) {
                                ULONG b0 = bitmapstart +
                                           (useq * longsperbmb + m) * 32;
                                ULONG v  = pfs_getl(scr, 12 + 4 * m);
                                ULONG nv = v;
                                for (ULONG k = 0; k < 32; k++) {
                                    ULONG blk = b0 + k;
                                    if (blk >= cur_disksize &&
                                        blk < new_disksize)
                                        nv |= (1UL << (31u - k));
                                }
                                if (nv != v) {
                                    pfs_setl(scr, 12 + 4 * m, nv);
                                    changed++;
                                }
                            }
                            if (changed)
                                (void)pfs_write_cluster(bd,
                                    (part_lbase + bmnr) * phys_per_lblock,
                                    scr, un_phys);
                        }
                    }
                    FreeVec(scr);
                }
            }
        }

        /* ---------------------------------------------------------------- */
        /* Build success message                                            */
        /* ---------------------------------------------------------------- */
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                GS(MSG_PFS_SUCCESS),
                (unsigned long)cyl_diff,
                (unsigned long)bpc,
                (unsigned long)delta_blocks,
                (unsigned long)blocksfree,
                (unsigned long)(blocksfree + delta_blocks),
                (unsigned long)cur_disksize,
                (unsigned long)new_disksize);

        ok = TRUE;
    }

done:
    /* Inhibit(DOSFALSE): tells PFS to resume and re-read the rootblock
       from disk (GetCurrentRoot), picking up our new blocksfree/disksize -
       or, after a failure, the unchanged one. */
    if (did_inhibit)
        Inhibit((STRPTR)inh_name, DOSFALSE);
    if (cluster_buf)  FreeVec(cluster_buf);
    return ok;

#undef PFS_PROGRESS
}

/* ================================================================== */
/* PFS_ShrinkInfo - READ-ONLY minimum-shrinkable-size scan.            */
/*                                                                     */
/* Unlike the grow above (which never needs to look at bitmap blocks - */
/* PFS3 auto-creates them), this walks the real allocation bitmap:     */
/* rootblock bitmapindex[] (idx.small and idx.large both start at byte */
/* 96, capacities 5 vs 104) -> bitmap index blocks ('MI') ->           */
/* bitmap blocks ('BM'), verified against pfs3aio allocation.c:        */
/* bits are MSB-first (1<<(31-i)), 1 = free, coverage starts at        */
/* bitmapstart = lastreserved+1.  Block numbers are partition-relative */
/* logical blocks; a metadata block spans reserved_blksize bytes.      */
/* A bitmapindex/index entry of 0 means PFS3 has not created that      */
/* bitmap block yet -> the whole covered range is untouched (free).    */
/* All PFS metadata lives in the reserved area at the partition START, */
/* so the tail is pure data: floor = highest used block + 1, nothing   */
/* to relocate.                                                        */
/* ================================================================== */

#define PFS_BMBLKID  0x424D  /* 'BM' bitmapblock id (pfs3aio blocks.h)   */
#define PFS_BMIBLKID 0x4D49  /* 'MI' bitmap index block id               */

BOOL PFS_ShrinkInfo(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi, struct ShrinkReport *rep,
                    char *err_buf)
{
    UBYTE  first_sector[512];
    UBYTE *idx_buf = NULL, *bm_buf = NULL;
    BOOL   ok = FALSE;

    ULONG heads   = pi->heads   > 0 ? pi->heads   : rdb->heads;
    ULONG sectors = pi->sectors > 0 ? pi->sectors : rdb->sectors;
    if (heads == 0 || sectors == 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_INVALID_GEOMETRY),
                (unsigned long)heads, (unsigned long)sectors);
        return FALSE;
    }

    ULONG phys_per_lblock = (pi->block_size >= 1024) ? (pi->block_size / 512) : 1;
    ULONG rb_lblock       = pi->reserved_blks > 0 ? pi->reserved_blks : 2;
    ULONG part_lbase      = pi->low_cyl * heads * sectors;   /* logical blocks */
    ULONG rb_abs          = (part_lbase + rb_lblock) * phys_per_lblock;

    if (!BlockDev_ReadBlock(bd, rb_abs, first_sector)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_CANNOT_READ_ROOTBLOCK),
                (unsigned long)rb_abs);
        return FALSE;
    }
    {
        ULONG disktype = pfs_getl(first_sector, PFS_RB_DISKTYPE);
        if (disktype != PFS_ID_PFS1 && disktype != PFS_ID_PFS2) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_NOT_ROOTBLOCK),
                    (unsigned long)disktype,
                    (unsigned long)PFS_ID_PFS1,
                    (unsigned long)PFS_ID_PFS2);
            return FALSE;
        }
    }

    UWORD reserved_blksize = pfs_getw(first_sector, PFS_RB_RESERVED_BLKSIZE);
    ULONG options          = pfs_getl(first_sector, PFS_RB_OPTIONS);
    ULONG lastreserved     = pfs_getl(first_sector, PFS_RB_LASTRESERVED);
    ULONG disksize         = pfs_getl(first_sector, PFS_RB_DISKSIZE);

    if (reserved_blksize < 512 || (reserved_blksize % 512) != 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_UNEXPECTED_BLKSIZE),
                (unsigned)reserved_blksize);
        return FALSE;
    }
    /* The volume is as large as its partition (see VOLUME SIZE at the top
       of this file): the scan below has to cover the whole envelope.  The
       rootblock's disksize, which this used to trust, may be 0 or stale
       once MODE_SIZEFIELD is clear - blocks the handler allocated beyond
       it were then missing from the report. */
    {
        ULONG env = 0;
        if (!pfs_env_blocks(pi->low_cyl, pi->high_cyl, heads, sectors, &env)) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_INVALID_GEOMETRY),
                    (unsigned long)heads, (unsigned long)sectors);
            return FALSE;
        }
        if (!pfs_size_ok(options, disksize, env, err_buf))
            return FALSE;
        disksize = env;
    }

    ULONG bitmapstart = lastreserved + 1;
    ULONG longsperbmb = (ULONG)(reserved_blksize / 4) - 3;
    ULONG bm_coverage = longsperbmb * 32;
    ULONG user        = (disksize > bitmapstart) ? disksize - bitmapstart : 0;
    ULONG num_bmb     = (user + bm_coverage - 1) / bm_coverage;
    ULONG idxperblk   = longsperbmb;
    ULONG num_idxb    = (num_bmb == 0) ? 0
                        : (num_bmb + idxperblk - 1) / idxperblk;
    /* Small-index and supermode share the SAME layout at the same offset
       (pfs3aio blocks.h: bitmapindex is the first member of both idx
       union variants at byte 96) and the same two-level walk - only the
       array capacity differs: 5 entries (MAXSMALLBITMAPINDEX+1) without
       MODE_SUPERINDEX, 104 with it.  Real-world small PFS3 partitions DO
       lack MODE_SUPERINDEX (found on user's A3000 DH3 2026-07-20 - the
       "supermode is always set" assumption from the grow comments only
       holds for large partitions).  Beyond 104 the real top level is the
       3-level extension superindex - refuse, same as the grow. */
    {
        ULONG max_idx = (options & PFS_MODE_SUPERINDEX)
                        ? (ULONG)PFS_MAX_BITMAPINDEX : 5UL;
        if (num_idxb > max_idx) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_SUPERINDEX), (unsigned long)options);
            return FALSE;
        }
    }

    ULONG n_phys = (ULONG)reserved_blksize / 512;
    idx_buf = (UBYTE *)AllocVec(reserved_blksize, MEMF_PUBLIC | MEMF_CLEAR);
    bm_buf  = (UBYTE *)AllocVec(reserved_blksize, MEMF_PUBLIC | MEMF_CLEAR);
    if (!idx_buf || !bm_buf) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_OUT_OF_MEMORY),
                (unsigned long)reserved_blksize);
        goto done;
    }

    ULONG used = 0, highest = 0;
    BOOL  any_used = FALSE;
    ULONG cur_idx = 0xFFFFFFFFUL;
    BOOL  idx_absent = FALSE;

    for (ULONG seq = 0; seq < num_bmb; seq++) {
        ULONG ii = seq / idxperblk;
        if (ii != cur_idx) {
            ULONG inr = pfs_getl(first_sector,
                                 PFS_RB_BITMAPINDEX + 4 * ii);
            cur_idx    = ii;
            idx_absent = (inr == 0);
            if (!idx_absent) {
                if (!pfs_read_cluster(bd, (part_lbase + inr) * phys_per_lblock,
                                      idx_buf, n_phys)) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_READ_FMT),
                            (unsigned long)inr);
                    goto done;
                }
                if (pfs_getw(idx_buf, 0) != PFS_BMIBLKID) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT),
                            (unsigned long)inr);
                    goto done;
                }
            }
        }
        if (idx_absent) continue;              /* untouched region = free */

        ULONG bmnr = pfs_getl(idx_buf, 12 + 4 * (seq % idxperblk));
        if (bmnr == 0) continue;               /* untouched region = free */

        if (!pfs_read_cluster(bd, (part_lbase + bmnr) * phys_per_lblock,
                              bm_buf, n_phys)) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_READ_FMT), (unsigned long)bmnr);
            goto done;
        }
        if (pfs_getw(bm_buf, 0) != PFS_BMBLKID ||
            pfs_getl(bm_buf, 8) != seq) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT), (unsigned long)bmnr);
            goto done;
        }

        for (ULONG m = 0; m < longsperbmb; m++) {
            ULONG b0 = bitmapstart + (seq * longsperbmb + m) * 32;
            if (b0 >= disksize) break;
            ULONG v = pfs_getl(bm_buf, 12 + 4 * m);
            ULONG in_range = disksize - b0;
            if (in_range > 32) in_range = 32;
            if (v == 0xFFFFFFFFUL) continue;               /* all free */
            if (v == 0 && in_range == 32) {                /* all used */
                used += 32; highest = b0 + 31; any_used = TRUE;
                continue;
            }
            for (ULONG k = 0; k < in_range; k++) {
                if (!(v & (1UL << (31u - k)))) {
                    used++; highest = b0 + k; any_used = TRUE;
                }
            }
        }
    }

    rep->total_blocks    = disksize;
    rep->used_blocks     = used + bitmapstart;  /* boot + reserved area */
    rep->highest_used    = any_used ? highest : 0;
    rep->min_blocks      = any_used ? highest + 1 : bitmapstart;
    if (rep->min_blocks < bitmapstart) rep->min_blocks = bitmapstart;
    rep->fs_block_bytes  = (pi->block_size > 0) ? pi->block_size : 512;
    rep->meta_note_block = 0;      /* PFS metadata all lives at the start */
    rep->deleted_blocks  = 0;
    rep->fresh           = FALSE;  /* read without Inhibit (see grow notes:
                                      reads after Inhibit can hang on PFS) */
    ok = TRUE;

done:
    if (idx_buf) FreeVec(idx_buf);
    if (bm_buf)  FreeVec(bm_buf);
    return ok;
}

/* ================================================================== */
/* PFS_ShrinkPartition - shrink the PFS3/PFS2 filesystem to a smaller */
/* cylinder range.  EXPERIMENTAL - writes filesystem metadata.        */
/*                                                                     */
/* The lightest surgery of the three filesystems: all PFS metadata    */
/* lives in the reserved area at the partition START, so nothing gets */
/* relocated - the on-disk changes are:                               */
/*                                                                     */
/*   1. TAIL-FREE GATE: every user block in [new_disksize,            */
/*      cur_disksize) must be FREE in the bitmap (absent bitmap/index */
/*      entries = region never touched by PFS3 = free).  One used     */
/*      block = clean refusal.  Unlike FFS there is no movable        */
/*      metadata to except.                                            */
/*   2. SEAL: in the last KEPT bitmap block, bits covering blocks     */
/*      >= new_disksize are cleared (marked allocated).  pfs3's       */
/*      allocator also has its own guard (allocation.c: "if (blocknr  */
/*      >= vol->numblocks) continue"), so this is defense in depth -  */
/*      and if the last kept bitmap block does not exist yet, pfs3    */
/*      auto-creates it all-free later and that same guard protects    */
/*      the out-of-range tail.  Bitmap/index blocks beyond the new    */
/*      coverage become orphaned reserved blocks (a few blocks leak;  */
/*      harmless, and never referenced again since pfs3 derives the   */
/*      bitmap count from disksize).                                   */
/*   3. Rootblock: disksize -> new_disksize, blocksfree -= delta      */
/*      (exact, because the gate proved every removed block free),    */
/*      MODE_SIZEFIELD handled exactly like the grow (update value,   */
/*      then clear the flag so the mount-time size check never trips),*/
/*      and roving_ptr clamped to 0 when it points into the removed   */
/*      bitmap range (it is a bitmap-FIELD offset - allocation.c      */
/*      divides it by longsperbmb to get a bitmap seqnr, and a stale  */
/*      seqnr >= the new bitmap count would index past the new        */
/*      coverage at mount).                                            */
/*                                                                     */
/* Caveat (documented): deldir entries for files deleted before the   */
/* shrink may reference blocks beyond the new end - undeleting such a */
/* file fails with a read error, but nothing is corrupted.            */
/*                                                                     */
/* Order: Inhibit, read the rootblock sector, gate, then ONE write of   */
/* that sector (disksize, blocksfree, roving_ptr, MODE_SIZEFIELD        */
/* cleared), read back and compared; Inhibit released.  That write is   */
/* the commit point: before it nothing on the disk has changed, a       */
/* failed write puts the saved sector back and returns FALSE.  The old  */
/* and new size are the old and new partition envelope, not the         */
/* rootblock's disksize (see VOLUME SIZE at the top of this file), so   */
/* the gate covers every block the handler could have allocated.        */
/* The caller writes the RDB after a TRUE return.                       */
/* ================================================================== */

#define PFS_RB_ROVING 76   /* ULONG roving_ptr (bytes 76-79) */

BOOL PFS_ShrinkPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                         const struct PartInfo *pi, ULONG old_high_cyl,
                         char *err_buf,
                         FFS_ProgressFn progress_fn, void *progress_ud)
{
#define PFS_SPROG(msg) do { if (progress_fn) progress_fn(progress_ud,(msg)); } while(0)
    UBYTE *cluster_buf = NULL;   /* 3 x 512: rootblock sector 0 (work copy),
                                    the original, scratch */
    UBYTE *original_buf, *verify_buf;
    UBYTE *idx_buf = NULL, *bm_buf = NULL;
    BOOL   ok = FALSE, did_inhibit = FALSE;
    ULONG  n_phys = 0;
    char   inh_name[44];

    ULONG heads   = pi->heads   > 0 ? pi->heads   : rdb->heads;
    ULONG sectors = pi->sectors > 0 ? pi->sectors : rdb->sectors;
    if (heads == 0 || sectors == 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_INVALID_GEOMETRY),
                (unsigned long)heads, (unsigned long)sectors);
        return FALSE;
    }

    ULONG phys_per_lblock = (pi->block_size >= 1024) ? (pi->block_size / 512) : 1;
    ULONG rb_lblock       = pi->reserved_blks > 0 ? pi->reserved_blks : 2;
    ULONG part_lbase      = pi->low_cyl * heads * sectors;
    ULONG part_abs        = (part_lbase + rb_lblock) * phys_per_lblock;

    /* Old and new size = old and new partition envelope (see VOLUME SIZE
       at the top of this file). */
    ULONG old_env = 0, new_env = 0;
    if (!pfs_env_blocks(pi->low_cyl, old_high_cyl, heads, sectors, &old_env) ||
        !pfs_env_blocks(pi->low_cyl, pi->high_cyl, heads, sectors, &new_env) ||
        new_env >= old_env) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_SHR_TOO_SMALL_FMT),
                (unsigned long)new_env);
        return FALSE;
    }

    cluster_buf = (UBYTE *)AllocVec(3 * 512, MEMF_PUBLIC);
    if (!cluster_buf) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_OUT_OF_MEMORY),
                (unsigned long)(3 * 512));
        return FALSE;
    }
    original_buf = cluster_buf + 512;
    verify_buf   = cluster_buf + 1024;

    /* ---- Phase 1: Inhibit FIRST, then read the flushed rootblock ---- */
    PFS_SPROG(GS(MSG_PFS_FLUSHING_CACHE));
    if (!pfs_inhibit(pi, inh_name, sizeof(inh_name), &did_inhibit, err_buf))
        goto done;

    PFS_SPROG(GS(MSG_PFS_READING_ROOTBLOCK));
    if (!BlockDev_ReadBlock(bd, part_abs, cluster_buf)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_CANNOT_READ_ROOTBLOCK),
                (unsigned long)part_abs);
        goto done;
    }
    memcpy(original_buf, cluster_buf, 512);
    {
        ULONG disktype = pfs_getl(cluster_buf, PFS_RB_DISKTYPE);
        if (disktype != PFS_ID_PFS1 && disktype != PFS_ID_PFS2) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_NOT_ROOTBLOCK),
                    (unsigned long)disktype,
                    (unsigned long)PFS_ID_PFS1,
                    (unsigned long)PFS_ID_PFS2);
            goto done;
        }
    }
    UWORD rblkcluster      = pfs_getw(cluster_buf, PFS_RB_RBLKCLUSTER);
    UWORD reserved_blksize = pfs_getw(cluster_buf, PFS_RB_RESERVED_BLKSIZE);
    if (rblkcluster == 0 || reserved_blksize < 512 ||
        (reserved_blksize % 512) != 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_UNEXPECTED_BLKSIZE),
                (unsigned)reserved_blksize);
        goto done;
    }

    idx_buf = (UBYTE *)AllocVec(reserved_blksize, MEMF_PUBLIC | MEMF_CLEAR);
    bm_buf  = (UBYTE *)AllocVec(reserved_blksize, MEMF_PUBLIC | MEMF_CLEAR);
    if (!idx_buf || !bm_buf) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_OUT_OF_MEMORY),
                (unsigned long)reserved_blksize);
        goto done;
    }
    n_phys = (ULONG)reserved_blksize / 512;

    {
        ULONG options      = pfs_getl(cluster_buf, PFS_RB_OPTIONS);
        ULONG lastreserved = pfs_getl(cluster_buf, PFS_RB_LASTRESERVED);
        ULONG blocksfree   = pfs_getl(cluster_buf, PFS_RB_BLOCKSFREE);
        ULONG cur_disksize = pfs_getl(cluster_buf, PFS_RB_DISKSIZE);
        ULONG roving       = pfs_getl(cluster_buf, PFS_RB_ROVING);

        /* ---- Phase 4: sizes ----
           The rootblock's disksize is checked, not trusted: with
           MODE_SIZEFIELD clear it may be 0 or stale, and a value smaller
           than the real volume made the gate below skip blocks the handler
           had allocated - the shrink then cut them off. */
        if (!pfs_size_ok(options, cur_disksize, old_env, err_buf))
            goto done;
        cur_disksize = old_env;
        ULONG new_disksize = new_env;
        ULONG delta_blocks = old_env - new_env;
        ULONG bitmapstart  = lastreserved + 1;

        if (bitmapstart >= cur_disksize || new_disksize <= bitmapstart + 1) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_SHR_TOO_SMALL_FMT),
                    (unsigned long)new_disksize);
            goto done;
        }
        if (blocksfree > cur_disksize) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_METADATA_CORRUPT),
                    (unsigned long)blocksfree, (unsigned long)cur_disksize,
                    pi->drive_name);
            goto done;
        }
        if (blocksfree < delta_blocks) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_SHR_FREECOUNT_FMT),
                    (unsigned long)blocksfree, (unsigned long)delta_blocks);
            goto done;
        }

        ULONG longsperbmb = (ULONG)(reserved_blksize / 4) - 3;
        ULONG bm_coverage = longsperbmb * 32;
        ULONG idxperblk   = longsperbmb;
        ULONG old_user    = cur_disksize - bitmapstart;
        ULONG new_user    = new_disksize - bitmapstart;
        ULONG old_num_bmb = (old_user + bm_coverage - 1) / bm_coverage;
        ULONG new_num_bmb = (new_user + bm_coverage - 1) / bm_coverage;
        ULONG old_num_idxb = (old_num_bmb + idxperblk - 1) / idxperblk;
        ULONG max_idx     = (options & PFS_MODE_SUPERINDEX)
                            ? (ULONG)PFS_MAX_BITMAPINDEX : 5UL;
        if (old_num_idxb > max_idx) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_SUPERINDEX), (unsigned long)options);
            goto done;
        }

        /* ---- Phase 5a: TAIL-FREE GATE over [new_disksize, cur_disksize) */
        PFS_SPROG(GS(MSG_PFS_PROG_SHR_VERIFY));
        {
            ULONG seq_lo  = (new_disksize - bitmapstart) / bm_coverage;
            ULONG cur_idx = 0xFFFFFFFFUL;
            BOOL  idx_absent = FALSE;
            for (ULONG seq = seq_lo; seq < old_num_bmb; seq++) {
                ULONG ii = seq / idxperblk;
                if (ii != cur_idx) {
                    ULONG inr = pfs_getl(cluster_buf,
                                         PFS_RB_BITMAPINDEX + 4 * ii);
                    cur_idx = ii;
                    idx_absent = (inr == 0);
                    if (!idx_absent) {
                        if (!pfs_read_cluster(bd,
                                (part_lbase + inr) * phys_per_lblock,
                                idx_buf, n_phys)) {
                            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_READ_FMT),
                                    (unsigned long)inr);
                            goto done;
                        }
                        if (pfs_getw(idx_buf, 0) != PFS_BMIBLKID) {
                            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT),
                                    (unsigned long)inr);
                            goto done;
                        }
                    }
                }
                if (idx_absent) continue;          /* untouched = free */
                ULONG bmnr = pfs_getl(idx_buf, 12 + 4 * (seq % idxperblk));
                if (bmnr == 0) continue;           /* untouched = free */
                if (!pfs_read_cluster(bd, (part_lbase + bmnr) * phys_per_lblock,
                                      bm_buf, n_phys)) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_READ_FMT),
                            (unsigned long)bmnr);
                    goto done;
                }
                if (pfs_getw(bm_buf, 0) != PFS_BMBLKID ||
                    pfs_getl(bm_buf, 8) != seq) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT),
                            (unsigned long)bmnr);
                    goto done;
                }
                for (ULONG m = 0; m < longsperbmb; m++) {
                    ULONG b0 = bitmapstart + (seq * longsperbmb + m) * 32;
                    if (b0 >= cur_disksize) break;
                    ULONG v = pfs_getl(bm_buf, 12 + 4 * m);
                    if (v == 0xFFFFFFFFUL) continue;
                    for (ULONG k = 0; k < 32; k++) {
                        ULONG blk = b0 + k;
                        if (blk >= cur_disksize) break;
                        if (blk < new_disksize) continue;
                        if (!(v & (1UL << (31u - k)))) {
                            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_SHR_TAIL_USED_FMT),
                                    (unsigned long)blk);
                            goto done;
                        }
                    }
                }
            }
        }

        /* NOTE 2026-07-20: an earlier version SEALED (marked allocated) the
           last kept bitmap block's out-of-range bits here.  DELIBERATELY
           REMOVED after the grow/shrink fuzz loop exposed the asymmetry:
           real pfs3 never seals (NewBitmapBlock inits all-free and the
           allocator bounds every hit with "blocknr >= numblocks", verified
           in pfs3aio allocation.c), and PFS grow did not unseal - so a
           shrink-then-grow left the re-added region permanently
           unallocatable with blocksfree disagreeing with the bitmap.
           Out-of-range bits now stay free, exactly like a freshly formatted
           pfs3 volume; PFS_GrowPartition additionally REPAIRS volumes that
           were sealed by the old shrink (see its unseal pass). */

        /* ---- Phase 6: update the rootblock sector, write it ONCE ----
           MODE_SIZEFIELD is cleared in the same write, exactly like the
           grow: the live handler's dg_TotalSectors still reflects the OLD
           RDB until reboot, so the mount-time "disksize == dg_TotalSectors"
           check must be disarmed. */
        PFS_SPROG(GS(MSG_PFS_PROG_SHR_ROOT));
        pfs_setl(cluster_buf, PFS_RB_DISKSIZE, new_disksize);
        pfs_setl(cluster_buf, PFS_RB_BLOCKSFREE, blocksfree - delta_blocks);
        if (roving / longsperbmb >= new_num_bmb)
            pfs_setl(cluster_buf, PFS_RB_ROVING, 0);
        pfs_setl(cluster_buf, PFS_RB_OPTIONS,
                 options & ~(ULONG)PFS_MODE_SIZEFIELD);

        if (!pfs_commit_root(bd, part_abs, cluster_buf, original_buf,
                             verify_buf)) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_PFS_CANNOT_WRITE), pi->drive_name);
            goto done;
        }
        /* committed; on success err_buf is empty (no warning to give) */
        err_buf[0] = '\0';
        ok = TRUE;
    }

done:
    if (did_inhibit)
        Inhibit((STRPTR)inh_name, DOSFALSE);
    if (cluster_buf)  FreeVec(cluster_buf);
    if (idx_buf)      FreeVec(idx_buf);
    if (bm_buf)       FreeVec(bm_buf);
    return ok;
#undef PFS_SPROG
}
