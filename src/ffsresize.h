/*
 * ffsresize.h - Experimental FFS/OFS filesystem grow after a partition
 *               cylinder range extension.
 *
 * EXPERIMENTAL: writes filesystem metadata blocks directly to disk.
 *               Keep this file separate so it can be removed cleanly.
 */

#ifndef FFSRESIZE_H
#define FFSRESIZE_H

#include <exec/types.h>
#include "rdb.h"

/*
 * Returns TRUE if dostype is an AmigaDOS OFS/FFS variant we can handle
 * (DOS\0 through DOS\7).
 */
BOOL FFS_IsSupportedType(ULONG dostype);

/*
 * Optional progress callback.  Called at the start of each phase with a
 * short human-readable description of what is about to happen.
 * ud  - opaque user-data pointer passed unchanged from FFS_GrowPartition.
 * msg - NUL-terminated ASCII string, valid only for the duration of the call.
 * The callback must return quickly; it must not block or do disk I/O.
 */
typedef void (*FFS_ProgressFn)(void *ud, const char *msg);

/*
 * Grow the filesystem on partition *pi to cover the extended cylinder range.
 * pi->high_cyl must already be set to the NEW (larger) value.
 * old_high_cyl is the value it had before the edit.
 *
 * Writes bitmap blocks directly to disk - the RDB write (high_cyl update)
 * should happen AFTER this call succeeds.
 *
 * CONTRACT (grow and shrink):
 *   Call the engine FIRST and write the partition table only when it
 *   returns TRUE.
 *   - FALSE: the filesystem on disk is still the old one.  Blocks of the
 *     old volume that were written before the failure have been put back
 *     (if that itself failed, err_buf ends with a "WARNING: could not undo
 *     all changes" line).  Blocks the old volume has free may hold
 *     leftovers.  err_buf holds the reason.
 *   - TRUE: the filesystem on disk is the new one and the partition table
 *     MUST be written.  The commit point is the pass that makes the root
 *     directory's entries name the new root block; whatever goes wrong
 *     after it (boot block update, read-back checks) cannot be undone and
 *     is reported as a warning: err_buf then holds text containing
 *     "WARNING" (grow: after the diagnostic text; shrink: err_buf is empty
 *     when there is nothing to report), and the same line is sent to
 *     progress_fn.
 *   The bitmap is never made to show a used block of the old volume as
 *   free before the commit point; the new root is written with bm_flag 0,
 *   so the filesystem's validator rebuilds the bitmap on the next mount.
 *
 * err_buf      : caller-supplied buffer of ENGINE_ERRBUF_SIZE (512) bytes.
 * progress_fn  : optional progress callback (may be NULL).
 * progress_ud  : opaque value passed to progress_fn.
 * Returns TRUE on success (see CONTRACT).
 */
/* old_blocks_ovr: 0 = derive the current FS size from old_high_cyl (normal
   grow).  Non-zero = the EXACT current FS block count, for the clone path
   where the source size is not a whole number of destination cylinders. */
BOOL FFS_GrowPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                       const struct PartInfo *pi, ULONG old_high_cyl,
                       ULONG old_blocks_ovr,
                       char *err_buf,
                       FFS_ProgressFn progress_fn, void *progress_ud);

/*
 * Shrink the filesystem to a smaller cylinder range.
 * pi->high_cyl must already be set to the NEW (smaller) value;
 * old_high_cyl is the value it had before the edit.  Refuses unless
 * every allocated block in the removed range is movable metadata.
 * Same CONTRACT as grow (see above): call this FIRST, write the RDB
 * only after it returns TRUE; err_buf is ENGINE_ERRBUF_SIZE bytes.
 */
BOOL FFS_ShrinkPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                         const struct PartInfo *pi, ULONG old_high_cyl,
                         char *err_buf,
                         FFS_ProgressFn progress_fn, void *progress_ud);

#endif /* FFSRESIZE_H */
