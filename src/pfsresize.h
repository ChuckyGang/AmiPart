/*
 * pfsresize.h - Experimental PFS3/PFS2 filesystem grow after a partition
 *               cylinder range extension.
 *
 * EXPERIMENTAL: writes filesystem metadata directly to disk.
 *               Keep this file separate so it can be removed cleanly.
 */

#ifndef PFSRESIZE_H
#define PFSRESIZE_H

#include <exec/types.h>
#include "rdb.h"
#include "ffsresize.h"   /* FFS_ProgressFn typedef */

/*
 * Returns TRUE if dostype is a PFS3/PFS2 variant we can handle.
 */
BOOL PFS_IsSupportedType(ULONG dostype);

/*
 * Grow the PFS3/PFS2 filesystem on partition *pi to cover the extended
 * cylinder range.  pi->high_cyl must already be set to the NEW (larger)
 * value.  old_high_cyl is the value it had before the edit.
 *
 * The handler is inhibited first; then the first sector of the rootblock
 * is read, changed and written back in ONE write (disksize, blocksfree,
 * MODE_SIZEFIELD cleared) and read back.  That write is the commit point:
 *   - FALSE: nothing on the disk was changed (a write that failed or
 *     could not be verified is answered by writing the saved sector back).
 *   - TRUE: the rootblock is the new one and the partition table MUST be
 *     written.  err_buf holds a diagnostic text.
 * Old and new size are the old and new partition envelope; the
 * rootblock's disksize is only checked against it (while MODE_SIZEFIELD
 * is set) - a mismatch is refused.
 *
 * err_buf     : caller-supplied buffer of ENGINE_ERRBUF_SIZE (512) bytes.
 * progress_fn : optional progress callback (may be NULL).
 * progress_ud : opaque value passed to progress_fn.
 * Returns TRUE on success.
 */
BOOL PFS_GrowPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                       const struct PartInfo *pi, ULONG old_high_cyl,
                       char *err_buf,
                       FFS_ProgressFn progress_fn, void *progress_ud);

/*
 * Shrink the PFS3/PFS2 filesystem to a smaller cylinder range.
 * pi->high_cyl must already be set to the NEW (smaller) value;
 * old_high_cyl is the value it had before the edit.  Refuses unless
 * every user block in the removed range (new envelope .. old envelope)
 * is free in the bitmap.  Same contract as grow: call this FIRST, write
 * the RDB only after it returns TRUE; FALSE = nothing was changed.
 * After a TRUE return the shrink cannot be taken back by leaving out the
 * RDB write.  err_buf (ENGINE_ERRBUF_SIZE bytes) is empty on success.
 */
BOOL PFS_ShrinkPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                         const struct PartInfo *pi, ULONG old_high_cyl,
                         char *err_buf,
                         FFS_ProgressFn progress_fn, void *progress_ud);

/*
 * The PFS3 volume's maximum filename size (30-107), read straight from the
 * partition's rootblock extension: works whether or not it is mounted.
 * 32 (the PFS3 default) when there is no extension yet; 0 when no PFS
 * rootblock is found there (not formatted, or the partition was moved in
 * memory and not written yet).
 */
LONG PFS_ReadFNSize(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi);

#endif /* PFSRESIZE_H */
