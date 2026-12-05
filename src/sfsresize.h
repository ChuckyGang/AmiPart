/*
 * sfsresize.h - Experimental SmartFileSystem (SFS) partition grow after a
 *               cylinder range extension.
 *
 * EXPERIMENTAL: writes filesystem metadata directly to disk.
 *               Keep this file separate so it can be removed cleanly.
 */

#ifndef SFSRESIZE_H
#define SFSRESIZE_H

#include <exec/types.h>
#include "rdb.h"
#include "ffsresize.h"   /* FFS_ProgressFn typedef */

/*
 * Returns TRUE if dostype is an SFS variant we can handle.
 * Accepts SFS\0 through SFS\3 (0x53465300..0x53465303).
 */
BOOL SFS_IsSupportedType(ULONG dostype);

/*
 * Grow the SmartFileSystem on partition *pi to cover the extended cylinder
 * range.  pi->high_cyl must already be set to the NEW (larger) value.
 * old_high_cyl is the value it had before the edit.
 *
 * Writes updated SFS bitmap blocks and both root blocks directly to disk.
 * The RDB write (high_cyl update) should happen AFTER this call succeeds.
 *
 * The new totalblocks and lastbyte are taken from the new partition
 * envelope, exactly as the handler computes them at mount.
 *
 * Commit point = the write of the start root (block 0):
 *   - FALSE: the old filesystem is intact.  Existing blocks modified
 *     before the failure are written back while the handler is still
 *     inhibited (if that fails, err_buf ends with a "WARNING: could not
 *     undo all changes" line); new blocks beyond the old end may remain.
 *   - TRUE: the filesystem is the new one and the partition table MUST be
 *     written.  The volume stays inhibited until reboot.
 *
 * err_buf     : caller-supplied buffer of ENGINE_ERRBUF_SIZE (512) bytes.
 * progress_fn : optional progress callback (may be NULL).
 * progress_ud : opaque value passed to progress_fn.
 * Returns TRUE on success.
 */
/* new_total_ovr : 0 = derive the new SFS-block count from the partition
 *                 cylinders (normal grow).  Non-zero = force the new total to
 *                 EXACTLY this many SFS blocks.  SmartFilesystem mounts only
 *                 when the root's be_totalblocks equals its DosEnvec-derived
 *                 blocks_total EXACTLY (Surfaces*BlocksPerTrack*ncyl /
 *                 SectorPerBlock; see SFS filesystemmain.c), so the clone path
 *                 passes the destination partition's exact block count. */
BOOL SFS_GrowPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                       const struct PartInfo *pi, ULONG old_high_cyl,
                       ULONG new_total_ovr, char *err_buf,
                       FFS_ProgressFn progress_fn, void *progress_ud);

/*
 * Shrink the SmartFileSystem to a smaller cylinder range.
 * pi->high_cyl must already be set to the NEW (smaller) value;
 * old_high_cyl is the value it had before the edit.  Refuses unless
 * every allocated block in the removed range is the (replaced) old end
 * root, and the bitmap lies below the new end.  Same contract as grow:
 * call this FIRST, write the RDB after it returns TRUE; FALSE = the old
 * filesystem is intact.  After the commit point (start-root write) the
 * function always returns TRUE; a problem found later is a warning:
 * err_buf (ENGINE_ERRBUF_SIZE bytes, empty when all is well) then holds a
 * text starting with "WARNING", also sent to progress_fn.
 */
BOOL SFS_ShrinkPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                         const struct PartInfo *pi, ULONG old_high_cyl,
                         char *err_buf,
                         FFS_ProgressFn progress_fn, void *progress_ud);

#endif /* SFSRESIZE_H */
