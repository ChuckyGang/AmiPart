/*
 * quickformat.h - OS-assisted quick format of a freshly written partition.
 *
 * Instead of hand-writing filesystem metadata, AmiPart temporarily mounts the
 * new partition (MakeDosNode + AddDosNode) and asks the real filesystem handler
 * to initialise an empty volume via dos.library Format().  The device is LEFT
 * MOUNTED on success, so no reboot is needed for the new partition.
 *
 * Only the real-device backend (BD_DEVICE) is supported; an image file has no
 * live handler to talk to.
 */
#ifndef QUICKFORMAT_H
#define QUICKFORMAT_H

#include <exec/types.h>
#include "rdb.h"

/* Mount the partition described by pi on the device behind bd, then quick-format
 * it with pi->volume_name as the label.  Returns TRUE on success.
 *
 *   mounted_name - optional (>= 40 bytes); receives the DOS device name used
 *                  (without colon).  May differ from pi->drive_name if that was
 *                  already in the mount list.
 *   errbuf/errlen - optional; on failure receives a short reason.
 *
 * Refuses when another DOS device still covers the partition's blocks and
 * cannot be taken offline (QuickFormat_RangeFree); MountPartition and
 * RemountPartition refuse in that case as well, without trying to unmount.
 */
BOOL QuickFormat_Partition(struct BlockDev *bd, const struct RDBInfo *rdb,
                           const struct PartInfo *pi,
                           char *mounted_name, char *errbuf, ULONG errlen);

/* After a successful quick-format of a PFS-family partition, tune the live
 * handler the way the PFS3 setfnsize/setdeldir utilities do, by sending their
 * DosPackets directly (no external binaries needed): raise the maximum
 * filename size to fnsize (30-107; 0 = 107 - a value at or below the
 * handler's fresh-volume default of 32 is left as it is, since PFS3 can't
 * lower it), and enable a deldir of deldir_blocks
 * blocks (0 = leave disabled; each block keeps 31 deleted files).
 * Best-effort: a handler too old for the packets keeps its defaults, and the
 * format result is unaffected either way.  Returns TRUE if the dostype was
 * PFS-family and tuning was attempted; notebuf (optional) then receives a
 * one-line, localized outcome for the user (no trailing newline). */
BOOL QuickFormat_PFS3Tune(const char *mounted_name, ULONG dostype,
                          UWORD deldir_blocks, UWORD fnsize,
                          char *notebuf, ULONG notelen);

/* PFS3 maximum filename size of partition *pi.  Its mounted volume is found
 * by this device + unit and the partition's start block, so it doesn't matter
 * under which name it is mounted.  (Label and creation date are no proof: a
 * cloned disk has the same ones.)
 *
 * disk : the value in the partition's rootblock extension (read from the
 *        disk, mounted or not; 0 = no PFS rootblock found there).
 * live : what the mounted volume's handler answers (0 = no answer); when
 *        set, PFS3_SetFNSize can raise it.
 * state: why live is (not) available - see PFS3FN_* - with err (the DOS
 *        error of a refused packet), name (what it is mounted as) and via
 *        ("device unit n, block x" a DOS entry of that name belongs to). */
#define PFS3FN_NOT_MOUNTED 0   /* no DOS device of that name */
#define PFS3FN_LIVE        1   /* mounted from this partition: can be raised */
#define PFS3FN_OTHER       2   /* a device of that name is mounted, but
                                  from somewhere else */
#define PFS3FN_NO_ANSWER   3   /* ours, but the handler refused the packet */
struct PFS3FNState {
    LONG  disk;
    LONG  live;
    UBYTE state;
    LONG  err;
    char  name[40];
    char  via[96];
};
void PFS3_QueryFNSize(struct BlockDev *bd, const struct RDBInfo *rdb,
                      const struct PartInfo *pi, struct PFS3FNState *st);
/* Raise it to fnsize on the mounted volume (PFS3 refuses to lower it).
 * Only when PFS3_QueryFNSize reported PFS3FN_LIVE.  TRUE on success; on
 * failure *err (optional) gets the DOS error. */
BOOL PFS3_SetFNSize(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi, LONG fnsize, LONG *err);

/* Make sure a handler for dostype exists in FileSystem.resource, loading
 * and registering it from the RDB (FSHD/LSEG code, or the FSHD's handler
 * file path) when it is not resident - the same thing the ROM strap does
 * at boot.  Call before QuickFormat_Partition()/MountPartition() when an
 * RDBInfo is at hand.  TRUE = handler available (already, or now).  The
 * registered entry persists until reboot. */
BOOL QuickFormat_EnsureHandler(const struct RDBInfo *rdb, ULONG dostype,
                               char *errbuf, ULONG errlen);

/* Mount the partition described by pi (with its current geometry) WITHOUT
 * formatting - used to remount after a resize so the handler picks up the new
 * cylinder range.  Returns TRUE on success; mounted_name (>=40 bytes, optional)
 * gets the DOS name used.  Real-device backend only.
 * rdb supplies heads / sectors when the partition has none of its own (the
 * same fallback RDB_Write uses); with neither known the mount is refused. */
BOOL MountPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi,
                    char *mounted_name, char *errbuf, ULONG errlen);

/* Same, but for the remount after a grow/shrink: the partition MUST come back
 * under its own drive name.  If that name is still in the DOS list (the old
 * handler was never taken offline) it refuses instead of mounting a second
 * handler under a DPFn name on the same partition. */
BOOL RemountPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                      const struct PartInfo *pi,
                      char *mounted_name, char *errbuf, ULONG errlen);

/* Unmount a DOS device by name (no colon) so a deleted partition doesn't need a
 * reboot to disappear.  Flushes and asks the handler to die (ACTION_DIE), then
 * removes the device node.  REFUSES (returns FALSE, errbuf set) if the volume is
 * in use - the caller should then still require a reboot.  Returns TRUE if the
 * device was unmounted or was not mounted to begin with.  dos.library only - no
 * expansion.library needed, so it works in CLI/script mode too. */
BOOL UnmountDevice(const char *name, char *errbuf, ULONG errlen);

/* Count the DOS devices on bd's exec device + unit, whether their handler
 * process is running or has not been started yet (the first access starts it
 * on the DosEnvec it was mounted with).  names (optional, nsz bytes) receives
 * their names separated by spaces.  Used before whole-disk overwrites
 * (COPYDISK, IMAGEIN, CLEARRDB, INIT NEW): writing underneath them corrupts
 * or crashes.  Image files and NULL return 0. */
UWORD MountedPartitionsOnDevice(struct BlockDev *bd, char *names, ULONG nsz);

/* Same, but only the devices whose DosEnvec shares a block with device
 * blocks first..last (512-byte blocks, inclusive). */
UWORD MountedOnRange(struct BlockDev *bd, UQUAD first, UQUAD last,
                     char *names, ULONG nsz);

/* TRUE when a DOS device of this name (no colon) exists - on any disk. */
BOOL DosNameInUse(const char *name);

/* Progress callback for UnmountPartition (same shape as the grow callbacks). */
typedef void (*UnmountProgressFn)(void *ud, const char *msg);

/* Unmount *our* partition before an offline grow.  Matches the on-disk RDB
 * name (name) but only among DOS entries backed by bd's device+unit, so a
 * same-named partition on another drive is left untouched (the device+unit
 * qualification disambiguates the name).  progress (may be NULL) is called
 * once if it has to wait for a just-mounted volume to settle.
 * Returns TRUE if our partition is offline (unmounted, or was never mounted on
 * this device); FALSE if our handler is genuinely busy (open files), or if a
 * device of that name is mounted but not recognisably ours (it may still be
 * a live handler on this partition, so it is treated as busy). */
BOOL UnmountPartition(struct BlockDev *bd, const char *name,
                      UnmountProgressFn progress, void *ud,
                      char *errbuf, ULONG errlen);

/* Take whatever is mounted on blocks first..last (512-byte device blocks) of
 * bd's device+unit offline, before those blocks are overwritten or relocated.
 * The DOS devices are found by their DosEnvec block range, not by name:
 * a partition can be mounted under another name than its RDB entry (a clash
 * with another disk gets a suffix, or the entry was renamed since), and a
 * same-named volume on another disk must not count.  A device whose handler
 * was never started is removed from the DOS list.  TRUE when nothing remains
 * on the range (or bd is an image file); FALSE with errbuf set when a
 * handler there is in use.
 *
 * THE RULE: every function that writes partition DATA (format, zero, clone,
 * restore, move, resize) calls this - or TakePartOffline - on the blocks it
 * is about to write, inside the engine, and gives up when it fails. */
BOOL TakeRangeOffline(struct BlockDev *bd, UQUAD first, UQUAD last,
                      char *errbuf, ULONG errlen);

/* Same; on failure who gets the name of the device that would not go and
 * why the short reason ("volume in use ..."), for callers with their own
 * wording. */
BOOL TakeRangeOfflineWhy(struct BlockDev *bd, UQUAD first, UQUAD last,
                         char *who, ULONG whosz, char *why, ULONG whysz);

/* TakeRangeOffline on the blocks of partition *pi as it stands in memory
 * ([RDB_PartStartBlock, RDB_PartEndBlock)). */
BOOL TakePartOffline(struct BlockDev *bd, const struct RDBInfo *rdb,
                     const struct PartInfo *pi, char *errbuf, ULONG errlen);

/* The gate in front of a format (the formatters call it themselves): take
 * everything on the partition's blocks offline; FALSE with "blocks still in
 * use by <names> - reboot first" in errbuf when something there is busy. */
BOOL QuickFormat_RangeFree(struct BlockDev *bd, const struct RDBInfo *rdb,
                           const struct PartInfo *pi,
                           char *errbuf, ULONG errlen);

/* Bring a just-mounted volume online (Lock+UnLock its root) so that any lock
 * orphaned while it was briefly absent (e.g. during a resize) revalidates
 * against it silently, instead of popping an "insert volume" requester.
 * Suppresses our own process's requesters while doing so. */
void MaterializeVolume(const char *name);

#endif /* QUICKFORMAT_H */
