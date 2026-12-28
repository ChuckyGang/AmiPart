/*
 * rdb.c - Block device I/O and RDB read/write for AmiPart.
 *
 * Stage 1: BlockDev_Open / BlockDev_Close / BlockDev_ReadBlock /
 *          BlockDev_WriteBlock / BlockDev_HasMBR.
 * RDB_Read / RDB_Write / RDB_InitFresh added in later stages.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/io.h>
#include <exec/ports.h>
#include <exec/lists.h>
#include <exec/nodes.h>
#include <exec/tasks.h>
#include <devices/trackdisk.h>
#include <devices/scsidisk.h>
#include <devices/hardblocks.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/filehandler.h>
#include <exec/errors.h>
#include <proto/exec.h>
#include <proto/dos.h>
#ifdef AMIGA_COMPAT_H
#include <stdlib.h>      /* getenv: AMIPART_KICKSTART, see RDB_OldKickstart() */
#endif

#include "clib.h"
#include "rdb.h"
#include "rdbbe.h"
#include "mbr.h"
#include "locale_support.h"

/* TD_READ64/TD_WRITE64 are not in the Bartman SDK trackdisk.h but are
   supported by most modern AmigaOS hard disk drivers (CMD_NONSTD=9). */
#ifndef TD_WRITE64
#define TD_WRITE64  (CMD_NONSTD + 16)   /* = 25 */
#endif
#ifndef TD_READ64
#define TD_READ64   (CMD_NONSTD + 15)   /* = 24 */
#endif

/* New-Style Device query (devices/newstyle.h is absent from the Bartman SDK).
   NSCMD_DEVICEQUERY (0x4000) is deliberately chosen so that pre-NSD drivers
   reject it with IOERR_NOCMD, making it a safe "is this a modern driver?"
   probe.  A driver that lists NSCMD_TD_READ64 reports honest 64-bit geometry,
   so its TD_GETGEOMETRY size can be trusted without the past-end capacity
   probe (which can hang/crash drivers that mishandle out-of-range reads). */
#ifndef NSCMD_DEVICEQUERY
#define NSCMD_DEVICEQUERY  0x4000
#define NSCMD_TD_READ64    0xC000
struct NSDeviceQueryResult {
    ULONG        DevQueryFormat;     /* always 0                      */
    ULONG        SizeAvailable;      /* bytes the driver filled in    */
    UWORD        DeviceType;
    UWORD        DeviceSubType;
    const UWORD *SupportedCommands;  /* 0-terminated command list     */
};
#endif
#ifndef NSCMD_TD_WRITE64
#define NSCMD_TD_WRITE64   0xC001
#endif
#ifndef TDERR_NotSpecified
#define TDERR_NotSpecified 20
#endif

/* ------------------------------------------------------------------ */
/* Local CreateMsgPort / DeleteMsgPort                                 */
/* (amiga.lib is not available in the ELF toolchain)                  */
/* ------------------------------------------------------------------ */

static struct MsgPort *local_create_port(void)
{
    struct MsgPort *port;
    BYTE sig = AllocSignal(-1);
    if (sig < 0) return NULL;

    port = (struct MsgPort *)AllocMem(sizeof(*port), MEMF_PUBLIC | MEMF_CLEAR);
    if (!port) { FreeSignal(sig); return NULL; }

    port->mp_Node.ln_Type = NT_MSGPORT;
    port->mp_Flags        = PA_SIGNAL;
    port->mp_SigBit       = (UBYTE)sig;
    port->mp_SigTask      = FindTask(NULL);

    port->mp_MsgList.lh_Head     = (struct Node *)&port->mp_MsgList.lh_Tail;
    port->mp_MsgList.lh_Tail     = NULL;
    port->mp_MsgList.lh_TailPred = (struct Node *)&port->mp_MsgList.lh_Head;

    return port;
}

static void local_delete_port(struct MsgPort *port)
{
    if (!port) return;
    FreeSignal((BYTE)port->mp_SigBit);
    FreeMem(port, sizeof(*port));
}

/* ------------------------------------------------------------------ */
/* try_read_capacity                                                   */
/* Issue SCSI READ CAPACITY(10) directly to the drive via HD_SCSICMD. */
/* Returns TRUE and fills out_total and out_blksz on success.          */
/* ------------------------------------------------------------------ */

static BOOL try_read_capacity(struct BlockDev *bd,
                               ULONG *out_total, ULONG *out_blksz)
{
    struct SCSICmd scsi;
    UBYTE *buf;     /* sector-sized + long-aligned, NOT an 8-byte stack array:
                       IDE-as-SCSI drivers (e.g. lide.device) transfer a whole
                       512-byte sector for HD_SCSICMD passthrough regardless of
                       the CDB allocation length, and do word-wide PIO that
                       needs even alignment.  A small/odd stack buffer is
                       overrun, smashing the exec memory list -> Guru 81000005
                       (AN_MemCorrupt) and a reboot during the unit probe. */
    UBYTE cdb[10];
    UBYTE sense[18];
    BOOL  ok = FALSE;

    buf = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) return FALSE;

    memset(&scsi,  0, sizeof(scsi));
    memset(cdb,    0, sizeof(cdb));
    memset(sense,  0, sizeof(sense));

    cdb[0] = 0x25;  /* READ CAPACITY (10) */

    scsi.scsi_Data        = (UWORD *)buf;
    scsi.scsi_Length      = 8;
    scsi.scsi_Command     = cdb;
    scsi.scsi_CmdLength   = 10;
    scsi.scsi_Flags       = SCSIF_READ | SCSIF_AUTOSENSE;
    scsi.scsi_SenseData   = sense;
    scsi.scsi_SenseLength = sizeof(sense);

    bd->iotd.iotd_Req.io_Command = HD_SCSICMD;
    bd->iotd.iotd_Req.io_Length  = sizeof(scsi);
    bd->iotd.iotd_Req.io_Data    = (APTR)&scsi;
    bd->iotd.iotd_Req.io_Flags   = 0;
    bd->iotd.iotd_Count          = 0;

    if (DoIO((struct IORequest *)&bd->iotd) == 0 && scsi.scsi_Status == 0) {
        ULONG last_lba = ((ULONG)buf[0]<<24)|((ULONG)buf[1]<<16)|
                         ((ULONG)buf[2]<<8) |(ULONG)buf[3];
        ULONG blksz    = ((ULONG)buf[4]<<24)|((ULONG)buf[5]<<16)|
                         ((ULONG)buf[6]<<8) |(ULONG)buf[7];
        if (last_lba != 0 && last_lba != 0xFFFFFFFFUL) {
            /* 0xFFFFFFFF = drive too big for READ CAPACITY(10); total would
               wrap to 0, so report "unknown" and let the fallbacks run. */
            *out_total = last_lba + 1;
            *out_blksz = (blksz >= 512) ? blksz : 512;
            ok = TRUE;
        }
    }

    FreeVec(buf);
    return ok;
}

/* ------------------------------------------------------------------ */
/* probe_last_block                                                    */
/*                                                                     */
/* Last resort when READ CAPACITY is unavailable and the driver's      */
/* geometry is suspect (e.g. internal IDE presented as scsi.device,    */
/* which truncates the reported size).  Find the true capacity by      */
/* binary-searching the highest block that BlockDev_ReadBlock can      */
/* read.  Driver-agnostic, read-only, no hardware register access.     */
/*                                                                     */
/* Cost: ~2*log2(size) single-block reads (~60 for a 1 TB ceiling).    */
/* Seeded from floor_blocks (the driver's reported total) so almost    */
/* all reads land in range and return fast; only the bracketing read   */
/* and the bisect overshoot ever address a non-existent block, and     */
/* real SCSI/IDE rejects those promptly with an illegal-LBA error.     */
/*                                                                     */
/* Returns the block count (last_readable + 1), or 0 on failure.       */
/* ------------------------------------------------------------------ */

/* 2^31 blocks * 512 bytes = 1 TB - well beyond any classic-Amiga RDB
   controller, and keeps (hi - lo) within ULONG range during bisect. */
#define PROBE_MAX_BLOCKS  0x80000000UL

static ULONG probe_last_block(struct BlockDev *bd, ULONG floor_blocks)
{
    UBYTE *buf;
    ULONG  lo;          /* highest block known readable          */
    ULONG  hi;          /* lowest block known unreadable (0=none) */
    ULONG  probe;

    buf = (UBYTE *)AllocVec(bd->block_size, MEMF_PUBLIC);
    if (!buf) return 0;

    /* Block 0 must read or the device is unusable - bail out. */
    if (!BlockDev_ReadBlock(bd, 0, buf)) { FreeVec(buf); return 0; }

    lo = 0;
    hi = 0;

    /* Gallop upward from just below the reported size, doubling each
       step, until a read fails or we reach the ceiling. */
    probe = (floor_blocks > 1 && floor_blocks <= PROBE_MAX_BLOCKS)
            ? floor_blocks - 1 : 1;
    while (probe < PROBE_MAX_BLOCKS) {
        if (BlockDev_ReadBlock(bd, probe, buf)) {
            lo = probe;
            probe <<= 1;
            if (probe > PROBE_MAX_BLOCKS) probe = PROBE_MAX_BLOCKS;
        } else {
            hi = probe;
            break;
        }
    }
    /* Readable right up to the ceiling: probe it once and stop there. */
    if (hi == 0) {
        if (BlockDev_ReadBlock(bd, PROBE_MAX_BLOCKS, buf)) lo = PROBE_MAX_BLOCKS;
        else hi = PROBE_MAX_BLOCKS;
    }

    /* lo == 0 here does NOT mean failure - block 0 was already confirmed
       readable above, so lo's initial value of 0 is itself a valid
       confirmed-good state (it just means the gallop loop's very first
       probe already failed, e.g. a 1-block device, or floor_blocks was
       already optimistic). hi is guaranteed non-zero by this point (either
       set in the gallop loop, or by the ceiling probe above), so the
       binary search below correctly resolves lo=0 against it. */
    if (hi == 0) { FreeVec(buf); return lo + 1; }  /* hit ceiling */

    /* Binary-search the boundary between lo (good) and hi (bad). */
    while (hi - lo > 1) {
        ULONG mid = lo + ((hi - lo) >> 1);
        if (BlockDev_ReadBlock(bd, mid, buf)) lo = mid;
        else                                   hi = mid;
    }

    FreeVec(buf);
    return lo + 1;
}

/* ------------------------------------------------------------------ */
/* probe_nsd                                                           */
/*                                                                     */
/* Ask the driver (NSCMD_DEVICEQUERY) which New-Style Device commands  */
/* it implements and record the two we use: NSCMD_TD_READ64 (0xC000)   */
/* and NSCMD_TD_WRITE64 (0xC001).  Used two ways:                      */
/*                                                                     */
/*  - nsd_read64 set = "modern driver" (lide.device 4.x, scsi.device   */
/*    43+, fat trackdisk): honest TD_GETGEOMETRY, so BlockDev_Open     */
/*    skips the past-end capacity probe.  Pre-NSD drivers reject the   */
/*    query (IOERR_NOCMD) and keep both flags clear, so the truncation */
/*    probe still runs for the old controllers that need it (A3000     */
/*    scsi.device under-reporting large drives).                       */
/*                                                                     */
/*  - the 64-bit I/O paths use the NSD opcode when it is advertised    */
/*    instead of the older TD64 opcodes 24/25 (see rd64_cmd/wr64_cmd). */
/* ------------------------------------------------------------------ */

static void probe_nsd(struct BlockDev *bd)
{
    struct NSDeviceQueryResult nsd;
    const UWORD *cmd;

    bd->nsd_read64  = 0;
    bd->nsd_write64 = 0;
    memset(&nsd, 0, sizeof(nsd));

    bd->iotd.iotd_Req.io_Command = NSCMD_DEVICEQUERY;
    bd->iotd.iotd_Req.io_Length  = sizeof(nsd);
    bd->iotd.iotd_Req.io_Data    = (APTR)&nsd;
    bd->iotd.iotd_Req.io_Offset  = 0;
    bd->iotd.iotd_Req.io_Actual  = 0;
    bd->iotd.iotd_Req.io_Flags   = 0;
    bd->iotd.iotd_Count          = 0;

    if (DoIO((struct IORequest *)&bd->iotd) != 0) return;      /* pre-NSD */

    /* A valid reply must point at a 0-terminated command list.  nsd was
       zero-initialised, so a driver that succeeded without filling it in
       leaves SupportedCommands NULL and is treated as not-modern. */
    if (!nsd.SupportedCommands) return;
    for (cmd = nsd.SupportedCommands; *cmd; cmd++) {
        if (*cmd == NSCMD_TD_READ64)  bd->nsd_read64  = 1;
        if (*cmd == NSCMD_TD_WRITE64) bd->nsd_write64 = 1;
    }
}

/* 64-bit transfer opcode for this driver.  Prefer the NSD commands when
   the driver advertises them: NSD-only drivers exist that do not implement
   the older TD64 opcodes 24/25 at all - warpATA.device (CS-Lab Warp
   560/1260) is one, and it answers them with TDERR_NotSpecified rather
   than IOERR_NOCMD, so AmiPart 0.8 could read such a disk (HD_SCSICMD
   path) but every RDB write failed with "err 20". */
static UWORD rd64_cmd(const struct BlockDev *bd)
{
    return bd->nsd_read64  ? NSCMD_TD_READ64  : TD_READ64;
}
static UWORD wr64_cmd(const struct BlockDev *bd)
{
    return bd->nsd_write64 ? NSCMD_TD_WRITE64 : TD_WRITE64;
}

#ifdef AMIPART_HOST
/* 64-bit positioned file I/O, provided by host/amiga_shim.c */
LONG  HostFilePRead(BPTR fh, void *buf, ULONG len, UQUAD off);
LONG  HostFilePWrite(BPTR fh, const void *buf, ULONG len, UQUAD off);
UQUAD HostFileSize(BPTR fh);
BOOL  HostFileTruncate(BPTR fh, UQUAD size);
#endif

/* ------------------------------------------------------------------ */
/* BlockDev_OpenFile / BlockDev_CreateFile                             */
/*                                                                     */
/* File backend: treat a host file as a 512-byte-block disk image.    */
/* Used for HDF/RDB image files (uaehf-style images, etc.) so AmiPart */
/* can edit them directly without going through a mounted device.     */
/* ------------------------------------------------------------------ */

struct BlockDev *BlockDev_OpenFile(const char *path)
{
    struct BlockDev *bd;
    BPTR             fh;
#ifdef AMIPART_HOST
    UQUAD            host_size;
#else
    LONG             size;
#endif

    if (!path || !*path) return NULL;

    fh = Open((CONST_STRPTR)path, MODE_OLDFILE);
    if (!fh) return NULL;

    /* Determine size via Seek(end)/Seek(start). Seek returns the previous
     * position, so the second Seek's return value equals the file size.
     * (host: fstat, so images beyond the 2 GB LONG range open too) */
#ifdef AMIPART_HOST
    host_size = HostFileSize(fh);
    if (host_size < 512) { Close(fh); return NULL; }
#else
    if (Seek(fh, 0, OFFSET_END) < 0) { Close(fh); return NULL; }
    size = Seek(fh, 0, OFFSET_BEGINNING);
    if (size < 0) { Close(fh); return NULL; }
#endif

    bd = (struct BlockDev *)AllocVec(sizeof(*bd), MEMF_PUBLIC | MEMF_CLEAR);
    if (!bd) { Close(fh); return NULL; }

    bd->backend     = BD_FILE;
    bd->fh          = fh;
    bd->open        = TRUE;
    bd->block_size  = 512;
#ifdef AMIPART_HOST
    bd->total_bytes = host_size;
#else
    bd->total_bytes = (UQUAD)(ULONG)size;
#endif
    bd->td_total_bytes  = bd->total_bytes;
    bd->rc_total_blocks = (ULONG)(bd->total_bytes / 512);
    bd->rc_block_size   = 512;

    strncpy(bd->filepath, path, sizeof(bd->filepath) - 1);
    /* Mirror full FILE:<path> form into devname so callers that look at
     * bd->devname (titles, error messages) see something sensible. */
    DP_SNPRINTF(bd->devname, "FILE:%.58s", path);
    bd->unit = 0;
    strncpy(bd->disk_brand, "Image File", sizeof(bd->disk_brand) - 1);

    return bd;
}

struct BlockDev *BlockDev_CreateFile(const char *path, UQUAD size_bytes)
{
    BPTR  fh;
#ifndef AMIPART_HOST
    ULONG sz;
    LONG  res;
#endif

    if (!path || !*path || size_bytes < 512) return NULL;

#ifdef AMIPART_HOST
    /* host: any size, sparse via ftruncate */
    fh = Open((CONST_STRPTR)path, MODE_NEWFILE);
    if (!fh) return NULL;
    if (!HostFileTruncate(fh, (size_bytes + 511) & ~(UQUAD)511)) {
        Close(fh); DeleteFile((CONST_STRPTR)path); return NULL;
    }
    Close(fh);
    return BlockDev_OpenFile(path);
#else
    /* dos.library Seek/SetFileSize use signed LONG offsets, so image files
       are capped at the largest block-aligned positive LONG value.  Reject
       anything larger here rather than silently truncating to 32 bits. */
    if (size_bytes > (UQUAD)0x7FFFFE00UL) return NULL;

    /* Round up to a 512-byte block boundary. */
    sz = (ULONG)((size_bytes + 511) & ~(UQUAD)511);
    if (sz == 0) return NULL;   /* overflow guard */

    fh = Open((CONST_STRPTR)path, MODE_NEWFILE);
    if (!fh) return NULL;

    /* SetFileSize is dos.library v37; main.c already opens dos v37.
     * On filesystems that support sparse files (SFS, PFS) this is instant
     * and uses no disk space until written. On FFS it allocates fully. */
    res = SetFileSize(fh, (LONG)sz, OFFSET_BEGINNING);
    if (res != (LONG)sz) {   /* returns the new size on success, -1 on error */
        /* Fallback: write a single byte at the end to extend the file. */
        UBYTE zero = 0;
        if (Seek(fh, (LONG)(sz - 1), OFFSET_BEGINNING) < 0 ||
            Write(fh, &zero, 1) != 1) {
            Close(fh);
            DeleteFile((CONST_STRPTR)path);
            return NULL;
        }
    }
    Close(fh);

    return BlockDev_OpenFile(path);
#endif
}

/* ------------------------------------------------------------------ */
/* BlockDev_Open                                                       */
/* ------------------------------------------------------------------ */

struct BlockDev *BlockDev_Open(const char *devname, ULONG unit)
{
    struct BlockDev *bd;
    struct DriveGeometry geom;
    LONG err;

    /* "FILE:<path>" alias so all existing call sites can transparently open
     * an image file by passing the marker as devname. */
    if (devname &&
        (devname[0]=='F'||devname[0]=='f') &&
        (devname[1]=='I'||devname[1]=='i') &&
        (devname[2]=='L'||devname[2]=='l') &&
        (devname[3]=='E'||devname[3]=='e') &&
         devname[4]==':')
        return BlockDev_OpenFile(devname + 5);

    bd = (struct BlockDev *)AllocVec(sizeof(*bd), MEMF_PUBLIC | MEMF_CLEAR);
    if (!bd) return NULL;

    bd->backend = BD_DEVICE;
    strncpy(bd->devname, devname, sizeof(bd->devname) - 1);
    bd->unit = unit;

    bd->port = local_create_port();
    if (!bd->port) { FreeVec(bd); return NULL; }

    bd->iotd.iotd_Req.io_Message.mn_Length    = sizeof(bd->iotd);
    bd->iotd.iotd_Req.io_Message.mn_ReplyPort = bd->port;

    err = OpenDevice((UBYTE *)devname, unit,
                     (struct IORequest *)&bd->iotd, 0);
    if (err != 0) {
        local_delete_port(bd->port);
        FreeVec(bd);
        return NULL;
    }
    bd->open = TRUE;

    /* Query drive geometry for block size and capacity */
    memset(&geom, 0, sizeof(geom));
    bd->iotd.iotd_Req.io_Command = TD_GETGEOMETRY;
    bd->iotd.iotd_Req.io_Length  = sizeof(geom);
    bd->iotd.iotd_Req.io_Data    = (APTR)&geom;
    bd->iotd.iotd_Req.io_Flags   = 0;
    if (DoIO((struct IORequest *)&bd->iotd) == 0) {
        /* Only trust dg_DeviceType on success - a failed/unsupported call
           leaves geom zeroed, which reads as DG_DIRECT_ACCESS (0) and would
           otherwise be mistaken for a real hard disk. */
        bd->device_type       = geom.dg_DeviceType;
        bd->device_type_known = TRUE;
    }

    /* Which 64-bit commands does the driver speak?  Decides the opcode the
       I/O paths use and whether the capacity probe below is needed. */
    probe_nsd(bd);

    bd->block_size  = 512;   /* RDB format requires 512-byte blocks */
    {
        ULONG sec_sz = (geom.dg_SectorSize >= 512) ? geom.dg_SectorSize : 512;
        bd->total_bytes    = (geom.dg_TotalSectors > 0)
                             ? (UQUAD)geom.dg_TotalSectors * sec_sz
                             : 0;
        bd->td_total_bytes = bd->total_bytes;
    }

    /* SCSI INQUIRY to get vendor/product for display (best effort) */
    {
        struct SCSICmd scmd;
        UBYTE cdb[6];
        UBYTE sense[18];
        /* 512, not 36: same lide.device full-sector-passthrough hazard as
           try_read_capacity() - an undersized buffer is overrun. */
        UBYTE *inq = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
        if (inq) {
            memset(&scmd, 0, sizeof(scmd));
            memset(cdb,   0, sizeof(cdb));
            memset(sense, 0, sizeof(sense));
            cdb[0] = 0x12;  /* INQUIRY */
            cdb[4] = 36;    /* allocation length */

            scmd.scsi_Data        = (UWORD *)inq;
            scmd.scsi_Length      = 36;
            scmd.scsi_Command     = cdb;
            scmd.scsi_CmdLength   = 6;
            scmd.scsi_Flags       = SCSIF_READ | SCSIF_AUTOSENSE;
            scmd.scsi_SenseData   = sense;
            scmd.scsi_SenseLength = sizeof(sense);

            bd->iotd.iotd_Req.io_Command = HD_SCSICMD;
            bd->iotd.iotd_Req.io_Length  = sizeof(scmd);
            bd->iotd.iotd_Req.io_Data    = (APTR)&scmd;
            bd->iotd.iotd_Req.io_Flags   = 0;
            bd->iotd.iotd_Count          = 0;

            /* scsi_Status must be checked too (like try_scsi_inquiry() in
               devices.c does): some HD_SCSICMD emulations return io_Error=0
               for a command they failed, and trusting the buffer then would
               plant a garbage device type that gets a good disk refused. */
            if (DoIO((struct IORequest *)&bd->iotd) == 0 &&
                scmd.scsi_Status == 0) {
                /* bytes 8-15: vendor (8 chars), 16-31: product (16 chars) */
                char vendor[9], product[17];
                WORD last;

                /* Byte 0 bits 0-4: peripheral device type (SCSI-2 spec).
                   More authoritative than TD_GETGEOMETRY's dg_DeviceType -
                   some drivers (e.g. emulated CD-ROM units) answer INQUIRY
                   correctly but don't implement TD_GETGEOMETRY at all, so
                   this must be allowed to override the geometry-based
                   guess set above. */
                bd->device_type       = inq[0] & 0x1F;
                bd->device_type_known = TRUE;

                memcpy(vendor,  inq + 8,  8);  vendor[8]   = '\0';
                memcpy(product, inq + 16, 16); product[16] = '\0';

                /* trim trailing spaces from vendor */
                for (last = 7; last >= 0 && vendor[last] == ' '; last--)
                    vendor[last] = '\0';
                /* trim trailing spaces from product */
                for (last = 15; last >= 0 && product[last] == ' '; last--)
                    product[last] = '\0';

                if (vendor[0] && product[0])
                    DP_SNPRINTF(bd->disk_brand, "%s %s", vendor, product);
                else if (product[0])
                    strncpy(bd->disk_brand, product, 35);
                else if (vendor[0])
                    strncpy(bd->disk_brand, vendor, 35);
                bd->disk_brand[35] = '\0';
            }
            FreeVec(inq);
        }
    }

    /* READ CAPACITY (10) - true capacity direct from drive, bypasses
       the cylinder count limitations in some older drivers (e.g. A3000
       scsi.device).  Overrides td_total_bytes when available. */
    {
        ULONG rc_total = 0, rc_blksz = 512;
        if (try_read_capacity(bd, &rc_total, &rc_blksz)) {
            bd->rc_total_blocks = rc_total;
            bd->rc_block_size   = rc_blksz;
            bd->total_bytes     = (UQUAD)rc_total * rc_blksz;
        }
    }

    /* If READ CAPACITY was unavailable (common for internal IDE drives
       presented as scsi.device, whose driver can't translate the SCSI
       opcode and may report a truncated geometry), fall back to probing
       the last readable block.  Seed from the driver's reported total so
       the search stays in range; only trust the probe when it finds MORE
       blocks than the driver claimed - i.e. the geometry was truncated.

       Skip the probe entirely for modern (NSD/TD64) drivers: they report
       honest geometry via TD_GETGEOMETRY, so the probe would gain nothing
       and its past-end reads can hang/crash drivers that don't range-check
       out-of-bounds blocks (e.g. lide.device).  Only legacy pre-NSD drivers
       - the ones that actually under-report - reach the probe. */
    if (bd->rc_total_blocks == 0 && !bd->nsd_read64) {
        ULONG floor_blocks = (ULONG)(bd->td_total_bytes / 512);
        ULONG probed = probe_last_block(bd, floor_blocks);
        if (probed > 0) {
            bd->probed_blocks = probed;
            if (probed > floor_blocks) {
                bd->total_bytes = (UQUAD)probed * 512;
            } else if (floor_blocks == 0) {
                /* Driver gave no size at all - the probe is all we have. */
                bd->total_bytes = (UQUAD)probed * 512;
            }
        }
    }

    return bd;
}

/* ------------------------------------------------------------------ */
/* BlockDev_Close                                                      */
/* ------------------------------------------------------------------ */

void BlockDev_Close(struct BlockDev *bd)
{
    if (!bd) return;
    if (bd->backend == BD_FILE) {
        if (bd->fh) Close(bd->fh);
    } else {
        if (bd->open) CloseDevice((struct IORequest *)&bd->iotd);
        local_delete_port(bd->port);
    }
    FreeVec(bd);
}

/* ------------------------------------------------------------------ */
/* BlockDev_ReadBlock                                                  */
/* ------------------------------------------------------------------ */

/* 64-bit single-block read, TD_READ64 or NSCMD_TD_READ64 (see rd64_cmd and
   the io_Actual note in BlockDev_ReadBlock). */
static BOOL rd_td64(struct BlockDev *bd, ULONG blocknum, void *buf)
{
    UQUAD byte_off = (UQUAD)blocknum * bd->block_size;
    bd->iotd.iotd_Req.io_Command = rd64_cmd(bd);
    bd->iotd.iotd_Req.io_Length  = bd->block_size;
    bd->iotd.iotd_Req.io_Data    = (APTR)buf;
    bd->iotd.iotd_Req.io_Offset  = (ULONG)(byte_off & 0xFFFFFFFFUL);
    bd->iotd.iotd_Req.io_Actual  = (ULONG)(byte_off >> 32);  /* high 32 bits */
    bd->iotd.iotd_Count          = (ULONG)(byte_off >> 32);  /* belt & braces */
    bd->iotd.iotd_Req.io_Flags   = 0;
    return DoIO((struct IORequest *)&bd->iotd) == 0;
}

/* CMD_READ single-block read: 32-bit byte offsets only.  Refuses rather than
   wraps past 4 GB - without that gate the capacity probe reads a wrapped
   offset (block 0) "successfully" and reports a huge disk. */
static BOOL rd_cmdread(struct BlockDev *bd, ULONG blocknum, void *buf)
{
    UQUAD byte_off = (UQUAD)blocknum * bd->block_size;
    if ((ULONG)(byte_off >> 32) != 0) return FALSE;
    bd->iotd.iotd_Req.io_Command = CMD_READ;
    bd->iotd.iotd_Req.io_Length  = bd->block_size;
    bd->iotd.iotd_Req.io_Data    = (APTR)buf;
    bd->iotd.iotd_Req.io_Offset  = (ULONG)byte_off;
    bd->iotd.iotd_Req.io_Actual  = 0;
    bd->iotd.iotd_Count          = 0;
    bd->iotd.iotd_Req.io_Flags   = 0;
    return DoIO((struct IORequest *)&bd->iotd) == 0;
}

#ifndef AMIPART_HOST
/* Byte offset of a block run in an image file.  dos.library Seek takes a
   LONG: a run that does not lie wholly below 2 GB is refused instead of
   wrapping round to another place in the file. */
static BOOL file_off(const struct BlockDev *bd, ULONG start, ULONG count,
                     LONG *off)
{
    UQUAD end = ((UQUAD)start + count) * bd->block_size;
    if (end > 0x7FFFFFFFULL) return FALSE;
    *off = (LONG)(start * bd->block_size);
    return TRUE;
}
#endif

BOOL BlockDev_ReadBlock(struct BlockDev *bd, ULONG blocknum, void *buf)
{
    /* File backend: dos.library Seek + Read.
     * AmigaOS Seek uses LONG offset, so image files are limited to ~2 GB
     * there; the host build uses 64-bit positioned I/O instead. */
    if (bd->backend == BD_FILE) {
#ifdef AMIPART_HOST
        return HostFilePRead(bd->fh, buf, bd->block_size,
                             (UQUAD)blocknum * bd->block_size) == (LONG)bd->block_size;
#else
        LONG off;
        if (!file_off(bd, blocknum, 1, &off)) return FALSE;
        if (Seek(bd->fh, off, OFFSET_BEGINNING) < 0) return FALSE;
        return (Read(bd->fh, buf, bd->block_size) == (LONG)bd->block_size);
#endif
    }

    /* Try HD_SCSICMD (SCSI READ(10)) first.
       Falls back to CMD_READ for devices that don't support HD_SCSICMD
       (e.g. UAE uaehf.device, older non-SCSI drivers).
       rd_pref remembers which of the three paths worked last time and is
       tried FIRST, so a driver without HD_SCSICMD no longer pays for a
       failed DoIO on every single block (2-3x faster whole-disk copies on
       uaehf/gayle).  A failure of the preferred path falls through to the
       full sequence, so a genuine read error still gets every chance. */
    if (bd->rd_pref == 2 && rd_td64(bd, blocknum, buf)) return TRUE;
    if (bd->rd_pref == 3 && rd_cmdread(bd, blocknum, buf)) return TRUE;
    {
        struct SCSICmd scmd;
        UBYTE cdb[10];
        UBYTE sense[16];
        BYTE  err;

        memset(&scmd,  0, sizeof(scmd));
        memset(cdb,    0, sizeof(cdb));
        memset(sense,  0, sizeof(sense));

        cdb[0] = 0x28;                         /* READ(10) */
        cdb[2] = (UBYTE)(blocknum >> 24);
        cdb[3] = (UBYTE)(blocknum >> 16);
        cdb[4] = (UBYTE)(blocknum >>  8);
        cdb[5] = (UBYTE) blocknum;
        cdb[8] = 1;                            /* 1 block */

        scmd.scsi_Data        = (UWORD *)buf;
        scmd.scsi_Length      = bd->block_size;
        scmd.scsi_Command     = cdb;
        scmd.scsi_CmdLength   = 10;
        scmd.scsi_Flags       = SCSIF_READ;
        scmd.scsi_SenseData   = sense;
        scmd.scsi_SenseLength = sizeof(sense);

        bd->iotd.iotd_Req.io_Command = HD_SCSICMD;
        bd->iotd.iotd_Req.io_Length  = sizeof(scmd);
        bd->iotd.iotd_Req.io_Data    = (APTR)&scmd;
        bd->iotd.iotd_Req.io_Flags   = 0;
        bd->iotd.iotd_Count          = 0;
        err = (BYTE)DoIO((struct IORequest *)&bd->iotd);
        if (err == 0) { bd->rd_pref = 1; return TRUE; }
    }

    /* Fall back to TD_READ64.  The TD64 standard (and UAE/scsi.device) take the
       HIGH 32 bits of the byte offset from io_Actual, NOT iotd_Count - getting
       this wrong silently wraps every access past 4 GB to (offset mod 4 GB). */
    if (bd->rd_pref != 2 && rd_td64(bd, blocknum, buf)) { bd->rd_pref = 2; return TRUE; }

    /* Last resort: CMD_READ (32-bit byte offset, no 64-bit support).
       Some older drivers / non-SCSI interfaces only implement CMD_READ.
       Do NOT use CMD_READ as the primary path on A3000 scsi.device - it has
       DMA timing issues with SD card adapters that corrupt data; those devices
       succeed on the HD_SCSICMD path above and never reach this fallback. */
    if (bd->rd_pref != 3 && rd_cmdread(bd, blocknum, buf)) { bd->rd_pref = 3; return TRUE; }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* BlockDev_WriteBlock                                                 */
/* ------------------------------------------------------------------ */

/* CMD_WRITE single-block write: 32-bit byte offsets only (caller checks).
   Returns the io_Error. */
static BYTE wr_cmdwrite(struct BlockDev *bd, UQUAD byte_off, const void *buf)
{
    bd->iotd.iotd_Req.io_Command = CMD_WRITE;
    bd->iotd.iotd_Req.io_Length  = bd->block_size;
    bd->iotd.iotd_Req.io_Data    = (APTR)buf;
    bd->iotd.iotd_Req.io_Offset  = (ULONG)(byte_off & 0xFFFFFFFFUL);
    bd->iotd.iotd_Req.io_Actual  = 0;
    bd->iotd.iotd_Count          = 0;
    bd->iotd.iotd_Req.io_Flags   = 0;
    return (BYTE)DoIO((struct IORequest *)&bd->iotd);
}

BOOL BlockDev_WriteBlock(struct BlockDev *bd, ULONG blocknum, const void *buf)
{
    BYTE err;
    UQUAD byte_off = (UQUAD)blocknum * bd->block_size;

    /* File backend: dos.library Seek + Write (host: 64-bit pwrite). */
    if (bd->backend == BD_FILE) {
#ifdef AMIPART_HOST
        if (HostFilePWrite(bd->fh, buf, bd->block_size, byte_off) != (LONG)bd->block_size) {
            bd->last_io_err = 1;
            return FALSE;
        }
        return TRUE;
#else
        LONG off;
        if (!file_off(bd, blocknum, 1, &off)) {
            bd->last_io_err = (BYTE)ERROR_SEEK_ERROR;
            return FALSE;
        }
        if (Seek(bd->fh, off, OFFSET_BEGINNING) < 0) {
            bd->last_io_err = (BYTE)IoErr();
            return FALSE;
        }
        if (Write(bd->fh, (APTR)buf, bd->block_size) != (LONG)bd->block_size) {
            bd->last_io_err = (BYTE)IoErr();
            return FALSE;
        }
        return TRUE;
#endif
    }

    /* TD_WRITE64 / NSCMD_TD_WRITE64 (whichever the driver speaks, see
       wr64_cmd).  CMD_WRITE and CMD_UPDATE both hang on cached filesystem
       partition blocks in UAE/Amiberry - they block waiting for the
       filesystem handler to flush its cache, which can deadlock if the
       handler is blocked.  TD_WRITE64 bypasses the driver's sector cache
       and writes directly without involving any filesystem handler.
       HD_SCSICMD WRITE must not be used (4-byte DMA shift on A3000 SD
       adapters).  CMD_UPDATE removed: TD_WRITE64 already commits the data
       directly, so CMD_UPDATE is redundant and hangs on active partitions. */
    /* Once CMD_WRITE has rescued a failed 64-bit write on this device, use
       it directly for every later block below 4 GB (wr_legacy): the 64-bit
       path would fail again on each block, and some drivers take a long
       error-recovery detour (bus reset, retries) before reporting it. */
    if (bd->wr_legacy && (ULONG)(byte_off >> 32) == 0) {
        err = wr_cmdwrite(bd, byte_off, buf);
        if (err == 0) return TRUE;
        bd->last_io_err = err;
        return FALSE;
    }

    bd->iotd.iotd_Req.io_Command = wr64_cmd(bd);
    bd->iotd.iotd_Req.io_Length  = bd->block_size;
    bd->iotd.iotd_Req.io_Data    = (APTR)buf;
    bd->iotd.iotd_Req.io_Offset  = (ULONG)(byte_off & 0xFFFFFFFFUL);
    bd->iotd.iotd_Req.io_Actual  = (ULONG)(byte_off >> 32);  /* TD64 high 32 bits */
    bd->iotd.iotd_Count          = (ULONG)(byte_off >> 32);  /* belt & braces */
    bd->iotd.iotd_Req.io_Flags   = 0;
    err = (BYTE)DoIO((struct IORequest *)&bd->iotd);
    if (err == 0) return TRUE;

    /* Fallback: CMD_WRITE (32-bit byte offset), the path HDToolBox and
       every filesystem use, for drivers whose 64-bit write does not work:
       - rejected as not implemented: IOERR_NOCMD (-3) on the old Commodore
         gayle scsi.device on A600/A1200 (KS 3.0/3.1), TDERR_NotSpecified
         (20) on warpATA.device;
       - accepted but failing: a SCSI driver on an A4000 answered TD_WRITE64
         with HFERR_BadStatus (45) or -1 on every block while CMD_WRITE to
         the same drive worked (and HDToolBox could partition it).
       So retry on ANY error, once, with the same data at the same offset.
       The retry is harmless by construction: same block, same bytes, and
       RDB_Write verifies every block afterwards.  A real media error
       (TDERR_WriteProt, bad block) simply fails a second time and the
       CMD_WRITE error is the one reported.
       The UAE/Amiberry "CMD_WRITE hangs on cached FS blocks" hazard only
       affects live, mounted partitions; AmiPart writes run with the
       partition inhibited/unmounted, and UAE supports TD_WRITE64 so it
       never reaches this fallback anyway.
       CMD_WRITE addresses at most 4 GB: refuse rather than wrap the
       offset if a block beyond that ever fails on the 64-bit path. */
    if ((ULONG)(byte_off >> 32) == 0) {
        BYTE err32 = wr_cmdwrite(bd, byte_off, buf);
        if (err32 == 0) { bd->wr_legacy = 1; return TRUE; }
        err = err32;
    }

    bd->last_io_err = err;
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* BlockDev_ReadBlocks / BlockDev_WriteBlocks - multi-block transfers   */
/* ------------------------------------------------------------------ */

static BOOL td64_multi(struct BlockDev *bd, UWORD cmd64, UWORD cmd32,
                       ULONG start, ULONG count, void *buf)
{
    UQUAD byte_off = (UQUAD)start * bd->block_size;
    ULONG length   = count * bd->block_size;
    BYTE  err;

    if (bd->wr_legacy && cmd32 == CMD_WRITE && (ULONG)(byte_off >> 32) == 0)
        goto legacy;                      /* see BlockDev_WriteBlock */

    bd->iotd.iotd_Req.io_Command = cmd64;
    bd->iotd.iotd_Req.io_Length  = length;
    bd->iotd.iotd_Req.io_Data    = (APTR)buf;
    bd->iotd.iotd_Req.io_Offset  = (ULONG)(byte_off & 0xFFFFFFFFUL);
    bd->iotd.iotd_Req.io_Actual  = (ULONG)(byte_off >> 32);  /* TD64: high 32 bits */
    bd->iotd.iotd_Count          = (ULONG)(byte_off >> 32);  /* belt & braces */
    bd->iotd.iotd_Req.io_Flags   = 0;
    err = (BYTE)DoIO((struct IORequest *)&bd->iotd);
    if (err == 0) return TRUE;

    /* 32-bit fallback on any error, same rule as BlockDev_WriteBlock:
       pre-TD64 drivers (old gayle scsi.device, warpATA) reject the 64-bit
       command, and at least one SCSI driver accepts it and fails every
       transfer while the 32-bit command works.  32-bit offsets only. */
    if ((ULONG)(byte_off >> 32) != 0) return FALSE;
legacy:
    bd->iotd.iotd_Req.io_Command = cmd32;
    bd->iotd.iotd_Req.io_Length  = length;
    bd->iotd.iotd_Req.io_Data    = (APTR)buf;
    bd->iotd.iotd_Req.io_Offset  = (ULONG)byte_off;
    bd->iotd.iotd_Req.io_Actual  = 0;
    bd->iotd.iotd_Count          = 0;
    bd->iotd.iotd_Req.io_Flags   = 0;
    if (DoIO((struct IORequest *)&bd->iotd) != 0) return FALSE;
    if (cmd32 == CMD_WRITE) bd->wr_legacy = 1;
    return TRUE;
}

BOOL BlockDev_ReadBlocks(struct BlockDev *bd, ULONG start, ULONG count, void *buf)
{
    ULONG i;
    if (!bd || count == 0) return FALSE;
    if (count == 1) return BlockDev_ReadBlock(bd, start, buf);
    if (bd->backend == BD_FILE) {
#ifdef AMIPART_HOST
        return HostFilePRead(bd->fh, buf, count * bd->block_size,
                             (UQUAD)start * bd->block_size) == (LONG)(count * bd->block_size);
#else
        LONG off;
        if (!file_off(bd, start, count, &off)) return FALSE;
        if (Seek(bd->fh, off, OFFSET_BEGINNING) < 0) return FALSE;
        return Read(bd->fh, buf, (LONG)(count * bd->block_size)) == (LONG)(count * bd->block_size);
#endif
    }
    if (td64_multi(bd, rd64_cmd(bd), CMD_READ, start, count, buf)) return TRUE;
    /* driver would not do it in one go (or a block is bad): per block, so
       the HD_SCSICMD path and the caller's per-block error handling apply */
    for (i = 0; i < count; i++)
        if (!BlockDev_ReadBlock(bd, start + i, (UBYTE *)buf + i * bd->block_size))
            return FALSE;
    return TRUE;
}

BOOL BlockDev_WriteBlocks(struct BlockDev *bd, ULONG start, ULONG count, const void *buf)
{
    ULONG i;
    if (!bd || count == 0) return FALSE;
    if (count == 1) return BlockDev_WriteBlock(bd, start, buf);
    if (bd->backend == BD_FILE) {
#ifdef AMIPART_HOST
        if (HostFilePWrite(bd->fh, buf, count * bd->block_size,
                           (UQUAD)start * bd->block_size) != (LONG)(count * bd->block_size)) {
            bd->last_io_err = 1; return FALSE;
        }
        return TRUE;
#else
        LONG off;
        if (!file_off(bd, start, count, &off)) {
            bd->last_io_err = (BYTE)ERROR_SEEK_ERROR; return FALSE;
        }
        if (Seek(bd->fh, off, OFFSET_BEGINNING) < 0) { bd->last_io_err = (BYTE)IoErr(); return FALSE; }
        if (Write(bd->fh, (APTR)buf, (LONG)(count * bd->block_size)) != (LONG)(count * bd->block_size)) {
            bd->last_io_err = (BYTE)IoErr(); return FALSE;
        }
        return TRUE;
#endif
    }
    if (td64_multi(bd, wr64_cmd(bd), CMD_WRITE, start, count, (void *)buf)) return TRUE;
    for (i = 0; i < count; i++)
        if (!BlockDev_WriteBlock(bd, start + i, (const UBYTE *)buf + i * bd->block_size))
            return FALSE;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* BlockDev_GetGeometry                                                */
/* ------------------------------------------------------------------ */

BOOL BlockDev_GetGeometry(struct BlockDev *bd,
                          ULONG *cyls, ULONG *heads, ULONG *sectors)
{
    struct DriveGeometry geom;
    BOOL td_ok;

    /* File backend: derive CHS from filesize using the conventional
     * HDF default of 16 heads x 63 sectors (matches what UAE/Amiberry
     * and most HDF tools assume). The user can still override via the
     * Manual Geometry dialog (GUI) or NEWGEO (CLI). */
    if (bd->backend == BD_FILE) {
        *heads   = 16;
        *sectors = 63;
        *cyls    = (ULONG)(bd->total_bytes / (UQUAD)(512UL * 16UL * 63UL));
        return (*cyls > 0);
    }

    memset(&geom, 0, sizeof(geom));
    bd->iotd.iotd_Req.io_Command = TD_GETGEOMETRY;
    bd->iotd.iotd_Req.io_Length  = sizeof(geom);
    bd->iotd.iotd_Req.io_Data    = (APTR)&geom;
    bd->iotd.iotd_Req.io_Flags   = 0;
    td_ok = (DoIO((struct IORequest *)&bd->iotd) == 0) &&
            (geom.dg_TotalSectors > 0 || geom.dg_Cylinders > 0);

    /* Fail only if TD_GETGEOMETRY, READ CAPACITY and the probe all have
       no data to offer. */
    if (!td_ok && bd->rc_total_blocks == 0 && bd->probed_blocks == 0)
        return FALSE;

    *heads   = (geom.dg_Heads        > 0) ? geom.dg_Heads        : 16;
    *sectors = (geom.dg_TrackSectors > 0) ? geom.dg_TrackSectors : 63;

    /* Cylinder count, most-trustworthy total first:
       READ CAPACITY (straight from the drive, no driver CHS math) >
       last-readable-block probe (measured, bypasses a lying driver) >
       the driver's own CHS values. */
    if (bd->rc_total_blocks > 0)
        *cyls = bd->rc_total_blocks / (*heads * *sectors);
    else if (bd->probed_blocks > 0)
        *cyls = bd->probed_blocks / (*heads * *sectors);
    else if (geom.dg_Cylinders > 0)
        *cyls = geom.dg_Cylinders;
    else
        *cyls = geom.dg_TotalSectors / (*heads * *sectors);

    return (*cyls > 0);
}

/* ------------------------------------------------------------------ */
/* BlockDev_HasMBR                                                     */
/* ------------------------------------------------------------------ */

BOOL BlockDev_HasMBR(struct BlockDev *bd)
{
    UBYTE *buf = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    BOOL   result = FALSE;
    if (!buf) return FALSE;
    if (BlockDev_ReadBlock(bd, 0, buf))
        result = (buf[510] == 0x55 && buf[511] == 0xAA) ? TRUE : FALSE;
    FreeVec(buf);
    return result;
}

/* ------------------------------------------------------------------ */
/* BlockDev_IsHardDisk                                                 */
/* ------------------------------------------------------------------ */

BOOL BlockDev_IsHardDisk(struct BlockDev *bd)
{
    if (!bd) return TRUE;
    if (bd->backend == BD_FILE) return TRUE;  /* image files always act as HDs */
    if (!bd->device_type_known) return TRUE;  /* driver answered neither query */

    /* Refuse only device types that are positively NOT rewritable disks.
       Everything else is accepted: besides DG_DIRECT_ACCESS that includes
       DG_OPTICAL_DISK (MO drives carry RDBs), 0x0E (RBC "simplified
       direct-access", reported by some flash/CF bridges) and DG_UNKNOWN
       (some IDE drivers use it for plain ATA drives) - a CF card behind
       one of those emulations must not be locked out. */
    switch (bd->device_type) {
        case DG_SEQUENTIAL_ACCESS:   /* tape */
        case DG_PRINTER:
        case DG_PROCESSOR:
        case DG_WORM:                /* write-once */
        case DG_CDROM:
        case DG_SCANNER:
        case DG_MEDIUM_CHANGER:
        case DG_COMMUNICATION:
            return FALSE;
        default:
            return TRUE;
    }
}

/* ------------------------------------------------------------------ */
/* BlockDev_EraseMBR                                                   */
/* ------------------------------------------------------------------ */

BOOL BlockDev_EraseMBR(struct BlockDev *bd)
{
    UBYTE *buf = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    BOOL   result = FALSE;
    UWORD  i;
    if (!buf) return FALSE;
    if (BlockDev_ReadBlock(bd, 0, buf)) {
        /* Zero the four MBR partition entries (446-509) and boot signature
           (510-511).  Bytes 0-445 (boot code area) are left intact. */
        for (i = 446; i < 512; i++) buf[i] = 0;
        result = BlockDev_WriteBlock(bd, 0, buf);
    }
    FreeVec(buf);
    return result;
}

/* ------------------------------------------------------------------ */
/* FormatDosType / FormatSize                                          */
/* ------------------------------------------------------------------ */

void FormatDosType(ULONG dostype, char *buf)
{
    char a = (char)((dostype >> 24) & 0xFF);
    char b = (char)((dostype >> 16) & 0xFF);
    char c = (char)((dostype >>  8) & 0xFF);
    UBYTE ver = (UBYTE)(dostype & 0xFF);
    if (a >= 32 && b >= 32 && c >= 32)
        sprintf(buf, "%c%c%c\\%u", a, b, c, (unsigned)ver);
    else
        sprintf(buf, "0x%08lX", (unsigned long)dostype);
}

void FormatSize(UQUAD bytes, char *buf)
{
    if (bytes >= (UQUAD)1024*1024*1024) {
        unsigned long whole = (unsigned long)(bytes / ((UQUAD)1024*1024*1024));
        unsigned long frac  = (unsigned long)((bytes % ((UQUAD)1024*1024*1024)) * 10 / ((UQUAD)1024*1024*1024));
        if (frac) sprintf(buf, "%lu.%lu GB", whole, frac);
        else      sprintf(buf, "%lu GB",     whole);
    }
    else if (bytes >= (UQUAD)1024*1024) {
        unsigned long whole = (unsigned long)(bytes / ((UQUAD)1024*1024));
        unsigned long frac  = (unsigned long)((bytes % ((UQUAD)1024*1024)) * 10 / ((UQUAD)1024*1024));
        if (frac) sprintf(buf, "%lu.%lu MB", whole, frac);
        else      sprintf(buf, "%lu MB",     whole);
    }
    else if (bytes >= (UQUAD)1024) sprintf(buf, "%lu KB", (unsigned long)(bytes / 1024));
    else                            sprintf(buf, "%lu B",  (unsigned long)bytes);
}

/* ------------------------------------------------------------------ */
/* chain_seen - cycle detection for RDB linked-list walks             */
/* Records each visited block number; returns TRUE if already seen.   */
/* seen[] must be zeroed before the walk begins.                      */
/* ------------------------------------------------------------------ */
#define CHAIN_SEEN_MAX 128

/* Hard cap on LSEG chain length.  Sized to round-trip a MAX_FS_CODE_SIZE
   handler (492 data bytes per block) so a large FS read back is never silently
   truncated.  Beyond chain_seen's CHAIN_SEEN_MAX-entry window the cycle
   detector saturates, so each LSEG walk is ALSO bounded by a block count
   (this cap, or the first-pass num_lseg for the copy pass) to stay safe on a
   corrupt disk regardless of CHAIN_SEEN_MAX. */
#define MAX_LSEG_BLOCKS  (((MAX_FS_CODE_SIZE) + 491UL) / 492UL + 4UL)

static BOOL chain_seen(ULONG *seen, UWORD *count, ULONG blk)
{
    UWORD i;
    for (i = 0; i < *count; i++)
        if (seen[i] == blk) return TRUE;
    if (*count < CHAIN_SEEN_MAX)
        seen[(*count)++] = blk;
    return FALSE;
}

void RDB_WriteFailText(const struct BlockDev *bd, const struct RDBInfo *rdb,
                       char *out, ULONG outsz)
{
    char why[160];

    if (outsz == 0) return;
    out[0] = '\0';
    if (!bd || bd->last_write_refused_trunc) return;

    if (bd->last_verify_fail == 2) {
        /* read-back mismatch: every block write itself succeeded */
        snprintf(out, outsz, GS(MSG_RDBFAIL_VERIFY_FMT),
                 (unsigned long)bd->last_verify_block,
                 (unsigned long)bd->last_verify_off,
                 bd->last_wrote[0], bd->last_wrote[1],
                 bd->last_wrote[2], bd->last_wrote[3],
                 bd->last_read[0],  bd->last_read[1],
                 bd->last_read[2],  bd->last_read[3]);
        return;
    }
    if (bd->last_verify_fail == 1) {
        snprintf(out, outsz, GS(MSG_RDBFAIL_VERIFY_READ_FMT),
                 (long)bd->last_io_err, (unsigned long)bd->last_verify_block);
        return;
    }
    if (bd->last_io_err != 0) {
        snprintf(out, outsz, GS(MSG_RDBFAIL_IO_FMT),
                 (long)bd->last_io_err, (unsigned long)bd->last_verify_block);
        return;
    }
    switch (bd->last_write_fail) {
    case RDBW_OVERFLOW:
        if (bd->last_overflow_mbr) {
            /* the RDB's blocks would run into a PC partition */
            /* last_overflow_need is a count: the last block is need - 1 */
            snprintf(out, outsz, GS(MSG_RDBFAIL_OVERFLOW_MBR_FMT),
                     (unsigned long)(bd->last_overflow_need
                                     ? bd->last_overflow_need - 1 : 0),
                     (unsigned long)bd->last_overflow_mbr,
                     (unsigned long)bd->last_overflow_avail,
                     (unsigned long)bd->last_overflow_mbr);
            return;
        }
        snprintf(out, outsz, GS(MSG_RDBFAIL_OVERFLOW_FMT),
                 (unsigned long)bd->last_overflow_need,
                 (unsigned long)bd->last_overflow_avail);
        return;
    case RDBW_INVALID: strncpy(why, GS(MSG_RDBW_INVALID), sizeof(why)-1); break;
    case RDBW_COUNTS:  strncpy(why, GS(MSG_RDBW_COUNTS),  sizeof(why)-1); break;
    case RDBW_NOMEM:   strncpy(why, GS(MSG_RDBW_NOMEM),   sizeof(why)-1); break;
    case RDBW_RANGE:
        if (rdb && bd->last_write_fail_part < rdb->num_parts) {
            const struct PartInfo *rp = &rdb->parts[bd->last_write_fail_part];
            snprintf(why, sizeof(why), GS(MSG_RDBW_RANGE_FMT), rp->drive_name,
                     (unsigned long)rp->low_cyl, (unsigned long)rp->high_cyl,
                     (unsigned long)rdb->lo_cyl, (unsigned long)rdb->hi_cyl);
        } else
            strncpy(why, GS(MSG_RDBW_UNKNOWN), sizeof(why)-1);
        break;
    case RDBW_OVERLAP:
        if (rdb && bd->last_write_fail_part < rdb->num_parts &&
            bd->last_write_fail_part2 < rdb->num_parts)
            snprintf(why, sizeof(why), GS(MSG_RDBW_OVERLAP_FMT),
                     rdb->parts[bd->last_write_fail_part].drive_name,
                     rdb->parts[bd->last_write_fail_part2].drive_name);
        else
            strncpy(why, GS(MSG_RDBW_UNKNOWN), sizeof(why)-1);
        break;
    case RDBW_MIRROR:
        RDB_MirrorFailText(bd, rdb, why, sizeof(why));
        break;
    default:           strncpy(why, GS(MSG_RDBW_UNKNOWN), sizeof(why)-1); break;
    }
    why[sizeof(why)-1] = '\0';
    snprintf(out, outsz, GS(MSG_RDBFAIL_REFUSED_FMT), why);
}

void RDB_MirrorFailText(const struct BlockDev *bd, const struct RDBInfo *rdb,
                        char *out, ULONG outsz)
{
    const struct PartInfo *pi = NULL;
    const char *nm = "?";
    char tn[12];

    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (!bd) return;
    if (rdb && bd->last_write_fail_part < rdb->num_parts &&
        bd->last_write_fail_part < MAX_PARTITIONS) {
        pi = &rdb->parts[bd->last_write_fail_part];
        nm = pi->drive_name;
    }
    switch (bd->last_mirror_fail) {
    case MBRM_NO_SLOT:
        snprintf(out, outsz, GS(MSG_MIRROR_NO_SLOT_FMT), nm); break;
    case MBRM_TOO_BIG:
        snprintf(out, outsz, GS(MSG_MIRROR_TOO_BIG_FMT), nm); break;
    case MBRM_CONFLICT:
        snprintf(out, outsz, GS(MSG_MIRROR_CONFLICT_FMT), nm,
                 (unsigned long)bd->last_overflow_mbr); break;
    case MBRM_TYPE:
        MBR_TypeName(pi ? (pi->mbr_type ? pi->mbr_type
                                        : MBR_DefaultType(rdb, pi)) : 0, tn);
        snprintf(out, outsz, GS(MSG_MIRROR_TYPE_FMT), nm, tn); break;
    default:
        snprintf(out, outsz, GS(MSG_MIRROR_NO_MBR_FMT), nm); break;
    }
}

const char *RDB_TruncReasonStr(UBYTE reason)
{
    switch (reason) {
    case RDB_TRUNC_READ:   return GS(MSG_RDB_TRUNC_READ);
    case RDB_TRUNC_ID:     return GS(MSG_RDB_TRUNC_ID);
    case RDB_TRUNC_CHKSUM: return GS(MSG_RDB_TRUNC_CHKSUM);
    case RDB_TRUNC_LOOP:   return GS(MSG_RDB_TRUNC_LOOP);
    case RDB_TRUNC_DRIVEINIT: return GS(MSG_RDB_TRUNC_DRIVEINIT);
    default:               return GS(MSG_RDB_TRUNC_SANITY);
    }
}

BOOL RDB_SameDisk(const UBYTE *blk, const struct RDBInfo *cur)
{
    const struct RigidDiskBlock *r = (const struct RigidDiskBlock *)blk;
    if (!cur || !cur->valid) return TRUE;
    if (BE32R(r->rdb_ID) != IDNAME_RIGIDDISK) return TRUE;   /* not an RDSK - nothing to compare */
    if (BE32R(r->rdb_Cylinders) != cur->cylinders ||
        BE32R(r->rdb_Heads)     != cur->heads     ||
        BE32R(r->rdb_Sectors)   != cur->sectors)
        return FALSE;
    if (memcmp(r->rdb_DiskProduct, cur->disk_product, 16) != 0)
        return FALSE;
    return TRUE;
}

BOOL RDB_IsLoadFile(const UBYTE *buf, ULONG size)
{
    return (BOOL)(buf && size >= 4 &&
                  buf[0] == 0x00 && buf[1] == 0x00 &&
                  buf[2] == 0x03 && buf[3] == 0xF3);
}

WORD RDB_FindFS(const struct RDBInfo *rdb, ULONG dos_type)
{
    UWORD i;
    for (i = 0; i < rdb->num_fs && i < MAX_FILESYSTEMS; i++)
        if (rdb->filesystems[i].dos_type == dos_type) return (WORD)i;
    return -1;
}

static UQUAD mul_sat(UQUAD a, UQUAD b);

/* The block (0..RDB_SCAN_LIMIT-1) that holds this disk's RDSK, by the rule
   RDB_Read uses: ID, and a zero sum when SummedLongs can be checked.
   buf: 512 bytes of scratch. */
static BOOL find_rdsk_block(struct BlockDev *bd, UBYTE *buf, ULONG *out)
{
    ULONG blk;
    for (blk = 0; blk < RDB_SCAN_LIMIT; blk++) {
        const ULONG *lp = (const ULONG *)buf;
        ULONG sl, sum = 0, ci;
        if (!BlockDev_ReadBlock(bd, blk, buf)) continue;
        if (BE32R(lp[0]) != IDNAME_RIGIDDISK) continue;
        sl = BE32R(lp[1]);
        if (sl >= 2 && sl <= 128) {
            for (ci = 0; ci < sl; ci++) sum += BE32R(lp[ci]);
            if (sum != 0) continue;
        }
        *out = blk;
        return TRUE;
    }
    return FALSE;
}

BOOL RDB_RestoreCheck(struct BlockDev *bd, const UBYTE *first,
                      BOOL ext, ULONG block_lo, ULONG num_blocks,
                      ULONG *home, char *why, ULONG whysz)
{
    const struct RigidDiskBlock *r = (const struct RigidDiskBlock *)first;
    const ULONG *lp = (const ULONG *)first;
    ULONG sl, sum = 0, ci, lo, dev_blocks;
    UQUAD end, limit, devq;

    if (whysz) why[0] = '\0';
    if (home) *home = 0;

    /* A real RDSK: ID, a SummedLongs that fits the block, sum zero.  (RDB_Read
       also takes a header whose SummedLongs cannot be checked; what is about
       to be WRITTEN has to prove itself.) */
    sl = BE32R(r->rdb_SummedLongs);
    if (BE32R(r->rdb_ID) != IDNAME_RIGIDDISK || sl < 2 || sl > 128) {
        snprintf(why, whysz, "%s", GS(MSG_RSTCHK_NOT_RDSK));
        return FALSE;
    }
    for (ci = 0; ci < sl; ci++) sum += BE32R(lp[ci]);
    if (sum != 0) {
        snprintf(why, whysz, "%s", GS(MSG_RSTCHK_NOT_RDSK));
        return FALSE;
    }

    lo = BE32R(r->rdb_RDBBlocksLo);
    if (ext) {
        /* Extended backup: the header's block_lo is the block the RDSK was
           FOUND at when the backup was made (RDB_Read does not trust
           rdb_RDBBlocksLo either).  It must be one the ROM scans. */
        if (block_lo >= RDB_SCAN_LIMIT) {
            snprintf(why, whysz, GS(MSG_RSTCHK_HOME_FMT), (unsigned long)block_lo,
                     (unsigned long)(RDB_SCAN_LIMIT - 1));
            return FALSE;
        }
    } else {
        /* Single block: it replaces the RDSK this disk has now, where that
           is.  A disk without one gets it at the block the saved header
           names, when the ROM scans that block - but never on top of an
           MBR at block 0. */
        ULONG cur = 0;
        UBYTE *b0 = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
        BOOL have, mbr0 = FALSE;
        if (!b0) {
            snprintf(why, whysz, "%s", GS(MSG_IC_OUT_OF_MEMORY));
            return FALSE;
        }
        have = find_rdsk_block(bd, b0, &cur);
        if (!have && BlockDev_ReadBlock(bd, 0, b0))
            mbr0 = (BOOL)(b0[510] == 0x55 && b0[511] == 0xAA);
        FreeVec(b0);
        if (have)
            block_lo = cur;
        else {
            if (lo >= RDB_SCAN_LIMIT) {
                snprintf(why, whysz, GS(MSG_RSTCHK_HOME_FMT), (unsigned long)lo,
                         (unsigned long)(RDB_SCAN_LIMIT - 1));
                return FALSE;
            }
            if (lo == 0 && mbr0) {
                snprintf(why, whysz, "%s", GS(MSG_RSTCHK_MBR0));
                return FALSE;
            }
            block_lo = lo;
        }
        num_blocks = 1;
    }
    if (num_blocks == 0) num_blocks = 1;
    end = (UQUAD)block_lo + num_blocks;          /* first block after */

    /* Extended backup: every block inside the area the saved RDB keeps for
       itself - below its first partitionable cylinder, or up to
       rdb_RDBBlocksHi when it names none. */
    if (ext) {
        ULONG lc = BE32R(r->rdb_LoCylinder);
        ULONG h  = BE32R(r->rdb_Heads), sc = BE32R(r->rdb_Sectors);
        if (lc > 0 && h > 0 && sc > 0)
            limit = mul_sat(mul_sat(lc, h), sc);
        else
            limit = (UQUAD)BE32R(r->rdb_RDBBlocksHi) + 1;
        if (end > limit) {
            snprintf(why, whysz, GS(MSG_RSTCHK_RANGE_FMT),
                     (unsigned long)block_lo, (unsigned long)(end - 1),
                     (unsigned long)(limit ? limit - 1 : 0));
            return FALSE;
        }
    }

    devq = bd->block_size ? bd->total_bytes / bd->block_size : 0;
    dev_blocks = devq > 0xFFFFFFFFUL ? 0xFFFFFFFFUL : (ULONG)devq;
    if (devq > 0 && end > devq) {
        snprintf(why, whysz, GS(MSG_RSTCHK_DEVICE_FMT),
                 (unsigned long)block_lo, (unsigned long)(end - 1),
                 (unsigned long)dev_blocks);
        return FALSE;
    }
    if (home) *home = block_lo;
    return TRUE;
}

ULONG RDB_LastMetaBlock(const struct RDBInfo *rdb)
{
    ULONG hi = rdb->rdb_block_lo;
    UWORD i;
    if (rdb->block_num > hi) hi = rdb->block_num;
    for (i = 0; i < rdb->num_parts; i++)
        if (rdb->parts[i].block_num != RDB_END_MARK && rdb->parts[i].block_num > hi)
            hi = rdb->parts[i].block_num;
    for (i = 0; i < rdb->num_fs; i++) {
        const struct FSInfo *fi = &rdb->filesystems[i];
        if (fi->block_num != RDB_END_MARK && fi->block_num > hi) hi = fi->block_num;
        if (fi->seg_last_blk != RDB_END_MARK && fi->seg_last_blk > hi) hi = fi->seg_last_blk;
    }
    if (rdb->bad_block_last != RDB_END_MARK && rdb->bad_block_last > hi)
        hi = rdb->bad_block_last;
    return hi;
}

BOOL RDB_GrowToDevice(const struct RDBInfo *rdb, const struct BlockDev *bd,
                      ULONG *old_cyls, ULONG *new_cyls)
{
    ULONG bs = (bd && bd->block_size) ? bd->block_size : 512;
    *old_cyls = rdb ? rdb->cylinders : 0;
    *new_cyls = *old_cyls;
    if (!rdb || !bd || rdb->heads == 0 || rdb->sectors == 0 || bd->total_bytes == 0)
        return FALSE;
    *new_cyls = (ULONG)((bd->total_bytes / bs) / ((UQUAD)rdb->heads * rdb->sectors));
    return (BOOL)(*new_cyls > *old_cyls);
}

/* ------------------------------------------------------------------ */
/* RDB_Read                                                            */
/* ------------------------------------------------------------------ */
/* On-disk block -> in-memory fields.  Used by RDB_Read, and by RDB_Write */
/* to see what a kept block (RDBInfo.keep) says, so that only fields      */
/* that were really changed are written over it.                          */
/* ------------------------------------------------------------------ */

static void part_parse(const UBYTE *blk, struct PartInfo *pi)
{
    const struct PartitionBlock *pb = (const struct PartitionBlock *)blk;
    const ULONG *env = pb->pb_Environment;
    const UBYTE *bstr = pb->pb_DriveName;
    UBYTE len = bstr[0];

    pi->next_part = BE32R(pb->pb_Next);
    pi->flags     = BE32R(pb->pb_Flags);

    /* BSTR drive name */
    if (len >= (UBYTE)sizeof(pi->drive_name))
        len = (UBYTE)(sizeof(pi->drive_name) - 1);
    memcpy(pi->drive_name, bstr + 1, len);
    pi->drive_name[len] = '\0';

    /* DosEnvec array */
    pi->low_cyl       = BE32R(env[DE_LOWCYL]);
    pi->high_cyl      = BE32R(env[DE_UPPERCYL]);
    pi->heads         = BE32R(env[DE_NUMHEADS]);
    pi->sectors       = BE32R(env[DE_BLKSPERTRACK]);
    pi->block_size    = BE32R(env[DE_SIZEBLOCK]) * 4;
    pi->sectors_per_block = (BE32R(env[DE_TABLESIZE]) >= DE_SECSPERBLK
                             && BE32R(env[DE_SECSPERBLK]) > 0)
                            ? BE32R(env[DE_SECSPERBLK]) : 1;
    pi->dos_type      = BE32R(env[DE_DOSTYPE]);
    pi->boot_pri      = (LONG)BE32R(env[DE_BOOTPRI]);
    pi->reserved_blks = BE32R(env[DE_RESERVEDBLKS]);
    pi->interleave    = BE32R(env[DE_INTERLEAVE]);
    pi->max_transfer  = BE32R(env[DE_MAXTRANSFER]);
    pi->mask          = BE32R(env[DE_MASK]);
    pi->num_buffer    = BE32R(env[DE_NUMBUFFERS]);
    pi->buf_mem_type  = BE32R(env[DE_BUFMEMTYPE]);
    pi->baud          = (BE32R(env[DE_TABLESIZE]) >= DE_BAUD)
                        ? BE32R(env[DE_BAUD])    : 0;
    pi->control       = (BE32R(env[DE_TABLESIZE]) >= DE_CONTROL)
                        ? BE32R(env[DE_CONTROL]) : 0;
    /* DE_BOOTBLOCKS = 19; only present when table size covers it */
    pi->boot_blocks   = (BE32R(env[DE_TABLESIZE]) >= 19)
                        ? BE32R(env[19]) : 0;
    pi->dev_flags     = BE32R(pb->pb_DevFlags);
}

static void fshd_parse(const UBYTE *blk, struct FSInfo *fi)
{
    const struct FileSysHeaderBlock *fhb = (const struct FileSysHeaderBlock *)blk;
    fi->next_fshd    = BE32R(fhb->fhb_Next);
    fi->flags        = BE32R(fhb->fhb_Flags);
    fi->dos_type     = BE32R(fhb->fhb_DosType);
    fi->version      = BE32R(fhb->fhb_Version);
    fi->patch_flags  = BE32R(fhb->fhb_PatchFlags);
    fi->stack_size   = BE32R(fhb->fhb_StackSize);
    fi->priority     = (LONG)BE32R(fhb->fhb_Priority);
    fi->global_vec   = (LONG)BE32R(fhb->fhb_GlobalVec);
    fi->seg_list_blk = BE32R(fhb->fhb_SegListBlocks);
    memcpy(fi->fs_name, fhb->fhb_FileSysName, 84);
    fi->fs_name[83]  = '\0';
}

/* rdb_LoCylinder / rdb_HiCylinder as RDB_Read takes them.
   Sanitize lo_cyl/hi_cyl: some tools write garbage here.
   Handle two distinct cases:
   1. hi_cyl >= cylinders: some tools (e.g. lide on large drives) write
      hi_cyl = cylinders rather than cylinders-1 (off-by-one).  Clamp
      silently - the rest of the RDB is valid and should not be reset.
   2. lo_cyl out of range or reversed: clearly garbage; derive both
      values from rdb_Cylinders. */
static void rdsk_cyl_range(ULONG cylinders, ULONG *lo_cyl, ULONG *hi_cyl)
{
    if (cylinders > 0) {
        if (*hi_cyl >= cylinders)
            *hi_cyl = cylinders - 1;
        if (*lo_cyl >= cylinders || *lo_cyl > *hi_cyl) {
            *lo_cyl = 1;                /* cyl 0 holds the RDB */
            *hi_cyl = cylinders - 1;
        }
    }
}

/* Entry idx (1-based) of the kept on-disk blocks, or NULL. */
static UBYTE *keep_ptr(const struct RDBInfo *rdb, UBYTE idx)
{
    if (!rdb->keep || idx == 0 || idx > rdb->keep_n) return NULL;
    return rdb->keep + (ULONG)(idx - 1) * RDB_KEEP_BYTES;
}

/* Keep the RDSK, PART and FSHD blocks of the table just read (rdb.h
   RDBInfo.keep).  No memory or an unreadable block only means that block
   is later written with AmiPart's defaults, as a new one would be. */
static void keep_blocks(struct BlockDev *bd, struct RDBInfo *rdb, UBYTE *buf)
{
    ULONG n = 1UL + rdb->num_parts + rdb->num_fs;
    UWORD i, used = 0;

    rdb->keep = (UBYTE *)AllocVec(n * RDB_KEEP_BYTES, MEMF_PUBLIC | MEMF_CLEAR);
    if (!rdb->keep) return;
    rdb->keep_n = (UWORD)n;

#define KEEP_ONE(blk_, id_, field_) do { \
        if (BlockDev_ReadBlock(bd, (blk_), buf) && \
            BE32R(((const ULONG *)buf)[0]) == (id_)) { \
            memcpy(rdb->keep + (ULONG)used * RDB_KEEP_BYTES, buf, RDB_KEEP_BYTES); \
            (field_) = (UBYTE)(++used); \
        } } while (0)

    KEEP_ONE(rdb->block_num, IDNAME_RIGIDDISK, rdb->rdsk_keep_idx);
    for (i = 0; i < rdb->num_parts; i++)
        KEEP_ONE(rdb->parts[i].block_num, IDNAME_PARTITION, rdb->parts[i].keep_idx);
    for (i = 0; i < rdb->num_fs; i++)
        KEEP_ONE(rdb->filesystems[i].block_num, IDNAME_FSHEADER,
                 rdb->filesystems[i].keep_idx);
#undef KEEP_ONE
}

/* ------------------------------------------------------------------ */

BOOL RDB_Read(struct BlockDev *bd, struct RDBInfo *rdb)
{
    struct RigidDiskBlock *rdsk;
    struct PartitionBlock *pb;
    UBYTE *buf;
    ULONG  blk, next;

    memset(rdb, 0, sizeof(*rdb));
    rdb->valid = FALSE;
    rdb->bad_block_list = RDB_END_MARK;
    rdb->bad_block_last = RDB_END_MARK;
    rdb->drive_init     = RDB_END_MARK;
    bd->rdb_block_bytes_bad = 0;
    bd->rdb_block_bytes_blk = 0;
/* Record the FIRST point where a chain could not be followed (see rdb.h). */
#define RDB_TRUNC(blk_, why_) do { if (!rdb->chain_truncated) { \
        rdb->chain_truncated    = TRUE; \
        rdb->chain_trunc_block  = (blk_); \
        rdb->chain_trunc_reason = (why_); } } while (0)

    buf = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) {
        rdb->read_nomem = TRUE;    /* not "no RDB": it was never looked for */
        return FALSE;
    }

    /* Scan first RDB_SCAN_LIMIT blocks for RDSK signature */
    for (blk = 0; blk < RDB_SCAN_LIMIT; blk++) {
        if (!BlockDev_ReadBlock(bd, blk, buf))
            continue;
        rdsk = (struct RigidDiskBlock *)buf;
        if (BE32R(rdsk->rdb_ID) != IDNAME_RIGIDDISK)
            continue;

        /* Validate by checksum when SummedLongs is in a valid range for a
           512-byte block (2..128 longs).  A random block that starts with
           "RDSK" will almost certainly fail the sum-to-zero test.
           When SummedLongs is outside this range the block was written by
           a non-standard tool (some old formatters store unusual values
           here, and other fields like rdb_BlockBytes may be non-standard
           too).  The 4-byte "RDSK" magic is a 1-in-4-billion discriminator
           on its own - accept the block as-is when the checksum is
           unverifiable. */
        {
            const ULONG *lp = (const ULONG *)buf;
            ULONG        sl = BE32R(rdsk->rdb_SummedLongs);
            if (sl >= 2 && sl <= 128) {
                ULONG sum = 0, ci;
                for (ci = 0; ci < sl; ci++) sum += BE32R(lp[ci]);
                if (sum != 0) continue;   /* checksum mismatch - not a valid RDSK */
            }
            /* sl == 0 or sl > 128: checksum unverifiable; trust the ID */
        }

        /* AmiPart works in 512-byte blocks throughout.  A table that says
           otherwise (old formatters wrote odd values here) is read as
           512-byte blocks all the same, and RDB_Write puts 512 into the
           field.  The value is noted so the caller can say so once. */
        if (BE32R(rdsk->rdb_BlockBytes) != 512UL) {
            bd->rdb_block_bytes_bad = BE32R(rdsk->rdb_BlockBytes);
            if (bd->rdb_block_bytes_bad == 0) bd->rdb_block_bytes_bad = 0xFFFFFFFFUL;
            bd->rdb_block_bytes_blk = blk;
        }

        rdb->valid       = TRUE;
        rdb->blk_size    = bd->block_size;
        rdb->block_num   = blk;
        rdb->flags       = BE32R(rdsk->rdb_Flags);
        rdb->cylinders   = BE32R(rdsk->rdb_Cylinders);
        rdb->sectors     = BE32R(rdsk->rdb_Sectors);
        rdb->heads       = BE32R(rdsk->rdb_Heads);
        /* RDB_Write puts the RDSK at rdb_block_lo and lays the other blocks
           out after it.  That must be where the RDSK actually IS (blk, inside
           the 0..15 scan range): a foreign or damaged rdb_RDBBlocksLo would
           otherwise move the RDSK out of the range the ROM scans, onto an
           MBR at block 0, or - with a huge value - wrap the layout around. */
        rdb->rdb_block_lo= blk;
        rdb->rdb_block_hi= BE32R(rdsk->rdb_RDBBlocksHi);
        rdb->lo_cyl      = BE32R(rdsk->rdb_LoCylinder);
        rdb->hi_cyl      = BE32R(rdsk->rdb_HiCylinder);

        rdsk_cyl_range(rdb->cylinders, &rdb->lo_cyl, &rdb->hi_cyl);

        rdb->part_list   = BE32R(rdsk->rdb_PartitionList);
        rdb->fshdr_list  = BE32R(rdsk->rdb_FileSysHeaderList);
        rdb->bad_block_list = BE32R(rdsk->rdb_BadBlockList);
        if (rdb->bad_block_list == 0) rdb->bad_block_list = RDB_END_MARK;
        rdb->bad_block_last = rdb->bad_block_list;
        rdb->drive_init  = BE32R(rdsk->rdb_DriveInit);
        if (rdb->drive_init == 0) rdb->drive_init = RDB_END_MARK;

        memcpy(rdb->disk_vendor,   rdsk->rdb_DiskVendor,   8);  rdb->disk_vendor[8]   = '\0';
        memcpy(rdb->disk_product,  rdsk->rdb_DiskProduct,  16); rdb->disk_product[16] = '\0';
        memcpy(rdb->disk_revision, rdsk->rdb_DiskRevision,  4); rdb->disk_revision[4] = '\0';
        break;
    }

    if (!rdb->valid) {
        FreeVec(buf);
        return FALSE;
    }

    /* Find the end of the BADB chain (if any) so RDB_Write can keep the
       chain covered by rdb_HighRDSKBlock.  Bounded, read-only, best effort. */
    if (rdb->bad_block_list != RDB_END_MARK) {
        ULONG bb = rdb->bad_block_list, n = 0;
        while (bb != RDB_END_MARK && bb != 0 && n < 64) {
            const ULONG *lp;
            if (!BlockDev_ReadBlock(bd, bb, buf)) break;
            lp = (const ULONG *)buf;
            if (BE32R(lp[0]) != IDNAME_BADBLOCK) break;
            rdb->bad_block_last = bb;
            bb = BE32R(lp[4]);           /* bbb_Next */
            n++;
        }
    }

    /* Walk partition linked list */
    {
    ULONG part_seen[CHAIN_SEEN_MAX]; UWORD part_seen_n = 0;
    memset(part_seen, 0, sizeof(part_seen));
    next = rdb->part_list;
    while (next != RDB_END_MARK && rdb->num_parts < MAX_PARTITIONS) {
        struct PartInfo *pi;

        if (next == 0 || next == rdb->block_num)         /* sanity: MBR/RDSK block */
            { RDB_TRUNC(next, RDB_TRUNC_SANITY); break; }
        if (chain_seen(part_seen, &part_seen_n, next))   /* cycle detected */
            { RDB_TRUNC(next, RDB_TRUNC_LOOP); break; }
        if (!BlockDev_ReadBlock(bd, next, buf))
            { RDB_TRUNC(next, RDB_TRUNC_READ); break; }
        pb = (struct PartitionBlock *)buf;
        if (BE32R(pb->pb_ID) != IDNAME_PARTITION)
            { RDB_TRUNC(next, RDB_TRUNC_ID); break; }
        /* Checksum-validate the PART block - same logic as for RDSK:
           verify when SummedLongs is in range (2..128), else trust ID. */
        {
            const ULONG *lp = (const ULONG *)buf;
            ULONG sl = BE32R(pb->pb_SummedLongs);
            if (sl >= 2 && sl <= 128) {
                ULONG sum = 0, ci;
                for (ci = 0; ci < sl; ci++) sum += BE32R(lp[ci]);
                if (sum != 0) { RDB_TRUNC(next, RDB_TRUNC_CHKSUM); break; }
            }
            /* sl out of range: non-standard tool; trust the PART ID */
        }

        pi = &rdb->parts[rdb->num_parts];
        pi->block_num = next;
        part_parse(buf, pi);

        next = BE32R(pb->pb_Next);
        rdb->num_parts++;
    }
    /* More entries on disk than the table holds: the rest is not in memory,
       and a write would drop it - same refusal as a broken chain. */
    if (next != RDB_END_MARK && rdb->num_parts >= MAX_PARTITIONS)
        RDB_TRUNC(next, RDB_TRUNC_SANITY);

    /* Sort partitions by low_cyl (insertion sort - n is small).
       Ensures display order and written PART-block order both follow
       cylinder position regardless of the order stored in the RDB link list. */
    {
        UWORD n = rdb->num_parts, i, j;
        for (i = 1; i < n; i++) {
            struct PartInfo tmp = rdb->parts[i];
            for (j = i; j > 0 && rdb->parts[j-1].low_cyl > tmp.low_cyl; j--)
                rdb->parts[j] = rdb->parts[j-1];
            rdb->parts[j] = tmp;
        }
    }
    } /* end PART walk scope */

    /* Walk FSHD linked list */
    {
    ULONG fshd_seen[CHAIN_SEEN_MAX]; UWORD fshd_seen_n = 0;
    memset(fshd_seen, 0, sizeof(fshd_seen));
    next = rdb->fshdr_list;
    while (next != RDB_END_MARK && rdb->num_fs < MAX_FILESYSTEMS) {
        struct FileSysHeaderBlock *fhb;
        struct FSInfo *fi;
        ULONG lseg_blk;
        ULONG num_lseg;
        UBYTE lseg_damaged = 0;      /* RDB_TRUNC_* reason, 0 = chain intact */

        if (next == 0 || next == rdb->block_num)         /* sanity: MBR/RDSK block */
            { RDB_TRUNC(next, RDB_TRUNC_SANITY); break; }
        if (chain_seen(fshd_seen, &fshd_seen_n, next))   /* cycle detected */
            { RDB_TRUNC(next, RDB_TRUNC_LOOP); break; }
        if (!BlockDev_ReadBlock(bd, next, buf))
            { RDB_TRUNC(next, RDB_TRUNC_READ); break; }
        fhb = (struct FileSysHeaderBlock *)buf;
        if (BE32R(fhb->fhb_ID) != IDNAME_FSHEADER)
            { RDB_TRUNC(next, RDB_TRUNC_ID); break; }
        /* Checksum-validate the FSHD block - same logic as RDSK/PART. */
        {
            const ULONG *lp = (const ULONG *)buf;
            ULONG sl = BE32R(fhb->fhb_SummedLongs);
            if (sl >= 2 && sl <= 128) {
                ULONG sum = 0, ci;
                for (ci = 0; ci < sl; ci++) sum += BE32R(lp[ci]);
                if (sum != 0) { RDB_TRUNC(next, RDB_TRUNC_CHKSUM); break; }
            }
            /* sl out of range: non-standard tool; trust the FSHD ID */
        }

        fi = &rdb->filesystems[rdb->num_fs];
        fi->block_num    = next;
        fshd_parse(buf, fi);
        fi->seg_last_blk = RDB_END_MARK;
        fi->code         = NULL;
        fi->code_size    = 0;

        next = BE32R(fhb->fhb_Next);

        /* Count LSEG blocks to allocate exact buffer */
        {
        ULONG lseg_seen[CHAIN_SEEN_MAX]; UWORD lseg_seen_n = 0;
        memset(lseg_seen, 0, sizeof(lseg_seen));
        num_lseg = 0;
        lseg_blk = fi->seg_list_blk;
        while (lseg_blk != RDB_END_MARK && num_lseg < MAX_LSEG_BLOCKS) {
            struct LoadSegBlock *lsb;
            const ULONG *lp;
            ULONG sum, sl, ci;
            if (lseg_blk == 0) {       /* sanity: block 0 is MBR */
                if (num_lseg > 0) lseg_damaged = RDB_TRUNC_SANITY;
                break;
            }
            if (chain_seen(lseg_seen, &lseg_seen_n, lseg_blk)) { lseg_damaged = RDB_TRUNC_LOOP; break; }
            if (!BlockDev_ReadBlock(bd, lseg_blk, buf)) { lseg_damaged = RDB_TRUNC_READ; break; }
            lsb = (struct LoadSegBlock *)buf;
            if (BE32R(lsb->lsb_ID) != IDNAME_LOADSEG) { lseg_damaged = RDB_TRUNC_ID; break; }
            lp = (const ULONG *)buf;
            sl = BE32R(lsb->lsb_SummedLongs);
            if (sl >= 2 && sl <= 128) {
                sum = 0; for (ci = 0; ci < sl; ci++) sum += BE32R(lp[ci]);
                if (sum != 0) { lseg_damaged = RDB_TRUNC_CHKSUM; break; }
            }
            /* sl out of range: non-standard tool; trust the LSEG ID */
            num_lseg++;
            if (fi->seg_last_blk == RDB_END_MARK || lseg_blk > fi->seg_last_blk)
                fi->seg_last_blk = lseg_blk;
            lseg_blk = BE32R(lsb->lsb_Next);
        }
        if (lseg_blk != RDB_END_MARK && num_lseg >= MAX_LSEG_BLOCKS)
            lseg_damaged = RDB_TRUNC_SANITY;     /* longer than we can hold */
        } /* end LSEG count scope */

        if (num_lseg > 0) {
            ULONG alloc_sz = num_lseg * 492UL;  /* upper bound - last block may be partial */
            fi->code = (UBYTE *)AllocVec(alloc_sz, MEMF_PUBLIC | MEMF_CLEAR);
            if (!fi->code)
                rdb->read_nomem = TRUE;
            if (fi->code) {
                ULONG lseg_seen2[CHAIN_SEEN_MAX]; UWORD lseg_seen2_n = 0;
                ULONG offset = 0;
                ULONG count2 = 0;
                BOOL  ok     = TRUE;
                memset(lseg_seen2, 0, sizeof(lseg_seen2));
                lseg_blk = fi->seg_list_blk;
                /* Bound by num_lseg (the exact first-pass count), not
                   alloc_sz alone: that guarantees we never write past the
                   num_lseg*492 buffer even if cycle detection saturates. */
                while (lseg_blk != RDB_END_MARK && offset < alloc_sz &&
                       count2 < num_lseg) {
                    struct LoadSegBlock *lsb;
                    const ULONG *lp;
                    ULONG data_bytes, sum, sl, ci;
                    if (lseg_blk == 0) { ok = FALSE; break; }
                    if (chain_seen(lseg_seen2, &lseg_seen2_n, lseg_blk)) { ok = FALSE; break; }
                    if (!BlockDev_ReadBlock(bd, lseg_blk, buf)) { ok = FALSE; break; }
                    lsb = (struct LoadSegBlock *)buf;
                    if (BE32R(lsb->lsb_ID) != IDNAME_LOADSEG) { ok = FALSE; break; }
                    lp = (const ULONG *)buf;
                    sl = BE32R(lsb->lsb_SummedLongs);
                    if (sl >= 2 && sl <= 128) {
                        sum = 0; for (ci = 0; ci < sl; ci++) sum += BE32R(lp[ci]);
                        if (sum != 0) { ok = FALSE; break; }
                    }
                    /* sl out of range: non-standard tool; trust the LSEG ID */
                    /* Respect lsb_SummedLongs - the last block may be partial.
                       SummedLongs includes 5 header longs; the rest is data.
                       Clamp to 492 bytes (123 longs) maximum per block. */
                    data_bytes = (sl > 5UL) ? (sl - 5UL) * 4UL : 0UL;
                    if (data_bytes > 492UL) data_bytes = 492UL;
                    memcpy(fi->code + offset, lsb->lsb_LoadData, data_bytes);
                    offset += data_bytes;
                    count2++;
                    lseg_blk = BE32R(lsb->lsb_Next);
                }
                if (ok) {
                    fi->code_size = offset;  /* actual bytes, not padded to 492 */
                } else {
                    FreeVec(fi->code);
                    fi->code = NULL;
                    fi->code_size = 0;
                }
            }
        }

        /* The FSHD names code blocks, but they could not all be loaded (a
           damaged LSEG block, a chain over the size limit).  A write would
           lay the handler out again from what IS in memory - shortened, or
           as "no code" - with fresh checksums.  Flag it like any other
           broken chain so the write is refused until the user has been told.
           No memory for the code is not damage and is not reported as such:
           read_nomem (set above) refuses the write on its own. */
        if (fi->seg_list_blk != RDB_END_MARK && fi->seg_list_blk != 0 &&
            (lseg_damaged || (!fi->code && !rdb->read_nomem)))
            RDB_TRUNC(fi->seg_list_blk, lseg_damaged ? lseg_damaged : RDB_TRUNC_READ);

        rdb->num_fs++;
    }
    if (next != RDB_END_MARK && rdb->num_fs >= MAX_FILESYSTEMS)
        RDB_TRUNC(next, RDB_TRUNC_SANITY);
    } /* end FSHD walk scope */

    /* A drive-init code list cannot be carried through a write (its blocks
       are not read, and the new layout may use them): the same refusal
       until the user has been told.  Recorded last, so real chain damage
       is the reason shown when both apply. */
    if (rdb->drive_init != RDB_END_MARK)
        RDB_TRUNC(rdb->drive_init, RDB_TRUNC_DRIVEINIT);

    keep_blocks(bd, rdb, buf);

    /* Partitions that block 0's PC partition table lists as well, on the
       same blocks: tie them to their entries, so that a write keeps both
       tables in step (mbr.h).  Only with the RDSK off block 0. */
    if (rdb->valid && rdb->rdb_block_lo >= 1) {
        struct MBRInfo *m = (struct MBRInfo *)
            AllocVec(sizeof(*m), MEMF_PUBLIC | MEMF_CLEAR);
        if (m) {
            if (MBR_Read(bd, m)) MBR_LinkMirrors(m, rdb);
            FreeVec(m);
        } else
            rdb->read_nomem = TRUE;   /* mirrors unknown: a write could not keep them in step */
    }

    FreeVec(buf);
    return TRUE;
}


/* ------------------------------------------------------------------ */
/* RDB_WriteKeepsData - would writing this table leave all data alone? */
/* ------------------------------------------------------------------ */

BOOL RDB_WriteKeepsData(struct BlockDev *bd, const struct RDBInfo *rdb)
{
    struct RDBInfo *disk;
    BOOL  keeps = FALSE;
    UWORD i, j;

    if (!bd || !rdb || !rdb->valid || rdb->chain_truncated ||
        rdb->mbr_init_pending)
        return FALSE;
    if (rdb->num_parts > MAX_PARTITIONS)
        return FALSE;

    disk = (struct RDBInfo *)AllocVec(sizeof(*disk), MEMF_PUBLIC | MEMF_CLEAR);
    if (!disk)
        return FALSE;

    if (RDB_Read(bd, disk) && disk->valid && !disk->chain_truncated &&
        disk->num_parts <= MAX_PARTITIONS &&
        disk->heads == rdb->heads && disk->sectors == rdb->sectors) {
        keeps = TRUE;
        for (i = 0; i < disk->num_parts && keeps; i++) {
            const struct PartInfo *d = &disk->parts[i];

            for (j = 0; j < rdb->num_parts; j++) {
                const struct PartInfo *p = &rdb->parts[j];

                if (p->low_cyl == d->low_cyl && p->high_cyl == d->high_cyl &&
                    p->heads == d->heads && p->sectors == d->sectors &&
                    p->block_size == d->block_size &&
                    p->sectors_per_block == d->sectors_per_block &&
                    p->dos_type == d->dos_type &&
                    p->reserved_blks == d->reserved_blks &&
                    p->interleave == d->interleave &&
                    !p->is_new && !p->want_format)
                    break;
            }
            if (j == rdb->num_parts)
                keeps = FALSE;      /* gone, moved, resized or reformatted */
        }
    }
    RDB_FreeCode(disk);
    FreeVec(disk);
    return keeps;
}

/* ------------------------------------------------------------------ */
/* RDB_FreeCode - free all AllocVec'd filesystem code buffers          */
/* ------------------------------------------------------------------ */

void RDB_FreeCode(struct RDBInfo *rdb)
{
    UWORD i;
    if (!rdb) return;
    for (i = 0; i < rdb->num_fs; i++) {
        if (rdb->filesystems[i].code) {
            FreeVec(rdb->filesystems[i].code);
            rdb->filesystems[i].code      = NULL;
            rdb->filesystems[i].code_size = 0;
        }
    }
    /* the on-disk blocks kept for the round trip (rdb.h RDBInfo.keep) */
    if (rdb->keep) FreeVec(rdb->keep);
    rdb->keep          = NULL;
    rdb->keep_n        = 0;
    rdb->rdsk_keep_idx = 0;
    for (i = 0; i < MAX_PARTITIONS; i++)  rdb->parts[i].keep_idx = 0;
    for (i = 0; i < MAX_FILESYSTEMS; i++) rdb->filesystems[i].keep_idx = 0;
}

/* ------------------------------------------------------------------ */
/* Partition / RDB extent in device blocks                             */
/* ------------------------------------------------------------------ */

/* a * b, saturating at the UQUAD maximum: garbage geometry in a PART block
   must give "far too big", never a small number that wrapped. */
static UQUAD mul_sat(UQUAD a, UQUAD b)
{
    if (b != 0 && a > (~(UQUAD)0) / b) return ~(UQUAD)0;
    return a * b;
}

UQUAD RDB_PartCylBlocks(const struct RDBInfo *rdb, const struct PartInfo *pi)
{
    ULONG heads = pi->heads   > 0 ? pi->heads   : rdb->heads;
    ULONG secs  = pi->sectors > 0 ? pi->sectors : rdb->sectors;
    ULONG spb   = (pi->block_size >= 1024) ? (pi->block_size / 512) : 1;
    return mul_sat(mul_sat(heads, secs), spb);
}

UQUAD RDB_PartEndBlock(const struct RDBInfo *rdb, const struct PartInfo *pi)
{
    return mul_sat(RDB_PartCylBlocks(rdb, pi), (UQUAD)pi->high_cyl + 1);
}

UQUAD RDB_PartStartBlock(const struct RDBInfo *rdb, const struct PartInfo *pi)
{
    return mul_sat(RDB_PartCylBlocks(rdb, pi), pi->low_cyl);
}

BOOL RDB_OldKickstart(void)
{
#ifdef AMIGA_COMPAT_H   /* any Linux build, test/host (no AMIPART_HOST) too */
    /* AMIPART_KICKSTART=<exec version> stands in for the Amiga (tests) */
    const char *e = getenv("AMIPART_KICKSTART");
    return (BOOL)(!e || atoi(e) <= 40);
#else
    return (BOOL)(((struct Library *)SysBase)->lib_Version <= 40);
#endif
}

const char *RDB_BootLimit(const struct RDBInfo *rdb, const struct PartInfo *pi)
{
    UQUAD end;
    if (!(pi->flags & 1UL) || !RDB_OldKickstart()) return NULL;   /* PBFF_BOOTABLE */
    end = RDB_PartEndBlock(rdb, pi);          /* first block after it */
    switch (pi->dos_type & 0xFFFFFF00UL) {
    case 0x444F5300UL:      /* DOS\x */
    case 0x53465300UL:      /* SFS\x */
        return end > 8388608ULL ? "4 GiB" : NULL;        /* 4294967296 bytes */
    case 0x50465300UL:      /* PFS\x */
    case 0x50445300UL:      /* PDS\x */
        return end > 16514064ULL ? "7.87 GiB" : NULL;    /* 8455200768 bytes */
    }
    return NULL;
}

void RDB_PartRdbCyls(const struct RDBInfo *rdb, const struct PartInfo *pi,
                     ULONG *lo, ULONG *hi)
{
    UQUAD cb = mul_sat(rdb->heads, rdb->sectors);
    UQUAD s  = RDB_PartStartBlock(rdb, pi);
    UQUAD e  = RDB_PartEndBlock(rdb, pi);
    UQUAD l, h;
    if (cb == 0 || e <= s) {            /* no geometry: its own numbers */
        *lo = pi->low_cyl; *hi = pi->high_cyl;
        return;
    }
    l = s / cb;
    h = (e - 1) / cb;
    *lo = l > 0xFFFFFFFFUL ? 0xFFFFFFFFUL : (ULONG)l;
    *hi = h > 0xFFFFFFFEUL ? 0xFFFFFFFEUL : (ULONG)h;   /* hi + 1 must not wrap */
}

UQUAD RDB_DiskEndBlock(const struct RDBInfo *rdb)
{
    return mul_sat(mul_sat((UQUAD)rdb->hi_cyl + 1, rdb->heads), rdb->sectors);
}

/* First block of the RDB's first partitionable cylinder (0 = no bound). */
static UQUAD rdb_area_start(const struct RDBInfo *rdb)
{
    return mul_sat(mul_sat(rdb->lo_cyl, rdb->heads), rdb->sectors);
}

BOOL RDB_RangeUsable(const struct RDBInfo *rdb, UQUAD start, UQUAD end)
{
    if (end <= start) return FALSE;
    if (rdb->lo_cyl > 0 && start < rdb_area_start(rdb)) return FALSE;
    if (rdb->hi_cyl > 0 && end > RDB_DiskEndBlock(rdb)) return FALSE;
    return TRUE;
}

WORD RDB_FindOverlap(const struct RDBInfo *rdb, UQUAD start, UQUAD end,
                     const struct PartInfo *skip)
{
    UWORD i;
    for (i = 0; i < rdb->num_parts; i++) {
        const struct PartInfo *pi = &rdb->parts[i];
        UQUAD ps, pe;
        if (pi == skip) continue;
        ps = RDB_PartStartBlock(rdb, pi);
        pe = RDB_PartEndBlock(rdb, pi);
        if (pe <= ps) continue;
        if (start < pe && ps < end) return (WORD)i;
    }
    return -1;
}

ULONG RDB_PartMaxHighCyl(const struct RDBInfo *rdb, const struct PartInfo *pi,
                         ULONG lo)
{
    UQUAD cb    = RDB_PartCylBlocks(rdb, pi);
    UQUAD first = mul_sat(cb, lo);
    UQUAD limit = RDB_DiskEndBlock(rdb);
    UQUAD cyls;
    UWORD i;
    if (cb == 0) return 0;
    for (i = 0; i < rdb->num_parts; i++) {
        const struct PartInfo *ex = &rdb->parts[i];
        UQUAD s;
        if (ex == pi) continue;
        s = RDB_PartStartBlock(rdb, ex);
        if (RDB_PartEndBlock(rdb, ex) <= s) continue;
        if (s > first && s < limit) limit = s;
    }
    cyls = limit / cb;                       /* whole cylinders below limit */
    if (cyls == 0) return 0;
    if (cyls - 1 > 0xFFFFFFFFULL) return 0xFFFFFFFFUL;
    return (ULONG)(cyls - 1);
}

/* Partition i inside the RDB's usable area?  Device blocks when the RDB has
   a geometry to turn its cylinders into blocks with; else the cylinder
   numbers are all there is. */
static BOOL part_in_area(const struct RDBInfo *rdb, const struct PartInfo *pi)
{
    if (pi->low_cyl > pi->high_cyl) return FALSE;
    if (rdb->heads == 0 || rdb->sectors == 0) {
        if (rdb->lo_cyl > 0 && pi->low_cyl  < rdb->lo_cyl) return FALSE;
        if (rdb->hi_cyl > 0 && pi->high_cyl > rdb->hi_cyl) return FALSE;
        return TRUE;
    }
    return RDB_RangeUsable(rdb, RDB_PartStartBlock(rdb, pi),
                           RDB_PartEndBlock(rdb, pi));
}

/* Do two partitions share device blocks?  (Same fallback as part_in_area.) */
static BOOL parts_overlap(const struct RDBInfo *rdb, const struct PartInfo *a,
                          const struct PartInfo *b)
{
    if (RDB_PartCylBlocks(rdb, a) == 0 || RDB_PartCylBlocks(rdb, b) == 0)
        return (BOOL)(a->low_cyl <= b->high_cyl && b->low_cyl <= a->high_cyl);
    return (BOOL)(RDB_PartStartBlock(rdb, a) < RDB_PartEndBlock(rdb, b) &&
                  RDB_PartStartBlock(rdb, b) < RDB_PartEndBlock(rdb, a));
}

/* Lowest first block of any partition; FALSE when there is none to bound
   the RDB's own blocks. */
static BOOL lowest_part_start(const struct RDBInfo *rdb, UQUAD *start, UWORD *idx)
{
    BOOL  any = FALSE;
    UWORD i;
    for (i = 0; i < rdb->num_parts; i++) {
        const struct PartInfo *pi = &rdb->parts[i];
        UQUAD s;
        if (RDB_PartCylBlocks(rdb, pi) == 0) continue;
        s = RDB_PartStartBlock(rdb, pi);
        if (!any || s < *start) { *start = s; *idx = i; any = TRUE; }
    }
    return any;
}

/* ------------------------------------------------------------------ */
/* RDB_IntegrityCheck                                                   */
/* ------------------------------------------------------------------ */

ULONG RDB_IntegrityCheck(struct BlockDev *bd, const struct RDBInfo *rdb,
                         RDB_CheckFn fn, void *ud)
{
    ULONG *buf;
    ULONG  errors = 0;
    char   line[80];
    UWORD  i;

#define IC_OUT(s)       do { if (fn) fn(ud, (s)); } while(0)
#define IC_LINE(...)    do { DP_SNPRINTF(line, __VA_ARGS__); IC_OUT(line); } while(0)
#define IC_ERR(s)       do { errors++; IC_OUT(s); } while(0)
#define IC_ERRLINE(...) do { errors++; DP_SNPRINTF(line, __VA_ARGS__); IC_OUT(line); } while(0)
#define IC_CHKSUM(sl_, buf_) do { \
    ULONG _sl = (sl_); \
    if (_sl >= 2 && _sl <= 128) { \
        ULONG _s = 0, _k; \
        for (_k = 0; _k < _sl; _k++) _s += BE32R((buf_)[_k]); \
        if (_s != 0) IC_ERR(GS(MSG_RDBC_CHECKSUM_BAD)); \
        else IC_OUT(GS(MSG_RDBC_CHECKSUM_OK)); \
    } else { IC_LINE(GS(MSG_RDBC_CHECKSUM_SKIPPED), _sl); } \
} while(0)

    if (!rdb || !rdb->valid) { IC_ERR(GS(MSG_RDBC_NO_VALID_RDB)); return 1; }

    buf = (ULONG *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) { IC_ERR(GS(MSG_RDBC_OUT_OF_MEMORY)); return 1; }

    IC_LINE(GS(MSG_RDBC_DEVICE_UNIT), bd->devname, (ULONG)bd->unit);
    IC_OUT("");

    /* --- RDSK block --- */
    IC_LINE(GS(MSG_RDBC_RDSK_BLOCK), rdb->block_num);
    if (!BlockDev_ReadBlock(bd, rdb->block_num, buf)) {
        IC_ERR(GS(MSG_RDBC_READ_FAILED_2));
    } else if (BE32R(buf[0]) != IDNAME_RIGIDDISK) {
        IC_ERRLINE(GS(MSG_RDBC_ID_WRONG_RDSK), BE32R(buf[0]));
    } else {
        IC_CHKSUM(BE32R(buf[1]), buf);
        IC_LINE(GS(MSG_RDBC_GEOMETRY),
                (ULONG)rdb->cylinders, (ULONG)rdb->heads, (ULONG)rdb->sectors,
                (ULONG)rdb->lo_cyl, (ULONG)rdb->hi_cyl);
        IC_LINE(GS(MSG_RDBC_RDB_BLOCKS),
                rdb->rdb_block_lo, rdb->rdb_block_hi);
        if (rdb->cylinders == 0 || rdb->heads == 0 || rdb->sectors == 0)
            IC_ERR(GS(MSG_RDBC_ERR_ZERO_GEOM));
        if (rdb->lo_cyl > rdb->hi_cyl)
            IC_ERRLINE(GS(MSG_RDBC_ERR_LOCYL_GT_HICYL),
                       (ULONG)rdb->lo_cyl, (ULONG)rdb->hi_cyl);
        /* The RDB must fit the device it is on (a layout made for a larger
           disk - or an oversized Emu68 0x76 unit - leaves its end unusable). */
        if (bd->total_bytes > 0 && rdb->heads > 0 && rdb->sectors > 0 &&
            RDB_DiskEndBlock(rdb) > bd->total_bytes / 512) {
            UQUAD cyls = (bd->total_bytes / 512) /
                         ((UQUAD)rdb->heads * rdb->sectors);
            IC_ERRLINE(GS(MSG_RDBC_ERR_HICYL_PAST_DEVICE),
                       (ULONG)rdb->hi_cyl, (ULONG)(cyls > 0 ? cyls - 1 : 0));
        }
    }

    /* --- PART blocks --- */
    IC_OUT("");
    IC_LINE(GS(MSG_RDBC_PARTITIONS), (unsigned)rdb->num_parts);
    for (i = 0; i < rdb->num_parts; i++) {
        const struct PartInfo *pi = &rdb->parts[i];
        char dtbuf[16];
        FormatDosType(pi->dos_type, dtbuf);
        IC_LINE(GS(MSG_RDBC_PART_ENTRY),
                (unsigned)i, pi->drive_name, pi->block_num,
                (ULONG)pi->low_cyl, (ULONG)pi->high_cyl, dtbuf);
        if (!BlockDev_ReadBlock(bd, pi->block_num, buf)) {
            IC_ERR(GS(MSG_RDBC_READ_FAILED_4)); continue;
        }
        if (BE32R(buf[0]) != IDNAME_PARTITION) {
            IC_ERRLINE(GS(MSG_RDBC_ID_WRONG_4), BE32R(buf[0]));
        } else {
            IC_CHKSUM(BE32R(buf[1]), buf);
        }
        if (pi->low_cyl > pi->high_cyl)
            IC_ERRLINE(GS(MSG_RDBC_ERR_LOWCYL_GT_HIGHCYL),
                       (ULONG)pi->low_cyl, (ULONG)pi->high_cyl);
        if ((rdb->heads > 0 && rdb->sectors > 0)
            ? RDB_PartEndBlock(rdb, pi) > RDB_DiskEndBlock(rdb)
            : pi->high_cyl > rdb->hi_cyl)
            IC_ERRLINE(GS(MSG_RDBC_WARN_HIGHCYL_GT_DISK),
                       (ULONG)pi->high_cyl, (ULONG)rdb->hi_cyl);
        if (bd->total_bytes > 0 &&
            RDB_PartEndBlock(rdb, pi) > bd->total_bytes / 512)
            IC_ERRLINE(GS(MSG_RDBC_ERR_PART_PAST_DEVICE),
                       (ULONG)(RDB_PartEndBlock(rdb, pi) - 1),
                       (ULONG)(bd->total_bytes / 512));
    }

    /* Overlap check */
    {
        BOOL any = FALSE;
        UWORD ai, bi;
        for (ai = 0; ai < rdb->num_parts; ai++) {
            for (bi = ai + 1; bi < rdb->num_parts; bi++) {
                if (parts_overlap(rdb, &rdb->parts[ai], &rdb->parts[bi])) {
                    IC_ERRLINE(GS(MSG_RDBC_OVERLAP),
                               rdb->parts[ai].drive_name,
                               (ULONG)rdb->parts[ai].low_cyl,
                               (ULONG)rdb->parts[ai].high_cyl,
                               rdb->parts[bi].drive_name,
                               (ULONG)rdb->parts[bi].low_cyl,
                               (ULONG)rdb->parts[bi].high_cyl);
                    any = TRUE;
                }
            }
        }
        if (!any)
            IC_OUT(GS(MSG_RDBC_OVERLAP_PASS));
    }

    /* Boot partitions old Kickstarts may not start from: not an error */
    for (i = 0; i < rdb->num_parts; i++) {
        const char *lim = RDB_BootLimit(rdb, &rdb->parts[i]);
        if (!lim) continue;
        IC_LINE("  %s:", rdb->parts[i].drive_name);
        IC_LINE(GS(MSG_RDBC_WARN_BOOTLIM_FMT), lim);
    }

    /* The RDB's own blocks must end before the first partition - whatever
       rdb_LoCylinder says (0 on some foreign tables). */
    {
        UQUAD first;
        UWORD fi;
        ULONG meta = RDB_LastMetaBlock(rdb);
        if (lowest_part_start(rdb, &first, &fi) && (UQUAD)meta >= first)
            IC_ERRLINE(GS(MSG_RDBC_ERR_META_IN_PART_FMT), meta,
                       rdb->parts[fi].drive_name, (ULONG)first);
    }

    /* --- FSHD + LSEG blocks --- */
    IC_OUT("");
    IC_LINE(GS(MSG_RDBC_FILESYSTEMS), (unsigned)rdb->num_fs);
    for (i = 0; i < rdb->num_fs; i++) {
        const struct FSInfo *fi = &rdb->filesystems[i];
        char  dtbuf[16];
        ULONG lseg_blk;
        ULONG lseg_ok = 0, lseg_bad = 0;
        ULONG lseg_seen[CHAIN_SEEN_MAX];
        UWORD lseg_seen_n = 0;

        FormatDosType(fi->dos_type, dtbuf);
        IC_LINE(GS(MSG_RDBC_FS_ENTRY), (unsigned)i, dtbuf, fi->block_num);

        if (!BlockDev_ReadBlock(bd, fi->block_num, buf)) {
            IC_ERR(GS(MSG_RDBC_READ_FAILED_4));
        } else if (BE32R(buf[0]) != IDNAME_FSHEADER) {
            IC_ERRLINE(GS(MSG_RDBC_ID_WRONG_4), BE32R(buf[0]));
        } else {
            IC_CHKSUM(BE32R(buf[1]), buf);
        }

        lseg_blk = fi->seg_list_blk;
        {
        ULONG lseg_count = 0;
        while (lseg_blk != RDB_END_MARK) {
            if (lseg_count >= MAX_LSEG_BLOCKS) {
                IC_ERRLINE(GS(MSG_RDBC_LSEG_EXCEEDS),
                           (unsigned)MAX_LSEG_BLOCKS);
                break;
            }
            if (chain_seen(lseg_seen, &lseg_seen_n, lseg_blk)) {
                IC_ERRLINE(GS(MSG_RDBC_LSEG_LOOP), lseg_blk);
                break;
            }
            if (!BlockDev_ReadBlock(bd, lseg_blk, buf)) {
                IC_ERRLINE(GS(MSG_RDBC_LSEG_READ_FAILED), lseg_blk);
                break;
            }
            if (BE32R(buf[0]) != IDNAME_LOADSEG) {
                IC_ERRLINE(GS(MSG_RDBC_LSEG_ID_WRONG),
                           lseg_blk, BE32R(buf[0]));
                lseg_bad++; break;
            }
            {
                ULONG sl = BE32R(buf[1]);
                if (sl >= 2 && sl <= 128) {
                    ULONG sum = 0, k;
                    for (k = 0; k < sl; k++) sum += BE32R(buf[k]);
                    if (sum != 0) { lseg_bad++; errors++; }
                    else lseg_ok++;
                } else {
                    lseg_ok++;
                }
            }
            lseg_blk = BE32R(buf[4]);   /* lsb_Next is longword index 4, not 127 */
            lseg_count++;
        }
        }
        if (lseg_bad > 0)
            IC_LINE(GS(MSG_RDBC_LSEG_BAD_OK), lseg_bad, lseg_ok);
        else if (fi->seg_list_blk != RDB_END_MARK)
            IC_LINE(GS(MSG_RDBC_LSEG_BLOCKS_OK), lseg_ok);
        else
            IC_OUT(GS(MSG_RDBC_LSEG_NO_CODE));
    }

    /* Summary */
    IC_OUT("");
    IC_OUT(GS(MSG_RDBC_SEPARATOR));
    if (errors == 0)
        IC_OUT(GS(MSG_RDBC_RESULT_PASS));
    else
        IC_LINE(GS(MSG_RDBC_RESULT_FAIL), errors);

#undef IC_OUT
#undef IC_LINE
#undef IC_ERR
#undef IC_ERRLINE
#undef IC_CHKSUM

    FreeVec(buf);
    return errors;
}

/* ------------------------------------------------------------------ */
/* Block checksum                                                       */
/* Sum of all 128 longwords (including the checksum field) must = 0.   */
/* Set checksum field to 0, compute, store -sum in checksum field.     */
/* ------------------------------------------------------------------ */

/* RDSK, PART and FSHD are 256-byte structures.  HDToolBox writes
   SummedLongs = sizeof(struct) / 4 = 64 for all three whatever the block
   size, and strict readers reject any other value - so do the same.  The
   rest of the block is zero. */
#define RDB_STRUCT_LONGS 64UL

static LONG block_checksum(const ULONG *buf, ULONG num_longs)
{
    ULONG sum = 0, i;
    for (i = 0; i < num_longs; i++) sum += BE32R(buf[i]);
    return (LONG)(-sum);
}

/* ------------------------------------------------------------------ */
/* RDB_InitFresh                                                        */
/* ------------------------------------------------------------------ */

void RDB_InitFresh(struct RDBInfo *rdb,
                   ULONG cylinders, ULONG heads, ULONG sectors)
{
    if (cylinders == 0) cylinders = 1;
    if (heads     == 0) heads     = 1;
    if (sectors   == 0) sectors   = 1;

    /* Free any filesystem driver code from a previously read RDB before we
       zero the struct, otherwise those AllocVec'd buffers leak.  Safe on a
       freshly MEMF_CLEAR'd struct (num_fs == 0, all code pointers NULL). */
    RDB_FreeCode(rdb);

    memset(rdb, 0, sizeof(*rdb));
    rdb->valid        = TRUE;
    rdb->cylinders    = cylinders;
    rdb->heads        = heads;
    rdb->sectors      = sectors;
    rdb->block_num    = 0;
    rdb->rdb_block_lo = 0;
    rdb->drive_init   = RDB_END_MARK;
    rdb->rdb_block_hi = 15;   /* reserve first 16 blocks (RDB_LOCATION_LIMIT) */
    /* Reserve enough cylinders for ~256 KB of filesystem driver code plus
       overhead (RDB + partition blocks + FSHD headers).
       target = ceil((1 + MAX_PARTITIONS + MAX_FILESYSTEMS + 533 LSEG) / blks_per_cyl)
              = ceil(630 / blks_per_cyl), minimum 1.
       On a large-geometry disk (heads=16, sectors=63 -> 1008 blks/cyl) this
       still gives lo_cyl=1; on a small-geometry disk it reserves more. */
    {
        ULONG blks_per_cyl = heads * sectors;   /* both are >= 1 after clamping */
        ULONG target       = 1UL + MAX_PARTITIONS + MAX_FILESYSTEMS + 533UL; /* ~630 */
        rdb->lo_cyl = (ULONG)((target + blks_per_cyl - 1) / blks_per_cyl);
        if (rdb->lo_cyl < 1) rdb->lo_cyl = 1;
    }
    rdb->hi_cyl       = cylinders - 1;
    rdb->part_list    = RDB_END_MARK;
    rdb->fshdr_list   = RDB_END_MARK;
    rdb->flags        = RDBFF_LASTTID;  /* LAST/LASTLUN unchecked by default; user-controlled */
    rdb->num_parts    = 0;
    rdb->num_fs       = 0;
}

/* ------------------------------------------------------------------ */
/* fill_lseg_chain - fill LSEG blocks into big_buf (no I/O)           */
/* ------------------------------------------------------------------ */

static void fill_lseg_chain(UBYTE *big_buf, ULONG base_blk, ULONG block_size,
                             const UBYTE *code, ULONG code_size,
                             ULONG first_blk)
{
    ULONG num_blocks = (code_size + 491UL) / 492UL;
    ULONG i;

    for (i = 0; i < num_blocks; i++) {
        ULONG  blk      = first_blk + i;
        ULONG  next     = (i + 1 < num_blocks) ? blk + 1 : RDB_END_MARK;
        ULONG  off      = i * 492UL;
        ULONG  chunk    = ((off + 492UL) <= code_size) ? 492UL : (code_size - off);
        ULONG *blk_buf  = (ULONG *)(big_buf + (blk - base_blk) * block_size);

        /* For the last block, SummedLongs = 5 header longs + actual data longs.
           The boot ROM copies exactly (SummedLongs - 5) * 4 bytes per block.
           All intermediate blocks use the full 128 longs (= 492 bytes of data). */
        ULONG data_longs   = (chunk + 3UL) / 4UL;
        ULONG summed_longs = (i + 1 < num_blocks) ? 128UL : (5UL + data_longs);

        memset(blk_buf, 0, block_size);
        BE32W(blk_buf[0], IDNAME_LOADSEG);
        BE32W(blk_buf[1], summed_longs);
        BE32W(blk_buf[2], 0);
        BE32W(blk_buf[3], 7);
        BE32W(blk_buf[4], next);
        memcpy((UBYTE *)blk_buf + 20, code + off, chunk);
        BE32W(blk_buf[2], (ULONG)block_checksum(blk_buf, summed_longs));
    }
}

/* ------------------------------------------------------------------ */
/* In-memory fields -> on-disk PART / FSHD block (first 256 bytes), with */
/* AmiPart's defaults.  Chain pointers and the checksum are the caller's. */
/* ------------------------------------------------------------------ */

static void part_build(ULONG *buf, const struct PartInfo *pi,
                       const struct RDBInfo *rdb)
{
    struct PartitionBlock *pb = (struct PartitionBlock *)buf;
    UBYTE *bstr;
    UBYTE  len;

    memset(buf, 0, RDB_KEEP_BYTES);
    BE32W(pb->pb_ID,          IDNAME_PARTITION);
    BE32W(pb->pb_SummedLongs, RDB_STRUCT_LONGS);
    BE32W(pb->pb_ChkSum,      0);
    BE32W(pb->pb_HostID,      7);
    BE32W(pb->pb_Flags,       pi->flags);
    BE32W(pb->pb_DevFlags,    pi->dev_flags);

    /* BSTR drive name */
    bstr = pb->pb_DriveName;
    len  = (UBYTE)strlen(pi->drive_name);
    if (len > 30) len = 30;
    bstr[0] = len;
    memcpy(bstr + 1, pi->drive_name, len);

    /* DosEnvec - index 19 (DE_BOOTBLOCKS) is the highest index we fill */
    BE32W(pb->pb_Environment[DE_TABLESIZE],    19);
    BE32W(pb->pb_Environment[DE_SIZEBLOCK],    pi->block_size > 0
                                               ? pi->block_size / 4 : 128);
    BE32W(pb->pb_Environment[DE_SECORG],       0);
    BE32W(pb->pb_Environment[DE_NUMHEADS],
        pi->heads   > 0 ? pi->heads   :
        rdb->heads  > 0 ? rdb->heads  : 1);
    BE32W(pb->pb_Environment[DE_SECSPERBLK],   pi->sectors_per_block > 0
                                               ? pi->sectors_per_block : 1);
    BE32W(pb->pb_Environment[DE_BLKSPERTRACK],
        pi->sectors > 0 ? pi->sectors :
        rdb->sectors > 0 ? rdb->sectors : 1);
    BE32W(pb->pb_Environment[DE_RESERVEDBLKS], pi->reserved_blks > 0
                                               ? pi->reserved_blks : 2);
    BE32W(pb->pb_Environment[DE_PREFAC],       0);
    BE32W(pb->pb_Environment[DE_INTERLEAVE],   pi->interleave);
    BE32W(pb->pb_Environment[DE_LOWCYL],       pi->low_cyl);
    BE32W(pb->pb_Environment[DE_UPPERCYL],     pi->high_cyl);
    BE32W(pb->pb_Environment[DE_NUMBUFFERS],
        pi->num_buffer   > 0 ? pi->num_buffer   : 30);
    BE32W(pb->pb_Environment[DE_MEMBUFTYPE],   pi->buf_mem_type);
    BE32W(pb->pb_Environment[DE_MAXTRANSFER],
        pi->max_transfer > 0 ? pi->max_transfer : 0x7FFFFFFFUL);
    BE32W(pb->pb_Environment[DE_MASK],
        pi->mask > 0         ? pi->mask         : 0x7FFFFFFCUL);
    BE32W(pb->pb_Environment[DE_BOOTPRI],      (ULONG)(LONG)pi->boot_pri);
    BE32W(pb->pb_Environment[DE_DOSTYPE],      pi->dos_type);
    BE32W(pb->pb_Environment[DE_BAUD],         pi->baud);
    BE32W(pb->pb_Environment[DE_CONTROL],      pi->control);
    BE32W(pb->pb_Environment[DE_BOOTBLOCKS],   pi->boot_blocks);
}

static void fshd_build(ULONG *buf, const struct FSInfo *fi)
{
    struct FileSysHeaderBlock *fhb = (struct FileSysHeaderBlock *)buf;

    memset(buf, 0, RDB_KEEP_BYTES);
    BE32W(fhb->fhb_ID,          IDNAME_FSHEADER);
    BE32W(fhb->fhb_SummedLongs, RDB_STRUCT_LONGS);
    BE32W(fhb->fhb_ChkSum,      0);
    BE32W(fhb->fhb_HostID,      7);
    BE32W(fhb->fhb_Flags,       fi->flags);
    BE32W(fhb->fhb_DosType,     fi->dos_type);
    BE32W(fhb->fhb_Version,     fi->version);
    BE32W(fhb->fhb_PatchFlags,  fi->patch_flags);  /* 0x180 set at Add time for new entries */
    BE32W(fhb->fhb_Type,        0);
    BE32W(fhb->fhb_Task,        0);
    BE32W(fhb->fhb_Lock,        0);
    BE32W(fhb->fhb_Handler,     0);
    BE32W(fhb->fhb_StackSize,   fi->stack_size);
    BE32W(fhb->fhb_Priority,    (ULONG)fi->priority);
    BE32W(fhb->fhb_Startup,     0);
    BE32W(fhb->fhb_GlobalVec,
          (ULONG)(fi->global_vec ? fi->global_vec : -1L));
    memcpy(fhb->fhb_FileSysName, fi->fs_name, 84);
}

/* Round trip (rdb.h RDBInfo.keep): n is the block built from the fields in
   memory, w the block the same builder makes from the fields the kept
   on-disk block k was read into.  A long that is the same in both was not
   changed by the user, so the bytes from the disk go back - whatever they
   are, including values AmiPart has no field for or would replace by a
   default.  A long that differs is a real change and is written. */
static void merge_kept(ULONG *n, const ULONG *w, const ULONG *k)
{
    UWORD j;
    for (j = 0; j < RDB_KEEP_BYTES / 4; j++)
        if (n[j] == w[j]) n[j] = k[j];
}

static struct PartInfo s_was_pi;       /* RDB_Write: fields of a kept block */
static struct FSInfo   s_was_fi;
static ULONG           s_was_blk[RDB_KEEP_BYTES / 4];

/* ------------------------------------------------------------------ */
/* RDB_Write                                                            */
/*                                                                      */
/* Layout:                                                              */
/*   rdb_block_lo+0          = RigidDiskBlock (RDSK)                  */
/*   rdb_block_lo+1 .. +N    = PartitionBlocks (N = num_parts)        */
/*   +N+1 .. +N+F            = FileSysHeaderBlocks (F = num_fs)       */
/*   +N+F+1 .. end           = LoadSegBlocks (filesystem code)        */
/*                                                                      */
/* All blocks are built into one contiguous MEMF_PUBLIC buffer, then   */
/* written one block at a time using TD_WRITE64.  A post-write         */
/* read-back pass verifies each block separately.  The write is NOT    */
/* atomic: a power failure or driver error mid-write leaves a partial  */
/* RDB.  Use backup/restore to protect against that.                   */
/* ------------------------------------------------------------------ */

static RDB_WriteProgressFn s_write_progress_fn = NULL;
static void               *s_write_progress_ud = NULL;

/* ------------------------------------------------------------------ */
/* wipe_new_boot_blocks - FFS 3.1 (and older) reads the first longword  */
/* of a partition as its DOS type.  Erased flash (CF/SD/DOM) reads back */
/* as $FF bytes, and $FFFFFFFF == -1 == ID_NO_DISK_PRESENT, so a freshly */
/* added, unformatted partition shows "no disk in drive" instead of NDOS */
/* and cannot be formatted from Workbench (fixed in OS 3.9 BB2 / 3.2).   */
/*                                                                      */
/* For every partition created this session (is_new) look at its boot   */
/* blocks and zero only those whose first longword really is $FFFFFFFF. */
/* That value is never a valid filesystem ID, so a partition re-added   */
/* over existing data (the delete-and-recreate recovery trick) is left  */
/* exactly as it was.  Best effort: the RDB is already on disk, so a    */
/* read or write failure here is not an error.                          */
/* ------------------------------------------------------------------ */
static void wipe_new_boot_blocks(struct BlockDev *bd, struct RDBInfo *rdb)
{
    UBYTE *rb, *zb;
    ULONG  bsz = bd->block_size > 0 ? bd->block_size : 512;
    UWORD  i;

    rb = (UBYTE *)AllocVec(bsz * 2, MEMF_PUBLIC | MEMF_CLEAR);
    if (!rb) {
        /* The table is on the disk: none of its partitions is "new" any
           more, whether or not their boot blocks could be looked at. */
        for (i = 0; i < rdb->num_parts; i++) rdb->parts[i].is_new = 0;
        return;
    }
    zb = rb + bsz;                                   /* stays zeroed */

    for (i = 0; i < rdb->num_parts; i++) {
        struct PartInfo *pi = &rdb->parts[i];
        ULONG spb, reserved, part_abs, n, k;
        UQUAD first, scale;

        if (!pi->is_new) continue;
        pi->is_new = 0;                              /* one shot per write */

        /* Where the partition really starts, in device blocks (its own
           heads / sectors / DE_SIZEBLOCK). */
        if (RDB_PartCylBlocks(rdb, pi) == 0) continue;
        first = RDB_PartStartBlock(rdb, pi);
        if (first > 0xFFFFFFFFULL - 16) continue;    /* not addressable here */
        part_abs = (ULONG)first;
        spb      = pi->sectors_per_block > 0 ? pi->sectors_per_block : 1;
        reserved = pi->reserved_blks > 0 ? pi->reserved_blks : 2UL;
        scale    = (pi->block_size >= 1024) ? (pi->block_size / 512) : 1;
        scale    = scale * spb * reserved;           /* device blocks */
        n        = (scale > 16) ? 16 : (ULONG)scale;

        for (k = 0; k < n; k++) {
            if (!BlockDev_ReadBlock(bd, part_abs + k, rb)) break;
            if (BE32R(((const ULONG *)rb)[0]) != 0xFFFFFFFFUL) continue;
            if (!BlockDev_WriteBlock(bd, part_abs + k, zb)) break;
        }
    }
    FreeVec(rb);
}

void RDB_SetWriteProgressHook(RDB_WriteProgressFn fn, void *ud)
{
    s_write_progress_fn = fn;
    s_write_progress_ud = ud;
}

/* Everything RDB_Write refuses before it looks at the layout: no table,
   counts, an unacknowledged damaged chain, a partition outside the usable
   area, two partitions on the same blocks.  Sets the bd->last_write_* fields
   RDB_WriteFailText() reads. */
static BOOL write_validate(struct BlockDev *bd, const struct RDBInfo *rdb)
{
    UWORD i, j;

    if (bd) {
        bd->last_write_fail       = RDBW_NONE;
        bd->last_write_fail_part  = 0;
        bd->last_write_fail_part2 = 0;
        bd->last_overflow_need    = 0;
        bd->last_overflow_avail   = 0;
        bd->last_overflow_mbr     = 0;
        bd->last_mirror_fail      = 0;
        bd->last_write_badb_lost  = 0;
        bd->last_io_err           = 0;   /* stale value must not mask a refusal */
        bd->last_verify_fail      = 0;
    }
    if (!bd) return FALSE;
    if (!rdb || !rdb->valid) { bd->last_write_fail = RDBW_INVALID; return FALSE; }

    /* Validate counts so write loops can never overrun their arrays */
    if (rdb->num_parts > MAX_PARTITIONS || rdb->num_fs > MAX_FILESYSTEMS)
        { bd->last_write_fail = RDBW_COUNTS; return FALSE; }

    /* A truncated chain means parts[]/filesystems[] is incomplete; writing
       it would silently drop the entries we could not read.  The caller has
       to warn the user and set allow_truncated_write explicitly. */
    bd->last_write_refused_trunc = FALSE;
    /* A table read short of memory lacks filesystem code that is on the
       disk: never write it back, acknowledged or not (rdb.h read_nomem). */
    if (rdb->read_nomem) {
        bd->last_write_fail = RDBW_NOMEM;
        bd->last_io_err = 0;
        return FALSE;
    }
    if (rdb->chain_truncated && !rdb->allow_truncated_write) {
        bd->last_write_refused_trunc = TRUE;
        bd->last_write_fail = RDBW_TRUNC;
        bd->last_io_err = 0;
        return FALSE;
    }
    /* Reject partitions that start inside the RDB reserved area or run past
       the last usable cylinder.  The CLI/script/GUI front-ends check this
       too, but enforce it here so the write path is a self-contained safety
       net.  Compared in DEVICE BLOCKS: a partition may have its own heads /
       sectors / DE_SIZEBLOCK, so its cylinder numbers are not the RDB's. */
    for (i = 0; i < rdb->num_parts; i++) {
        if (!part_in_area(rdb, &rdb->parts[i])) {
            bd->last_write_fail      = RDBW_RANGE;
            bd->last_write_fail_part = i;
            return FALSE;
        }
    }
    /* Overlap check: O(n^2) but n <= MAX_PARTITIONS (64) so it is fine */
    for (i = 0; i < rdb->num_parts; i++) {
        for (j = i + 1; j < rdb->num_parts; j++) {
            if (parts_overlap(rdb, &rdb->parts[i], &rdb->parts[j])) {
                bd->last_write_fail       = RDBW_OVERLAP;
                bd->last_write_fail_part  = i;
                bd->last_write_fail_part2 = j;
                return FALSE;
            }
        }
    }
    return TRUE;
}

/* Guard: the RDB's own blocks (RDSK .. last_used_blk) must not spill into
   partition data.  They have to end before the first partitionable cylinder
   (blocks 0 .. lo_cyl * heads * sectors - 1 are the reserved area) AND before
   the lowest partition start - the second bound is the only one there is on
   a table whose rdb_LoCylinder is 0. */
static BOOL write_fits(struct BlockDev *bd, const struct RDBInfo *rdb,
                       ULONG last_used_blk)
{
    UQUAD avail = 0, first;
    BOOL  bounded = FALSE;
    UWORD fi;

    if (rdb->heads > 0 && rdb->sectors > 0 && rdb->lo_cyl > 0) {
        avail   = rdb_area_start(rdb);
        bounded = TRUE;
    }
    if (lowest_part_start(rdb, &first, &fi) && (!bounded || first < avail)) {
        avail   = first;
        bounded = TRUE;
    }
    if (bounded && (UQUAD)last_used_blk >= avail) {
        /* Store the actual numbers so the caller can show a useful message. */
        bd->last_overflow_need  = last_used_blk + 1;
        bd->last_overflow_avail = (ULONG)avail;
        bd->last_write_fail     = RDBW_OVERFLOW;
        bd->last_io_err = 0;
        return FALSE;
    }
    /* A PC partition table in block 0 (RDSK at block 1+): the RDB's blocks
       must also stop before every PC partition.  Those often start inside
       the reserved area (LBA 63, 2048...) - blocks the two bounds above
       still count as free.  Block 0 is read for this; with "Init with MBR"
       pending the table on the disk is about to be replaced by an empty
       one and does not count. */
    if (rdb->rdb_block_lo >= 1 && !rdb->mbr_init_pending) {
        struct MBRInfo *m = (struct MBRInfo *)
            AllocVec(sizeof(*m), MEMF_PUBLIC | MEMF_CLEAR);
        WORD slot = -1;
        if (!m) { bd->last_write_fail = RDBW_NOMEM; return FALSE; }
        if (MBR_Read(bd, m))
            slot = MBR_FindOverlap(m, rdb->rdb_block_lo,
                                   (UQUAD)last_used_blk + 1, 0, 0);
        if (slot >= 0) {
            bd->last_overflow_need  = last_used_blk + 1;
            bd->last_overflow_avail = m->parts[slot].lba_start;
            bd->last_overflow_mbr   = (UBYTE)(slot + 1);
            bd->last_write_fail     = RDBW_OVERFLOW;
        }
        bd->last_io_err = 0;      /* an unreadable block 0 is not a refusal */
        FreeVec(m);
        if (slot >= 0) return FALSE;
    }
    return TRUE;
}

ULONG RDB_LayoutLastBlock(const struct RDBInfo *rdb)
{
    ULONG end = rdb->rdb_block_lo + 1 + rdb->num_parts + rdb->num_fs;
    UWORD i;
    for (i = 0; i < rdb->num_fs && i < MAX_FILESYSTEMS; i++) {
        const struct FSInfo *fi = &rdb->filesystems[i];
        if (fi->code && fi->code_size > 0)
            end += (fi->code_size + 491UL) / 492UL;
    }
    return end - 1;
}

/* Partitions that are also listed in block 0's PC partition table: work out
   the table that goes with the RDB in memory (mbr.h MBR_PlanMirrors).
   TRUE with *plan == NULL: nothing is shared, block 0 is not touched.
   TRUE with *plan set (AllocVec'd, caller frees): write it after the RDB;
   assign[MAX_PARTITIONS] has each partition's slot.
   FALSE: refused, bd->last_write_fail = RDBW_MIRROR and the reason set. */
static BOOL mirror_plan(struct BlockDev *bd, const struct RDBInfo *rdb,
                        struct MBRInfo **plan, UBYTE *assign)
{
    struct MBRInfo *base, *out;
    UWORD bad_part = 0;
    UBYTE bad_slot = 0;
    int   why;

    *plan = NULL;
    if (!MBR_HasMirrorWork(rdb)) return TRUE;

    base = (struct MBRInfo *)AllocVec(sizeof(*base) * 2, MEMF_PUBLIC | MEMF_CLEAR);
    if (!base) { bd->last_write_fail = RDBW_NOMEM; return FALSE; }
    out = base + 1;

    if (rdb->rdb_block_lo < 1) {
        /* RDSK on block 0: there is no room for a PC partition table */
    } else if (bd->mbr_stage && bd->mbr_stage->valid) {
        *base = *bd->mbr_stage;            /* the owner's copy, queued entries
                                              included */
    } else if (rdb->mbr_init_pending) {
        UBYTE k;
        base->valid = TRUE;                /* the empty table of this write */
        for (k = 0; k < MBR_MAX_PARTS; k++)
            snprintf(base->parts[k].name, sizeof(base->parts[k].name),
                     "MBR%u", k + 1);
    } else if (!MBR_Read(bd, base)) {
        memset(base, 0, sizeof(*base));
    }

    why = MBR_PlanMirrors(base, rdb, out, assign, &bad_part, &bad_slot);
    if (why != MBRM_OK) {
        bd->last_write_fail      = RDBW_MIRROR;
        bd->last_mirror_fail     = (UBYTE)why;
        bd->last_write_fail_part = bad_part;
        bd->last_overflow_mbr    = (UBYTE)(why == MBRM_CONFLICT ? bad_slot + 1 : 0);
        bd->last_io_err          = 0;
        FreeVec(base);
        return FALSE;
    }
    if (!base->valid) { FreeVec(base); return TRUE; }   /* nothing to write */
    /* Every entry already is what it has to be (a table change elsewhere):
       block 0 is left exactly as it is on the disk. */
    if (!rdb->mbr_init_pending) {
        UBYTE k;
        for (k = 0; k < MBR_MAX_PARTS; k++) {
            const struct MBRPart *a = &base->parts[k], *b = &out->parts[k];
            if (a->present != b->present) break;
            if (!a->present) continue;
            if (a->type != b->type || a->lba_start != b->lba_start ||
                a->lba_size != b->lba_size || a->active != b->active) break;
        }
        if (k == MBR_MAX_PARTS) { FreeVec(base); return TRUE; }
    }
    *base = *out;
    *plan = base;
    return TRUE;
}

BOOL RDB_MirrorCheck(struct BlockDev *bd, const struct RDBInfo *rdb,
                     char *why, ULONG whysz)
{
    struct MBRInfo *plan = NULL;
    UBYTE assign[MAX_PARTITIONS];

    if (why && whysz) why[0] = '\0';
    if (!bd || !rdb) return FALSE;
    if (mirror_plan(bd, rdb, &plan, assign)) {
        if (plan) FreeVec(plan);
        return TRUE;
    }
    if (why && whysz) RDB_MirrorFailText(bd, rdb, why, whysz);
    return FALSE;
}

BOOL RDB_WriteCheck(struct BlockDev *bd, const struct RDBInfo *rdb)
{
    struct MBRInfo *plan = NULL;
    UBYTE assign[MAX_PARTITIONS];

    if (!write_validate(bd, rdb)) return FALSE;
    /* same layout arithmetic as RDB_Write: RDSK, PART and FSHD blocks, then
       the LSEG chains */
    if (!write_fits(bd, rdb, RDB_LayoutLastBlock(rdb))) return FALSE;
    if (!mirror_plan(bd, rdb, &plan, assign)) return FALSE;
    if (plan) FreeVec(plan);
    return TRUE;
}

BOOL RDB_Write(struct BlockDev *bd, struct RDBInfo *rdb)
{
    struct RigidDiskBlock *rdsk;
    struct PartitionBlock *pb;
    UBYTE *big_buf;
    ULONG *buf;
    UWORD  i;
    ULONG  part_blk, fshd_blk, lseg_blk;
    ULONG  lseg_starts[MAX_FILESYSTEMS];
    ULONG  last_used_blk;
    ULONG  hi_blk;              /* rdb_HighRDSKBlock: last block in use */
    ULONG  total_blocks;
    ULONG  badb_lost = 0;
    const struct RigidDiskBlock *kr;
    struct MBRInfo *mplan = NULL;       /* block 0's table, if it changes */
    UBYTE  massign[MAX_PARTITIONS];

    if (!write_validate(bd, rdb)) return FALSE;

    /* First partition block immediately after the RDB block */
    part_blk = rdb->rdb_block_lo + 1;
    fshd_blk = part_blk + rdb->num_parts;

    /* Pre-calculate where each FS's LSEG chain will start */
    lseg_blk = fshd_blk + rdb->num_fs;
    for (i = 0; i < rdb->num_fs; i++) {
        struct FSInfo *fi = &rdb->filesystems[i];
        if (fi->code && fi->code_size > 0) {
            lseg_starts[i] = lseg_blk;
            lseg_blk += (fi->code_size + 491UL) / 492UL;
        } else {
            lseg_starts[i] = RDB_END_MARK;
        }
    }
    /* lseg_blk now points one past the last used block */
    total_blocks = lseg_blk - rdb->rdb_block_lo;
    if (lseg_blk > fshd_blk)
        last_used_blk = lseg_blk - 1;
    else if (rdb->num_parts > 0)
        last_used_blk = part_blk + rdb->num_parts - 1;
    else
        last_used_blk = rdb->rdb_block_lo;

    if (!write_fits(bd, rdb, last_used_blk)) return FALSE;
    if (!mirror_plan(bd, rdb, &mplan, massign)) return FALSE;

    /* Single contiguous buffer - all blocks filled in-memory first, then
       written one block at a time. */
    big_buf = (UBYTE *)AllocVec(total_blocks * bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!big_buf) {
        if (mplan) FreeVec(mplan);
        bd->last_write_fail = RDBW_NOMEM; return FALSE;
    }
    bd->last_write_fail = RDBW_IO;   /* any FALSE from here on is a device error */

/* pointer into big_buf for an absolute block number */
#define BLKPTR(blk) ((ULONG *)(big_buf + ((blk) - rdb->rdb_block_lo) * bd->block_size))

    rdb->part_list  = (rdb->num_parts > 0) ? part_blk : RDB_END_MARK;
    rdb->fshdr_list = (rdb->num_fs   > 0) ? fshd_blk : RDB_END_MARK;

    /* --- Fill PartitionBlocks --- */
    for (i = 0; i < rdb->num_parts; i++) {
        struct PartInfo *pi  = &rdb->parts[i];
        ULONG            blk  = part_blk + i;
        ULONG            next = (i + 1 < rdb->num_parts)
                                ? (blk + 1) : RDB_END_MARK;
        const ULONG *kp = (const ULONG *)keep_ptr(rdb, pi->keep_idx);

        pi->block_num = blk;
        pi->next_part = next;

        buf = BLKPTR(blk);
        pb  = (struct PartitionBlock *)buf;

        part_build(buf, pi, rdb);
        if (kp) {
            /* The DosEnvec on the disk is kept at its own length.  Shorter
               than what AmiPart fills (19): it stays short while every
               entry behind it is 0 in memory; otherwise it becomes 19 and
               those entries are written.  Longer: the extra entries stay. */
            ULONG kts  = BE32R(kp[32 + DE_TABLESIZE]);
            BOOL  grow = FALSE;
            UWORD j;

            memset(&s_was_pi, 0, sizeof(s_was_pi));
            part_parse((const UBYTE *)kp, &s_was_pi);
            part_build(s_was_blk, &s_was_pi, rdb);
            /* Entries with a default for "0 in memory" are written as
               before: the formatter and the resize engines assume the same
               defaults (quickformat.c), and table and filesystem must agree. */
            {
                static const UBYTE dflt[] = {
                    DE_SIZEBLOCK, DE_NUMHEADS, DE_SECSPERBLK, DE_BLKSPERTRACK,
                    DE_RESERVEDBLKS, DE_NUMBUFFERS, DE_MAXTRANSFER, DE_MASK };
                for (j = 0; j < sizeof(dflt); j++)
                    s_was_blk[32 + dflt[j]] = ~buf[32 + dflt[j]];
            }
            if (kts < 19)
                for (j = (UWORD)(kts + 1); j <= 19; j++)
                    if (buf[32 + j] != 0) grow = TRUE;
            if (grow) {
                s_was_blk[32 + DE_TABLESIZE] = ~buf[32 + DE_TABLESIZE];
                for (j = (UWORD)(kts + 1); j <= 19; j++)
                    s_was_blk[32 + j] = ~buf[32 + j];
            }
            merge_kept(buf, s_was_blk, kp);
            BE32W(pb->pb_ID,          IDNAME_PARTITION);
            BE32W(pb->pb_SummedLongs, RDB_STRUCT_LONGS);
            BE32W(pb->pb_ChkSum,      0);
        }
        BE32W(pb->pb_Next, next);

        BE32W(pb->pb_ChkSum, (ULONG)block_checksum(buf, RDB_STRUCT_LONGS));
    }

    /* --- Fill FileSysHeaderBlocks --- */
    for (i = 0; i < rdb->num_fs; i++) {
        struct FileSysHeaderBlock *fhb;
        struct FSInfo *fi  = &rdb->filesystems[i];
        ULONG next_fshd = (i + 1 < rdb->num_fs) ? fshd_blk + i + 1 : RDB_END_MARK;

        fi->block_num = fshd_blk + i;

        buf = BLKPTR(fshd_blk + i);
        fhb = (struct FileSysHeaderBlock *)buf;

        fshd_build(buf, fi);
        {
            const ULONG *kf = (const ULONG *)keep_ptr(rdb, fi->keep_idx);
            if (kf) {
                memset(&s_was_fi, 0, sizeof(s_was_fi));
                fshd_parse((const UBYTE *)kf, &s_was_fi);
                fshd_build(s_was_blk, &s_was_fi);
                merge_kept(buf, s_was_blk, kf);
                /* fshd_build writes a GlobalVec of 0 as -1, so a change
                   from the on-disk 0 to -1 looks like "unchanged" above:
                   a value that differs from what was read is written. */
                if (fi->global_vec != s_was_fi.global_vec)
                    BE32W(fhb->fhb_GlobalVec,
                          (ULONG)(fi->global_vec ? fi->global_vec : -1L));
                BE32W(fhb->fhb_ID,          IDNAME_FSHEADER);
                BE32W(fhb->fhb_SummedLongs, RDB_STRUCT_LONGS);
                BE32W(fhb->fhb_ChkSum,      0);
            }
        }
        BE32W(fhb->fhb_Next,          next_fshd);
        BE32W(fhb->fhb_SegListBlocks, lseg_starts[i]);

        BE32W(fhb->fhb_ChkSum, (ULONG)block_checksum(buf, RDB_STRUCT_LONGS));
    }

    /* --- Fill LoadSegBlock chains (filesystem code) --- */
    for (i = 0; i < rdb->num_fs; i++) {
        struct FSInfo *fi = &rdb->filesystems[i];
        if (fi->code && fi->code_size > 0 && lseg_starts[i] != RDB_END_MARK) {
            fill_lseg_chain(big_buf, rdb->rdb_block_lo, bd->block_size,
                            fi->code, fi->code_size, lseg_starts[i]);
            /* keep RDB_LastMetaBlock() right for the layout just built */
            fi->seg_last_blk = lseg_starts[i] + (fi->code_size + 491UL) / 492UL - 1;
        } else {
            fi->seg_last_blk = RDB_END_MARK;
        }
    }

    /* --- Fill RigidDiskBlock (last: needs part_list / fshdr_list) --- */
    /* Always write RDSK at rdb_block_lo (layout slot 0).  block_num records
       where the header was *found* on read, which may differ from rdb_block_lo
       on disks written by other tools.  BLKPTR() is offset from rdb_block_lo,
       so using block_num here would produce an out-of-bounds write if they
       differ.  Normalize block_num so post-write reads land in the right place. */
    rdb->block_num = rdb->rdb_block_lo;
    buf  = BLKPTR(rdb->rdb_block_lo);
    rdsk = (struct RigidDiskBlock *)buf;
    hi_blk = last_used_blk;

    /* A table read from this disk: start from its RDSK block, so the
       fields AmiPart has no use for (host id, reserved longs, interleave,
       park / precomp / reduced-write cylinder, step rate, auto park,
       controller strings) go back as they were.  A new table gets the
       values HDToolBox writes for a drive without special needs:
       interleave 1, park / precomp / reduced-write cylinder = cylinder
       count ("never"), step rate 3. */
    kr = (const struct RigidDiskBlock *)keep_ptr(rdb, rdb->rdsk_keep_idx);
    if (kr) {
        ULONG kcyl = BE32R(kr->rdb_Cylinders);
        memcpy(buf, kr, RDB_KEEP_BYTES);
        /* "never" (= cylinder count) follows a changed cylinder count */
        if (kcyl != rdb->cylinders) {
            if (BE32R(kr->rdb_Park) == kcyl)
                BE32W(rdsk->rdb_Park,         rdb->cylinders);
            if (BE32R(kr->rdb_WritePreComp) == kcyl)
                BE32W(rdsk->rdb_WritePreComp, rdb->cylinders);
            if (BE32R(kr->rdb_ReducedWrite) == kcyl)
                BE32W(rdsk->rdb_ReducedWrite, rdb->cylinders);
        }
    } else {
        UWORD r;
        BE32W(rdsk->rdb_HostID,       7);
        /* Reserved1[6] must be 0xFFFFFFFF per spec */
        for (r = 0; r < 6; r++)
            BE32W(rdsk->rdb_Reserved1[r], 0xFFFFFFFFUL);
        BE32W(rdsk->rdb_Interleave,   1);
        BE32W(rdsk->rdb_Park,         rdb->cylinders);
        BE32W(rdsk->rdb_WritePreComp, rdb->cylinders);
        BE32W(rdsk->rdb_ReducedWrite, rdb->cylinders);
        BE32W(rdsk->rdb_StepRate,     3);
        BE32W(rdsk->rdb_AutoParkSeconds, 0);
    }

    BE32W(rdsk->rdb_ID,          IDNAME_RIGIDDISK);
    BE32W(rdsk->rdb_SummedLongs, RDB_STRUCT_LONGS);
    BE32W(rdsk->rdb_ChkSum,      0);
    BE32W(rdsk->rdb_BlockBytes,  bd->block_size);
    /* RDBFF_LAST/LASTLUN user-controlled; LASTTID always set - except that
       flags nobody changed go back as read */
    if (!kr || rdb->flags != BE32R(kr->rdb_Flags))
        BE32W(rdsk->rdb_Flags,   rdb->flags | RDBFF_LASTTID);

    /* Optional block list heads: 0xFFFFFFFF = none.  A BADB chain written by
       the bad-block scan lives OUTSIDE our sequential layout; keep it (and
       cover it in HighRDSKBlock below) unless this layout now overwrites it.
       That loss is reported: bd->last_write_badb_lost. */
    if (rdb->bad_block_list != RDB_END_MARK && rdb->bad_block_list != 0 &&
        (rdb->bad_block_list < rdb->rdb_block_lo ||
         rdb->bad_block_list > last_used_blk)) {
        BE32W(rdsk->rdb_BadBlockList, rdb->bad_block_list);
        if (rdb->bad_block_last != RDB_END_MARK && rdb->bad_block_last > hi_blk)
            hi_blk = rdb->bad_block_last;
    } else {
        if (rdb->bad_block_list != RDB_END_MARK && rdb->bad_block_list != 0)
            badb_lost = rdb->bad_block_list;
        BE32W(rdsk->rdb_BadBlockList, RDB_END_MARK);
        rdb->bad_block_list = RDB_END_MARK;
        rdb->bad_block_last = RDB_END_MARK;
    }
    BE32W(rdsk->rdb_PartitionList,     rdb->part_list);
    BE32W(rdsk->rdb_FileSysHeaderList, rdb->fshdr_list);
    /* a drive-init list is not carried (RDB_TRUNC_DRIVEINIT: the user has
       acknowledged that before this point) */
    BE32W(rdsk->rdb_DriveInit,         RDB_END_MARK);

    /* Physical drive characteristics */
    BE32W(rdsk->rdb_Cylinders,    rdb->cylinders);
    BE32W(rdsk->rdb_Sectors,      rdb->sectors);
    BE32W(rdsk->rdb_Heads,        rdb->heads);

    /* Logical drive characteristics */
    /* rdb_RDBBlocksHi is the END OF THE RESERVED AREA (the last block before
       the first partitionable cylinder), as HDToolBox writes it - not the
       last block in use; that is rdb_HighRDSKBlock.  Other tools size the
       room for more PART/FSHD/LSEG blocks from RDBBlocksHi. */
    {
        ULONG area_hi = hi_blk;
        if (rdb->heads > 0 && rdb->sectors > 0 && rdb->lo_cyl > 0) {
            ULONG reserved_end = rdb->lo_cyl * rdb->heads * rdb->sectors;
            if (reserved_end - 1 > area_hi) area_hi = reserved_end - 1;
        }
        rdb->rdb_block_hi = area_hi;
    }
    BE32W(rdsk->rdb_RDBBlocksLo,    rdb->rdb_block_lo);
    BE32W(rdsk->rdb_RDBBlocksHi,    rdb->rdb_block_hi);
    /* RDB_Read corrects a LoCylinder / HiCylinder that is out of range;
       values that still read as what is in memory go back as they are */
    {
        ULONG klo = 0, khi = 0;
        if (kr) {
            klo = BE32R(kr->rdb_LoCylinder);
            khi = BE32R(kr->rdb_HiCylinder);
            rdsk_cyl_range(BE32R(kr->rdb_Cylinders), &klo, &khi);
        }
        if (!kr || klo != rdb->lo_cyl || khi != rdb->hi_cyl ||
            BE32R(kr->rdb_Cylinders) != rdb->cylinders) {
            BE32W(rdsk->rdb_LoCylinder, rdb->lo_cyl);
            BE32W(rdsk->rdb_HiCylinder, rdb->hi_cyl);
        }
    }
    BE32W(rdsk->rdb_CylBlocks,      rdb->heads * rdb->sectors);
    BE32W(rdsk->rdb_HighRDSKBlock,  hi_blk);

    /* Drive identification strings (preserve if read earlier) */
    memcpy(rdsk->rdb_DiskVendor,   rdb->disk_vendor,   8);
    memcpy(rdsk->rdb_DiskProduct,  rdb->disk_product,  16);
    memcpy(rdsk->rdb_DiskRevision, rdb->disk_revision, 4);

    BE32W(rdsk->rdb_ChkSum, (ULONG)block_checksum(buf, RDB_STRUCT_LONGS));

#undef BLKPTR

    /* --- Write one block at a time via BlockDev_WriteBlock ---
       A3000 SDMAC multi-block SCSI WRITE DMA produces a 4-byte data shift
       on disk regardless of buffer memory type.  Single-block transfers
       (cdb[8]=1) do not have this problem; BlockDev_WriteBlock uses them.
       ORDER: the PART/FSHD/LSEG blocks go first and the RDSK (layout slot 0,
       which points at them) LAST, so a power loss mid-write leaves either
       the old RDSK with the old chains or the new RDSK with complete new
       chains - never a new RDSK pointing at half-written blocks. */
    {
        ULONG b;
        for (b = 0; b < total_blocks; b++) {
            ULONG slot   = (b + 1 < total_blocks) ? b + 1 : 0;
            ULONG blknum = rdb->rdb_block_lo + slot;
            if (!BlockDev_WriteBlock(bd, blknum,
                                     big_buf + slot * bd->block_size)) {
                bd->last_verify_block = blknum;   /* for the failure report */
                bd->last_verify_off   = 0;
                FreeVec(big_buf);
                if (mplan) FreeVec(mplan);
                return FALSE;
            }
            if (s_write_progress_fn)
                s_write_progress_fn(s_write_progress_ud, b + 1, total_blocks,
                                    "Writing");
        }
    }

    /* --- Post-write verification: read each block back and compare ---
       Done after the full write (not block-by-block) to avoid hitting
       the A3000 scsi.device write cache with an immediate read.         */
    {
        UBYTE *vbuf = (UBYTE *)AllocVec(bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
        if (vbuf) {
            ULONG b;
            for (b = 0; b < total_blocks; b++) {
                ULONG blknum = rdb->rdb_block_lo + b;
                const UBYTE *w = big_buf + b * bd->block_size;
                if (!BlockDev_ReadBlock(bd, blknum, vbuf)) {
                    bd->last_io_err       = 1;
                    bd->last_verify_fail  = 1;
                    bd->last_verify_block = blknum;
                    bd->last_verify_off   = 0;
                    FreeVec(vbuf); FreeVec(big_buf);
                    if (mplan) FreeVec(mplan);
                    return FALSE;
                }
                if (memcmp(w, vbuf, bd->block_size) != 0) {
                    ULONG j;
                    bd->last_io_err       = 1;
                    bd->last_verify_fail  = 2;
                    bd->last_verify_block = blknum;
                    bd->last_verify_off   = 0;
                    for (j = 0; j < bd->block_size; j++) {
                        if (w[j] != vbuf[j]) {
                            bd->last_verify_off   = j;
                            bd->last_wrote[0] = w[j];
                            bd->last_wrote[1] = (j+1 < bd->block_size) ? w[j+1] : 0;
                            bd->last_wrote[2] = (j+2 < bd->block_size) ? w[j+2] : 0;
                            bd->last_wrote[3] = (j+3 < bd->block_size) ? w[j+3] : 0;
                            bd->last_read[0]  = vbuf[j];
                            bd->last_read[1]  = (j+1 < bd->block_size) ? vbuf[j+1] : 0;
                            bd->last_read[2]  = (j+2 < bd->block_size) ? vbuf[j+2] : 0;
                            bd->last_read[3]  = (j+3 < bd->block_size) ? vbuf[j+3] : 0;
                            break;
                        }
                    }
                    FreeVec(vbuf); FreeVec(big_buf);
                    if (mplan) FreeVec(mplan);
                    return FALSE;
                }
                if (s_write_progress_fn)
                    s_write_progress_fn(s_write_progress_ud, b + 1, total_blocks,
                                        "Verifying");
            }
            FreeVec(vbuf);
        }
        /* If vbuf alloc failed, treat write as successful (no verify) */
    }

    /* Retire any OTHER RDSK block in the ROM scan range 0..15.  The ROM (and
       RDB_Read) take the first one they find, so a stale header left at a
       lower block by another tool would keep winning over the one just
       written.  Only blocks carrying the RDSK ID are touched - an MBR at
       block 0 or our own PART/FSHD blocks are left alone. */
    {
        ULONG blk;
        UBYTE *zb = big_buf;             /* reuse: zeroed below */
        memset(zb, 0, bd->block_size);
        for (blk = 0; blk < RDB_SCAN_LIMIT; blk++) {
            UBYTE *rb;
            if (blk == rdb->rdb_block_lo) continue;
            rb = (UBYTE *)AllocVec(bd->block_size, MEMF_PUBLIC);
            if (!rb) break;
            if (BlockDev_ReadBlock(bd, blk, rb) &&
                BE32R(((const ULONG *)rb)[0]) == IDNAME_RIGIDDISK)
                (void)BlockDev_WriteBlock(bd, blk, zb);
            FreeVec(rb);
        }
    }

    /* Init "with an MBR at block 0": the empty MBR is committed here, with
       the table it belongs to (the RDSK sits at block 1 or above, and any old
       RDSK on block 0 has just been retired). */
    if (rdb->mbr_init_pending && rdb->rdb_block_lo >= 1) {
        if (!MBR_WriteEmpty(bd)) {
            FreeVec(big_buf);
            if (mplan) FreeVec(mplan);
            return FALSE;
        }
        rdb->mbr_init_pending = FALSE;
    }

    /* Partitions listed in both tables: block 0's entries follow the table
       that has just been written. */
    if (mplan) {
        UWORD mi;
        if (!MBR_Write(bd, mplan)) {
            FreeVec(big_buf);
            FreeVec(mplan);
            return FALSE;
        }
        rdb->mbr_mirror_slots = 0;
        for (mi = 0; mi < rdb->num_parts && mi < MAX_PARTITIONS; mi++) {
            struct PartInfo *pi = &rdb->parts[mi];
            pi->mbr_mirror = massign[mi];
            if (pi->mbr_mirror) {
                pi->mbr_type = mplan->parts[pi->mbr_mirror - 1].type;
                rdb->mbr_mirror_slots |= (UBYTE)(1 << (pi->mbr_mirror - 1));
            } else {
                pi->mbr_type = 0;
            }
        }
        if (bd->mbr_stage) *bd->mbr_stage = *mplan;
        FreeVec(mplan);
        mplan = NULL;
    }

    wipe_new_boot_blocks(bd, rdb);

    bd->last_write_badb_lost = badb_lost;
    /* the drive-init list is off the disk now: nothing left to acknowledge */
    rdb->drive_init = RDB_END_MARK;
    if (rdb->chain_truncated && rdb->chain_trunc_reason == RDB_TRUNC_DRIVEINIT)
        rdb->chain_truncated = FALSE;

    FreeVec(big_buf);
    return TRUE;
}
