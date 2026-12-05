/*
 * partmove.h - Partition data move: copies all blocks from the current
 *              cylinder range to a new one, updating filesystem metadata
 *              where required (SFS firstbyte/lastbyte).
 *
 * WARNING: moving a partition physically copies every block on disk.
 *          Power loss or a crash during the copy will leave both the
 *          old and new locations partially written.  There is NO
 *          automatic rollback.  The caller must have warned the user.
 */

#ifndef PARTMOVE_H
#define PARTMOVE_H

#include <exec/types.h>
#include "rdb.h"

/*
 * Progress callback.  Called repeatedly during the block copy.
 *   done  : blocks copied so far (0 on first call before any I/O)
 *   total : total blocks to copy
 *   phase : short phase description, e.g. "Copying...", "Updating SFS..."
 */
typedef void (*MoveProgressFn)(void *ud,
                               ULONG done, ULONG total,
                               const char *phase);

/*
 * Take a partition offline before its blocks are overwritten or relocated
 * (move, zero, restore, clone): a live handler would keep writing to the old
 * contents and corrupt the result.  Unmounts whatever DOS device is live on
 * this partition's blocks on bd's device+unit (quickformat.h
 * TakeRangeOffline).  TRUE when it is offline (or was not mounted / bd is an
 * image file); FALSE with err_buf set when it is in use - nothing must be
 * written then.  err_buf: at least ENGINE_ERRBUF_SIZE bytes.
 */
BOOL PART_TakeOffline(struct BlockDev *bd, const struct RDBInfo *rdb,
                      const struct PartInfo *pi, char *err_buf);

/*
 * The gate in front of every grow / shrink engine call (GUI, CLI, script).
 * pi carries the NEW high_cyl, old_hi the one on disk.  The resize engines
 * write filesystem blocks themselves and protect them only by
 * Inhibit("<pi->drive_name>:") - which does nothing when the volume is
 * mounted under another name (renamed in the same Edit, or a suffixed name),
 * and locks the wrong volume when another disk has a device of that name.
 * So before an engine runs:
 *   - the cylinders a grow takes over are taken offline by block range;
 *   - the partition's own DOS device is looked up by the blocks it has on
 *     disk (low_cyl..old_hi), not by name.
 * keep_mounted = FALSE: unmount it.  keep_mounted = TRUE (NOUNMOUNT, or the
 * user accepted "resize in place"): leave it mounted if - and only if - it
 * is mounted as pi->drive_name, so that the engine's Inhibit reaches it.
 *
 * PART_RSZ_OFFLINE  nothing is mounted on these blocks (any more): run the
 *                   engine, remount afterwards.
 * PART_RSZ_LIVE     keep_mounted only: still mounted, as pi->drive_name.
 * PART_RSZ_BUSY     keep_mounted FALSE only: mounted as pi->drive_name and
 *                   in use; err_buf says why.  A resize in place is possible
 *                   (call again with keep_mounted = TRUE).
 * PART_RSZ_REFUSED  the engine must not run; err_buf says why.
 * err_buf: at least ENGINE_ERRBUF_SIZE bytes.  Image files: always OFFLINE.
 */
#define PART_RSZ_OFFLINE 0
#define PART_RSZ_LIVE    1
#define PART_RSZ_BUSY    2
#define PART_RSZ_REFUSED 3
int PART_ResizeGate(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi, ULONG old_hi,
                    BOOL keep_mounted, char *err_buf);

/*
 * Check whether moving partition pi to new_low_cyl is valid.
 *   - new range must fit inside rdb->lo_cyl .. rdb->hi_cyl
 *   - new range must not overlap any other partition
 *   - new_low_cyl must differ from pi->low_cyl
 * new_high_cyl_out (may be NULL) receives the computed new hi cylinder.
 * err_buf must be at least ENGINE_ERRBUF_SIZE bytes.
 * Returns TRUE if the move is valid.
 */
BOOL PART_CanMove(const struct RDBInfo *rdb, const struct PartInfo *pi,
                  ULONG new_low_cyl, ULONG *new_high_cyl_out,
                  char *err_buf);

/*
 * Move all partition data to new_low_cyl.
 *
 * On entry  : pi->low_cyl / pi->high_cyl are the CURRENT values.
 * On success: pi->low_cyl and pi->high_cyl are updated to the new values.
 *             Caller must call RDB_Write() afterwards.
 * On failure: the disk may be partially written; err_buf is filled.
 *             pi->low_cyl / pi->high_cyl are left unchanged on failure.
 *
 * The RDB PART block is NOT written by this function.
 */
BOOL PART_Move(struct BlockDev *bd, const struct RDBInfo *rdb,
               struct PartInfo *pi, ULONG new_low_cyl,
               char *err_buf,
               MoveProgressFn progress_fn, void *progress_ud);

/*
 * Zero out all blocks in a partition (overwrite with zeros).
 * Useful before disk imaging so unused space compresses well.
 * err_buf must be at least ENGINE_ERRBUF_SIZE bytes.
 */
/*
 * Zero exactly the device blocks [first, first + count) - a range that is
 * NOT a whole number of cylinders, e.g. a PC (MBR) partition.  Takes any DOS
 * device on those blocks offline first (TakeRangeOffline).  Refuses block 0
 * and anything past the device.  The CALLER checks that the range holds no
 * RDB block and no Amiga partition (MBR_ZeroRefusal).
 */
BOOL PART_ZeroBlocks(struct BlockDev *bd, UQUAD first, UQUAD count,
                     char *err_buf,
                     MoveProgressFn progress_fn, void *progress_ud);

BOOL PART_Zero(struct BlockDev *bd, const struct RDBInfo *rdb,
               const struct PartInfo *pi,
               char *err_buf,
               MoveProgressFn progress_fn, void *progress_ud);

#endif /* PARTMOVE_H */
