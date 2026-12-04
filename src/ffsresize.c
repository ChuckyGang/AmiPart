/*
 * ffsresize.c - EXPERIMENTAL: grow an FFS/OFS filesystem to cover an
 *               extended partition cylinder range.
 *
 * Only growing is supported (never shrinking).
 * Supports DOS\0 through DOS\7 (OFS, FFS, IntlOFS, IntlFFS, DCOFS, DCFFS
 * and variants) - they all share the same on-disk bitmap structure.
 * Supports FS block sizes of 512 or 1024 bytes (DE_SECSPERBLK = 1 or 2
 * with a 512-byte device sector).
 *
 * Block-unit conventions used throughout this file:
 *   - "FS block"     = logical filesystem block; size = eff_bsz bytes.
 *                      All numbers stored in the boot, root, bm, and ext
 *                      blocks (bb[2], root_blk, bm_pages[], bm_ext) are
 *                      FS-block numbers relative to the partition start.
 *   - "device block" = the unit BlockDev_ReadBlock/WriteBlock operates on
 *                      (typically 512 bytes).  part_abs and all values
 *                      passed to BlockDev_* are device-block numbers.
 *   - Translation:   device_blk_for(fs_blk) = part_abs + fs_blk * spb.
 *                    spb = pi->sectors_per_block (1 for 512-byte FS,
 *                    2 for 1024-byte FS).  One FS-block I/O issues spb
 *                    consecutive device-block I/Os via the helpers below.
 *
 * Algorithm:
 *   1. Read + validate the partition boot block -> locate root block.
 *   2. Read + validate the root block -> locate the bitmap chain.
 *   3. Update the last existing bitmap block: mark newly-available blocks
 *      (those that were beyond old_size but within the last bm block's
 *      range) as free.
 *   4. Create new bitmap blocks for ranges beyond the old bitmap coverage,
 *      placed at their natural position (bm_index * blocks_per_bm_block).
 *   5. Append the new bm block numbers to the root bm_pages[] array or
 *      into the bm_ext chain.  A single new bm_ext block is allocated in
 *      the new partition space if the existing chain has no free slots.
 *   6. Recompute and write the root block.
 *
 * Limitations of this experimental version:
 *   - FS block sizes other than 512 / 1024 are refused.
 *   - If more than one new bm_ext block would be needed the operation is
 *     refused (this covers any practical grow on a partition up to ~4 GB).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <proto/exec.h>
#include <dos/dos.h>
#include <proto/dos.h>

#include "clib.h"
#include "rdb.h"
#include "rdbbe.h"
#include "ffsresize.h"
#include "shrinkinfo.h"
#include "locale_support.h"

/* ------------------------------------------------------------------ */
/* AmigaDOS constants                                                   */
/* ------------------------------------------------------------------ */

#define T_SHORT         2UL
/* ST_ROOT (1) is defined by dos/dosextens.h via proto/dos.h */
#define BM_VALID        0xFFFFFFFFUL

/* Root-block long-word offsets.
   Layout from moredos.i; positions counted from END-of-block are computed
   from nlongs at run time (works for both 128-long and 256-long blocks): */
#define RL_TYPE         0
/* L[1] = rb_OwnKey   = always 0 (FFS checks this; non-zero -> RootCorrupt) */
/* L[2] = rb_SeqNum   = always 0 */
/* L[3] = rb_HTSize   = nlongs - 56 (72 for 512-byte, 200 for 1024-byte)   */
/* L[4] = rb_Nothing1 = always 0 (FFS checks this; non-zero -> RootCorrupt) */
#define RL_CHKSUM       5
#define RL_HT_START     6                       /* L[6..] hash table */
#define RL_HT_SIZE(nl)  ((nl) - 56)             /* hash table entry count */
#define RL_BM_FLAG(nl)  ((nl) - 50)             /* bm_flag (78 / 206)  */
#define RL_BM_PAGES(nl) ((nl) - 49)             /* bm_pages[] start (79 / 207) */
#define RL_BM_EXT(nl)   ((nl) - 24)             /* bm_ext (104 / 232) */
#define RL_PARENT(nl)   ((nl) - 3)              /* rb_Parent (125 / 253) */
#define RL_SEC_TYPE(nl) ((nl) - 1)              /* sec_type (127 / 255) */

/* Boot block long-word offsets */
#define BL_DOSTYPE      0
#define BL_ROOT_BLK     2

/* Bitmap chain limits */
#define ROOT_BM_MAX     25   /* bm_pages[] slots in root block (fixed) */
#define EXT_BM_MAX(nl)  ((nl) - 1)  /* bm pointer slots per ext block;
                                       last long = next ext block or 0 */
#define MAX_EXT_CHAIN   32   /* maximum ext blocks we'll follow */
/* Worst-case ext-pointer count, for sizing static buffers - assumes
   1024-byte blocks (nlongs = 256, slots/ext = 255). */
#define EXT_BM_MAX_MAX  255

/* ------------------------------------------------------------------ */
/* FS-block I/O helpers - translate one FS-block I/O into spb device  */
/* block I/Os of bd->block_size bytes each.                            */
/* ------------------------------------------------------------------ */
/* All FFS metadata this engine touches (boot/root/bitmap/bm-ext blocks)
   is an array of big-endian longwords on disk.  The two I/O helpers
   below swab the whole block at the boundary (a no-op on the Amiga),
   so all engine code operates on native values on any host.  Byte
   regions inside the blocks (volume name, boot code) are only ever
   copied, never interpreted, and an untouched longword swaps back to
   its original bytes on write. */

static BOOL read_fs_block(struct BlockDev *bd, ULONG part_abs, ULONG fs_blk,
                          ULONG spb, void *buf)
{
    UBYTE *p   = (UBYTE *)buf;
    ULONG  abs = part_abs + fs_blk * spb;
    ULONG  bsz = bd->block_size > 0 ? bd->block_size : 512;
    ULONG  i;
    for (i = 0; i < spb; i++) {
        if (!BlockDev_ReadBlock(bd, abs + i, p + i * bsz))
            return FALSE;
    }
    BE32_SWAB_BUF(buf, (spb * bsz) / 4);
    return TRUE;
}

static BOOL write_fs_block(struct BlockDev *bd, ULONG part_abs, ULONG fs_blk,
                           ULONG spb, const void *buf)
{
    UBYTE *p   = (UBYTE *)buf;   /* swabbed in place, restored below */
    ULONG  abs = part_abs + fs_blk * spb;
    ULONG  bsz = bd->block_size > 0 ? bd->block_size : 512;
    ULONG  i;
    BOOL   ok  = TRUE;
    BE32_SWAB_BUF(p, (spb * bsz) / 4);
    for (i = 0; i < spb; i++) {
        if (!BlockDev_WriteBlock(bd, abs + i, p + i * bsz)) {
            ok = FALSE;
            break;
        }
    }
    BE32_SWAB_BUF(p, (spb * bsz) / 4);   /* caller's buffer stays native */
    return ok;
}

/* FFS bitmap bit macros.
   FFS uses LSB-first within each longword: bit 0 = lowest block, bit 31 =
   highest (ADF spec / ADFlib adfIsBlockFree: 1 << (blockNr % 32) - and
   amitools writes the same, verified against an xdftool-formatted volume).
   NOTE 2026-07-20: this was MSB-first for a long time, which never hurt
   the grow path only because it sets bm_flag=0 and FFS rebuilds the whole
   bitmap from the directory tree at the next mount - but FFS_ShrinkInfo()
   below actually TRUSTS these bits, so the order is load-bearing now.
   (SFS and PFS3 really are MSB-first; each per its own source.)
   off = block offset within the bm block's coverage range.
   bm block's L[0] = checksum; bitmap data starts at L[1]. */
#define BM_BIT(off)       ((unsigned)(off) % 32u)
#define BM_TESTFREE(b,off) ((b)[1u + (unsigned)(off)/32u] &   (1UL << BM_BIT(off)))
#define BM_SETFREE(b,off)  ((b)[1u + (unsigned)(off)/32u] |=  (1UL << BM_BIT(off)))
#define BM_SETUSED(b,off)  ((b)[1u + (unsigned)(off)/32u] &= ~(1UL << BM_BIT(off)))

/* ------------------------------------------------------------------ */

BOOL FFS_IsSupportedType(ULONG dostype)
{
    return (dostype & 0xFFFFFF00UL) == 0x444F5300UL &&
           (dostype & 0xFFUL) <= 7;
}

/* AmigaDOS block checksum: sum of all longs must be 0.
   Returns the value to store in the checksum field. */
static ULONG ffs_checksum(const ULONG *buf, ULONG nlongs)
{
    ULONG sum = 0, i;
    for (i = 0; i < nlongs; i++) sum += buf[i];
    return (ULONG)(-(LONG)sum);
}

/* ------------------------------------------------------------------ */
/* Helpers shared by grow, shrink and the shrink report                 */
/* ------------------------------------------------------------------ */

/* Append to an engine message (err_buf holds ENGINE_ERRBUF_SIZE bytes). */
static void ffs_msg_append(char *err_buf, const char *text)
{
    ULONG len = (ULONG)strlen(err_buf);
    if (len + 1 < ENGINE_ERRBUF_SIZE)
        snprintf(err_buf + len, ENGINE_ERRBUF_SIZE - len, "%s", text);
}

/* A block number taken from the disk may only be used when it lies inside
   the volume and outside the reserved (boot) blocks. */
static BOOL ffs_ptr_ok(ULONG p, ULONG reserved, ULONG blocks)
{
    return (p >= reserved && p < blocks) ? TRUE : FALSE;
}

/* Where the filesystem itself puts the root (init.asm):
   RootKey = (Reserved + HighestBlock) / 2, HighestBlock = blocks - 1.
   Every place that looks for or writes a root uses this one formula. */
static ULONG ffs_root_key(ULONG reserved, ULONG blocks)
{
    return (reserved + blocks - 1) / 2;
}

/* A root block with a correct checksum? */
static BOOL ffs_is_root(const ULONG *buf, ULONG nlongs)
{
    return (buf[RL_TYPE] == T_SHORT &&
            buf[RL_SEC_TYPE(nlongs)] == (ULONG)ST_ROOT &&
            ffs_checksum(buf, nlongs) == 0) ? TRUE : FALSE;
}

/* The Amiga boot block is 1024 bytes (two 512-byte device blocks) whatever
   the FS block size is; its checksum covers exactly those 256 longs.  With
   one reserved 512-byte block only that block belongs to it.  bb must hold
   BOOT_LONGS longs; it is native-endian in memory like every other block. */
#define BOOT_LONGS 256
static ULONG ffs_boot_secs(ULONG reserved, ULONG spb)
{
    return (reserved * spb >= 2) ? 2 : 1;
}

static BOOL ffs_boot_read(struct BlockDev *bd, ULONG part_abs, ULONG secs,
                          ULONG *bb)
{
    ULONG i;
    memset(bb, 0, BOOT_LONGS * 4);
    for (i = 0; i < secs; i++)
        if (!BlockDev_ReadBlock(bd, part_abs + i, (UBYTE *)bb + i * 512))
            return FALSE;
    BE32_SWAB_BUF(bb, BOOT_LONGS);
    return TRUE;
}

/* Sum with end-around carry over the whole boot block.  A boot block with
   a correct checksum sums to 0xFFFFFFFF. */
static ULONG ffs_boot_sum(const ULONG *bb)
{
    ULONG sum = 0, i;
    for (i = 0; i < BOOT_LONGS; i++) {
        ULONG prev = sum;
        sum += bb[i];
        if (sum < prev) sum++;
    }
    return sum;
}

/* Store the root block number in bb[2] and write the boot block back.  The
   checksum is renewed only when it was correct before: a boot block that
   was never checksummed (a plain formatted hard disk partition) must not
   suddenly look like a bootable one. */
static BOOL ffs_boot_set_root(struct BlockDev *bd, ULONG part_abs, ULONG secs,
                              ULONG *bb, ULONG new_root)
{
    BOOL had_sum = (ffs_boot_sum(bb) == 0xFFFFFFFFUL) ? TRUE : FALSE;
    BOOL ok = TRUE;
    ULONG i;
    bb[BL_ROOT_BLK] = new_root;
    if (had_sum) {
        bb[1] = 0;
        bb[1] = ~ffs_boot_sum(bb);
    }
    BE32_SWAB_BUF(bb, BOOT_LONGS);
    for (i = 0; i < secs; i++)
        if (!BlockDev_WriteBlock(bd, part_abs + i, (UBYTE *)bb + i * 512)) {
            ok = FALSE;
            break;
        }
    BE32_SWAB_BUF(bb, BOOT_LONGS);
    return ok;
}

/* Find the root block of a volume of 'blocks' FS blocks.
   The handler looks only at ffs_root_key(); so do we.  bb[2] of the boot
   block is consulted only when no root is found there (a volume that is
   not the size of its partition), and reported in *alt_blk when it names
   a SECOND valid root block: one of the two is stale, and the caller has
   to find out which before it changes anything.
   Returns FALSE only on a read error at the computed position.  On TRUE
   root_buf holds the chosen block (or the block at the computed position
   when no root was found - the caller's type/checksum tests then give the
   message) and *root_blk its number. */
static BOOL ffs_find_root(struct BlockDev *bd, ULONG part_abs, ULONG spb,
                          ULONG nlongs, ULONG reserved, ULONG blocks,
                          ULONG stored, ULONG *root_buf, ULONG *scr,
                          ULONG *root_blk, ULONG *alt_blk)
{
    ULONG calc = ffs_root_key(reserved, blocks);
    BOOL  st_ok = FALSE;

    *root_blk = calc;
    *alt_blk  = 0;
    if (!read_fs_block(bd, part_abs, calc, spb, root_buf))
        return FALSE;
    if (stored != calc && ffs_ptr_ok(stored, reserved, blocks) &&
        read_fs_block(bd, part_abs, stored, spb, scr))
        st_ok = ffs_is_root(scr, nlongs);
    if (ffs_is_root(root_buf, nlongs)) {
        if (st_ok) *alt_blk = stored;
    } else if (st_ok) {
        memcpy(root_buf, scr, nlongs * 4);
        *root_blk = stored;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Undo journal.  Every write that lands on a block the OLD volume     */
/* still uses goes through ffs_jwrite(): the block's current content   */
/* is saved first and written back if the operation fails before its   */
/* commit point.  Writes to blocks that are free in the old volume, or */
/* beyond its end, need no journal.                                     */
/* ------------------------------------------------------------------ */
struct FfsUndo {
    ULONG   n, cap;
    ULONG  *blk;
    ULONG **copy;
};

static BOOL ffs_undo_init(struct FfsUndo *u, ULONG cap)
{
    u->n = 0; u->cap = cap;
    u->blk  = (ULONG *)AllocVec(cap * sizeof(ULONG), MEMF_PUBLIC | MEMF_CLEAR);
    u->copy = (ULONG **)AllocVec(cap * sizeof(ULONG *), MEMF_PUBLIC | MEMF_CLEAR);
    return (u->blk && u->copy) ? TRUE : FALSE;
}

static void ffs_undo_free(struct FfsUndo *u)
{
    ULONG i;
    if (u->copy) {
        for (i = 0; i < u->n; i++)
            if (u->copy[i]) FreeVec(u->copy[i]);
        FreeVec(u->copy);
    }
    if (u->blk) FreeVec(u->blk);
    u->blk = NULL; u->copy = NULL; u->n = 0;
}

/* Save the block (unless this run saved it already), then write it.
   FALSE = nothing was saved or the write failed; a failed write stays in
   the journal so that the rollback repairs a half-written block. */
static BOOL ffs_jwrite(struct FfsUndo *u, struct BlockDev *bd, ULONG part_abs,
                       ULONG spb, ULONG eff_bsz, ULONG blk, const ULONG *buf)
{
    ULONG i;
    for (i = 0; i < u->n; i++)
        if (u->blk[i] == blk) break;
    if (i == u->n) {
        ULONG *c;
        if (!u->blk || !u->copy || u->n >= u->cap) return FALSE;
        c = (ULONG *)AllocVec(eff_bsz, MEMF_PUBLIC);
        if (!c) return FALSE;
        if (!read_fs_block(bd, part_abs, blk, spb, c)) {
            FreeVec(c);
            return FALSE;
        }
        u->blk[u->n]  = blk;
        u->copy[u->n] = c;
        u->n++;
    }
    return write_fs_block(bd, part_abs, blk, spb, buf);
}

/* Write every saved block back, newest first.  FALSE = at least one could
   not be restored. */
static BOOL ffs_undo_rollback(struct FfsUndo *u, struct BlockDev *bd,
                              ULONG part_abs, ULONG spb)
{
    BOOL  ok = TRUE;
    ULONG i;
    for (i = u->n; i > 0; i--)
        if (!write_fs_block(bd, part_abs, u->blk[i - 1], spb, u->copy[i - 1]))
            ok = FALSE;
    return ok;
}

/* ------------------------------------------------------------------ */
/* Root directory entries.                                              */
/*                                                                      */
/* FFS v40 (exinfo.asm:682, 1024) lists an entry only when its          */
/* fhb_Parent equals the key of the directory being read, so moving the */
/* root means rewriting the parent field of every header block on the   */
/* root's hash chains (one level; deeper entries have another parent).  */
/*                                                                      */
/* FFS_RP_VERIFY  read only: every entry must be readable, a T_SHORT    */
/*                header with its own key and a correct checksum inside */
/*                [lo,hi), and name 'parent' as its parent; no chain    */
/*                may loop.  Run BEFORE the first write of a resize.    */
/* FFS_RP_WRITE   set the parent field to 'parent' on the first 'limit' */
/*                entries (0 = all); stop at the first error.           */
/* FFS_RP_FORCE   like WRITE, but carry on past errors and count them   */
/*                in *skipped (a chain cannot be followed past a block  */
/*                that cannot be read).                                 */
/* *count = entries dealt with; *bad_blk / *why describe the error.     */
/* ------------------------------------------------------------------ */
#define FFS_RP_VERIFY 0
#define FFS_RP_WRITE  1
#define FFS_RP_FORCE  2

#define FFS_RPE_READ   1
#define FFS_RPE_HEADER 2
#define FFS_RPE_CHKSUM 3
#define FFS_RPE_PARENT 4
#define FFS_RPE_LOOP   5
#define FFS_RPE_RANGE  6
#define FFS_RPE_WRITE  7

static BOOL ffs_reparent(struct BlockDev *bd, ULONG part_abs, ULONG spb,
                         ULONG nlongs, const ULONG *root_buf, ULONG *scr,
                         ULONG lo, ULONG hi, int mode, ULONG parent,
                         ULONG limit, ULONG *count, ULONG *skipped,
                         ULONG *bad_blk, int *why)
{
    ULONG FHB_PARENT    = nlongs - 3;     /* vfhb_Parent    EQU -12 from end */
    ULONG FHB_HASHCHAIN = nlongs - 4;     /* vfhb_HashChain EQU -16 from end */
    ULONG ht_size       = RL_HT_SIZE(nlongs);
    ULONG ht_i, done = 0, skip = 0;
    int   err = 0;
    ULONG errblk = 0;

    for (ht_i = 0; ht_i < ht_size && !err; ht_i++) {
        ULONG blkno = root_buf[RL_HT_START + ht_i];
        /* Brent's cycle search: 'mark' is an entry seen earlier on this
           chain; meeting it again means the chain loops. */
        ULONG mark = 0, power = 1, lam = 0;
        while (blkno != 0) {
            ULONG next;
            int   e = 0;
            if (limit != 0 && done >= limit) break;
            if (blkno == mark)                          e = FFS_RPE_LOOP;
            else if (!ffs_ptr_ok(blkno, lo, hi))        e = FFS_RPE_RANGE;
            else if (!read_fs_block(bd, part_abs, blkno, spb, scr))
                                                        e = FFS_RPE_READ;
            else if (scr[0] != T_SHORT || scr[1] != blkno)
                                                        e = FFS_RPE_HEADER;
            else if (mode == FFS_RP_VERIFY &&
                     ffs_checksum(scr, nlongs) != 0)    e = FFS_RPE_CHKSUM;
            else if (mode == FFS_RP_VERIFY &&
                     scr[FHB_PARENT] != parent)         e = FFS_RPE_PARENT;
            if (e) {
                if (mode == FFS_RP_FORCE) { skip++; break; }  /* next chain */
                err = e; errblk = blkno;
                break;
            }
            next = scr[FHB_HASHCHAIN];
            /* (a wrong checksum here = a write of this block that failed
               part-way on an earlier pass: written again) */
            if (mode != FFS_RP_VERIFY &&
                (scr[FHB_PARENT] != parent ||
                 ffs_checksum(scr, nlongs) != 0)) {
                scr[FHB_PARENT] = parent;
                scr[RL_CHKSUM]  = 0;
                scr[RL_CHKSUM]  = ffs_checksum(scr, nlongs);
                if (!write_fs_block(bd, part_abs, blkno, spb, scr)) {
                    if (mode == FFS_RP_FORCE) {
                        skip++;
                    } else {
                        err = FFS_RPE_WRITE; errblk = blkno;
                        break;
                    }
                }
            }
            done++;
            if (++lam == power) { mark = blkno; power *= 2; lam = 0; }
            blkno = next;
        }
        if (limit != 0 && done >= limit) break;
    }
    if (count)   *count   = done;
    if (skipped) *skipped = skip;
    if (bad_blk) *bad_blk = errblk;
    if (why)     *why     = err;
    return err ? FALSE : TRUE;
}

/* Text for a failed read-only pass over the root directory. */
static void ffs_reparent_msg(char *err_buf, ULONG blk, int why)
{
    static const char *const what[] = {
        "", "cannot be read", "is not a header block", "has a bad checksum",
        "names another parent directory", "is on a hash chain that loops",
        "lies outside the volume", "cannot be written"
    };
    snprintf(err_buf, ENGINE_ERRBUF_SIZE,
             "Root directory entry at block %lu %s.\n"
             "Nothing was changed - repair the volume first.",
             (unsigned long)blk, what[(why >= 1 && why <= 7) ? why : 0]);
}

/* Collect the bitmap chain: bm_pages[] of the root, then the bm_ext
   chain.  Every block number is range-checked before it is read; a chain
   longer than MAX_EXT_CHAIN blocks or one that visits a block twice is
   refused (nothing here may ever become a write target unchecked).
   bm_list (max_bm_list entries) receives the bitmap block numbers in
   coverage order, ext_blks/ext_used (MAX_EXT_CHAIN entries; ext_used may
   be NULL) the chain itself.  FALSE = err_buf holds the reason. */
static BOOL ffs_read_bm_chain(struct BlockDev *bd, ULONG part_abs, ULONG spb,
                              ULONG nlongs, ULONG reserved, ULONG blocks,
                              const ULONG *root_buf, ULONG *scr,
                              ULONG *bm_list, ULONG max_bm_list,
                              ULONG *bm_count_out,
                              ULONG *ext_blks, ULONG *ext_used,
                              ULONG *ext_count_out, char *err_buf)
{
    ULONG ext_slots = EXT_BM_MAX(nlongs);
    ULONG bm_count = 0, ext_count = 0, i, ext_blk;

    for (i = 0; i < ROOT_BM_MAX; i++) {
        if (root_buf[RL_BM_PAGES(nlongs) + i] == 0) break;
        if (bm_count < max_bm_list)
            bm_list[bm_count++] = root_buf[RL_BM_PAGES(nlongs) + i];
    }
    ext_blk = root_buf[RL_BM_EXT(nlongs)];
    while (ext_blk != 0) {
        BOOL loop = FALSE;
        for (i = 0; i < ext_count; i++)
            if (ext_blks[i] == ext_blk) loop = TRUE;
        if (loop || ext_count >= MAX_EXT_CHAIN) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                     "Bitmap extension chain loops or is longer than %u blocks.",
                     (unsigned)MAX_EXT_CHAIN);
            return FALSE;
        }
        if (!ffs_ptr_ok(ext_blk, reserved, blocks)) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                     "Bitmap pointer %lu lies outside the volume (%lu blocks).",
                     (unsigned long)ext_blk, (unsigned long)blocks);
            return FALSE;
        }
        if (!read_fs_block(bd, part_abs, ext_blk, spb, scr)) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_CANNOT_READ_EXT),
                    (unsigned long)(part_abs + ext_blk * spb));
            return FALSE;
        }
        ext_blks[ext_count] = ext_blk;
        if (ext_used) ext_used[ext_count] = 0;
        for (i = 0; i < ext_slots; i++) {
            if (scr[i] == 0) break;
            if (ext_used) ext_used[ext_count]++;
            if (bm_count < max_bm_list)
                bm_list[bm_count++] = scr[i];
        }
        ext_count++;
        ext_blk = scr[nlongs - 1];
    }
    *bm_count_out  = bm_count;
    *ext_count_out = ext_count;
    return TRUE;
}

/* The first 'need' bitmap block numbers are the ones the volume uses:
   each must lie inside the volume, and none may be the root block. */
static BOOL ffs_check_bm_ptrs(const ULONG *bm_list, ULONG need, ULONG reserved,
                              ULONG blocks, ULONG root_blk, char *err_buf)
{
    ULONG i;
    for (i = 0; i < need; i++)
        if (!ffs_ptr_ok(bm_list[i], reserved, blocks) ||
            bm_list[i] == root_blk) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                     "Bitmap pointer %lu lies outside the volume (%lu blocks).",
                     (unsigned long)bm_list[i], (unsigned long)blocks);
            return FALSE;
        }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* FFS_GrowPartition                                                    */
/*                                                                      */
/* COMMIT POINT: the pass that re-parents the root's directory entries  */
/* (Phase 9b).  Everything before it is either written to blocks the    */
/* old volume does not use (new bitmap/ext blocks, the new root) or     */
/* goes through the undo journal and only ADDS a used mark; a failure   */
/* there restores the journalled blocks and returns FALSE with the old  */
/* volume as it was.  A failure inside the pass is undone entry by      */
/* entry.  Once the pass is complete the function returns TRUE whatever */
/* happens next (a warning is appended to the diagnostic text and sent  */
/* to the progress callback): the old root no longer owns the entries,  */
/* so the caller MUST write the partition table.                        */
/* No used bit of the old volume is ever cleared: the vacated root      */
/* block stays marked used and is reclaimed by the validator, which     */
/* runs anyway because the new root is written with bm_flag = 0.        */
/* ------------------------------------------------------------------ */

BOOL FFS_GrowPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                       const struct PartInfo *pi, ULONG old_high_cyl,
                       ULONG old_blocks_ovr,
                       char *err_buf,
                       FFS_ProgressFn progress_fn, void *progress_ud)
{
#define FFS_PROGRESS(msg) do { if (progress_fn) progress_fn(progress_ud, (msg)); } while(0)
    /* --- all heap pointers null-initialised for single cleanup path --- */
    ULONG *boot_buf    = NULL;
    ULONG *root_buf    = NULL;
    ULONG *bm_buf      = NULL;   /* scratch for one bitmap or ext block  */
    ULONG *bm_blknums  = NULL;   /* flat array of all bm block numbers   */
    BOOL   ok          = FALSE;
    BOOL   did_inhibit = FALSE;
    BOOL   committed   = FALSE;  /* TRUE once the entries name the new root */
    struct FfsUndo undo = { 0, 0, NULL, NULL };
    char   warn[160];            /* first warning after the commit point */
    char   inh_name[36];
    /* Declared (and zeroed) ahead of the three early 'goto done' below: the
       success text at done: reads them. */
    ULONG  part_abs = 0, new_blocks = 0, reserved = 0, new_bm_need = 0;
    ULONG  new_root       = 0;   /* set in Phase 8; used by done: verify */
    ULONG  root_blk       = 0;   /* set in Phase 1; shown in diagnostic  */
    ULONG  nr_bm_blknum   = 0;   /* bm block address covering new_root   */
    ULONG  nr_bm_off      = 0;   /* bit offset of new_root in that block */

    /* --- geometry ---
       heads/sectors come from the DosEnvec and refer to DEVICE sectors.
       spb (sectors_per_block) folds a run of spb device sectors into one
       FS block.  All FFS-internal numbers are in FS-block units. */
    ULONG heads      = pi->heads   > 0 ? pi->heads   : rdb->heads;
    ULONG sectors    = pi->sectors > 0 ? pi->sectors : rdb->sectors;
    ULONG dev_bsz    = (pi->block_size > 0) ? pi->block_size : 512;
    ULONG spb        = (pi->sectors_per_block > 0) ? pi->sectors_per_block : 1;
    ULONG eff_bsz    = dev_bsz * spb;
    ULONG nlongs     = eff_bsz / 4;

    warn[0] = '\0';
    if (heads == 0 || sectors == 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_INVALID_GEOMETRY),
                (unsigned long)heads, (unsigned long)sectors);
        goto done;
    }
    if (dev_bsz != 512) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_ONLY_512_SECTORS),
                (unsigned long)dev_bsz);
        goto done;
    }
    /* FS block size must be a power of two in [512, 16384].
       The block-layout math (RL_* offsets, bpbm, HTSize) scales naturally
       to any of these sizes.  Sizes >1024 are less common in the wild -
       the standard Amiga BootBlockChecksum convention covers a fixed
       1024-byte area, so a *bootable* partition with larger FS blocks
       may show "Not a DOS disk" until rewritten with a proper boot;
       data-only partitions are unaffected. */
    if (eff_bsz < 512 || eff_bsz > 16384 || (eff_bsz & (eff_bsz - 1)) != 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                GS(MSG_FFS_UNSUPPORTED_BLOCKSIZE),
                (unsigned long)eff_bsz, (unsigned long)spb);
        goto done;
    }

    /* Device-block totals (heads/sectors are device-sectors per cyl/track). */
    part_abs             = pi->low_cyl * heads * sectors;
    ULONG new_dev_blocks = (pi->high_cyl - pi->low_cyl + 1) * heads * sectors;
    /* FS-block totals - FFS rounds down: HighestBlock = total/spb - 1.
       old_blocks_ovr (non-zero) gives the EXACT current FS size in FS blocks,
       used by the partition-clone path where the source's block count is not
       a whole number of destination cylinders (so it can't be expressed as
       old_high_cyl); 0 = derive from old_high_cyl as usual. */
    ULONG old_blocks     = old_blocks_ovr ? old_blocks_ovr
                           : ((old_high_cyl - pi->low_cyl + 1) * heads * sectors / spb);
    new_blocks           = new_dev_blocks / spb;

    /* FS blocks per bitmap block: (nlongs-1)*32
         512-byte FS: 127*32 = 4064
         1024-byte FS: 255*32 = 8160 */
    ULONG bpbm = (nlongs - 1) * 32;

    /* DE_RESERVEDBLKS: number of reserved blocks at start of partition.
       Standard FFS format uses 2.  FFS bitmap bit arithmetic subtracts
       this offset before computing bm_block_index and bit_within_block:
         bm_idx = (block - reserved) / bpbm
         bit    = (block - reserved) % bpbm
       All our bitmap index and offset calculations must use this same
       convention or we mark the WRONG bits, leaving the root block
       incorrectly flagged as free (FFS then clobbers it on first write). */
    reserved = (pi->reserved_blks > 0) ? pi->reserved_blks : 2UL;

    if (old_blocks <= reserved) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                GS(MSG_FFS_PART_TOO_SMALL),
                (unsigned long)old_blocks, (unsigned long)reserved);
        goto done;
    }
    if (new_blocks <= reserved) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                GS(MSG_FFS_NEWPART_TOO_SMALL),
                (unsigned long)new_blocks, (unsigned long)reserved);
        goto done;
    }
    /* A grow must grow: with new <= old the bitmap counts below would wrap
       and "new" blocks would be laid over the existing volume. */
    if (new_blocks <= old_blocks) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                 "New size (%lu blocks) is not larger than the filesystem (%lu blocks).",
                 (unsigned long)new_blocks, (unsigned long)old_blocks);
        goto done;
    }

    /* FFS BitmapCount formula (from init.asm):
       BitmapCount = (BlocksPerBM - 1 + HighestBlock - Reserved) / BlocksPerBM
       where HighestBlock = blocks - 1, all integer (floor) division. */
    ULONG old_bm_need = (bpbm - 2 + old_blocks - reserved) / bpbm;
    new_bm_need       = (bpbm - 2 + new_blocks - reserved) / bpbm;
    ULONG num_new_bm  = new_bm_need - old_bm_need;
    ULONG boot_secs   = ffs_boot_secs(reserved, spb);

    /* --- allocate scratch buffers --- */
    boot_buf = (ULONG *)AllocVec(BOOT_LONGS * 4, MEMF_PUBLIC | MEMF_CLEAR);
    root_buf = (ULONG *)AllocVec(eff_bsz, MEMF_PUBLIC | MEMF_CLEAR);
    bm_buf   = (ULONG *)AllocVec(eff_bsz, MEMF_PUBLIC | MEMF_CLEAR);
    /* flat bm list: ROOT_BM_MAX + MAX_EXT_CHAIN * ext_slots entries max */
    ULONG ext_slots   = EXT_BM_MAX(nlongs);
    ULONG max_bm_list = (ULONG)(ROOT_BM_MAX + MAX_EXT_CHAIN * ext_slots);
    bm_blknums = (ULONG *)AllocVec(max_bm_list * sizeof(ULONG),
                                    MEMF_PUBLIC | MEMF_CLEAR);
    if (!boot_buf || !root_buf || !bm_buf || !bm_blknums ||
        !ffs_undo_init(&undo, 4)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_OUT_OF_MEMORY));
        goto done;
    }

    /* Inhibit the filesystem handler BEFORE any disk reads.
       This ensures we read a fully stable, post-flush snapshot:
       FFS flushes all dirty buffers (including the root block) and
       clears its cache before we read anything.  Any reads we do
       from here on reflect the actual on-disk state with no pending
       FFS writes racing against us.
       If the partition isn't mounted, Inhibit() returns FALSE and we
       continue anyway - direct access to an unmounted partition is safe. */
    DP_SNPRINTF(inh_name, "%s:", pi->drive_name);
    FFS_PROGRESS(GS(MSG_FFS_PROG_INHIBITING));
    did_inhibit = Inhibit((STRPTR)inh_name, DOSTRUE);

    /* ---------------------------------------------------------------- */
    /* Phase 1 - read + validate boot block, get root block number      */
    /* ---------------------------------------------------------------- */
    FFS_PROGRESS(GS(MSG_FFS_PROG_READING_BOOT));

    if (!ffs_boot_read(bd, part_abs, boot_secs, boot_buf)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_CANNOT_READ_BOOT),
                (unsigned long)part_abs);
        goto done;
    }
    if ((boot_buf[BL_DOSTYPE] & 0xFFFFFF00UL) != 0x444F5300UL) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_BOOT_DOSTYPE_MISMATCH),
                (unsigned long)boot_buf[BL_DOSTYPE]);
        goto done;
    }

    ULONG root_blk_stored = boot_buf[BL_ROOT_BLK];
    ULONG alt_root        = 0;   /* a second valid root named by bb[2] */

    /* ---------------------------------------------------------------- */
    /* Phase 2 - read + validate root block                             */
    /* ---------------------------------------------------------------- */
    FFS_PROGRESS(GS(MSG_FFS_PROG_READING_ROOT));

    if (!ffs_find_root(bd, part_abs, spb, nlongs, reserved, old_blocks,
                       root_blk_stored, root_buf, bm_buf,
                       &root_blk, &alt_root)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_CANNOT_READ_ROOT),
                (unsigned long)(part_abs + root_blk * spb),
                (unsigned long)root_blk);
        goto done;
    }
    if (root_buf[RL_TYPE] != T_SHORT || root_buf[RL_SEC_TYPE(nlongs)] != ST_ROOT) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                GS(MSG_FFS_ROOT_WRONG_TYPE),
                (unsigned long)root_buf[RL_TYPE],
                (unsigned long)root_buf[RL_SEC_TYPE(nlongs)],
                (unsigned long)part_abs,
                (unsigned long)root_blk_stored,
                (unsigned long)root_blk,
                (unsigned long)old_blocks,
                (unsigned long)spb);
        goto done;
    }
    {
        ULONG save = root_buf[RL_CHKSUM];
        root_buf[RL_CHKSUM] = 0;
        ULONG csum = ffs_checksum(root_buf, nlongs);
        root_buf[RL_CHKSUM] = save;
        if (csum != save) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_ROOT_CHECKSUM_INVALID),
                    (unsigned long)save, (unsigned long)csum);
            goto done;
        }
    }
    if (root_buf[RL_BM_FLAG(nlongs)] != BM_VALID) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_BITMAP_NOT_VALID),
                (unsigned long)root_buf[RL_BM_FLAG(nlongs)]);
        goto done;
    }

    /* ---------------------------------------------------------------- */
    /* Phase 3 - collect existing bm block numbers into flat array,     */
    /*           track the ext block chain for later rewriting          */
    /* ---------------------------------------------------------------- */
    FFS_PROGRESS(GS(MSG_FFS_PROG_READING_BITMAP));

    ULONG bm_count    = 0;
    /* ext chain info: block numbers and per-block used-slot counts */
    ULONG ext_relblk[MAX_EXT_CHAIN];   /* partition-relative block numbers */
    ULONG ext_used[MAX_EXT_CHAIN];     /* entries used in each ext block   */
    ULONG ext_count   = 0;

    if (!ffs_read_bm_chain(bd, part_abs, spb, nlongs, reserved, old_blocks,
                           root_buf, bm_buf, bm_blknums, max_bm_list,
                           &bm_count, ext_relblk, ext_used, &ext_count,
                           err_buf))
        goto done;

    if (bm_count < old_bm_need) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_BITMAP_CHAIN_SHORT),
                (unsigned long)bm_count, (unsigned long)old_bm_need);
        goto done;
    }

    /* More pointers than the volume's size needs: left behind by an earlier
       grow that stopped after extending the chain (FFS itself only uses the
       first BitmapCount entries, so the volume was fine).  They are not part
       of the bitmap - forget them, or the new pointers would be appended
       after them and the chain would name the wrong blocks. */
    BOOL chain_trimmed = FALSE;
    if (bm_count > old_bm_need) {
        ULONG in_ext   = (old_bm_need > ROOT_BM_MAX) ? old_bm_need - ROOT_BM_MAX : 0;
        ULONG need_ext = (in_ext + ext_slots - 1) / ext_slots;
        for (ULONG i = old_bm_need; i < ROOT_BM_MAX; i++)
            root_buf[RL_BM_PAGES(nlongs) + i] = 0;
        if (need_ext < ext_count) ext_count = need_ext;
        if (ext_count > 0)
            ext_used[ext_count - 1] = in_ext - (ext_count - 1) * ext_slots;
        bm_count      = old_bm_need;
        chain_trimmed = TRUE;
    }

    /* These numbers become read and write targets below. */
    if (!ffs_check_bm_ptrs(bm_blknums, old_bm_need, reserved, old_blocks,
                           root_blk, err_buf))
        goto done;

    /* The flat list (and MAX_EXT_CHAIN) bound what this code can describe. */
    if (new_bm_need > max_bm_list) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_TOO_MANY_EXT),
                (unsigned long)((new_bm_need - ROOT_BM_MAX + ext_slots - 1) / ext_slots),
                (unsigned)MAX_EXT_CHAIN);
        goto done;
    }

    /* ---------------------------------------------------------------- */
    /* Phase 4 - check we can accommodate the new bm block numbers      */
    /* ---------------------------------------------------------------- */

    /* Available slots in the existing chain after the current entries */
    ULONG root_free = (bm_count < ROOT_BM_MAX) ? (ROOT_BM_MAX - bm_count) : 0;
    ULONG last_ext_free = 0;
    if (ext_count > 0)
        last_ext_free = ext_slots - ext_used[ext_count - 1];

    ULONG avail_slots = root_free + last_ext_free;

    /* Compute how many new ext blocks are needed to hold the overflow.
       Each new ext block provides ext_slots (nlongs-1) additional pointer slots.
       We support as many new ext blocks as MAX_EXT_CHAIN allows. */
    ULONG num_new_ext = 0;
    BOOL  need_new_ext = FALSE;
    ULONG new_ext_relblk[MAX_EXT_CHAIN];  /* positions of new ext blocks */

    if (num_new_bm > avail_slots) {
        ULONG overflow = num_new_bm - avail_slots;
        num_new_ext = (overflow + ext_slots - 1) / ext_slots;
        need_new_ext = TRUE;
        if (ext_count + num_new_ext > MAX_EXT_CHAIN) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                    GS(MSG_FFS_TOO_MANY_EXT),
                    (unsigned long)num_new_ext, (unsigned)MAX_EXT_CHAIN);
            goto done;
        }
        /* Place new ext blocks one after another immediately after the last
           new bm block (reserved + (new_bm_need-1)*bpbm).  They all land
           within that bm block's coverage range so Phase 6 marks them used. */
        for (ULONG ei = 0; ei < num_new_ext; ei++) {
            new_ext_relblk[ei] = reserved + (new_bm_need - 1) * bpbm + 1 + ei;
            if (new_ext_relblk[ei] >= new_blocks) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                        GS(MSG_FFS_NO_ROOM_EXT),
                        (unsigned long)ei);
                goto done;
            }
        }
    }

    /* ---------------------------------------------------------------- */
    /* Phase 4b - can the root move to its new position?  Checked here,  */
    /* BEFORE the first write: Phase 8 refuses an occupied target, and a */
    /* refusal after Phases 5-7 would leave their changes on the disk.   */
    /* ---------------------------------------------------------------- */
    {
        ULONG nr = ffs_root_key(reserved, new_blocks);   /* same as Phase 8 */
        if (nr >= reserved && nr != root_blk) {
            BOOL used = FALSE;
            if (nr < old_blocks) {
                /* inside the existing volume: ask its bitmap */
                ULONG bi = (nr - reserved) / bpbm;
                if (bi >= bm_count ||
                    !read_fs_block(bd, part_abs, bm_blknums[bi], spb, bm_buf)) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_READ_BM_RELOC_FAIL),
                            (unsigned long)(bi < bm_count ? bm_blknums[bi] : 0));
                    goto done;
                }
                /* the answer is only as good as the block it comes from */
                if (ffs_checksum(bm_buf, nlongs) != 0) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT),
                            (unsigned long)bm_blknums[bi]);
                    goto done;
                }
                used = !BM_TESTFREE(bm_buf, (nr - reserved) % bpbm);
            } else {
                /* in the added space: only this grow's own blocks live there */
                if (nr >= reserved + old_bm_need * bpbm &&
                    (nr - reserved) % bpbm == 0)
                    used = TRUE;                       /* a new bitmap block */
                for (ULONG ei = 0; ei < num_new_ext; ei++)
                    if (new_ext_relblk[ei] == nr) used = TRUE;
            }
            if (used) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_SHR_TARGET_USED_FMT),
                        (unsigned long)nr);
                goto done;
            }
        }
    }

    /* ---------------------------------------------------------------- */
    /* Phase 4c - read-only pass over the root directory entries.       */
    /* Phase 9b rewrites every one of them; an entry that cannot be     */
    /* read, is damaged or sits on a looping chain must stop the grow   */
    /* HERE, while nothing has been written.  Each entry must also name */
    /* this root as its parent: when the boot block names another valid */
    /* root block (alt_root) that tells the live root from a stale one  */
    /* left by an earlier resize whose partition table was not written. */
    /* ---------------------------------------------------------------- */
    {
        ULONG n_entries = 0, bad = 0;
        int   why = 0;
        if (!ffs_reparent(bd, part_abs, spb, nlongs, root_buf, bm_buf,
                          reserved, old_blocks, FFS_RP_VERIFY, root_blk, 0,
                          &n_entries, NULL, &bad, &why)) {
            ffs_reparent_msg(err_buf, bad, why);
            goto done;
        }
        if (alt_root != 0 && n_entries == 0) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                     "Two root blocks found (%lu from the partition size, %lu in the boot block)\n"
                     "and the volume is empty: cannot tell which one is current.",
                     (unsigned long)root_blk, (unsigned long)alt_root);
            goto done;
        }
    }

    /* (Phase 5, freeing the bits of the added blocks in the last existing
       bitmap block, now runs AFTER the commit point - see below.) */

    /* ---------------------------------------------------------------- */
    /* Phase 6 - create new bm blocks                                   */
    FFS_PROGRESS(GS(MSG_FFS_PROG_WRITING_BM));
    /*                                                                   */
    /* New bm block N (N = old_bm_need .. new_bm_need-1) is placed at   */
    /* partition block N * bpbm (natural position, always in new space). */
    /* ---------------------------------------------------------------- */

    for (ULONG k = 0; k < num_new_bm; k++) {
        ULONG bm_idx    = old_bm_need + k;
        /* Place new bm block at the start of its own coverage range.
           FFS: bm block bm_idx covers reserved+bm_idx*bpbm .. reserved+(bm_idx+1)*bpbm-1.
           Placing abs_blk = reserved+bm_idx*bpbm means:
             - abs_blk is at offset 0 within the block's own coverage range
             - BM_SETUSED(bm_buf,0) correctly marks the bm block itself as used */
        ULONG abs_blk   = reserved + bm_idx * bpbm;  /* partition-relative   */
        ULONG b_start   = reserved + bm_idx * bpbm;  /* first block in range */
        ULONG b_end     = reserved + (bm_idx + 1) * bpbm; /* exclusive        */
        if (b_end > new_blocks) b_end = new_blocks;

        /* record in flat list */
        if (bm_count < max_bm_list)
            bm_blknums[bm_count++] = abs_blk;

        memset(bm_buf, 0, eff_bsz);

        /* Mark all blocks in range as free (bit = 1).
           FFS bit offset: off = b - b_start (= b - reserved - bm_idx*bpbm) */
        for (ULONG b = b_start; b < b_end; b++) {
            ULONG off = b - b_start;
            BM_SETFREE(bm_buf, off);
        }
        /* Mark this bm block itself as used (offset 0 = b_start = abs_blk) */
        BM_SETUSED(bm_buf, 0);

        /* Mark any new ext blocks that fall in this bm block's range as used */
        if (need_new_ext) {
            ULONG ei;
            for (ei = 0; ei < num_new_ext; ei++) {
                if (new_ext_relblk[ei] >= b_start && new_ext_relblk[ei] < b_end) {
                    ULONG off = new_ext_relblk[ei] - b_start;
                    BM_SETUSED(bm_buf, off);
                }
            }
        }

        bm_buf[0] = 0;
        bm_buf[0] = ffs_checksum(bm_buf, nlongs);

        if (!write_fs_block(bd, part_abs, abs_blk, spb, bm_buf)) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_WRITE_NEW_BM_FAIL),
                    (unsigned long)abs_blk,
                    (unsigned long)(part_abs + abs_blk * spb));
            goto done;
        }
    }

    /* ---------------------------------------------------------------- */
    /* Phase 7 - add new bm block numbers to the chain                  */
    /* ---------------------------------------------------------------- */
    FFS_PROGRESS(GS(MSG_FFS_PROG_UPDATING_CHAIN));

    /* The new numbers are bm_blknums[old_bm_need .. new_bm_need-1].
       Fill slots in order: root bm_pages[] first, then last existing ext
       block, then new ext block if needed. */

    {
        ULONG src_idx = old_bm_need;   /* index into bm_blknums[] */
        ULONG added   = 0;

        /* Root bm_pages[] free slots */
        for (ULONG i = bm_count - num_new_bm; i < ROOT_BM_MAX && added < num_new_bm; i++, added++, src_idx++)
            root_buf[RL_BM_PAGES(nlongs) + i] = bm_blknums[src_idx];

        /* Existing last ext block free slots */
        if ((added < num_new_bm || chain_trimmed) && ext_count > 0) {
            if (!read_fs_block(bd, part_abs, ext_relblk[ext_count - 1], spb, bm_buf)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_REREAD_EXT_FAIL),
                        (unsigned long)ext_relblk[ext_count - 1]);
                goto done;
            }
            ULONG slot = ext_used[ext_count - 1];
            while (slot < ext_slots && added < num_new_bm) {
                bm_buf[slot++] = bm_blknums[src_idx++];
                added++;
            }
            while (slot < ext_slots) bm_buf[slot++] = 0;   /* nothing stale after them */
            /* next ext pointer: wire to first new ext block if we created any */
            bm_buf[nlongs - 1] = need_new_ext ? new_ext_relblk[0] : 0;
            /* ext blocks have no checksum field */
            /* In place, inside the old volume: journalled.  The old volume
               only reads its first old_bm_need pointers, so the appended
               ones do not disturb it while the grow is under way. */
            if (!ffs_jwrite(&undo, bd, part_abs, spb, eff_bsz,
                            ext_relblk[ext_count - 1], bm_buf)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_WRITE_UPDATED_EXT_FAIL),
                        (unsigned long)ext_relblk[ext_count - 1]);
                goto done;
            }
        }

        /* New ext blocks (chain as many as needed) */
        if (need_new_ext) {
            ULONG ei;
            for (ei = 0; ei < num_new_ext; ei++) {
                memset(bm_buf, 0, eff_bsz);
                ULONG slot = 0;
                while (slot < ext_slots && added < num_new_bm) {
                    bm_buf[slot++] = bm_blknums[src_idx++];
                    added++;
                }
                /* Chain to next new ext block, or terminate */
                bm_buf[nlongs - 1] = (ei + 1 < num_new_ext) ? new_ext_relblk[ei + 1] : 0;
                /* ext blocks have no checksum field */
                if (!write_fs_block(bd, part_abs, new_ext_relblk[ei], spb, bm_buf)) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_WRITE_NEW_EXT_FAIL),
                            (unsigned long)new_ext_relblk[ei],
                            (unsigned long)(part_abs + new_ext_relblk[ei] * spb));
                    goto done;
                }
            }
            /* Wire the first new ext block into the chain */
            if (ext_count == 0)
                root_buf[RL_BM_EXT(nlongs)] = new_ext_relblk[0];
            /* else: already wired via the last existing ext block's next pointer above */
        }

        /* If we never needed an ext block and there was no existing one,
           clear root's bm_ext field (it should already be 0). */
        if (!need_new_ext && ext_count == 0)
            root_buf[RL_BM_EXT(nlongs)] = 0;
    }

    /* ---------------------------------------------------------------- */
    /* Phase 8 - relocate root block to new_blocks/2 and write it      */
    FFS_PROGRESS(GS(MSG_FFS_PROG_RELOCATING_ROOT));
    /*                                                                   */
    /* After the RDB is updated with new high_cyl, AmigaOS FFS computes */
    /* the root block position as new_blocks/2 from the DosEnvec.  The  */
    /* root must actually live there or the partition shows              */
    /* "Uninitialized".  We move the root in place:                     */
    /*   a) confirm the target block is free (bit=1) in the bitmap,     */
    /*   b) mark the target as used and the old root position as free,  */
    /*   c) write root_buf (already updated with new bm pointers) at    */
    /*      the new position.                                            */
    /* ---------------------------------------------------------------- */

    {
        /* FFS RootKey formula (from init.asm):
           RootKey = (Reserved + HighestBlock) / 2
           where HighestBlock = new_blocks - 1, integer division. */
        new_root = ffs_root_key(reserved, new_blocks);

        /* FFS bitmap convention (bitmap.asm, AllocKeys):
             bm_idx = (block - reserved) / bpbm
             off    = (block - reserved) % bpbm
           Using any other formula selects the WRONG bit. */
        if (new_root < reserved) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_NEWROOT_LT_RESERVED),
                    (unsigned long)new_root, (unsigned long)reserved);
            goto done;
        }
        {
            ULONG bm_idx_nr = (new_root - reserved) / bpbm;

            if (bm_idx_nr >= bm_count) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                        GS(MSG_FFS_NEWROOT_BM_OOR),
                        (unsigned long)bm_idx_nr, (unsigned long)bm_count);
                goto done;
            }
            /* save for Stage 2 verify (after bm_idx_nr validated) */
            nr_bm_blknum = bm_blknums[bm_idx_nr];
            nr_bm_off    = (new_root - reserved) % bpbm;

            /* ALWAYS mark new_root USED - even when new_root == root_blk.
               Phase 6 creates the bm block covering new_root as all-free
               (only bit-0 USED for the bm block itself).  If we only update
               the bitmap when new_root != root_blk, new_root stays FREE and
               FFS allocates it for file data on the first write -> root
               overwritten -> "Uninitialized" after reboot.
               The "is target free?" sanity check is only meaningful when we
               are relocating to a new position; skip it for in-place. */
            if (!read_fs_block(bd, part_abs, bm_blknums[bm_idx_nr], spb, bm_buf)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_READ_BM_RELOC_FAIL),
                        (unsigned long)bm_blknums[bm_idx_nr]);
                goto done;
            }
            /* Never modify a bitmap block whose checksum is wrong: writing
               it back with a fresh checksum would make damaged content look
               valid. */
            if (ffs_checksum(bm_buf, nlongs) != 0) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT),
                        (unsigned long)bm_blknums[bm_idx_nr]);
                goto done;
            }
            {
                ULONG off = (new_root - reserved) % bpbm;
                /* REFUSE an occupied relocation target (2026-07-20).  This
                   used to "supersede" whatever sat at new_root - the fuzz
                   loop proved that corrupts data: a small grow of a well-
                   filled partition computes a new centre that lands on file
                   data, and the old code overwrote that block with the
                   relocated root (fail_it0: sub/f5.bin lost a block).  The
                   old rationale (a stale validator-written bm block at the
                   target) was also unsafe: the on-disk chain still points
                   there, so the validator would rebuild bitmap content
                   over the root.  Same remedy as the shrink: pick a
                   slightly different size.
                   Only blocks of the old volume have a meaningful bit; a
                   target in the added space was checked in Phase 4b. */
                if (new_root != root_blk && new_root < old_blocks &&
                    !BM_TESTFREE(bm_buf, off)) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_SHR_TARGET_USED_FMT),
                            (unsigned long)new_root);
                    goto done;
                }
                BM_SETUSED(bm_buf, off);  /* protect new_root */
            }
            /* The OLD root's bit is NOT freed, here or later: until the
               commit point the old volume is the live one, and a root block
               marked free in its bitmap can be handed out for file data.
               It stays marked used; the validator reclaims it (the new root
               has bm_flag = 0, see below).  Adding a used mark is harmless
               to the old volume, and the block is journalled, so a failure
               puts even that back. */
            bm_buf[0] = 0;
            bm_buf[0] = ffs_checksum(bm_buf, nlongs);
            if (!ffs_jwrite(&undo, bd, part_abs, spb, eff_bsz,
                            bm_blknums[bm_idx_nr], bm_buf)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_WRITE_BM_RELOC_FAIL),
                        (unsigned long)bm_blknums[bm_idx_nr]);
                goto done;
            }
        }

        /* Write root at new_root (or in-place if new_root == root_blk).
           L[1] = rb_OwnKey and L[4] = rb_Nothing1 MUST remain 0.
           FFS restart validation ORs L[1], L[2], L[4] and goes to
           RootCorrupt if any are non-zero (restart.asm:226-229).
           Force both to 0 regardless of what the source root contained - a
           root written by an older buggy version of this code may have had
           non-zero values here, and we must not carry them forward.
           The new disk size comes from the DosEnvec (updated by RDB_Write),
           not from the root block - FFS never reads disk_size from the root.
           bm_flag is set to 0 so FFS runs its validator - see comment below. */
        /* All fields validated by FFS restart.asm - force correct values
           regardless of what the source root contained: */
        root_buf[1]            = 0;            /* rb_OwnKey   must be 0 */
        root_buf[2]            = 0;            /* rb_SeqNum   must be 0 */
        root_buf[4]            = 0;            /* rb_Nothing1 must be 0 */
        root_buf[3]            = RL_HT_SIZE(nlongs); /* rb_HTSize: 72/200 */
        root_buf[RL_PARENT(nlongs)] = 0;       /* rb_Parent   must be 0 for root */
        /* Set bm_flag = 0 (NOT VALID) so FFS runs its own bitmap validator
           after the first reboot with the new DosEnvec.  This avoids the
           stale in-memory bm cache problem: our TD_WRITE64 writes bypass
           FFS's handler cache.  After Inhibit(FALSE), FFS may still hold a
           cached copy of the bm block covering new_root with the FREE bit
           set (from before our write).  If bm_flag=VALID, FFS trusts that
           cached state and allocates new_root for file data on the first
           write -> root overwritten -> "Uninitialized" after next reboot.
           With bm_flag=0, FFS knows the bitmap is invalid and rebuilds it
           from the directory tree.  It marks new_root USED (it found it as
           the root block) and the volume name in L[108] is preserved. */
        root_buf[RL_BM_FLAG(nlongs)] = 0;
        root_buf[RL_CHKSUM]          = 0;
        root_buf[RL_CHKSUM]          = ffs_checksum(root_buf, nlongs);
        /* Inside the old volume the target is a free block or (in-place)
           the old root itself: journalled, so a failure before the commit
           point puts the old content back.  In the added space there is
           nothing to save. */
        if (!((new_root < old_blocks)
              ? ffs_jwrite(&undo, bd, part_abs, spb, eff_bsz, new_root, root_buf)
              : write_fs_block(bd, part_abs, new_root, spb, root_buf))) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_WRITE_ROOT_FAIL),
                    (unsigned long)new_root,
                    (unsigned long)(part_abs + new_root * spb));
            goto done;
        }

        /* Immediate read-back: verify the root was actually written.
           A driver that returns success for TD_WRITE64 but ignores the
           write (common on some IDE/CF setups at byte offsets > 4 GB)
           will be caught here.  If verification fails we skip Phase 9b
           and 9c - no further writes are attempted to avoid writing to
           wrong disk locations. */
        {
            ULONG save_cs = root_buf[RL_CHKSUM];
            if (!read_fs_block(bd, part_abs, new_root, spb, bm_buf)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                        GS(MSG_FFS_ROOT_WRITE_READBACK_FAIL),
                        (unsigned long)(part_abs + new_root * spb));
                goto done;
            }
            if (bm_buf[RL_TYPE]              != T_SHORT       ||
                bm_buf[RL_SEC_TYPE(nlongs)]  != (ULONG)ST_ROOT ||
                bm_buf[RL_CHKSUM]            != save_cs) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                        GS(MSG_FFS_ROOT_WRITE_VERIFY_FAIL),
                        (unsigned long)(part_abs + new_root * spb),
                        inh_name);
                goto done;
            }
        }
    }

    /* ---------------------------------------------------------------- */
    /* Phase 9b - update fhb_Parent in all of root's direct children   */
    FFS_PROGRESS(GS(MSG_FFS_PROG_UPDATING_PARENTS));
    /*                                                                   */
    /* FFS v40 (exinfo.asm:682, 1024) checks:                           */
    /*   cmp.l vfhb_Parent(a0), <current_directory_key>                 */
    /* before including an entry in ExNext / ExAll results.  After root */
    /* relocation, file/dir headers still hold the OLD root block       */
    /* number as their parent field -> FFS skips every entry -> "no      */
    /* files".                                                           */
    /*                                                                   */
    /* Walk root hash table L[6..77] and every hash chain hanging off   */
    /* it; for each valid T_SHORT header block update:                  */
    /*   fhb_Parent  (L[nlongs-3], EQU -12 from end)  = new_root       */
    /* and recompute the block checksum.  We only need to do this for   */
    /* the *direct* children of the root (one level down); deeper       */
    /* entries have a different parent and are unaffected.              */
    /* ---------------------------------------------------------------- */
    /* THIS PASS IS THE COMMIT POINT.  Phase 4c proved every entry      */
    /* readable and sound, so only an I/O error can stop it; the entries */
    /* already changed are then pointed back at the old root and the     */
    /* grow fails with the old volume intact.  Only if that undo fails   */
    /* too do we go forward (best effort) and report success with a      */
    /* warning: most entries then belong to the new root, and the table  */
    /* must follow.                                                      */
    /* ---------------------------------------------------------------- */
    if (new_root != root_blk) {
        ULONG n_done = 0, bad = 0, skipped = 0;
        int   why = 0;
        if (!ffs_reparent(bd, part_abs, spb, nlongs, root_buf, bm_buf,
                          reserved, old_blocks, FFS_RP_WRITE, new_root, 0,
                          &n_done, NULL, &bad, &why)) {
            if (ffs_reparent(bd, part_abs, spb, nlongs, root_buf, bm_buf,
                             reserved, old_blocks, FFS_RP_WRITE, root_blk,
                             n_done + 1, NULL, NULL, NULL, NULL)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                        GS(MSG_FFS_UPDATE_PARENT_FAIL),
                        (unsigned long)bad,
                        (unsigned long)(part_abs + bad * spb));
                goto done;
            }
            (void)ffs_reparent(bd, part_abs, spb, nlongs, root_buf, bm_buf,
                               reserved, old_blocks, FFS_RP_FORCE, new_root, 0,
                               NULL, &skipped, NULL, NULL);
            snprintf(warn, sizeof(warn),
                     "WARNING: %lu root directory entries not updated (block %lu) - check the volume.",
                     (unsigned long)(skipped ? skipped : 1), (unsigned long)bad);
        }
    }
    committed = TRUE;

    /* ================= COMMITTED - nothing below may fail the grow ==== */

    /* ---------------------------------------------------------------- */
    /* Phase 5 (moved here) - free the added blocks' bits in the last   */
    /* EXISTING bitmap block: old_blocks .. min(range end, new_blocks)-1 */
    /* were beyond the old partition end.  Not done before the commit    */
    /* point (the old volume's bitmap is left alone until then), and     */
    /* best effort only: the validator rebuilds the whole bitmap anyway. */
    /* ---------------------------------------------------------------- */
    FFS_PROGRESS(GS(MSG_FFS_PROG_EXTENDING_BM));
    {
        ULONG bm_idx    = old_bm_need - 1;
        /* FFS: bm block bm_idx covers reserved+bm_idx*bpbm .. reserved+(bm_idx+1)*bpbm-1 */
        ULONG range_end = reserved + old_bm_need * bpbm;  /* excl., in partition blocks */
        ULONG free_end  = (range_end < new_blocks) ? range_end : new_blocks;

        if (old_blocks < free_end &&
            read_fs_block(bd, part_abs, bm_blknums[bm_idx], spb, bm_buf) &&
            ffs_checksum(bm_buf, nlongs) == 0) {
            /* Set bits for blocks old_blocks .. free_end-1, except the new
               root when it lies there (Phase 8 marked it used).
               FFS bit offset: off = b - reserved - bm_idx*bpbm */
            for (ULONG b = old_blocks; b < free_end; b++) {
                ULONG off = b - reserved - bm_idx * bpbm;
                if (b != new_root) BM_SETFREE(bm_buf, off);
            }
            bm_buf[0] = 0;
            bm_buf[0] = ffs_checksum(bm_buf, nlongs);
            (void)write_fs_block(bd, part_abs, bm_blknums[bm_idx], spb, bm_buf);
        }
    }

    /* ---------------------------------------------------------------- */
    /* Phase 9 - update boot block bb[2] to point to new_root          */
    FFS_PROGRESS(GS(MSG_FFS_PROG_UPDATING_BOOT));
    /*                                                                   */
    /* Some FFS implementations read the root block number from bb[2]   */
    /* of the partition boot block (the first block of the partition).  */
    /* Writing new_root here costs nothing and eliminates any ambiguity  */
    /* about which root block to use.  boot_buf still holds the boot    */
    /* block data from Phase 1 - we just update the one field and       */
    /* write it back.                                                    */
    /* ---------------------------------------------------------------- */
    /* The checksum covers the 1024-byte boot block, not one FS block,   */
    /* and is only renewed when it was correct (ffs_boot_set_root).      */
    /* After the commit point: a failure is reported as a warning.       */
    if (!ffs_boot_set_root(bd, part_abs, boot_secs, boot_buf, new_root) &&
        !warn[0])
        snprintf(warn, sizeof(warn), GS(MSG_FFS_UPDATE_BOOT_FAIL),
                (unsigned long)part_abs);

    /* ---------------------------------------------------------------- */
    /* Phase 9c - stamp bm_flag=VALID on the OLD root block             */
    /*                                                                   */
    /* After Inhibit(FALSE), FFS restarts using the OLD DosEnvec (RDB   */
    /* is not written yet - new HiCyl is not visible to FFS yet).  FFS  */
    /* computes the root block number from the OLD DosEnvec.  If that   */
    /* old root has bm_flag=0 (e.g. from DiskSalv, a prior failed grow, */
    /* or any other corruption), FFS runs its bitmap validator.          */
    /*                                                                   */
    /* The validator scans all reachable file/dir blocks from the OLD    */
    /* root, marks them USED, and marks EVERYTHING ELSE FREE - including */
    /* new_root, which is not a regular file/dir block referenced from   */
    /* the old directory tree.  After validation: new_root = FREE.      */
    /* FFS then allocates new_root for the next file header written to   */
    /* the partition, which overwrites our new root block and causes     */
    /* "Uninitialized" after reboot.                                     */
    /*                                                                   */
    /* Fix: write bm_flag=0xFFFFFFFF to the old root so FFS treats its  */
    /* bitmap as already validated and skips the validator.  Our Phase 8 */
    /* bitmap (new_root marked USED) is then preserved intact.           */
    /*                                                                   */
    /* Only needed when the root is actually moving (new_root != root).  */
    /* Non-fatal: if the write fails the filesystem structure is still   */
    /* intact; we just log it and continue.                              */
    /* ---------------------------------------------------------------- */
    if (new_root != root_blk) {
        if (read_fs_block(bd, part_abs, root_blk, spb, bm_buf) &&
            bm_buf[0]                   == T_SHORT &&
            bm_buf[RL_SEC_TYPE(nlongs)] == (ULONG)ST_ROOT &&
            bm_buf[RL_BM_FLAG(nlongs)]  != BM_VALID) {
            bm_buf[RL_BM_FLAG(nlongs)] = BM_VALID;
            bm_buf[RL_CHKSUM]          = 0;
            bm_buf[RL_CHKSUM]          = ffs_checksum(bm_buf, nlongs);
            if (!write_fs_block(bd, part_abs, root_blk, spb, bm_buf)) {
                /* Non-fatal: the new filesystem structure is correct.
                   Worst case the FFS validator runs on the old root. */
                if (!warn[0])
                    snprintf(warn, sizeof(warn),
                            GS(MSG_FFS_STAMP_OLDROOT_WARN),
                            (unsigned long)root_blk);
            }
        }
    }

    ok = TRUE;

done:
    /* Failed before the commit point: put back every block of the old
       volume this run wrote to (while the handler is still inhibited).  The
       new bitmap / ext / root blocks lie in space the old volume does not
       use and need no undo. */
    if (!ok && !committed && undo.n > 0) {
        if (!ffs_undo_rollback(&undo, bd, part_abs, spb))
            ffs_msg_append(err_buf,
                "\nWARNING: could not undo all changes - check the volume.");
    }
    ffs_undo_free(&undo);

    /* ------------------------------------------------------------------ */
    /* Two-stage verification: catch FFS-induced corruption               */
    /* Stage 1: verify root is intact while FFS is still inhibited        */
    /* These checks run AFTER the commit point, so what they find is a    */
    /* warning (in 'warn'), never a failed grow: the entries already name */
    /* the new root and the partition table has to be written.            */
    /* ------------------------------------------------------------------ */
    if (ok && !warn[0] && new_root != 0 && bm_buf) {
        if (!read_fs_block(bd, part_abs, new_root, spb, bm_buf)) {
            snprintf(warn, sizeof(warn),
                    GS(MSG_FFS_ROOT_READBACK_PRE_FAIL),
                    (unsigned long)(part_abs + new_root * spb));
        } else {
            ULONG save_cs = bm_buf[RL_CHKSUM];
            bm_buf[RL_CHKSUM] = 0;
            ULONG calc_cs = ffs_checksum(bm_buf, nlongs);
            bm_buf[RL_CHKSUM] = save_cs;
            if (bm_buf[RL_TYPE]              != T_SHORT ||
                bm_buf[1]                    != 0        ||
                bm_buf[4]                    != 0        ||
                bm_buf[RL_SEC_TYPE(nlongs)]  != (ULONG)ST_ROOT) {
                snprintf(warn, sizeof(warn),
                        GS(MSG_FFS_ROOT_CORRUPTED_PHASE9),
                        (unsigned long)(part_abs + new_root * spb),
                        (unsigned long)bm_buf[RL_TYPE],
                        (unsigned long)bm_buf[1],
                        (unsigned long)bm_buf[4],
                        (unsigned long)bm_buf[RL_SEC_TYPE(nlongs)]);
            } else if (calc_cs != save_cs) {
                snprintf(warn, sizeof(warn),
                        GS(MSG_FFS_ROOT_CHECKSUM_PRE_WRONG),
                        (unsigned long)save_cs, (unsigned long)calc_cs,
                        (unsigned long)(part_abs + new_root * spb));
            }
            /* bm_flag is intentionally 0 (validator will run after reboot) */
        }
    }

    FFS_PROGRESS(GS(MSG_FFS_PROG_VERIFY_PRE));
    if (did_inhibit)
        Inhibit((STRPTR)inh_name, DOSFALSE);

    /* Give FFS time to process its message queue and run any validator
       triggered by the restart.  FFS validator is asynchronous - it may
       not run until several scheduler ticks after Inhibit release.
       5 seconds is ample for any partition size on real or emulated hw. */
    if (did_inhibit) {              /* nothing to wait for on an image / unmounted volume */
        FFS_PROGRESS(GS(MSG_FFS_PROG_WAITING_RESUME));
        Delay(250);
    }

    /* ------------------------------------------------------------------ */
    /* Stage 2: verify root is still intact AFTER FFS has resumed         */
    FFS_PROGRESS(GS(MSG_FFS_PROG_VERIFY_POST));
    /* If this fails but Stage 1 passed, Inhibit(FALSE) caused corruption */
    /* ------------------------------------------------------------------ */
    if (ok && !warn[0] && new_root != 0 && bm_buf) {
        if (!read_fs_block(bd, part_abs, new_root, spb, bm_buf)) {
            snprintf(warn, sizeof(warn),
                    GS(MSG_FFS_ROOT_READBACK_POST_FAIL),
                    (unsigned long)(part_abs + new_root * spb));
        } else {
            ULONG save_cs = bm_buf[RL_CHKSUM];
            bm_buf[RL_CHKSUM] = 0;
            ULONG calc_cs = ffs_checksum(bm_buf, nlongs);
            bm_buf[RL_CHKSUM] = save_cs;
            if (bm_buf[RL_TYPE]              != T_SHORT ||
                bm_buf[1]                    != 0        ||
                bm_buf[4]                    != 0        ||
                bm_buf[RL_SEC_TYPE(nlongs)]  != (ULONG)ST_ROOT) {
                snprintf(warn, sizeof(warn),
                        GS(MSG_FFS_ROOT_CORRUPTED_POST),
                        (unsigned long)bm_buf[RL_TYPE],
                        (unsigned long)bm_buf[1],
                        (unsigned long)bm_buf[4],
                        (unsigned long)bm_buf[RL_SEC_TYPE(nlongs)],
                        (unsigned long)(part_abs + new_root * spb));
            } else if (calc_cs != save_cs) {
                snprintf(warn, sizeof(warn),
                        GS(MSG_FFS_ROOT_CHECKSUM_POST_CORRUPT),
                        (unsigned long)save_cs, (unsigned long)calc_cs,
                        (unsigned long)(part_abs + new_root * spb));
            }
            /* bm_flag=0 is expected - FFS will run its validator after reboot */
        }
    }

    /* ------------------------------------------------------------------ */
    /* Stage 2b: verify the bm block covering new_root after Inhibit(FALSE)*/
    /* A bad bm checksum or new_root marked FREE here means FFS will run  */
    /* its validator, which will free new_root -> root overwritten on copy */
    /* ------------------------------------------------------------------ */
    if (ok && !warn[0] && nr_bm_blknum != 0 && bm_buf) {
        if (!read_fs_block(bd, part_abs, nr_bm_blknum, spb, bm_buf)) {
            snprintf(warn, sizeof(warn),
                    GS(MSG_FFS_BM_UNREADABLE_POST),
                    (unsigned long)nr_bm_blknum,
                    (unsigned long)(part_abs + nr_bm_blknum * spb));
        } else {
            ULONG save_cs = bm_buf[0];
            bm_buf[0] = 0;
            ULONG calc_cs = ffs_checksum(bm_buf, nlongs);
            bm_buf[0] = save_cs;
            if (calc_cs != save_cs) {
                snprintf(warn, sizeof(warn),
                        GS(MSG_FFS_BM_CHECKSUM_BAD_POST),
                        (unsigned long)nr_bm_blknum,
                        (unsigned long)save_cs, (unsigned long)calc_cs,
                        (unsigned long)new_root);
            } else if (BM_TESTFREE(bm_buf, nr_bm_off)) {
                snprintf(warn, sizeof(warn),
                        GS(MSG_FFS_BM_NEWROOT_FREE_POST),
                        (unsigned long)nr_bm_blknum,
                        (unsigned long)new_root,
                        (unsigned long)nr_bm_off);
            }
        }
    }

    /* On success, write diagnostic info to err_buf so the caller can
       display it - useful to verify new_root matches FFS expectations. */
    if (ok) {
        /* Count hash table entries (non-zero = files/dirs in root).
           Hash table is L[6..77] (72 entries) in the root block. */
        ULONG ht_entries = 0;
        if (root_buf) {
            /* hash table = longs 6 .. (L-51): 72 entries at 512 bytes, 200 at 1024 */
            for (ULONG i = 0; i < (spb * 512UL) / 4UL - 56UL; i++)
                if (root_buf[6 + i]) ht_entries++;
        }
        snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                GS(MSG_FFS_SUCCESS_DIAG),
                (unsigned long)root_blk,
                (unsigned long)new_root,
                (unsigned long)(part_abs + new_root * spb),
                (unsigned long)part_abs,
                (unsigned long)new_blocks,
                (unsigned long)spb,
                (unsigned long)heads,
                (unsigned long)sectors,
                (unsigned long)reserved,
                (unsigned long)ht_entries,
                (unsigned long)new_bm_need,
                (unsigned long)nr_bm_blknum,
                (unsigned long)nr_bm_off);
        /* A problem found after the commit point: the grow stands (the
           caller writes the partition table), the user is told. */
        if (warn[0]) {
            ffs_msg_append(err_buf, "\n");
            ffs_msg_append(err_buf, warn);
            FFS_PROGRESS(warn);
        }
    }

    if (boot_buf)   FreeVec(boot_buf);
    if (root_buf)   FreeVec(root_buf);
    if (bm_buf)     FreeVec(bm_buf);
    if (bm_blknums) FreeVec(bm_blknums);
    return ok;
}

/* ================================================================== */
/* FFS_ShrinkInfo - READ-ONLY minimum-shrinkable-size scan.            */
/*                                                                     */
/* Walks the same boot->root->bitmap chain as FFS_GrowPartition above  */
/* (same validations, same Inhibit-before-reads rule so the bitmap is  */
/* post-flush current) but only READS: counts allocated blocks and     */
/* finds the highest one.  The root block and the bitmap/ext blocks    */
/* themselves are movable metadata (grow already relocates the root),  */
/* so the shrink floor walks down past them to the highest block a     */
/* SHRINK could NOT move (file data / directories).                    */
/* ================================================================== */

/* Shell sort + binary search for the movable-metadata set (root + bm  */
/* + ext block numbers; a few thousand entries at most).               */
static void ffs_sort_ulongs(ULONG *a, ULONG n)
{
    ULONG gap, i, j, v;
    for (gap = n / 2; gap > 0; gap /= 2)
        for (i = gap; i < n; i++) {
            v = a[i];
            for (j = i; j >= gap && a[j - gap] > v; j -= gap)
                a[j] = a[j - gap];
            a[j] = v;
        }
}

static BOOL ffs_in_sorted(const ULONG *a, ULONG n, ULONG v)
{
    ULONG lo = 0, hi = n;
    while (lo < hi) {
        ULONG mid = lo + (hi - lo) / 2;
        if (a[mid] == v) return TRUE;
        if (a[mid] < v) lo = mid + 1; else hi = mid;
    }
    return FALSE;
}

BOOL FFS_ShrinkInfo(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi, struct ShrinkReport *rep,
                    char *err_buf)
{
    ULONG *boot_buf = NULL, *root_buf = NULL, *bm_buf = NULL;
    ULONG *bm_list  = NULL;   /* bm block numbers in coverage order      */
    ULONG *meta     = NULL;   /* root + bm + ext blocks, sorted          */
    ULONG  bm_count = 0, meta_n = 0;
    BOOL   ok = FALSE, did_inhibit = FALSE;
    char   inh_name[36];

    ULONG heads   = pi->heads   > 0 ? pi->heads   : rdb->heads;
    ULONG sectors = pi->sectors > 0 ? pi->sectors : rdb->sectors;
    ULONG dev_bsz = (pi->block_size > 0) ? pi->block_size : 512;
    ULONG spb     = (pi->sectors_per_block > 0) ? pi->sectors_per_block : 1;
    ULONG eff_bsz = dev_bsz * spb;
    ULONG nlongs  = eff_bsz / 4;

    if (heads == 0 || sectors == 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_INVALID_GEOMETRY),
                (unsigned long)heads, (unsigned long)sectors);
        return FALSE;
    }
    if (dev_bsz != 512) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_ONLY_512_SECTORS), (unsigned long)dev_bsz);
        return FALSE;
    }
    if (eff_bsz < 512 || eff_bsz > 16384 || (eff_bsz & (eff_bsz - 1)) != 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_UNSUPPORTED_BLOCKSIZE),
                (unsigned long)eff_bsz, (unsigned long)spb);
        return FALSE;
    }

    ULONG part_abs = pi->low_cyl * heads * sectors;
    ULONG blocks   = (pi->high_cyl - pi->low_cyl + 1) * heads * sectors / spb;
    ULONG bpbm     = (nlongs - 1) * 32;
    ULONG reserved = (pi->reserved_blks > 0) ? pi->reserved_blks : 2UL;

    if (blocks <= reserved) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_PART_TOO_SMALL),
                (unsigned long)blocks, (unsigned long)reserved);
        return FALSE;
    }

    ULONG ext_slots   = EXT_BM_MAX(nlongs);
    ULONG max_bm_list = (ULONG)(ROOT_BM_MAX + MAX_EXT_CHAIN * ext_slots);
    /* Same BitmapCount formula as the grow path. */
    ULONG need_bm     = (bpbm - 2 + blocks - reserved) / bpbm;

    boot_buf = (ULONG *)AllocVec(BOOT_LONGS * 4, MEMF_PUBLIC | MEMF_CLEAR);
    root_buf = (ULONG *)AllocVec(eff_bsz, MEMF_PUBLIC | MEMF_CLEAR);
    bm_buf   = (ULONG *)AllocVec(eff_bsz, MEMF_PUBLIC | MEMF_CLEAR);
    bm_list  = (ULONG *)AllocVec(max_bm_list * sizeof(ULONG),
                                 MEMF_PUBLIC | MEMF_CLEAR);
    meta     = (ULONG *)AllocVec((max_bm_list + MAX_EXT_CHAIN + 1) *
                                 sizeof(ULONG), MEMF_PUBLIC | MEMF_CLEAR);
    if (!boot_buf || !root_buf || !bm_buf || !bm_list || !meta) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_OUT_OF_MEMORY));
        goto done;
    }

    DP_SNPRINTF(inh_name, "%s:", pi->drive_name);
    did_inhibit = Inhibit((STRPTR)inh_name, DOSTRUE);

    /* Boot block, then the root where the filesystem puts it (same rule
       as grow and shrink: ffs_find_root) */
    if (!ffs_boot_read(bd, part_abs, ffs_boot_secs(reserved, spb), boot_buf)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_CANNOT_READ_BOOT), (unsigned long)part_abs);
        goto done;
    }
    if ((boot_buf[BL_DOSTYPE] & 0xFFFFFF00UL) != 0x444F5300UL) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_BOOT_DOSTYPE_MISMATCH),
                (unsigned long)boot_buf[BL_DOSTYPE]);
        goto done;
    }
    ULONG root_blk = 0, alt_root = 0;

    if (!ffs_find_root(bd, part_abs, spb, nlongs, reserved, blocks,
                       boot_buf[BL_ROOT_BLK], root_buf, bm_buf,
                       &root_blk, &alt_root)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_CANNOT_READ_ROOT),
                (unsigned long)(part_abs + root_blk * spb),
                (unsigned long)root_blk);
        goto done;
    }
    if (root_buf[RL_TYPE] != T_SHORT ||
        root_buf[RL_SEC_TYPE(nlongs)] != ST_ROOT) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_ROOT_WRONG_TYPE),
                (unsigned long)root_buf[RL_TYPE],
                (unsigned long)root_buf[RL_SEC_TYPE(nlongs)],
                (unsigned long)part_abs,
                (unsigned long)boot_buf[BL_ROOT_BLK],
                (unsigned long)root_blk,
                (unsigned long)blocks,
                (unsigned long)spb);
        goto done;
    }
    {
        ULONG save = root_buf[RL_CHKSUM];
        root_buf[RL_CHKSUM] = 0;
        ULONG csum = ffs_checksum(root_buf, nlongs);
        root_buf[RL_CHKSUM] = save;
        if (csum != save) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_ROOT_CHECKSUM_INVALID),
                    (unsigned long)save, (unsigned long)csum);
            goto done;
        }
    }
    /* The bitmap is the sole source of truth here - refuse when FFS says
       it is not valid, exactly like the grow path. */
    if (root_buf[RL_BM_FLAG(nlongs)] != BM_VALID) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_BITMAP_NOT_VALID),
                (unsigned long)root_buf[RL_BM_FLAG(nlongs)]);
        goto done;
    }

    /* Collect the bm chain (coverage order) + the movable-metadata set. */
    meta[meta_n++] = root_blk;
    for (ULONG i = 0; i < ROOT_BM_MAX; i++) {
        ULONG p = root_buf[RL_BM_PAGES(nlongs) + i];
        if (p == 0) break;
        if (bm_count < max_bm_list) bm_list[bm_count++] = p;
        meta[meta_n++] = p;
    }
    {
        ULONG ext_blk = root_buf[RL_BM_EXT(nlongs)];
        ULONG chain = 0;
        while (ext_blk != 0 && chain < MAX_EXT_CHAIN) {
            if (!read_fs_block(bd, part_abs, ext_blk, spb, bm_buf)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_CANNOT_READ_EXT),
                        (unsigned long)(part_abs + ext_blk * spb));
                goto done;
            }
            meta[meta_n++] = ext_blk;
            for (ULONG i = 0; i < ext_slots; i++) {
                if (bm_buf[i] == 0) break;
                if (bm_count < max_bm_list) bm_list[bm_count++] = bm_buf[i];
                meta[meta_n++] = bm_buf[i];
            }
            chain++;
            ext_blk = bm_buf[nlongs - 1];
        }
    }
    if (bm_count < need_bm) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT), (unsigned long)bm_count);
        goto done;
    }

    /* Full scan: count used blocks, find the highest one.  Bits are
       LSB-first, 1=free (see BM_BIT above); all-free / all-used longs
       take the fast paths so a multi-GB partition stays quick. */
    ULONG used = 0, highest = 0;
    BOOL  any_used = FALSE;
    for (ULONG bi = 0; bi < need_bm; bi++) {
        if (!read_fs_block(bd, part_abs, bm_list[bi], spb, bm_buf)) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_READ_FMT),
                    (unsigned long)bm_list[bi]);
            goto done;
        }
        if (ffs_checksum(bm_buf, nlongs) != 0) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT),
                    (unsigned long)bm_list[bi]);
            goto done;
        }
        ULONG base = reserved + bi * bpbm;
        for (ULONG li = 1; li < nlongs; li++) {
            ULONG b0 = base + (li - 1) * 32;
            if (b0 >= blocks) break;
            ULONG v = bm_buf[li];
            ULONG in_range = blocks - b0;
            if (in_range > 32) in_range = 32;
            if (v == 0xFFFFFFFFUL) continue;              /* all free */
            if (v == 0 && in_range == 32) {               /* all used */
                used += 32; highest = b0 + 31; any_used = TRUE;
                continue;
            }
            for (ULONG k = 0; k < in_range; k++) {
                if (!(v & (1UL << k))) {   /* LSB-first, see BM_BIT */
                    used++; highest = b0 + k; any_used = TRUE;
                }
            }
        }
    }

    /* Shrink floor: walk down from the top past movable metadata (and
       free blocks) to the highest immovable used block.  Terminates
       almost immediately in practice - format places the original bm
       blocks next to the root at the centre, not in the tail. */
    ffs_sort_ulongs(meta, meta_n);
    ULONG floor_blk = 0;
    BOOL  floor_found = FALSE;
    if (any_used) {
        ULONG blk = highest;
        ULONG cached_bi = 0xFFFFFFFFUL;
        ULONG steps = 0;
        BOOL  cap_hit = FALSE;
        while (blk >= reserved) {
            if (++steps > 0x40000UL) { cap_hit = TRUE; break; }
            if (!ffs_in_sorted(meta, meta_n, blk)) {
                ULONG bi2 = (blk - reserved) / bpbm;
                if (bi2 != cached_bi) {
                    if (!read_fs_block(bd, part_abs, bm_list[bi2], spb, bm_buf)) {
                        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_READ_FMT),
                                (unsigned long)bm_list[bi2]);
                        goto done;
                    }
                    cached_bi = bi2;
                }
                ULONG off = (blk - reserved) % bpbm;
                if (!BM_TESTFREE(bm_buf, off)) {
                    floor_blk = blk; floor_found = TRUE;
                    break;
                }
            }
            blk--;
        }
        /* cap hit without a verdict: be conservative, keep the overall
           highest as the floor.  Walking out the bottom instead means
           every used block above 'reserved' is movable metadata - the
           reserved+2 minimum below applies (empty volume). */
        if (cap_hit && !floor_found) {
            floor_blk = highest; floor_found = TRUE;
        }
    }

    rep->total_blocks    = blocks;
    rep->used_blocks     = used + reserved;   /* boot blocks always occupied */
    rep->highest_used    = any_used ? highest : 0;
    rep->min_blocks      = floor_found ? floor_blk + 1 : reserved + 2;
    if (rep->min_blocks < reserved + 2) rep->min_blocks = reserved + 2;
    rep->fs_block_bytes  = eff_bsz;
    rep->meta_note_block = (any_used && (!floor_found || highest > floor_blk))
                           ? highest : 0;
    rep->deleted_blocks  = 0;
    rep->fresh           = TRUE;   /* Inhibit above flushed before we read */
    ok = TRUE;

done:
    if (did_inhibit) Inhibit((STRPTR)inh_name, DOSFALSE);
    if (boot_buf) FreeVec(boot_buf);
    if (root_buf) FreeVec(root_buf);
    if (bm_buf)   FreeVec(bm_buf);
    if (bm_list)  FreeVec(bm_list);
    if (meta)     FreeVec(meta);
    return ok;
}

/* ================================================================== */
/* FFS_ShrinkPartition - shrink the filesystem to a smaller cylinder  */
/* range.  EXPERIMENTAL - writes filesystem metadata directly.        */
/*                                                                     */
/* Mirror of FFS_GrowPartition's proven machinery with the direction  */
/* inverted, plus two shrink-specific rules:                          */
/*                                                                     */
/* 1. TAIL-FREE GATE: every allocated block in the removed range      */
/*    [new_blocks, old_blocks) must be movable metadata (the root,    */
/*    bitmap or ext blocks - all relocated/truncated here).  A single */
/*    data block there = clean refusal.  This re-verifies on the spot */
/*    what SHRINKINFO reported, under Inhibit.                        */
/*                                                                     */
/* 2. ONLY-MARK-USED: the rewritten bitmap content never clears a     */
/*    used bit.  Between our writes and the reboot/remount the old-   */
/*    geometry FFS may still mount this volume (NOUNMOUNT window) and */
/*    - because Phase 9c stamps its root bm_flag=VALID - would trust  */
/*    any bit we cleared and allocate over live structures.  Bits we  */
/*    leak as "used" (the vacated old root/bm positions below the new */
/*    end) are reclaimed automatically after reboot: the NEW root has */
/*    bm_flag=0, so FFS rebuilds the whole bitmap from the directory  */
/*    tree.                                                            */
/*                                                                     */
/* Reversibility: all writes before the root goes down at new_root    */
/* touch only bitmap-free blocks or add used-marks; the volume stays  */
/* fully mountable at its OLD geometry until the caller writes the    */
/* RDB (FFS computes the root position from the DosEnvec, so the      */
/* "switch" to the shrunk filesystem happens exactly at RDB write).   */
/* ================================================================== */

/* Find a block that is FREE per the on-disk bitmap, below 'limit',
   not in claimed[]/nclaimed and not skip1/skip2.  Searches upward from
   'hint', then downward.  Returns 0 when nothing is free (0 is always
   < reserved, so it can double as the failure sentinel). */
static ULONG ffs_shr_find_free(struct BlockDev *bd, ULONG part_abs,
                               ULONG spb, ULONG nlongs, ULONG reserved,
                               ULONG bpbm,
                               const ULONG *bm_chain, ULONG bm_chain_n,
                               ULONG limit, ULONG hint,
                               const ULONG *claimed, ULONG nclaimed,
                               ULONG skip1, ULONG skip2, ULONG *scr)
{
    (void)nlongs;
    ULONG cached = 0xFFFFFFFFUL;
    for (int pass = 0; pass < 2; pass++) {
        ULONG b   = (pass == 0) ? hint : (hint > reserved ? hint - 1 : reserved);
        LONG  dir = (pass == 0) ? 1 : -1;
        while (b >= reserved && b < limit) {
            ULONG idx = (b - reserved) / bpbm;
            if (idx >= bm_chain_n) break;
            if (idx != cached) {
                if (!read_fs_block(bd, part_abs, bm_chain[idx], spb, scr))
                    return 0;
                cached = idx;
            }
            if (BM_TESTFREE(scr, (b - reserved) % bpbm) &&
                b != skip1 && b != skip2) {
                ULONG c;
                for (c = 0; c < nclaimed; c++)
                    if (claimed[c] == b) break;
                if (c == nclaimed) return b;
            }
            if (dir < 0 && b == reserved) break;
            b += dir;
        }
    }
    return 0;
}

BOOL FFS_ShrinkPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                         const struct PartInfo *pi, ULONG old_high_cyl,
                         char *err_buf,
                         FFS_ProgressFn progress_fn, void *progress_ud)
{
#define FFS_SPROG(msg) do { if (progress_fn) progress_fn(progress_ud, (msg)); } while(0)
    ULONG *boot_buf = NULL, *root_buf = NULL, *bm_buf = NULL, *scr_buf = NULL;
    ULONG *bm_blknums = NULL;   /* old bm chain, coverage order          */
    ULONG *final_bm   = NULL;   /* new bm chain positions                */
    ULONG *claimed    = NULL;   /* freshly allocated positions this run  */
    ULONG *meta       = NULL;   /* sorted movable-metadata set           */
    ULONG  bm_count = 0, nclaimed = 0, meta_n = 0;
    ULONG  ext_relblk[MAX_EXT_CHAIN], ext_count = 0;
    ULONG  final_ext[MAX_EXT_CHAIN];
    BOOL   ok = FALSE, did_inhibit = FALSE;
    BOOL   committed = FALSE;   /* TRUE once the entries name the new root */
    struct FfsUndo undo = { 0, 0, NULL, NULL };
    char   warn[160];           /* first warning after the commit point */
    char   inh_name[36];
    ULONG  new_root = 0, root_blk = 0, alt_root = 0;

    warn[0] = '\0';

    ULONG heads   = pi->heads   > 0 ? pi->heads   : rdb->heads;
    ULONG sectors = pi->sectors > 0 ? pi->sectors : rdb->sectors;
    ULONG dev_bsz = (pi->block_size > 0) ? pi->block_size : 512;
    ULONG spb     = (pi->sectors_per_block > 0) ? pi->sectors_per_block : 1;
    ULONG eff_bsz = dev_bsz * spb;
    ULONG nlongs  = eff_bsz / 4;

    if (heads == 0 || sectors == 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_INVALID_GEOMETRY),
                (unsigned long)heads, (unsigned long)sectors);
        return FALSE;
    }
    if (dev_bsz != 512) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_ONLY_512_SECTORS), (unsigned long)dev_bsz);
        return FALSE;
    }
    if (eff_bsz < 512 || eff_bsz > 16384 || (eff_bsz & (eff_bsz - 1)) != 0) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_UNSUPPORTED_BLOCKSIZE),
                (unsigned long)eff_bsz, (unsigned long)spb);
        return FALSE;
    }

    ULONG part_abs   = pi->low_cyl * heads * sectors;
    ULONG old_blocks = (old_high_cyl - pi->low_cyl + 1) * heads * sectors / spb;
    ULONG new_blocks = (pi->high_cyl - pi->low_cyl + 1) * heads * sectors / spb;
    ULONG bpbm       = (nlongs - 1) * 32;
    ULONG reserved   = (pi->reserved_blks > 0) ? pi->reserved_blks : 2UL;

    if (new_blocks >= old_blocks) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_PART_TOO_SMALL),
                (unsigned long)new_blocks, (unsigned long)old_blocks);
        return FALSE;
    }
    if (new_blocks <= reserved + 4) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_SHR_TOO_SMALL_FMT),
                (unsigned long)new_blocks);
        return FALSE;
    }

    ULONG ext_slots   = EXT_BM_MAX(nlongs);
    ULONG max_bm_list = (ULONG)(ROOT_BM_MAX + MAX_EXT_CHAIN * ext_slots);
    ULONG old_bm_need = (bpbm - 2 + old_blocks - reserved) / bpbm;
    ULONG new_bm_need = (bpbm - 2 + new_blocks - reserved) / bpbm;
    ULONG boot_secs   = ffs_boot_secs(reserved, spb);

    boot_buf   = (ULONG *)AllocVec(BOOT_LONGS * 4, MEMF_PUBLIC | MEMF_CLEAR);
    root_buf   = (ULONG *)AllocVec(eff_bsz, MEMF_PUBLIC | MEMF_CLEAR);
    bm_buf     = (ULONG *)AllocVec(eff_bsz, MEMF_PUBLIC | MEMF_CLEAR);
    scr_buf    = (ULONG *)AllocVec(eff_bsz, MEMF_PUBLIC | MEMF_CLEAR);
    bm_blknums = (ULONG *)AllocVec(max_bm_list * sizeof(ULONG),
                                   MEMF_PUBLIC | MEMF_CLEAR);
    final_bm   = (ULONG *)AllocVec(max_bm_list * sizeof(ULONG),
                                   MEMF_PUBLIC | MEMF_CLEAR);
    claimed    = (ULONG *)AllocVec((max_bm_list + MAX_EXT_CHAIN + 2) *
                                   sizeof(ULONG), MEMF_PUBLIC | MEMF_CLEAR);
    meta       = (ULONG *)AllocVec((max_bm_list + MAX_EXT_CHAIN + 1) *
                                   sizeof(ULONG), MEMF_PUBLIC | MEMF_CLEAR);
    /* journal: the kept bitmap blocks that change, the root target */
    if (!boot_buf || !root_buf || !bm_buf || !scr_buf ||
        !bm_blknums || !final_bm || !claimed || !meta ||
        !ffs_undo_init(&undo, new_bm_need + 4)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_OUT_OF_MEMORY));
        goto done;
    }

    DP_SNPRINTF(inh_name, "%s:", pi->drive_name);
    FFS_SPROG(GS(MSG_FFS_PROG_INHIBITING));
    did_inhibit = Inhibit((STRPTR)inh_name, DOSTRUE);

    /* ---- Phase 1/2: boot + root (old geometry), same rules as grow ---- */
    FFS_SPROG(GS(MSG_FFS_PROG_READING_BOOT));
    if (!ffs_boot_read(bd, part_abs, boot_secs, boot_buf)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_CANNOT_READ_BOOT), (unsigned long)part_abs);
        goto done;
    }
    if ((boot_buf[BL_DOSTYPE] & 0xFFFFFF00UL) != 0x444F5300UL) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_BOOT_DOSTYPE_MISMATCH),
                (unsigned long)boot_buf[BL_DOSTYPE]);
        goto done;
    }
    FFS_SPROG(GS(MSG_FFS_PROG_READING_ROOT));
    if (!ffs_find_root(bd, part_abs, spb, nlongs, reserved, old_blocks,
                       boot_buf[BL_ROOT_BLK], root_buf, bm_buf,
                       &root_blk, &alt_root)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_CANNOT_READ_ROOT),
                (unsigned long)(part_abs + root_blk * spb),
                (unsigned long)root_blk);
        goto done;
    }
    if (root_buf[RL_TYPE] != T_SHORT ||
        root_buf[RL_SEC_TYPE(nlongs)] != ST_ROOT) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_ROOT_WRONG_TYPE),
                (unsigned long)root_buf[RL_TYPE],
                (unsigned long)root_buf[RL_SEC_TYPE(nlongs)],
                (unsigned long)part_abs,
                (unsigned long)boot_buf[BL_ROOT_BLK],
                (unsigned long)root_blk,
                (unsigned long)old_blocks,
                (unsigned long)spb);
        goto done;
    }
    {
        ULONG save = root_buf[RL_CHKSUM];
        root_buf[RL_CHKSUM] = 0;
        ULONG csum = ffs_checksum(root_buf, nlongs);
        root_buf[RL_CHKSUM] = save;
        if (csum != save) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_ROOT_CHECKSUM_INVALID),
                    (unsigned long)save, (unsigned long)csum);
            goto done;
        }
    }
    if (root_buf[RL_BM_FLAG(nlongs)] != BM_VALID) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_BITMAP_NOT_VALID),
                (unsigned long)root_buf[RL_BM_FLAG(nlongs)]);
        goto done;
    }

    /* ---- Phase 3: collect old bm chain + movable-metadata set ---- */
    FFS_SPROG(GS(MSG_FFS_PROG_READING_BITMAP));
    if (!ffs_read_bm_chain(bd, part_abs, spb, nlongs, reserved, old_blocks,
                           root_buf, bm_buf, bm_blknums, max_bm_list,
                           &bm_count, ext_relblk, NULL, &ext_count, err_buf))
        goto done;
    if (bm_count < old_bm_need) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT), (unsigned long)bm_count);
        goto done;
    }
    if (!ffs_check_bm_ptrs(bm_blknums, old_bm_need, reserved, old_blocks,
                           root_blk, err_buf))
        goto done;
    /* Movable metadata = the root, the old_bm_need bitmap blocks the volume
       really uses and the ext blocks that hold their numbers.  Pointers
       beyond those (left by an interrupted grow) are not bitmap blocks; a
       data block they happen to name must not pass the gate below. */
    {
        ULONG in_ext   = (old_bm_need > ROOT_BM_MAX) ? old_bm_need - ROOT_BM_MAX : 0;
        ULONG need_ext = (in_ext + ext_slots - 1) / ext_slots;
        if (need_ext < ext_count) ext_count = need_ext;
        meta[meta_n++] = root_blk;
        for (ULONG i = 0; i < old_bm_need; i++) meta[meta_n++] = bm_blknums[i];
        for (ULONG i = 0; i < ext_count; i++)   meta[meta_n++] = ext_relblk[i];
    }
    ffs_sort_ulongs(meta, meta_n);

    /* ---- Phase 4: TAIL-FREE GATE over [new_blocks, old_blocks) ---- */
    FFS_SPROG(GS(MSG_FFS_PROG_SHR_VERIFY));
    {
        ULONG first_idx = (new_blocks - reserved) / bpbm;
        for (ULONG bi = first_idx; bi < old_bm_need; bi++) {
            if (!read_fs_block(bd, part_abs, bm_blknums[bi], spb, bm_buf)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_READ_FMT),
                        (unsigned long)bm_blknums[bi]);
                goto done;
            }
            if (ffs_checksum(bm_buf, nlongs) != 0) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT),
                        (unsigned long)bm_blknums[bi]);
                goto done;
            }
            ULONG base = reserved + bi * bpbm;
            for (ULONG li = 1; li < nlongs; li++) {
                ULONG b0 = base + (li - 1) * 32;
                if (b0 >= old_blocks) break;
                ULONG v = bm_buf[li];
                if (v == 0xFFFFFFFFUL) continue;
                for (ULONG k = 0; k < 32; k++) {
                    ULONG blk = b0 + k;
                    if (blk >= old_blocks) break;
                    if (blk < new_blocks) continue;
                    if (!(v & (1UL << k)) &&
                        !ffs_in_sorted(meta, meta_n, blk)) {
                        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_SHR_TAIL_USED_FMT),
                                (unsigned long)blk);
                        goto done;
                    }
                }
            }
        }
    }

    /* ---- Phase 4b: read-only pass over the root directory entries (see
       the grow's Phase 4c): Phase 9b rewrites every one, so an unreadable
       or damaged entry or a looping chain stops the shrink before the
       first write; the parent test tells a live root from a stale one. */
    {
        ULONG n_entries = 0, bad = 0;
        int   why = 0;
        if (!ffs_reparent(bd, part_abs, spb, nlongs, root_buf, bm_buf,
                          reserved, old_blocks, FFS_RP_VERIFY, root_blk, 0,
                          &n_entries, NULL, &bad, &why)) {
            ffs_reparent_msg(err_buf, bad, why);
            goto done;
        }
        if (alt_root != 0 && n_entries == 0) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE,
                     "Two root blocks found (%lu from the partition size, %lu in the boot block)\n"
                     "and the volume is empty: cannot tell which one is current.",
                     (unsigned long)root_blk, (unsigned long)alt_root);
            goto done;
        }
    }

    /* ---- Phase 5: plan the new bm/ext chain + root target ---- */
    new_root = ffs_root_key(reserved, new_blocks);   /* FFS RootKey formula */
    {
        ULONG new_num_ext = (new_bm_need > ROOT_BM_MAX)
            ? (new_bm_need - ROOT_BM_MAX + ext_slots - 1) / ext_slots : 0;

        for (ULONG k = 0; k < new_bm_need; k++) {
            if (bm_blknums[k] < new_blocks && bm_blknums[k] != new_root) {
                final_bm[k] = bm_blknums[k];      /* keep in place */
            } else {
                ULONG p = ffs_shr_find_free(bd, part_abs, spb, nlongs,
                                            reserved, bpbm,
                                            bm_blknums, old_bm_need,
                                            new_blocks, new_root + 1,
                                            claimed, nclaimed,
                                            new_root, root_blk, scr_buf);
                if (p == 0) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_SHR_NO_FREE_FMT),
                            (unsigned long)bm_blknums[k]);
                    goto done;
                }
                final_bm[k]        = p;
                claimed[nclaimed++] = p;
            }
        }
        for (ULONG e = 0; e < new_num_ext; e++) {
            /* The new ext chain ALWAYS goes to free blocks.  Rewriting an
               old ext block in place (shorter pointer list, other bitmap
               block numbers) would cut the old volume's bitmap chain while
               that volume is still the live one. */
            {
                ULONG p = ffs_shr_find_free(bd, part_abs, spb, nlongs,
                                            reserved, bpbm,
                                            bm_blknums, old_bm_need,
                                            new_blocks, new_root + 1,
                                            claimed, nclaimed,
                                            new_root, root_blk, scr_buf);
                if (p == 0) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_SHR_NO_FREE_FMT),
                            (unsigned long)(e < ext_count ? ext_relblk[e] : 0));
                    goto done;
                }
                final_ext[e]       = p;
                claimed[nclaimed++] = p;
            }
        }

        /* Root target: must be the old root, movable metadata (its chain
           entry was re-homed above via the != new_root checks), or a
           bitmap-free block.  Anything else is user data - refuse. */
        if (new_root != root_blk && !ffs_in_sorted(meta, meta_n, new_root)) {
            ULONG idx = (new_root - reserved) / bpbm;
            if (idx >= old_bm_need ||
                !read_fs_block(bd, part_abs, bm_blknums[idx], spb, scr_buf)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_READ_FMT),
                        (unsigned long)(idx < old_bm_need ? bm_blknums[idx] : 0));
                goto done;
            }
            if (!BM_TESTFREE(scr_buf, (new_root - reserved) % bpbm)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_SHR_TARGET_USED_FMT),
                        (unsigned long)new_root);
                goto done;
            }
        }
        claimed[nclaimed++] = new_root;

        /* ---- Phase 6: rewrite bitmap content for the new size ----
           Source content for coverage range k is the OLD bm block k
           (coverage ranges do not shift).  Edits are ONLY-MARK-USED:
           the out-of-range tail of the last block, plus every claimed
           position (replacement bm/ext blocks and new_root). */
        FFS_SPROG(GS(MSG_FFS_PROG_SHR_BITMAP));
        for (ULONG k = 0; k < new_bm_need; k++) {
            BOOL changed = FALSE;
            if (!read_fs_block(bd, part_abs, bm_blknums[k], spb, bm_buf)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_READ_FMT),
                        (unsigned long)bm_blknums[k]);
                goto done;
            }
            /* a block with a wrong checksum is never copied or modified */
            if (ffs_checksum(bm_buf, nlongs) != 0) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_SI_BM_BAD_FMT),
                        (unsigned long)bm_blknums[k]);
                goto done;
            }
            ULONG b_start = reserved + k * bpbm;
            ULONG b_end   = reserved + (k + 1) * bpbm;   /* exclusive */
            if (k == new_bm_need - 1) {
                for (ULONG b = new_blocks; b < b_end; b++)
                    if (BM_TESTFREE(bm_buf, b - b_start)) {
                        BM_SETUSED(bm_buf, b - b_start);
                        changed = TRUE;
                    }
            }
            for (ULONG c = 0; c < nclaimed; c++) {
                if (claimed[c] >= b_start && claimed[c] < b_end &&
                    claimed[c] < new_blocks &&
                    BM_TESTFREE(bm_buf, claimed[c] - b_start)) {
                    BM_SETUSED(bm_buf, claimed[c] - b_start);
                    changed = TRUE;
                }
            }
            bm_buf[0] = 0;
            bm_buf[0] = ffs_checksum(bm_buf, nlongs);
            if (final_bm[k] == bm_blknums[k]) {
                /* Kept in place = a block of the live old volume.  Left
                   alone when nothing changes; otherwise journalled (the
                   edits only add used marks, and a failure before the
                   commit point puts the original back). */
                if (changed &&
                    !ffs_jwrite(&undo, bd, part_abs, spb, eff_bsz,
                                final_bm[k], bm_buf)) {
                    snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_WRITE_NEW_BM_FAIL),
                            (unsigned long)final_bm[k],
                            (unsigned long)(part_abs + final_bm[k] * spb));
                    goto done;
                }
            } else if (!write_fs_block(bd, part_abs, final_bm[k], spb, bm_buf)) {
                /* relocated copy: goes to a block the old volume has free */
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_WRITE_NEW_BM_FAIL),
                        (unsigned long)final_bm[k],
                        (unsigned long)(part_abs + final_bm[k] * spb));
                goto done;
            }
        }

        /* ---- Phase 7: write the new ext chain, update root fields ---- */
        FFS_SPROG(GS(MSG_FFS_PROG_UPDATING_CHAIN));
        for (ULONG e = 0; e < new_num_ext; e++) {
            memset(bm_buf, 0, eff_bsz);
            ULONG src = ROOT_BM_MAX + e * ext_slots;
            for (ULONG s = 0; s < ext_slots && src + s < new_bm_need; s++)
                bm_buf[s] = final_bm[src + s];
            bm_buf[nlongs - 1] = (e + 1 < new_num_ext) ? final_ext[e + 1] : 0;
            if (!write_fs_block(bd, part_abs, final_ext[e], spb, bm_buf)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_WRITE_NEW_EXT_FAIL),
                        (unsigned long)final_ext[e],
                        (unsigned long)(part_abs + final_ext[e] * spb));
                goto done;
            }
        }
        for (ULONG i = 0; i < ROOT_BM_MAX; i++)
            root_buf[RL_BM_PAGES(nlongs) + i] =
                (i < new_bm_need) ? final_bm[i] : 0;
        root_buf[RL_BM_EXT(nlongs)] = new_num_ext ? final_ext[0] : 0;
    }

    /* ---- Phase 8: write the root at its new computed position ---- */
    FFS_SPROG(GS(MSG_FFS_PROG_RELOCATING_ROOT));
    root_buf[1] = 0;                              /* rb_OwnKey   */
    root_buf[2] = 0;                              /* rb_SeqNum   */
    root_buf[4] = 0;                              /* rb_Nothing1 */
    root_buf[3] = RL_HT_SIZE(nlongs);             /* rb_HTSize   */
    root_buf[RL_PARENT(nlongs)]  = 0;
    root_buf[RL_BM_FLAG(nlongs)] = 0;   /* force validator rebuild - see grow */
    root_buf[RL_CHKSUM]          = 0;
    root_buf[RL_CHKSUM]          = ffs_checksum(root_buf, nlongs);
    /* The target is a free block, the old root (in place) or an old bitmap
       / ext block whose content was re-homed above: journalled, so a
       failure before the commit point puts the old content back. */
    if (!ffs_jwrite(&undo, bd, part_abs, spb, eff_bsz, new_root, root_buf)) {
        snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_WRITE_ROOT_FAIL),
                (unsigned long)new_root,
                (unsigned long)(part_abs + new_root * spb));
        goto done;
    }
    {
        ULONG save_cs = root_buf[RL_CHKSUM];
        if (!read_fs_block(bd, part_abs, new_root, spb, bm_buf)) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_ROOT_WRITE_READBACK_FAIL),
                    (unsigned long)(part_abs + new_root * spb));
            goto done;
        }
        if (bm_buf[RL_TYPE]             != T_SHORT        ||
            bm_buf[RL_SEC_TYPE(nlongs)] != (ULONG)ST_ROOT ||
            bm_buf[RL_CHKSUM]           != save_cs) {
            snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_ROOT_WRITE_VERIFY_FAIL),
                    (unsigned long)(part_abs + new_root * spb),
                    inh_name);
            goto done;
        }
    }

    /* ---- Phase 9b: re-parent the root's direct children = THE COMMIT
       POINT (see grow).  An I/O error is undone entry by entry and fails
       the shrink with the old volume intact; only if that undo fails too
       do we go forward and report success with a warning. ---- */
    FFS_SPROG(GS(MSG_FFS_PROG_UPDATING_PARENTS));
    if (new_root != root_blk) {
        ULONG n_done = 0, bad = 0, skipped = 0;
        int   why = 0;
        if (!ffs_reparent(bd, part_abs, spb, nlongs, root_buf, bm_buf,
                          reserved, old_blocks, FFS_RP_WRITE, new_root, 0,
                          &n_done, NULL, &bad, &why)) {
            if (ffs_reparent(bd, part_abs, spb, nlongs, root_buf, bm_buf,
                             reserved, old_blocks, FFS_RP_WRITE, root_blk,
                             n_done + 1, NULL, NULL, NULL, NULL)) {
                snprintf(err_buf, ENGINE_ERRBUF_SIZE, GS(MSG_FFS_UPDATE_PARENT_FAIL),
                        (unsigned long)bad,
                        (unsigned long)(part_abs + bad * spb));
                goto done;
            }
            (void)ffs_reparent(bd, part_abs, spb, nlongs, root_buf, bm_buf,
                               reserved, old_blocks, FFS_RP_FORCE, new_root, 0,
                               NULL, &skipped, NULL, NULL);
            snprintf(warn, sizeof(warn),
                     "WARNING: %lu root directory entries not updated (block %lu) - check the volume.",
                     (unsigned long)(skipped ? skipped : 1), (unsigned long)bad);
        }
    }
    committed = TRUE;

    /* ================= COMMITTED - nothing below may fail the shrink == */

    /* ---- Phase 9: boot block bb[2] -> new_root (see grow) ---- */
    FFS_SPROG(GS(MSG_FFS_PROG_UPDATING_BOOT));
    if (!ffs_boot_set_root(bd, part_abs, boot_secs, boot_buf, new_root) &&
        !warn[0])
        snprintf(warn, sizeof(warn), GS(MSG_FFS_UPDATE_BOOT_FAIL),
                (unsigned long)part_abs);

    /* ---- Phase 9c: stamp bm_flag=VALID on the OLD root (see grow -
       protects the pre-reboot window where FFS still mounts with the
       old geometry; non-fatal on failure) ---- */
    if (new_root != root_blk) {
        if (read_fs_block(bd, part_abs, root_blk, spb, bm_buf) &&
            bm_buf[0]                   == T_SHORT &&
            bm_buf[RL_SEC_TYPE(nlongs)] == (ULONG)ST_ROOT &&
            bm_buf[RL_BM_FLAG(nlongs)]  != BM_VALID) {
            bm_buf[RL_BM_FLAG(nlongs)] = BM_VALID;
            bm_buf[RL_CHKSUM]          = 0;
            bm_buf[RL_CHKSUM]          = ffs_checksum(bm_buf, nlongs);
            (void)write_fs_block(bd, part_abs, root_blk, spb, bm_buf);
        }
    }

    ok = TRUE;
    /* On success err_buf is empty or holds a warning (also sent to the
       progress callback); the caller writes the partition table either way. */
    err_buf[0] = '\0';
    if (warn[0]) {
        ffs_msg_append(err_buf, warn);
        FFS_SPROG(warn);
    }

done:
    /* Failed before the commit point: put back the blocks of the old volume
       this run wrote to, while the handler is still inhibited. */
    if (!ok && !committed && undo.n > 0) {
        if (!ffs_undo_rollback(&undo, bd, part_abs, spb))
            ffs_msg_append(err_buf,
                "\nWARNING: could not undo all changes - check the volume.");
    }
    ffs_undo_free(&undo);
    if (did_inhibit) Inhibit((STRPTR)inh_name, DOSFALSE);
    if (boot_buf)   FreeVec(boot_buf);
    if (root_buf)   FreeVec(root_buf);
    if (bm_buf)     FreeVec(bm_buf);
    if (scr_buf)    FreeVec(scr_buf);
    if (bm_blknums) FreeVec(bm_blknums);
    if (final_bm)   FreeVec(final_bm);
    if (claimed)    FreeVec(claimed);
    if (meta)       FreeVec(meta);
    return ok;
#undef FFS_SPROG
}
