/*
 * quickformat.c - OS-assisted quick format of a freshly written partition.
 *
 * See quickformat.h for the rationale.  The flow is:
 *   1. Build a MakeDosNode parameter packet from the PartInfo geometry,
 *      mirroring the DosEnvec that RDB_Write() stores (rdb.c).
 *   2. MakeDosNode() to create the DeviceNode (handler resolved by dostype via
 *      FileSystem.resource - ROM FFS automatically; PFS3/SFS if the system
 *      booted from a disk that registered them).
 *   3. AddDosNode(..., ADNF_STARTPROC, ...) to mount and start the handler.
 *   4. dos.library Format() to write an empty volume (ACTION_FORMAT = quick).
 * The node is left in the mount list on success - no reboot required.
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/filehandler.h>
#include <resources/filesysres.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/expansion.h>

#include "clib.h"
#include "locale_support.h"
#include "rdb.h"
#include "pfsresize.h"
#include "quickformat.h"

/* ExpansionBase is declared by <proto/expansion.h> and defined in main.c. */

#ifndef ADNF_STARTPROC
#define ADNF_STARTPROC 1
#endif

/* Copy a reason into errbuf with guaranteed NUL-termination. */
static void set_err(char *errbuf, ULONG errlen, const char *msg)
{
    if (!errbuf || errlen == 0) return;
    strncpy(errbuf, msg, errlen - 1);
    errbuf[errlen - 1] = '\0';
}

/* TRUE if a device of this name (no colon) is already in the DOS mount list. */
static BOOL name_in_use(const char *name)
{
    struct DosList *dl, *found;
    dl    = LockDosList(LDF_DEVICES | LDF_READ);
    found = FindDosEntry(dl, (CONST_STRPTR)name, LDF_DEVICES);
    UnLockDosList(LDF_DEVICES | LDF_READ);
    return (found != NULL);
}

/* Snapshot of a FileSysEntry's patchable handler fields.  A DeviceNode built
   at runtime by MakeDosNode has no handler attached - the boot strap normally
   matches the dostype against FileSystem.resource and patches the node.  We do
   the same here so the mounted partition actually has a filesystem to Format. */
struct FsPatch {
    BOOL  found;
    ULONG patch_flags;
    ULONG type;
    APTR  task;
    BPTR  lock;
    BPTR  handler;
    ULONG stack_size;
    LONG  priority;
    BPTR  startup;
    BPTR  seglist;
    BPTR  global_vec;
};

/* Locate the filesystem for dostype in FileSystem.resource.  Pass 1 matches the
   exact dostype; pass 2 accepts any FFS-family (0x444F53xx) entry, since one FFS
   handler serves all DOS\0..DOS\7 variants (the real dostype comes from the
   partition environment). */
static void find_filesys(ULONG dostype, struct FsPatch *fp)
{
    struct FileSysResource *fsr;
    struct FileSysEntry    *fse;
    int pass;

    fp->found = FALSE;
    fsr = (struct FileSysResource *)OpenResource("FileSystem.resource");
    if (!fsr) return;

    Forbid();
    for (pass = 0; pass < 2 && !fp->found; pass++) {
        for (fse = (struct FileSysEntry *)fsr->fsr_FileSysEntries.lh_Head;
             fse->fse_Node.ln_Succ;
             fse = (struct FileSysEntry *)fse->fse_Node.ln_Succ) {
            BOOL match = (pass == 0)
                ? (fse->fse_DosType == dostype)
                : ((dostype & 0xFFFFFF00UL) == 0x444F5300UL &&
                   (fse->fse_DosType & 0xFFFFFF00UL) == 0x444F5300UL);
            if (match) {
                fp->patch_flags = fse->fse_PatchFlags;
                fp->type        = fse->fse_Type;
                fp->task        = (APTR)fse->fse_Task;
                fp->lock        = fse->fse_Lock;
                fp->handler     = fse->fse_Handler;
                fp->stack_size  = fse->fse_StackSize;
                fp->priority    = fse->fse_Priority;
                fp->startup     = fse->fse_Startup;
                fp->seglist     = fse->fse_SegList;
                fp->global_vec  = fse->fse_GlobalVec;
                fp->found       = TRUE;
                break;
            }
        }
    }
    Permit();
}

/* Copy the handler fields the filesystem asked for (per PatchFlags) into the
   DeviceNode.  Fields NOT named by PatchFlags (notably dn_Startup, which holds
   the FileSysStartupMsg MakeDosNode built) are left intact. */
static void apply_patch(struct DeviceNode *node, const struct FsPatch *fp)
{
    ULONG p = fp->patch_flags;
    if (p & 0x0001) node->dn_Type      = fp->type;
    if (p & 0x0002) node->dn_Task      = (struct MsgPort *)fp->task;
    if (p & 0x0004) node->dn_Lock      = fp->lock;
    if (p & 0x0008) node->dn_Handler   = fp->handler;
    if (p & 0x0010) node->dn_StackSize = fp->stack_size;
    if (p & 0x0020) node->dn_Priority  = fp->priority;
    if (p & 0x0040) node->dn_Startup   = fp->startup;
    if (p & 0x0080) node->dn_SegList   = fp->seglist;
    if (p & 0x0100) node->dn_GlobalVec = fp->global_vec;
}

static BOOL mount_partition(struct BlockDev *bd, const struct RDBInfo *rdb,
                            const struct PartInfo *pi,
                            BOOL exact_name, char *mounted_name,
                            char *errbuf, ULONG errlen)
{
    LONG  parmpkt[24];
    char  devname[40];
    struct DeviceNode *node;
    struct FsPatch     fp;
    ULONG eff_heads, eff_secs;
    int   i;

    if (mounted_name) mounted_name[0] = '\0';

    if (!ExpansionBase) {
        set_err(errbuf, errlen, GS(MSG_QF_NO_EXPANSION));
        return FALSE;
    }
    if (!bd || bd->backend != BD_DEVICE) {
        set_err(errbuf, errlen, GS(MSG_QF_IMAGE_NO_MOUNT));
        return FALSE;
    }

    /* Never start a handler on blocks another DOS device still covers (a
       deleted or resized partition that could not be unmounted, whatever
       its name): two handlers on the same blocks destroy both volumes. */
    if (rdb) {
        char  on[48];
        UQUAD first = RDB_PartStartBlock(rdb, pi);
        UQUAD end   = RDB_PartEndBlock(rdb, pi);
        if (end > first && MountedOnRange(bd, first, end - 1, on, sizeof(on))) {
            char msg[160];
            DP_SNPRINTF(msg, GS(MSG_QF_RANGE_IN_USE_FMT), on[0] ? on : "?");
            set_err(errbuf, errlen, msg);
            return FALSE;
        }
    }

    /* Resolve the filesystem handler before allocating anything, so we can bail
       cleanly when the dostype isn't registered (e.g. a PFS3/SFS the running
       system never loaded). */
    find_filesys(pi->dos_type, &fp);
    if (!fp.found) {
        char msg[96];
        DP_SNPRINTF(msg, GS(MSG_QF_NO_HANDLER_FMT), (unsigned long)pi->dos_type);
        set_err(errbuf, errlen, msg);
        return FALSE;
    }

    /* Pick a DOS device name not already mounted.  Prefer the real drive name;
       fall back to DPF0..DPF9 if it (or an empty name) collides - unless the
       caller needs the real name (a resize remount): mounting a second handler
       under another name while the old one is still alive would put two
       handlers on one partition, so refuse and let the caller require a
       reboot. */
    strncpy(devname, pi->drive_name, sizeof(devname) - 1);
    devname[sizeof(devname) - 1] = '\0';
    if (exact_name && devname[0] && name_in_use(devname)) {
        char msg[96];
        DP_SNPRINTF(msg, GS(MSG_QF_NAME_TAKEN_FMT), devname);
        set_err(errbuf, errlen, msg);
        return FALSE;
    }
    if (devname[0] == '\0' || name_in_use(devname)) {
        for (i = 0; i < 10; i++) {
            DP_SNPRINTF(devname, "DPF%d", i);
            if (!name_in_use(devname)) break;
        }
    }

    /* Same fallback chain as RDB_Write(): the partition's own heads /
       sectors, else the RDB's (script ADDPART leaves them 0 = "the disk's").
       Never 1 x 1: the handler would be started on block LowCyl of the disk
       instead of on the partition. */
    eff_heads = pi->heads   > 0 ? pi->heads   : (rdb ? rdb->heads   : 0);
    eff_secs  = pi->sectors > 0 ? pi->sectors : (rdb ? rdb->sectors : 0);
    if (eff_heads == 0 || eff_secs == 0) {
        set_err(errbuf, errlen, GS(MSG_QF_NO_GEOMETRY));
        return FALSE;
    }

    /* name / exec-device / unit / flags, then the DosEnvec (indices 4 + DE_x).
       Mirrors RDB_Write()'s environment (rdb.c). */
    memset(parmpkt, 0, sizeof(parmpkt));
    parmpkt[0] = (LONG)devname;
    parmpkt[1] = (LONG)bd->devname;
    parmpkt[2] = (LONG)bd->unit;
    parmpkt[3] = 0;                                  /* OpenDevice flags */
    parmpkt[4 + DE_TABLESIZE]    = DE_DOSTYPE;       /* env longwords supplied */
    parmpkt[4 + DE_SIZEBLOCK]    = (pi->block_size > 0 ? pi->block_size : 512) / 4;
    parmpkt[4 + DE_SECORG]       = 0;
    parmpkt[4 + DE_NUMHEADS]     = eff_heads;
    parmpkt[4 + DE_SECSPERBLK]   = pi->sectors_per_block > 0 ? pi->sectors_per_block : 1;
    parmpkt[4 + DE_BLKSPERTRACK] = eff_secs;
    parmpkt[4 + DE_RESERVEDBLKS] = pi->reserved_blks > 0 ? pi->reserved_blks : 2;
    parmpkt[4 + DE_PREFAC]       = 0;
    parmpkt[4 + DE_INTERLEAVE]   = pi->interleave;
    parmpkt[4 + DE_LOWCYL]       = pi->low_cyl;
    parmpkt[4 + DE_UPPERCYL]     = pi->high_cyl;
    parmpkt[4 + DE_NUMBUFFERS]   = pi->num_buffer > 0 ? pi->num_buffer : 30;
    parmpkt[4 + DE_MEMBUFTYPE]   = pi->buf_mem_type;
    parmpkt[4 + DE_MAXTRANSFER]  = pi->max_transfer ? pi->max_transfer : 0x00FFFFFFUL;
    parmpkt[4 + DE_MASK]         = pi->mask ? pi->mask : 0x7FFFFFFEUL;
    parmpkt[4 + DE_BOOTPRI]      = (ULONG)(LONG)pi->boot_pri;
    parmpkt[4 + DE_DOSTYPE]      = pi->dos_type;

    node = MakeDosNode(parmpkt);
    if (!node) {
        set_err(errbuf, errlen, GS(MSG_QF_MAKEDOSNODE_FAIL));
        return FALSE;
    }

    /* Attach the resolved handler (seglist etc.) - MakeDosNode leaves it blank. */
    apply_patch(node, &fp);
    /* The ROM's own FFS has FileSysEntries that name no segment.  The boot code
       fills it in for the partitions it finds; do the same here, as not every
       dos.library does so when the handler is started. */
    if (!node->dn_SegList && !node->dn_Handler &&
        (pi->dos_type & 0xFFFFFF00UL) == 0x444F5300UL)
        node->dn_SegList = ((struct RootNode *)
            ((struct DosLibrary *)DOSBase)->dl_Root)->rn_FileHandlerSegment;
    /* Non-BCPL handlers (FFS etc.) need dn_GlobalVec = -1.  If the FileSysEntry
       didn't patch it, default it so CreateProc doesn't treat the handler as a
       BCPL segment and fail to start it. */
    if (!(fp.patch_flags & 0x0100) && node->dn_GlobalVec == 0)
        node->dn_GlobalVec = (BPTR)-1;

    /* AddDosNode consumes the node on success and starts the handler process. */
    if (!AddDosNode((LONG)pi->boot_pri, ADNF_STARTPROC, node)) {
        set_err(errbuf, errlen, GS(MSG_QF_ADDDOSNODE_FAIL));
        return FALSE;
    }

    if (mounted_name) {
        strncpy(mounted_name, devname, 39);
        mounted_name[39] = '\0';
    }
    set_err(errbuf, errlen, "");
    return TRUE;
}

BOOL QuickFormat_Partition(struct BlockDev *bd, const struct RDBInfo *rdb,
                           const struct PartInfo *pi,
                           char *mounted_name, char *errbuf, ULONG errlen)
{
    char mnt[40];
    char withcolon[44];

    if (mounted_name) mounted_name[0] = '\0';
    if (!QuickFormat_RangeFree(bd, rdb, pi, errbuf, errlen))
        return FALSE;
    if (!MountPartition(bd, rdb, pi, mnt, errbuf, errlen))
        return FALSE;             /* errbuf already set */
    if (mounted_name) {
        strncpy(mounted_name, mnt, 39);
        mounted_name[39] = '\0';
    }

    /* Let the handler come up before formatting (cf. the Delay before Inhibit
       in pfsresize.c). */
    Delay(25);

    DP_SNPRINTF(withcolon, "%s:", mnt);

    /* ACTION_FORMAT requires the filesystem to be inhibited first - otherwise
       the just-started handler is busy validating the (garbage) partition and
       Format() returns ERROR_OBJECT_IN_USE (202).  Same Inhibit pattern as
       pfsresize.c. */
    Inhibit((CONST_STRPTR)withcolon, DOSTRUE);
    if (!Format((CONST_STRPTR)withcolon, (CONST_STRPTR)pi->volume_name,
                pi->dos_type)) {
        char msg[64];
        DP_SNPRINTF(msg, GS(MSG_QF_FORMAT_ERR_FMT), (long)IoErr());
        set_err(errbuf, errlen, msg);
        Inhibit((CONST_STRPTR)withcolon, DOSFALSE);
        return FALSE;   /* left mounted; user can format it manually */
    }
    /* Re-enable the handler so the freshly formatted volume mounts (no reboot). */
    Inhibit((CONST_STRPTR)withcolon, DOSFALSE);

    set_err(errbuf, errlen, "");
    return TRUE;
}

/* PFS3 handler-private DosPackets, as sent by the setfnsize/setdeldir tools
   shipped with PFS3 (verified against the pfs3aio source, struct.h /
   dd_funcs.c).  Arg1 must be ID_PFS_DISK, Arg2 carries the value. */
#define ACTION_PFS_SET_DELDIR 2221
#define ACTION_PFS_SET_FNSIZE 2222
#define ID_PFS_DISK           0x50465302UL   /* 'PFS\2' */
#define PFS_MAX_FNSIZE        107
#define PFS_MAX_DELDIR_BLOCKS 32
#define PFS_DELDIR_PER_BLOCK  31

BOOL QuickFormat_PFS3Tune(const char *mounted_name, ULONG dostype,
                          UWORD deldir_blocks, UWORD fnsize,
                          char *notebuf, ULONG notelen)
{
    struct MsgPort *port;
    char  wc[44];
    char  note[160];
    ULONG len;

    if (notebuf && notelen) notebuf[0] = '\0';
    if (!mounted_name || !mounted_name[0] || !PFS_IsSupportedType(dostype))
        return FALSE;

    /* The handler only accepts these packets with the volume online; a
       just-formatted volume needs a root Lock to come up. */
    MaterializeVolume(mounted_name);

    DP_SNPRINTF(wc, "%s:", mounted_name);
    port = DeviceProc((CONST_STRPTR)wc);
    if (!port) {
        set_err(notebuf, notelen, GS(MSG_QF_PFS3_NOT_SUPPORTED));
        return TRUE;
    }

    /* Raise the maximum filename size (default 107; always safe on a fresh,
       empty volume).  The handler rejects anything below its current size,
       so a requested value at or below the fresh volume's 32 stays as is. */
    if (fnsize == 0 || fnsize > PFS_MAX_FNSIZE) fnsize = PFS_MAX_FNSIZE;
    if (fnsize <= 32) {
        LONG cur = 32;   /* query only (Arg2 = 0) */
        if (DoPkt(port, ACTION_PFS_SET_FNSIZE, ID_PFS_DISK, 0, 0, 0, 0)) {
            cur = IoErr();
        } else if (IoErr() == ERROR_ACTION_NOT_KNOWN) {
            set_err(notebuf, notelen, GS(MSG_QF_PFS3_NOT_SUPPORTED));
            return TRUE;
        }
        DP_SNPRINTF(note, GS(MSG_QF_PFS3_FNSIZE_KEPT_FMT), (long)cur);
    } else if (DoPkt(port, ACTION_PFS_SET_FNSIZE, ID_PFS_DISK, (LONG)fnsize,
              0, 0, 0)) {
        DP_SNPRINTF(note, GS(MSG_QF_PFS3_FNSIZE_OK_FMT), (long)fnsize);
    } else {
        LONG err = IoErr();
        if (err == ERROR_ACTION_NOT_KNOWN) {
            /* Handler predates the packet - setdeldir would fail the same
               way, so report once and stop. */
            set_err(notebuf, notelen, GS(MSG_QF_PFS3_NOT_SUPPORTED));
            return TRUE;
        }
        DP_SNPRINTF(note, GS(MSG_QF_PFS3_FNSIZE_FAIL_FMT), (long)err);
    }

    /* Optionally enable the deldir (hidden deleted-file history). */
    if (deldir_blocks) {
        if (deldir_blocks > PFS_MAX_DELDIR_BLOCKS)
            deldir_blocks = PFS_MAX_DELDIR_BLOCKS;
        len = strlen(note);
        if (DoPkt(port, ACTION_PFS_SET_DELDIR, ID_PFS_DISK,
                  (LONG)deldir_blocks, 0, 0, 0))
            snprintf(note + len, sizeof(note) - len,
                     GS(MSG_QF_PFS3_DELDIR_OK_FMT), (long)deldir_blocks,
                     (long)deldir_blocks * PFS_DELDIR_PER_BLOCK);
        else
            snprintf(note + len, sizeof(note) - len,
                     GS(MSG_QF_PFS3_DELDIR_FAIL_FMT), (long)IoErr());
    }

    set_err(notebuf, notelen, note);
    return TRUE;
}

void MaterializeVolume(const char *name)
{
    struct Process *me;
    APTR  oldwin;
    char  wc[44];
    BPTR  l;

    if (!name || !name[0]) return;
    me = (struct Process *)FindTask(NULL);

    Delay(25);                          /* give the handler time to start */
    oldwin = me->pr_WindowPtr;
    me->pr_WindowPtr = (APTR)-1;        /* suppress our own DOS requesters */
    DP_SNPRINTF(wc, "%s:", name);
    l = Lock((CONST_STRPTR)wc, SHARED_LOCK);   /* brings the volume online */
    if (l) UnLock(l);
    me->pr_WindowPtr = oldwin;
}

BOOL MountPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi,
                    char *mounted_name, char *errbuf, ULONG errlen)
{
    return mount_partition(bd, rdb, pi, FALSE, mounted_name, errbuf, errlen);
}

BOOL RemountPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                      const struct PartInfo *pi,
                      char *mounted_name, char *errbuf, ULONG errlen)
{
    return mount_partition(bd, rdb, pi, TRUE, mounted_name, errbuf, errlen);
}

BOOL UnmountDevice(const char *name, char *errbuf, ULONG errlen)
{
    struct DosList *dl, *de;
    struct MsgPort *task = NULL;

    if (!name || !name[0]) {
        set_err(errbuf, errlen, GS(MSG_QF_NO_NAME));
        return FALSE;
    }

    /* Is it mounted?  Grab the handler port while we hold the list lock. */
    dl = LockDosList(LDF_DEVICES | LDF_READ);
    de = FindDosEntry(dl, (CONST_STRPTR)name, LDF_DEVICES);
    if (de) task = de->dol_Task;
    UnLockDosList(LDF_DEVICES | LDF_READ);
    if (!de) {
        set_err(errbuf, errlen, "");
        return TRUE;            /* not mounted - nothing to do */
    }

    /* Ask the handler to flush and quit.  ACTION_DIE returns DOSFALSE when the
       volume is in use (open files/locks), which keeps us from yanking a busy
       device out from under the user. */
    if (task) {
        if (!DoPkt(task, ACTION_DIE, 0, 0, 0, 0, 0)) {
            set_err(errbuf, errlen, GS(MSG_QF_VOLUME_IN_USE));
            return FALSE;
        }
    }

    /* Remove the device node so the now-dead handler can't be restarted on
       stale (possibly re-allocated) cylinders. */
    dl = LockDosList(LDF_DEVICES | LDF_WRITE);
    de = FindDosEntry(dl, (CONST_STRPTR)name, LDF_DEVICES);
    if (de) RemDosEntry(de);
    UnLockDosList(LDF_DEVICES | LDF_WRITE);

    set_err(errbuf, errlen, "");
    return TRUE;
}

/* ci_dev_eq - case-insensitive compare of a C string against a DOS name held
 * in a BSTR (byte 0 = length, bytes 1.. = chars). */
static BOOL ci_dev_eq(const UBYTE *bstr, const char *cstr)
{
    UBYTE len, k;
    if (!bstr || !cstr) return FALSE;
    len = bstr[0];
    /* Kickstart's boot-time mounts store the device name with the NUL counted
       in the length (17 for "brcm-emmc.device"). */
    if (len > 0 && bstr[len] == '\0') len--;
    for (k = 0; k < len; k++) {
        char a = (char)bstr[1 + k], b = cstr[k];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return FALSE;
        if (b == '\0') return FALSE;   /* cstr ended early */
    }
    return (cstr[len] == '\0');        /* exact length match */
}

/* drv_eq - the same for the exec device name in fssm_Device, which is read up
 * to its NUL, whatever its length byte says (DevName_Copy): these compares
 * decide whether a drive counts as in use. */
static BOOL drv_eq(const UBYTE *bstr, const char *cstr)
{
    char name[64];
    UWORD k;
    if (!bstr || !cstr) return FALSE;
    if (!DevName_Copy(bstr, name, sizeof(name))) return FALSE;
    for (k = 0; ; k++) {
        char a = name[k], b = cstr[k];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return FALSE;
        if (a == '\0') return TRUE;
    }
}

/* Device name, unit and start block (512-byte blocks) of a DOS device entry.
   FALSE for entries without a FileSysStartupMsg and a usable DosEnvec. */
static BOOL de_where(struct DosList *de, const UBYTE **devb, ULONG *unit,
                     UQUAD *start)
{
    struct FileSysStartupMsg *fssm;
    const ULONG *env;

    /* dol_Startup < 1024 is a plain integer (AUX:/SER:/PIPE:), not a BPTR */
    if ((ULONG)de->dol_misc.dol_handler.dol_Startup < 1024) return FALSE;
    fssm = (struct FileSysStartupMsg *)
           BADDR(de->dol_misc.dol_handler.dol_Startup);
    if (!fssm || (ULONG)fssm->fssm_Device < 256) return FALSE;
    env = (const ULONG *)BADDR(fssm->fssm_Environ);
    if ((ULONG)fssm->fssm_Environ < 256 || env[DE_TABLESIZE] < DE_UPPERCYL)
        return FALSE;
    *devb  = (const UBYTE *)BADDR(fssm->fssm_Device);
    *unit  = fssm->fssm_Unit;
    *start = (UQUAD)env[DE_LOWCYL] * env[DE_NUMHEADS] * env[DE_BLKSPERTRACK] *
             ((env[DE_SIZEBLOCK] >= 256) ? env[DE_SIZEBLOCK] / 128 : 1);
    return TRUE;
}

/* Handler port of the volume mounted from partition *pi, for the PFS3
   packets: the DOS entry on this device + unit whose DosEnvec starts at the
   partition's first block.  Fills st->state/name/via; NULL unless found. */
static struct MsgPort *pfs_port(struct BlockDev *bd, const struct RDBInfo *rdb,
                                const struct PartInfo *pi,
                                struct PFS3FNState *st)
{
    struct DosList *dl;
    struct MsgPort *port = NULL;
    BOOL   ours = FALSE;
    ULONG  heads, secs, spb;
    UQUAD  first;

    st->state   = PFS3FN_NOT_MOUNTED;
    st->name[0] = st->via[0] = '\0';
    if (!bd || bd->backend != BD_DEVICE || !rdb) return NULL;
    heads = pi->heads   > 0 ? pi->heads   : rdb->heads;
    secs  = pi->sectors > 0 ? pi->sectors : rdb->sectors;
    spb   = (pi->block_size >= 1024) ? (pi->block_size / 512) : 1;
    first = (UQUAD)pi->low_cyl * heads * secs * spb;

    dl = LockDosList(LDF_DEVICES | LDF_READ);
    while (!ours && (dl = NextDosEntry(dl, LDF_DEVICES)) != NULL) {
        const UBYTE *devb, *nm = (const UBYTE *)BADDR(dl->dol_Name);
        ULONG unit, n;
        UQUAD start;
        if (!nm || !de_where(dl, &devb, &unit, &start)) continue;
        if (unit == bd->unit && start == first && drv_eq(devb, bd->devname)) {
            n = nm[0];
            if (n > sizeof(st->name) - 2) n = sizeof(st->name) - 2;
            memcpy(st->name, nm + 1, n);
            st->name[n] = '\0';
            port = dl->dol_Task;
            ours = TRUE;
        } else if (!st->via[0] && ci_dev_eq(nm, pi->drive_name)) {
            char dn[40];
            DevName_Copy(devb, dn, sizeof(dn));
            snprintf(st->via, sizeof(st->via), GS(MSG_PFSFN_VIA_FMT), dn,
                     (unsigned long)unit, (unsigned long)start);
        }
    }
    UnLockDosList(LDF_DEVICES | LDF_READ);

    if (!ours) {
        if (st->via[0]) st->state = PFS3FN_OTHER;
        return NULL;
    }
    if (!port) {            /* mounted but never used: start the handler */
        char wc[44];
        DP_SNPRINTF(wc, "%s:", st->name);
        port = DeviceProc((CONST_STRPTR)wc);
        if (!port) {
            st->state = PFS3FN_NO_ANSWER;
            st->err   = IoErr();
            return NULL;
        }
    }
    st->state = PFS3FN_LIVE;
    return port;
}

void PFS3_QueryFNSize(struct BlockDev *bd, const struct RDBInfo *rdb,
                      const struct PartInfo *pi, struct PFS3FNState *st)
{
    struct MsgPort *port;

    memset(st, 0, sizeof(*st));
    if (!pi) return;
    st->disk = PFS_ReadFNSize(bd, rdb, pi);
    port = pfs_port(bd, rdb, pi, st);
    if (!port) return;
    if (DoPkt(port, ACTION_PFS_SET_FNSIZE, ID_PFS_DISK, 0, 0, 0, 0)) {
        LONG v = IoErr();
        if (v >= 30 && v <= PFS_MAX_FNSIZE) { st->live = v; return; }
        st->err = v;
    } else {
        st->err = IoErr();
    }
    st->state = PFS3FN_NO_ANSWER;
}

BOOL PFS3_SetFNSize(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi, LONG fnsize, LONG *err)
{
    struct PFS3FNState st;
    struct MsgPort    *port;

    if (err) *err = 0;
    memset(&st, 0, sizeof(st));
    port = pfs_port(bd, rdb, pi, &st);
    if (!port) { if (err) *err = ERROR_DEVICE_NOT_MOUNTED; return FALSE; }
    if (DoPkt(port, ACTION_PFS_SET_FNSIZE, ID_PFS_DISK, fnsize, 0, 0, 0))
        return TRUE;
    if (err) *err = IoErr();
    return FALSE;
}

/* match_partition - scan the (already locked) device list for the entry that is
 * *our* partition: its DOS name matches the on-disk RDB name AND it is backed
 * by our exec device + unit.  Matching by name alone is unsafe - a foreign
 * device may share the name (e.g. a pre-existing DH2 on another drive), which
 * we must NEVER unmount - so the device+unit qualification is what makes the
 * on-disk name unambiguous. */
static struct DosList *match_partition(struct DosList *head,
                                       const char *devname, ULONG unit,
                                       const char *partname)
{
    struct DosList *dl = head;
    while ((dl = NextDosEntry(dl, LDF_DEVICES)) != NULL) {
        struct FileSysStartupMsg *fssm;
        const UBYTE *devb;
        const UBYTE *nm;

        /* dol_Startup < 1024 is a plain integer (AUX:/SER:/PIPE:), not a BPTR */
        if ((ULONG)dl->dol_misc.dol_handler.dol_Startup < 1024) continue;
        fssm = (struct FileSysStartupMsg *)
               BADDR(dl->dol_misc.dol_handler.dol_Startup);
        if (!fssm) continue;
        if (fssm->fssm_Unit != unit) continue;
        if ((ULONG)fssm->fssm_Device < 256) continue;

        devb = (const UBYTE *)BADDR(fssm->fssm_Device);
        if (!drv_eq(devb, devname)) continue;

        nm = (const UBYTE *)BADDR(dl->dol_Name);
        if (!ci_dev_eq(nm, partname)) continue;

        return dl;     /* our disk's partition, by its on-disk RDB name */
    }
    return NULL;
}

/* The volume a handler has in the DOS list now, NULL if none. */
static struct DosList *volume_of(struct MsgPort *task, BOOL *locked)
{
    struct DosList *dl, *vol = NULL;

    *locked = FALSE;
    dl = LockDosList(LDF_VOLUMES | LDF_READ);
    while ((dl = NextDosEntry(dl, LDF_VOLUMES)) != NULL)
        if (dl->dol_Task == task) {
            vol = dl;
            if (dl->dol_misc.dol_volume.dol_LockList) *locked = TRUE;
        }
    UnLockDosList(LDF_VOLUMES | LDF_READ);
    return vol;
}

/* id_DiskType as the handler reports it, 0 if it does not answer. */
static ULONG disk_type_of(struct MsgPort *task)
{
    ULONG buf[(sizeof(struct InfoData) + 3) / 4 + 1];
    struct InfoData *id = (struct InfoData *)(((ULONG)buf + 3) & ~3UL);

    memset(buf, 0, sizeof(buf));
    if (!DoPkt(task, ACTION_DISK_INFO, MKBADDR(id), 0, 0, 0, 0)) return 0;
    return (ULONG)id->id_DiskType;
}

/* Inhibit an FFS handler and tell whether its volume is free.  FFS keeps its
 * locks and open files to itself while the disk is in the drive; only when it
 * lets go of the volume does it show them: a volume nobody holds leaves the DOS
 * list, one with locks stays there without a handler.
 * TRUE: free, and the handler stays inhibited.  FALSE: held, not to be told, or
 * it refuses to be inhibited; it works on as before. */
static BOOL ffs_inhibit_free(struct MsgPort *task)
{
    struct DosList *dl, *was;
    BOOL  held;
    ULONG type = disk_type_of(task);
    int   i;

    /* Inhibited already, e.g. after a NOUNMOUNT grow: its volume entry has no
       dol_Task, so nobody can tell whether there are locks on it. */
    if (type == 0 || type == 0x42555359UL /* 'BUSY' */) return FALSE;
    was = volume_of(task, &held);
    /* A DOS disk without a volume: FFS is still mounting it, or it is of a kind
       this FFS cannot read.  When none has come after 5 s nobody can have a lock
       on it. */
    if ((type & 0xFFFFFF00UL) == 0x444F5300UL)
        for (i = 0; i < 50 && !was; i++) {
            Delay(5);
            was = volume_of(task, &held);
        }
    if (held) return FALSE;
    if (!DoPkt(task, ACTION_INHIBIT, DOSTRUE, 0, 0, 0, 0)) return FALSE;
    if (was) {
        dl = LockDosList(LDF_VOLUMES | LDF_READ);
        while ((dl = NextDosEntry(dl, LDF_VOLUMES)) != NULL)
            if (dl == was) held = TRUE;
        UnLockDosList(LDF_VOLUMES | LDF_READ);
    }
    if (held) {
        BOOL locked;
        DoPkt(task, ACTION_INHIBIT, DOSFALSE, 0, 0, 0, 0);
        /* FFS mounts the volume again on its own time; up to 5 s. */
        for (i = 0; i < 50 && !volume_of(task, &locked); i++) Delay(5);
    }
    return (BOOL)!held;
}

/* UnmountPartition - take *our* partition offline before an offline grow.
 *
 * Unlike UnmountDevice (name-only), this matches the on-disk RDB name *on our
 * device+unit*, so it is immune to DOS-name collisions with other drives: a
 * foreign partition that shares the name lives on a different device and is
 * left untouched.
 *
 * Returns TRUE if our partition is now offline (whether it was mounted and we
 * unmounted it, or it was never mounted on this device).  Returns FALSE only
 * when our partition's handler is genuinely busy (open files/locks) after a
 * short grace period.  progress (may be NULL) is called once if we have to
 * wait for a just-mounted volume to settle. */
BOOL UnmountPartition(struct BlockDev *bd, const char *name,
                      UnmountProgressFn progress, void *ud,
                      char *errbuf, ULONG errlen)
{
    struct DosList *dl, *de;
    struct MsgPort *task = NULL;

    if (!bd || !name || !name[0]) {
        set_err(errbuf, errlen, GS(MSG_QF_NO_NAME));
        return FALSE;
    }

    dl = LockDosList(LDF_DEVICES | LDF_READ);
    de = match_partition(dl, bd->devname, bd->unit, name);
    if (de) task = de->dol_Task;
    UnLockDosList(LDF_DEVICES | LDF_READ);
    if (!de) {
        /* A DOS device of that name that is NOT recognisably ours (different
           exec device name or unit in its startup message) may still be a
           live handler on this very partition - e.g. mounted through another
           driver alias.  Treating it as "not mounted" would let the caller
           resize under a live handler, so report it as busy instead; the
           caller then falls back to its inhibit-and-reboot path. */
        if (name_in_use(name)) {
            char msg[128];
            DP_SNPRINTF(msg, GS(MSG_QF_MOUNTED_OTHER_FMT), name, bd->devname,
                        (unsigned long)bd->unit);
            set_err(errbuf, errlen, msg);
            return FALSE;
        }
        set_err(errbuf, errlen, "");
        return TRUE;            /* our partition is not mounted - nothing to do */
    }

    /* Ask the handler to flush and quit.  A freshly mounted/formatted volume
       (e.g. just created with ADDPART VOLNAME=) is briefly busy while the
       handler settles and the FFS validator runs, so the first ACTION_DIE can
       spuriously fail.  Retry a few times: a genuinely busy volume (real open
       files/locks) still fails after the grace period. */
    if (task) {
        int  tries;
        BOOL died = FALSE;
        for (tries = 0; tries < 8; tries++) {
            /* Inhibited by somebody else, e.g. after a NOUNMOUNT grow: the
               handler has lost sight of the locks on its volume, and the FFS of
               3.2 and pfs3aio would end in spite of them.  Whoever holds one
               waits for ever then. */
            if (disk_type_of(task) == 0x42555359UL /* 'BUSY' */) {
                if (tries == 0 && progress) progress(ud, GS(MSG_QF_WAIT_SETTLE));
                Delay(25);
                continue;
            }
            if (DoPkt(task, ACTION_DIE, 0, 0, 0, 0, 0)) { died = TRUE; break; }
            /* The FFS of Kickstart 2.0 to 3.1 does not know the packet at all.
               When nobody holds the volume, leave the handler inhibited: it has
               let go of the disk and neither reads nor writes it.  Its process
               stays, idle, until the next reset.  A volume written to a moment
               ago is held by FFS itself for a few seconds, hence the retries. */
            if (IoErr() == ERROR_ACTION_NOT_KNOWN && ffs_inhibit_free(task)) {
                died = TRUE;
                break;
            }
            if (tries == 0 && progress) progress(ud, GS(MSG_QF_WAIT_SETTLE));
            Delay(25);          /* ~0.5s on PAL; up to ~4s total before giving up */
        }
        if (!died) {
            set_err(errbuf, errlen, GS(MSG_QF_VOLUME_IN_USE));
            return FALSE;
        }
    }

    /* Re-find the same entry (our name on our device+unit) and remove it. */
    dl = LockDosList(LDF_DEVICES | LDF_WRITE);
    de = match_partition(dl, bd->devname, bd->unit, name);
    if (de) RemDosEntry(de);
    UnLockDosList(LDF_DEVICES | LDF_WRITE);

    /* The name must now be free, or the remount cannot reuse it. */
    if (name_in_use(name)) {
        char msg[96];
        DP_SNPRINTF(msg, GS(MSG_QF_NAME_TAKEN_FMT), name);
        set_err(errbuf, errlen, msg);
        return FALSE;
    }

    set_err(errbuf, errlen, "");
    return TRUE;
}

/* ================================================================== */
/* QuickFormat_EnsureHandler - make sure a filesystem handler for      */
/* dostype exists in FileSystem.resource, loading it from the RDB if   */
/* necessary (exactly what the ROM strap does at boot).                */
/*                                                                     */
/* Source 1: the RDB's own FSHD/LSEG code (RDB_Read keeps it in        */
/*           FSInfo.code) - relocated into a SegList with              */
/*           InternalLoadSeg() reading from memory.                    */
/* Source 2: the handler path stored in the FSHD (e.g. "L:pfs3aio")    */
/*           via plain LoadSeg(), when the RDB carries no code.        */
/*                                                                     */
/* On success a FileSysEntry (ln_Name "AmiPart") is added to the      */
/* resource, so the existing find_filesys()/apply_patch() machinery -  */
/* and every later mount until reboot - just works.  The entry, its    */
/* name and the SegList are allocated with AllocMem and deliberately   */
/* never freed: the resource owns them for the rest of this uptime,    */
/* same as ROM-strap-loaded filesystems.                               */
/* ================================================================== */

/* Relocate raw LSEG hunk code into a SegList by round-tripping it
   through a RAM-backed temp file and the OS's own LoadSeg() - the
   loader that handles every hunk variant correctly.  (InternalLoadSeg
   with memory-read hooks would avoid the file, but its hooks take
   register arguments, which this toolchain cannot express in C.)
   The temp file is deleted immediately; the SegList lives on. */
static BPTR qf_loadseg_mem(const UBYTE *data, ULONG size)
{
    static const char *paths[] = {
        "T:amipart_fs.ldtmp", "RAM:amipart_fs.ldtmp"
    };
    int i;
    for (i = 0; i < 2; i++) {
        BPTR fh = Open((CONST_STRPTR)paths[i], MODE_NEWFILE);
        BPTR seg;
        LONG wr;
        if (!fh) continue;
        wr = Write(fh, (APTR)data, (LONG)size);
        Close(fh);
        if (wr != (LONG)size) {
            DeleteFile((CONST_STRPTR)paths[i]);
            continue;
        }
        seg = LoadSeg((CONST_STRPTR)paths[i]);
        DeleteFile((CONST_STRPTR)paths[i]);
        if (seg) return seg;
    }
    return 0;
}

BOOL QuickFormat_EnsureHandler(const struct RDBInfo *rdb, ULONG dostype,
                               char *errbuf, ULONG errlen)
{
    struct FileSysResource *fsr;
    struct FileSysEntry    *fse;
    const struct FSInfo    *fi = NULL;
    BPTR   seg = 0;
    char  *name;
    UWORD  i;
    char   msg[96];

    set_err(errbuf, errlen, "");
    fsr = (struct FileSysResource *)OpenResource("FileSystem.resource");
    if (!fsr) {
        set_err(errbuf, errlen, GS(MSG_QF_NO_EXPANSION));
        return FALSE;
    }

    /* Already available?  Same matching rule as find_filesys(): exact
       dostype, or any FFS-family entry for a DOS\x request. */
    {
        BOOL found = FALSE;
        Forbid();
        for (fse = (struct FileSysEntry *)fsr->fsr_FileSysEntries.lh_Head;
             fse->fse_Node.ln_Succ;
             fse = (struct FileSysEntry *)fse->fse_Node.ln_Succ) {
            if (fse->fse_DosType == dostype ||
                ((dostype & 0xFFFFFF00UL) == 0x444F5300UL &&
                 (fse->fse_DosType & 0xFFFFFF00UL) == 0x444F5300UL)) {
                found = TRUE;
                break;
            }
        }
        Permit();
        if (found) return TRUE;
    }

    /* Not resident - find the filesystem in the RDB. */
    if (rdb) {
        for (i = 0; i < rdb->num_fs; i++) {
            if (rdb->filesystems[i].dos_type == dostype) {
                fi = &rdb->filesystems[i];
                break;
            }
        }
    }
    if (!fi) {
        DP_SNPRINTF(msg, GS(MSG_QF_ENS_NOT_IN_RDB_FMT),
                    (unsigned long)dostype);
        set_err(errbuf, errlen, msg);
        return FALSE;
    }

    if (fi->code && fi->code_size)
        seg = qf_loadseg_mem(fi->code, fi->code_size);
    if (!seg && fi->fs_name[0])
        seg = LoadSeg((CONST_STRPTR)fi->fs_name);
    if (!seg) {
        DP_SNPRINTF(msg, GS(MSG_QF_ENS_LOAD_FAIL_FMT),
                    (unsigned long)dostype);
        set_err(errbuf, errlen, msg);
        return FALSE;
    }

    fse  = (struct FileSysEntry *)AllocMem(sizeof(*fse),
                                           MEMF_PUBLIC | MEMF_CLEAR);
    name = (char *)AllocMem(16, MEMF_PUBLIC);
    if (!fse || !name) {
        if (fse)  FreeMem(fse, sizeof(*fse));
        if (name) FreeMem(name, 16);
        UnLoadSeg(seg);
        { char m[128];
          snprintf(m, sizeof(m), GS(MSG_QF_ENS_LOAD_FAIL_FMT), (unsigned long)dostype);
          set_err(errbuf, errlen, m); }
        return FALSE;
    }
    memcpy(name, "AmiPart", sizeof("AmiPart"));

    fse->fse_Node.ln_Name = name;
    fse->fse_DosType    = dostype;
    fse->fse_Version    = fi->version;
    /* FSHD patch flags say which fields the handler wants copied into
       the DeviceNode; a zero (sloppy FSHD) falls back to the classic
       SegList+GlobalVec pair. */
    fse->fse_PatchFlags = fi->patch_flags ? fi->patch_flags : 0x0180;
    fse->fse_SegList    = seg;
    fse->fse_GlobalVec  = fi->global_vec ? fi->global_vec : -1;
    fse->fse_StackSize  = fi->stack_size ? fi->stack_size : 4096;
    fse->fse_Priority   = fi->priority;

    Forbid();
    AddHead(&fsr->fsr_FileSysEntries, &fse->fse_Node);
    Permit();
    return TRUE;
}

/* DOS devices on bd's device+unit whose DosEnvec range shares a block with
   device blocks first..last: their number, and their names (C strings, no
   colon, separated by spaces) in names.  A device whose handler has not been
   started yet (dol_Task == NULL) counts as well: the first access to it
   starts a handler on the old DosEnvec.  Same walk as
   MountedPartitionsOnDevice below. */
UWORD MountedOnRange(struct BlockDev *bd, UQUAD first, UQUAD last,
                     char *names, ULONG nsz)
{
    struct DosList *dl;
    UWORD n = 0;
    ULONG used = 0;

    if (names && nsz) names[0] = '\0';
    if (!bd || bd->backend != BD_DEVICE) return 0;

    dl = LockDosList(LDF_DEVICES | LDF_READ);
    while ((dl = NextDosEntry(dl, LDF_DEVICES)) != NULL) {
        struct FileSysStartupMsg *fssm;
        const UBYTE *devb, *nm;
        const ULONG *env;
        UQUAD bpc, lo, hi;

        if ((ULONG)dl->dol_misc.dol_handler.dol_Startup < 1024) continue;
        fssm = (struct FileSysStartupMsg *)
               BADDR(dl->dol_misc.dol_handler.dol_Startup);
        if (!fssm) continue;
        if (fssm->fssm_Unit != bd->unit) continue;
        if ((ULONG)fssm->fssm_Device < 256) continue;
        devb = (const UBYTE *)BADDR(fssm->fssm_Device);
        if (!drv_eq(devb, bd->devname)) continue;

        env = (const ULONG *)BADDR(fssm->fssm_Environ);
        if (!env || env[DE_TABLESIZE] < DE_UPPERCYL) continue;
        /* 512-byte device blocks per cylinder (DE_SIZEBLOCK is in longs) */
        bpc = (UQUAD)env[DE_NUMHEADS] * env[DE_BLKSPERTRACK] *
              ((env[DE_SIZEBLOCK] >= 256) ? env[DE_SIZEBLOCK] / 128 : 1);
        if (bpc == 0 || env[DE_UPPERCYL] < env[DE_LOWCYL]) continue;
        lo = (UQUAD)env[DE_LOWCYL] * bpc;
        hi = ((UQUAD)env[DE_UPPERCYL] + 1) * bpc - 1;
        if (lo > last || hi < first) continue;

        n++;
        nm = (const UBYTE *)BADDR(dl->dol_Name);
        if (names && nm && nm[0] && used + (ULONG)nm[0] + 2 < nsz) {
            if (used) names[used++] = ' ';
            memcpy(names + used, nm + 1, nm[0]);
            used += nm[0];
            names[used] = '\0';
        }
    }
    UnLockDosList(LDF_DEVICES | LDF_READ);
    return n;
}

BOOL DosNameInUse(const char *name)
{
    return (name && name[0]) ? name_in_use(name) : FALSE;
}

BOOL TakeRangeOfflineWhy(struct BlockDev *bd, UQUAD first, UQUAD last,
                         char *who, ULONG whosz, char *why, ULONG whysz)
{
    char  names[48], reason[96];
    UWORD tries, k;

    set_err(who, whosz, "");
    set_err(why, whysz, "");
    if (!bd || bd->backend != BD_DEVICE) return TRUE;
    if (last < first) return TRUE;
    names[0] = '\0';

    /* More than one device can sit on the range (stale table entries);
       each successful unmount removes one, so this terminates.  names holds
       as many as fit; the first one is taken offline each time round. */
    for (tries = 0; tries < MAX_PARTITIONS + 8; tries++) {
        if (!MountedOnRange(bd, first, last, names, sizeof(names)))
            return TRUE;
        if (!names[0]) break;              /* a device without a usable name */
        for (k = 0; names[k] && names[k] != ' '; k++) ;
        names[k] = '\0';
        reason[0] = '\0';
        /* A device whose handler was never started has no process to ask:
           UnmountPartition then only removes its DOS list entry. */
        if (!UnmountPartition(bd, names, NULL, NULL, reason, sizeof(reason))) {
            set_err(who, whosz, names);
            set_err(why, whysz, reason[0] ? reason : GS(MSG_MOVE_IN_USE));
            return FALSE;
        }
    }
    set_err(who, whosz, names[0] ? names : "?");
    set_err(why, whysz, GS(MSG_MOVE_IN_USE));
    return FALSE;
}

BOOL TakeRangeOffline(struct BlockDev *bd, UQUAD first, UQUAD last,
                      char *errbuf, ULONG errlen)
{
    char who[48], why[96], msg[200];

    set_err(errbuf, errlen, "");
    if (TakeRangeOfflineWhy(bd, first, last, who, sizeof(who), why, sizeof(why)))
        return TRUE;
    DP_SNPRINTF(msg, GS(MSG_PM_MOUNTED_BUSY_FMT), who, why);
    set_err(errbuf, errlen, msg);
    return FALSE;
}

BOOL QuickFormat_RangeFree(struct BlockDev *bd, const struct RDBInfo *rdb,
                           const struct PartInfo *pi,
                           char *errbuf, ULONG errlen)
{
    char  why[200], on[48], msg[160];
    UQUAD first, end;

    if (TakePartOffline(bd, rdb, pi, why, sizeof(why))) {
        set_err(errbuf, errlen, "");
        return TRUE;
    }
    on[0] = '\0';
    first = RDB_PartStartBlock(rdb, pi);
    end   = RDB_PartEndBlock(rdb, pi);
    if (end > first) MountedOnRange(bd, first, end - 1, on, sizeof(on));
    DP_SNPRINTF(msg, GS(MSG_QF_RANGE_IN_USE_FMT), on[0] ? on : "?");
    set_err(errbuf, errlen, msg);
    return FALSE;
}

BOOL TakePartOffline(struct BlockDev *bd, const struct RDBInfo *rdb,
                     const struct PartInfo *pi, char *errbuf, ULONG errlen)
{
    UQUAD first, end;

    set_err(errbuf, errlen, "");
    if (!bd || bd->backend != BD_DEVICE || !rdb || !pi) return TRUE;
    first = RDB_PartStartBlock(rdb, pi);
    end   = RDB_PartEndBlock(rdb, pi);
    if (end <= first) return TRUE;          /* callers report bad geometry */
    return TakeRangeOffline(bd, first, end - 1, errbuf, errlen);
}

UWORD MountedPartitionsOnDevice(struct BlockDev *bd, char *names, ULONG nsz)
{
    struct DosList *dl;
    UWORD n = 0;
    ULONG used = 0;

    if (names && nsz) names[0] = '\0';
    if (!bd || bd->backend != BD_DEVICE) return 0;

    dl = LockDosList(LDF_DEVICES | LDF_READ);
    while ((dl = NextDosEntry(dl, LDF_DEVICES)) != NULL) {
        struct FileSysStartupMsg *fssm;
        const UBYTE *devb, *nm;

        /* no dol_Task = handler not started yet: it counts, the first
           access starts it on the DosEnvec it was mounted with */
        if ((ULONG)dl->dol_misc.dol_handler.dol_Startup < 1024) continue;
        fssm = (struct FileSysStartupMsg *)
               BADDR(dl->dol_misc.dol_handler.dol_Startup);
        if (!fssm) continue;
        if (fssm->fssm_Unit != bd->unit) continue;
        if ((ULONG)fssm->fssm_Device < 256) continue;
        devb = (const UBYTE *)BADDR(fssm->fssm_Device);
        if (!drv_eq(devb, bd->devname)) continue;

        n++;
        nm = (const UBYTE *)BADDR(dl->dol_Name);
        if (names && nm && used + (ULONG)nm[0] + 2 < nsz) {
            if (used) names[used++] = ' ';
            memcpy(names + used, nm + 1, nm[0]);
            used += nm[0];
            names[used] = '\0';
        }
    }
    UnLockDosList(LDF_DEVICES | LDF_READ);
    return n;
}
