/*
 * partview_internal.h - Cross-file declarations for partview module.
 *
 * partview.c was split into:
 *   partview.c          - map drawing, list rendering, build_gadgets, event loop
 *   partview_dialogs.c  - partition dialog, advanced dialog, geometry, about,
 *                         parse helpers, FriendlyDosType helper
 *   partview_fs.c       - filesystem manager dialog
 *   partview_rdb.c      - RDB backup/restore/view and diagnostic tools
 *   partview_move.c     - partition move, filesystem grow operations
 *
 * Functions promoted from static are declared here and included by all
 * partview_*.c files.  Do NOT include this header outside the partview group.
 */

#ifndef PARTVIEW_INTERNAL_H
#define PARTVIEW_INTERNAL_H

#include <exec/types.h>
#include <intuition/intuition.h>
#include "rdb.h"
#include "partview.h"
#include "devices.h"

/* ------------------------------------------------------------------ */
/* partview.c                                                           */
/* ------------------------------------------------------------------ */

/* Human-readable filesystem name for a DosType. buf >= 16 bytes. */
void FriendlyDosType(ULONG dostype, char *buf);

/* The PC partition table (MBR) of the disk in the main window, or NULL.
   No Amiga partition may be put on the blocks of a PC partition: the Edit
   and Move dialogs check their ranges against it (mbr.h MBR_FindOverlap). */
struct MBRInfo;
const struct MBRInfo *pv_mbr(void);

/* Warn that Kickstart 3.1 and older may not boot from pi (RDB_BootLimit).
   was_past: this was so before the change being made too - say nothing.
   FALSE = the user chose to go back. */
BOOL  pv_boot_limit_ok(struct Window *win, const struct RDBInfo *rdb,
                       const struct PartInfo *pi, const char *name, BOOL was_past);

/* ------------------------------------------------------------------ */
/* partview_dialogs.c                                                   */
/* ------------------------------------------------------------------ */

ULONG parse_num (const char *s);
LONG  parse_long(const char *s);
ULONG parse_dostype(const char *s);

/* Lowest "DH<N>" not used by any partition in rdb nor by any mounted
   DosList device (avoids colliding with e.g. the boot DH0).  buf >= 8 bytes. */
void  next_drive_name(const struct RDBInfo *rdb, char *buf);

/* Block size in bytes to suggest for a new partition: by filesystem and
   size (blocks = device blocks of 512 bytes). */
ULONG recommend_block_size(ULONG dos_type, UQUAD blocks);

void  partition_advanced_dialog(struct PartInfo *pi);
/* bd (may be NULL) is the disk being edited: used to read / raise the
   PFS3 max. filename size of the partition while it is mounted. */
BOOL  partition_dialog(struct PartInfo *pi, const char *title,
                       const struct RDBInfo *rdb, BOOL is_new,
                       struct BlockDev *bd);

void  show_about(struct Window *win);
BOOL  geometry_dialog(ULONG def_cyls, ULONG def_heads, ULONG def_secs,
                      ULONG *out_cyls, ULONG *out_heads, ULONG *out_secs);

/* ------------------------------------------------------------------ */
/* partview_fs.c                                                        */
/* ------------------------------------------------------------------ */

/* Returns TRUE if any changes were made to the RDB filesystem list. */
BOOL  filesystem_manager_dialog(struct RDBInfo *rdb);

/* ------------------------------------------------------------------ */
/* partview_rdb.c                                                       */
/* ------------------------------------------------------------------ */

void  rdb_backup_block   (struct Window *win, struct BlockDev *bd,
                          struct RDBInfo *rdb);
/* Return TRUE only if the RDB block(s) were actually written to disk,
   so callers know when the in-memory RDBInfo needs to be re-read. */
BOOL  rdb_restore_block  (struct Window *win, struct BlockDev *bd);
void  rdb_backup_extended(struct Window *win, struct BlockDev *bd,
                          struct RDBInfo *rdb);
BOOL  rdb_restore_extended(struct Window *win, struct BlockDev *bd);
void  rdb_view_block     (struct Window *win, struct BlockDev *bd,
                          struct RDBInfo *rdb);
void  rdb_raw_scan       (struct Window *win, struct BlockDev *bd);
void  raw_disk_read      (struct Window *win, struct BlockDev *bd);
void  raw_hex_dump       (struct Window *win, struct BlockDev *bd);
void  smart_status       (struct Window *win, struct BlockDev *bd);
/* Release the shared list-dialog buffer (partview_rdb.c); safe when idle. */
void  vrdb_end           (void);
void  bad_block_scan     (struct Window *win, struct BlockDev *bd,
                          struct RDBInfo *rdb);
void  rdb_integrity_check(struct Window *win, struct BlockDev *bd,
                          const struct RDBInfo *rdb);
void  rdb_verify_block   (struct Window *win, struct BlockDev *bd,
                          const struct RDBInfo *rdb);
void  rdb_verify_extended(struct Window *win, struct BlockDev *bd);
void  pv_export_mountlist(struct Window *win, struct BlockDev *bd,
                          struct RDBInfo *rdb);
/* Advanced > Rescue Lost Partitions...: scan, report, and on request merge
   the findings into rdb (in memory only).  TRUE = rdb was changed. */
BOOL  pv_rescue          (struct Window *win, struct BlockDev *bd,
                          struct RDBInfo *rdb);

/* ------------------------------------------------------------------ */
/* partview_image.c                                                     */
/* ------------------------------------------------------------------ */

void  image_dump_disk    (struct Window *win, struct BlockDev *bd);
BOOL  image_restore_disk (struct Window *win, struct BlockDev *bd);

/* TRUE while the table in memory holds edits that are not on disk yet, as of
   the start of the user action being handled (set by the main window loop).
   Grow / shrink / move / restore-partition write the WHOLE table, so they
   refuse to run then - they would commit those edits without the Write
   confirmation.  pv_refuse_pending() shows the explanation. */
extern BOOL pv_other_edits_pending;
BOOL  pv_refuse_pending(struct Window *win);

/* Grow, shrink, move and restore-partition write the table themselves,
   after the filesystem or the data has been changed.  They leave the
   outcome here for the main window (which clears it before each action):
   WRITTEN - disk and memory agree, no unsaved changes remain;
   FAILED  - the filesystem is ahead of the table on disk: the changes
             stay unsaved and leaving without writing is not offered. */
#define PV_RDB_NONE    0
#define PV_RDB_WRITTEN 1
#define PV_RDB_FAILED  2
extern UBYTE pv_rdb_result;


/* ------------------------------------------------------------------ */
/* partview_diskcopy.c                                                  */
/* ------------------------------------------------------------------ */

/* Copies bd (cur_devname/cur_unit, for display and self-copy guarding)
   block-for-block onto a destination disk the user picks via the same
   device/unit selector main.c uses at startup. Destructive to the
   destination - confirmed twice before anything is written. */
void  copy_whole_disk_to_disk(struct Window *win, struct BlockDev *bd,
                              const char *cur_devname, ULONG cur_unit);

/* ------------------------------------------------------------------ */
/* partview_zero.c                                                      */
/* ------------------------------------------------------------------ */

void  offer_zero_partition(struct Window *win, struct BlockDev *bd,
                           const struct RDBInfo *rdb, struct PartInfo *pi);
/* Same flow (pending-edits refusal, confirmation with the given body,
   progress, result) for exactly the device blocks [first, first + count). */
void  pv_zero_blocks(struct Window *win, struct BlockDev *bd,
                     const char *name, UQUAD first, UQUAD count,
                     const char *body);

/* ------------------------------------------------------------------ */
/* partview_shrink.c                                                    */
/* ------------------------------------------------------------------ */

void  pv_shrink_report(struct Window *win, struct BlockDev *bd,
                       struct RDBInfo *rdb, struct PartInfo *pi);

/* ------------------------------------------------------------------ */
/* partview_mbr.c                                                       */
/* ------------------------------------------------------------------ */

#include "mbr.h"

/* Init-RDB GadTools dialog with "Add MBR at block 0" checkbox.
   has_rdb=TRUE  → Re-init/Update Geo/Manual.../Cancel (returns 1/2/3/0)
   has_rdb=FALSE → Yes/Manual.../No                   (returns 1/2/0)
   *out_add_mbr set only when return value is 1. */
LONG  init_rdb_dialog    (struct Window *parent, const char *body,
                          BOOL has_rdb, BOOL *out_add_mbr);

/* Add a new MBR partition (writes MBR immediately on OK). */
void  offer_add_mbr_part (struct Window *win, struct BlockDev *bd,
                          struct MBRInfo *mbr, const struct RDBInfo *rdb);

/* Edit an existing MBR partition (writes MBR immediately on OK).
   slot = 0..MBR_MAX_PARTS-1 */
void  offer_edit_mbr_part(struct Window *win, struct BlockDev *bd,
                          struct MBRInfo *mbr, const struct RDBInfo *rdb,
                          UBYTE slot);

/* Resize an existing MBR partition by its end (the map drag).
   pv_mbr_resize_bounds: the cylinders the entry in slot uses now and the
   highest cylinder its end may be moved to (next partition / end of disk);
   FALSE when the entry cannot be resized here (empty, shared with an Amiga
   partition, no geometry).  pv_mbr_size_for_hi: its size in blocks when it
   ends with cylinder new_hi (the start is kept exactly).
   offer_resize_mbr_part: warn that the data inside is lost, then write
   block 0; TRUE = written. */
BOOL  pv_mbr_resize_bounds(const struct BlockDev *bd, const struct MBRInfo *mbr,
                           const struct RDBInfo *rdb, UBYTE slot,
                           ULONG *lo_out, ULONG *hi_out, ULONG *max_out);
ULONG pv_mbr_size_for_hi (const struct MBRPart *mp, const struct RDBInfo *rdb,
                           ULONG new_hi);
BOOL  offer_resize_mbr_part(struct Window *win, struct BlockDev *bd,
                           struct MBRInfo *mbr, const struct RDBInfo *rdb,
                           UBYTE slot, ULONG new_hi);

/* partview_clear.c - Advanced > Clear RDB and MBR...  TRUE = disk written. */
BOOL  offer_clear_rdb(struct Window *win, struct BlockDev *bd,
                      const struct RDBInfo *rdb, const struct MBRInfo *mbr);

/* Zero-out an MBR partition: exactly its blocks [lba_start, lba_start +
   lba_size), refused when they hold block 0, an RDB block or blocks of an
   Amiga partition (mbr.h MBR_ZeroRefusal). */
void  offer_zero_mbr_part(struct Window *win, struct BlockDev *bd,
                          const struct RDBInfo *rdb, const struct MBRInfo *mbr,
                          UBYTE slot);

/* ------------------------------------------------------------------ */
/* partview_move.c                                                      */
/* ------------------------------------------------------------------ */

void  check_ffs_root(struct Window *win, struct BlockDev *bd,
                     const struct RDBInfo *rdb, WORD sel);
BOOL  offer_move_partition(struct Window *win, struct BlockDev *bd,
                           struct RDBInfo *rdb, struct PartInfo *pi,
                           ULONG default_lo);
/* offer_*_grow return codes: tell the caller whether a reboot is still needed. */
#define GROW_NONE        0   /* nothing grown (not applicable / user skipped)   */
#define GROW_REMOUNTED   1   /* grown and remounted live - no reboot needed     */
#define GROW_NEED_REBOOT 2   /* grown but couldn't remount live - reboot needed */
#define GROW_ABORTED     3   /* refused (volume in use) or failed+restored      */

/* GUI clone one partition onto a partition on another (or the same) disk.
   Returns TRUE if a destination RDB was written (a reboot is then needed for
   the new/changed partition to mount). */
BOOL  copy_partition_to_disk(struct Window *win, struct BlockDev *bd,
                             struct RDBInfo *rdb, struct PartInfo *src,
                             const char *cur_devname, ULONG cur_unit);

/* GUI partition dump / restore (Advanced menu). */
void  pv_dump_partition(struct Window *win, struct BlockDev *bd,
                        struct RDBInfo *rdb, struct PartInfo *pi);
BOOL  pv_restore_partition(struct Window *win, struct BlockDev *bd,
                           struct RDBInfo *rdb, struct PartInfo *pi);

/* GUI shrink flow (map drag + Edit dialog).  pi->high_cyl = requested
   new (smaller) value; old_lo/old_hi = pre-edit values.  GROW_NONE =
   not a plain supported shrink (caller falls back to legacy handling);
   GROW_ABORTED = user cancelled / refused, pi->high_cyl restored.
   On success the RDB has already been written. */
int   offer_shrink(struct Window *win, struct BlockDev *bd,
                   struct RDBInfo *rdb, struct PartInfo *pi,
                   ULONG old_lo, ULONG old_hi);

int   offer_ffs_grow(struct Window *win, struct BlockDev *bd,
                     const struct RDBInfo *rdb, struct PartInfo *pi,
                     ULONG old_hi);
int   offer_pfs_grow(struct Window *win, struct BlockDev *bd,
                     const struct RDBInfo *rdb, struct PartInfo *pi,
                     ULONG old_hi);
int   offer_sfs_grow(struct Window *win, struct BlockDev *bd,
                     struct RDBInfo *rdb, struct PartInfo *pi,
                     ULONG old_hi);

#endif /* PARTVIEW_INTERNAL_H */
