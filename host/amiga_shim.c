/* Host implementations of the AmigaOS calls rdb.c needs. Only the file
 * (dos.library) path is functional; the exec device path is stubbed to
 * fail, since the PoC uses BlockDev_OpenFile (BD_FILE) exclusively. */
#include <errno.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "amiga_compat.h"
#include "rdb.h"
#include "quickformat.h"

static LONG g_ioerr = 0;

APTR AllocVec(ULONG size, ULONG flags) {
    void *p = malloc(size);
    if (p && (flags & MEMF_CLEAR)) memset(p, 0, size);
    return p;
}
void FreeVec(APTR p) { free(p); }
APTR AllocMem(ULONG size, ULONG flags) { return AllocVec(size, flags); }
void FreeMem(APTR p, ULONG size) { (void)size; free(p); }
void CopyMem(const void *src, void *dst, ULONG size) { memcpy(dst, src, size); }

/* BPTR holds a FILE* cast to long. */
BPTR Open(CONST_STRPTR name, LONG mode) {
    /* AmigaOS MODE_OLDFILE is read/WRITE on an existing file - map it to
       "r+b", falling back to "rb" for genuinely read-only files. */
    FILE *f;
    if (mode == MODE_NEWFILE) f = fopen(name, "w+b");
    else {
        f = fopen(name, "r+b");
        /* read-only only when writing is what was refused */
        if (!f && (errno == EACCES || errno == EROFS)) f = fopen(name, "rb");
    }
    if (!f) { g_ioerr = 205; return 0; }   /* ERROR_OBJECT_NOT_FOUND */
    return (BPTR)(size_t)f;
}
static int shim_sync_close(int fd);
void Close(BPTR fh) {
    FILE *f = (FILE *)(size_t)fh;
    if (!f) return;
    fflush(f);
    shim_sync_close(fileno(f));
    fclose(f);
}

LONG Read(BPTR fh, void *buf, LONG len) {
    LONG n;
    if (!fh) return -1;
    n = (LONG)fread(buf, 1, (size_t)len, (FILE *)(size_t)fh);
    return n;
}
LONG Write(BPTR fh, const void *buf, LONG len) {
    LONG n;
    if (!fh) return -1;
    n = (LONG)fwrite(buf, 1, (size_t)len, (FILE *)(size_t)fh);
    /* Push it to the file now: Close() has no way to report a failed flush,
       so a full disk would otherwise look like a successful backup. */
    if (fflush((FILE *)(size_t)fh) != 0) return -1;
    return n;
}
/* AmigaOS Seek returns the OLD position; mode maps to SEEK_SET/CUR/END. */
LONG Seek(BPTR fh, LONG pos, LONG mode) {
    FILE *f = (FILE *)(size_t)fh;
    long old;
    int whence = (mode == OFFSET_END) ? SEEK_END
               : (mode == OFFSET_CURRENT) ? SEEK_CUR : SEEK_SET;
    if (!f) return -1;
    old = ftell(f);
    if (fseek(f, pos, whence) != 0) return -1;
    /* A position that does not fit the LONG result is an error, as with
       dos.library - never a wrapped number that looks like a small one. */
    if (old < 0 || old > 0x7FFFFFFFL) { g_ioerr = 219; return -1; } /* ERROR_SEEK_ERROR */
    return (LONG)old;
}
/* 64-bit positioned file I/O for rdb.c's image backend (AMIPART_HOST):
   dos.library's LONG Seek() caps images at 2 GB on the Amiga, but 4 GB+
   HDFs are everyday objects on the host. */
/* Test hooks: AMIPART_SHIM_FAILWRITE=<first>-<last> makes every write that
   touches a 512-byte block in that range fail, on image files and raw
   devices alike; AMIPART_SHIM_FAILREAD does the same for reads
   (test/reviewtest.py: a table write that fails after the data was moved,
   bad blocks for the bad-block scan). */
static int shim_fail_range(const char *var, int *parsed,
                           unsigned long long *lo, unsigned long long *hi,
                           UQUAD off, UQUAD len)
{
    if (!*parsed) {
        const char *e = getenv(var);
        *parsed = 1;
        if (!e || sscanf(e, "%llu-%llu", lo, hi) != 2) { *lo = 1; *hi = 0; }
    }
    if (*lo > *hi || len == 0) return 0;
    return off / 512 <= *hi && (off + len - 1) / 512 >= *lo;
}
static int shim_fail_write(UQUAD off, UQUAD len)
{
    static int parsed = 0;
    static unsigned long long lo = 1, hi = 0;
    return shim_fail_range("AMIPART_SHIM_FAILWRITE", &parsed, &lo, &hi, off, len);
}
static int shim_fail_read(UQUAD off, UQUAD len)
{
    static int parsed = 0;
    static unsigned long long lo = 1, hi = 0;
    return shim_fail_range("AMIPART_SHIM_FAILREAD", &parsed, &lo, &hi, off, len);
}

/* Writes to an image file or a raw device sit in the page cache until
   they are synced; an error at that point (bad stick, full disk under a
   sparse image, pulled cable) would otherwise never be seen and the
   program would report success.  The byte range written since the last
   sync is remembered per descriptor.  It is synced
     - before a read that overlaps it: that is the verify read-back, and a
       failed sync makes that read fail, i.e. an I/O error to the caller;
     - when the descriptor is closed: nothing can be returned from there,
       so a failure is printed.
   Reads elsewhere (copying from another area) do not sync, so a long copy
   is not slowed down.  AMIPART_SHIM_FAILSYNC=1 makes every sync fail
   (test/reviewtest.py). */
#define SHIM_SYNC_SLOTS 8
static struct { int used, fd, failed; UQUAD lo, hi; } shim_dirty[SHIM_SYNC_SLOTS];

static int shim_do_sync(int fd)
{
    const char *e = getenv("AMIPART_SHIM_FAILSYNC");
    if (e && *e == '1') { errno = EIO; return -1; }
    if (fdatasync(fd) == 0) return 0;
    /* a descriptor that cannot be synced at all is not a write error */
    return (errno == EINVAL || errno == EROFS || errno == ENOTSUP) ? 0 : -1;
}
static void shim_sync_mark(int fd, UQUAD off, UQUAD len)
{
    int i, free_i = -1;
    if (len == 0) return;
    for (i = 0; i < SHIM_SYNC_SLOTS; i++) {
        if (shim_dirty[i].used && shim_dirty[i].fd == fd) {
            if (off < shim_dirty[i].lo) shim_dirty[i].lo = off;
            if (off + len > shim_dirty[i].hi) shim_dirty[i].hi = off + len;
            return;
        }
        if (!shim_dirty[i].used && free_i < 0) free_i = i;
    }
    if (free_i < 0) { (void)shim_do_sync(fd); return; }   /* no slot: sync now */
    shim_dirty[free_i].used = 1; shim_dirty[free_i].fd = fd;
    shim_dirty[free_i].failed = 0;
    shim_dirty[free_i].lo = off; shim_dirty[free_i].hi = off + len;
}
/* 0 = nothing to do or synced, -1 = the sync failed */
static int shim_sync_range(int fd, UQUAD off, UQUAD len)
{
    int i;
    for (i = 0; i < SHIM_SYNC_SLOTS; i++)
        if (shim_dirty[i].used && shim_dirty[i].fd == fd) {
            if (off >= shim_dirty[i].hi || off + len <= shim_dirty[i].lo) return 0;
            /* A failed sync stays failed: the kernel reports the error
               once, and the caller may retry the read another way. */
            if (shim_dirty[i].failed) return -1;
            if (shim_do_sync(fd) != 0) { shim_dirty[i].failed = 1; return -1; }
            shim_dirty[i].used = 0;
            return 0;
        }
    return 0;
}
/* Set when a sync at close failed: the command has already printed its
   result by then, so the host main() turns this into a failure code. */
int host_sync_failed = 0;
static int shim_sync_close(int fd)
{
    int i;
    for (i = 0; i < SHIM_SYNC_SLOTS; i++)
        if (shim_dirty[i].used && shim_dirty[i].fd == fd) {
            shim_dirty[i].used = 0;
            if (shim_dirty[i].failed || shim_do_sync(fd) != 0) {
                fflush(stdout);
                fprintf(stderr, "\nERROR: the last writes could not be synced to "
                        "the disk - they may be LOST.\n");
                host_sync_failed = 1;
                return -1;
            }
        }
    return 0;
}

LONG HostFilePRead(BPTR fh, void *buf, ULONG len, UQUAD off)
{
    FILE *f = (FILE *)(size_t)fh;
    if (!f) return -1;
    if (shim_fail_read(off, len)) return -1;
    fflush(f);
    if (shim_sync_range(fileno(f), off, len) != 0) return -1;
    return (LONG)pread(fileno(f), buf, (size_t)len, (off_t)off);
}
LONG HostFilePWrite(BPTR fh, const void *buf, ULONG len, UQUAD off)
{
    FILE *f = (FILE *)(size_t)fh;
    if (!f) return -1;
    if (shim_fail_write(off, len)) return -1;
    fflush(f);
    shim_sync_mark(fileno(f), off, len);
    return (LONG)pwrite(fileno(f), buf, (size_t)len, (off_t)off);
}
UQUAD HostFileSize(BPTR fh)
{
    FILE *f = (FILE *)(size_t)fh;
    struct stat st;
    if (!f || fstat(fileno(f), &st) != 0) return 0;
    return (UQUAD)st.st_size;
}
BOOL HostFileTruncate(BPTR fh, UQUAD size)
{
    FILE *f = (FILE *)(size_t)fh;
    if (!f) return FALSE;
    fflush(f);
    return ftruncate(fileno(f), (off_t)size) == 0;
}

/* dos.library semantics: returns the new file size, -1 on failure. */
LONG SetFileSize(BPTR fh, LONG pos, LONG mode) {
    FILE *f = (FILE *)(size_t)fh;
    long cur, newsize;
    if (!f) return -1;
    fflush(f);
    cur = ftell(f);
    if (mode == OFFSET_END) {
        if (fseek(f, 0, SEEK_END) != 0) return -1;
        newsize = ftell(f) + pos;
        fseek(f, cur, SEEK_SET);
    } else if (mode == OFFSET_CURRENT) {
        newsize = cur + pos;
    } else {
        newsize = pos;
    }
    if (newsize < 0 || ftruncate(fileno(f), (off_t)newsize) != 0) return -1;
    return (LONG)newsize;
}
LONG IoErr(void) { return g_ioerr; }

/* ------------------------------------------------------------------ */
/* Device path: trackdisk.device emulation over a raw block device.   */
/*                                                                     */
/* OpenDevice("/dev/sdX", ...) opens the node with O_EXCL, so a disk  */
/* that is mounted (or held by LVM/another process) is REFUSED by the */
/* kernel - the same guard mkfs/wipefs rely on.  Only real block      */
/* devices are accepted; regular files must go through IMAGE=<file>.  */
/* DoIO serves the commands rdb.c's device backend uses:              */
/* TD_GETGEOMETRY, TD_READ64/CMD_READ, TD_WRITE64/CMD_WRITE (pread/   */
/* pwrite, full 64-bit offsets).  Everything else - HD_SCSICMD,       */
/* NSCMD_DEVICEQUERY - returns IOERR_NOCMD, which rdb.c already       */
/* handles gracefully on the Amiga for drivers without those commands.*/
/*                                                                     */
/* Test knob AMIPART_SHIM_DRIVER picks which 64-bit dialect the fake   */
/* driver speaks, so rdb.c's opcode selection and fallbacks can be     */
/* regression-tested without the hardware that exposed them:          */
/*   (unset)   TD64 24/25 + CMD_READ/WRITE; NSD query -> IOERR_NOCMD   */
/*   warpata   NSD query lists 0xC000/0xC001 and only those (plus      */
/*             CMD_READ/WRITE) work; 24/25 answer TDERR_NotSpecified   */
/*             (20) - what warpATA.device on a CS-Lab Warp does        */
/*   legacy20  no NSD; 24/25 answer 20; only CMD_READ/WRITE work       */
/* When the knob is set a regular file may stand in for the block      */
/* device so the tests need no root/loop device.                       */
/* ------------------------------------------------------------------ */
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#ifdef __linux
	#include <linux/fs.h>
#endif
#ifdef __APPLE__
	#include <sys/disk.h>
#endif
#include <stdint.h>

struct HostDev {
    int      fd;
    int      read_only;
    uint64_t bytes;
    uint32_t sector;
};

#define SHIM_NSCMD_DEVICEQUERY 0x4000
#define SHIM_NSCMD_TD_READ64   0xC000
#define SHIM_NSCMD_TD_WRITE64  0xC001
struct ShimNSDQuery {
    ULONG        DevQueryFormat;
    ULONG        SizeAvailable;
    UWORD        DeviceType;
    UWORD        DeviceSubType;
    const UWORD *SupportedCommands;
};
static const UWORD shim_nsd_cmds[] = {
    CMD_READ, CMD_WRITE, TD_GETGEOMETRY,
    SHIM_NSCMD_TD_READ64, SHIM_NSCMD_TD_WRITE64, 0
};
enum { SHIM_DRV_DEFAULT, SHIM_DRV_WARPATA, SHIM_DRV_LEGACY20 };
static int shim_driver(void)
{
    const char *e = getenv("AMIPART_SHIM_DRIVER");
    if (!e || !*e)                return SHIM_DRV_DEFAULT;
    if (!strcmp(e, "warpata"))    return SHIM_DRV_WARPATA;
    if (!strcmp(e, "legacy20"))   return SHIM_DRV_LEGACY20;
    fprintf(stderr, "AMIPART_SHIM_DRIVER=%s: unknown (warpata|legacy20)\n", e);
    return SHIM_DRV_DEFAULT;
}

struct MsgPort *CreateMsgPort(void) { return NULL; }
void DeleteMsgPort(struct MsgPort *p) { (void)p; }

/* Why the last OpenDevice failed, or the read-only note when it worked.
   Printed for the CLI; the GUI shows it in a requester (host_open_message). */
static char host_open_msg[300];
static void open_msg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(host_open_msg, sizeof(host_open_msg), fmt, ap);
    va_end(ap);
    fputs(host_open_msg, stderr);
}
const char *host_open_message(void)      /* read once: the message is then cleared */
{
    static char out[300];
    memcpy(out, host_open_msg, sizeof(out));
    host_open_msg[0] = '\0';
    return out;
}

LONG OpenDevice(CONST_STRPTR n, ULONG u, struct IORequest *io, ULONG f)
{
    const char *name = (const char *)n;
    struct HostDev *hd;
    struct stat st;
    int fd, ro = 0;
    (void)u; (void)f;

    host_open_msg[0] = '\0';
    if (!name || name[0] != '/' || !io) return -1;

    if (stat(name, &st) != 0) {
        open_msg("%s: %s\n", name, strerror(errno));
        return -1;
    }
    if (!S_ISBLK(st.st_mode) &&
        !(shim_driver() != SHIM_DRV_DEFAULT && S_ISREG(st.st_mode))) {
        open_msg("%s: not a block device (use IMAGE=<file> for image files)\n", name);
        return -1;
    }

    fd = open(name, O_RDWR | O_EXCL);
    /* read-only only when writing is what was refused: no permission, or a
       write-protected medium / read-only device */
    if (fd < 0 && (errno == EACCES || errno == EROFS)) {
        fd = open(name, O_RDONLY | O_EXCL);
        ro = 1;
    }
    if (fd < 0) {
        if (errno == EBUSY)
            open_msg("%s: device is busy - a partition is mounted or "
                    "another program holds it. Unmount it first.\n", name);
        else if (errno == EACCES)
            open_msg("%s: permission denied (try sudo, or add yourself "
                    "to the 'disk' group)\n", name);
        else
            open_msg("%s: %s\n", name, strerror(errno));
        return -1;
    }
    if (ro)
        open_msg("%s: opened READ-ONLY (no write permission) - "
                "writes will fail\n", name);

    hd = (struct HostDev *)calloc(1, sizeof(*hd));
    if (!hd) { close(fd); return -1; }
    hd->fd = fd;
    hd->read_only = ro;
    {
        unsigned long long b = 0;
        int ssz = 512;
#ifdef __APPLE__
    // macOS Implementation
    uint64_t block_count = 0;
    uint32_t block_size = 0;

    if (ioctl(fd, DKIOCGETBLOCKCOUNT, &block_count) == 0 &&
        ioctl(fd, DKIOCGETBLOCKSIZE, &block_size) == 0) {
        b = block_count * block_size;
        ssz = block_size;
    } else {
        // Fallback to lseek if ioctls fail
        off_t end = lseek(fd, 0, SEEK_END);
        b = (end > 0) ? (unsigned long long)end : 0;
        lseek(fd, 0, SEEK_SET);
        ssz = 512; // Default safe assumption for sector size
    }
#else /* linux */    
    if (ioctl(fd, BLKGETSIZE64, &b) != 0) {
            off_t end = lseek(fd, 0, SEEK_END);
            b = (end > 0) ? (unsigned long long)end : 0;
            lseek(fd, 0, SEEK_SET);
        }
        ioctl(fd, BLKSSZGET, &ssz);
#endif
        hd->bytes  = b;
        hd->sector = (ssz >= 512) ? (uint32_t)ssz : 512;
    }
    io->io_Device = (APTR)hd;
    io->io_Error  = 0;
    return 0;
}

void CloseDevice(struct IORequest *io)
{
    struct HostDev *hd = io ? (struct HostDev *)io->io_Device : NULL;
    if (hd) {
        shim_sync_close(hd->fd);
        close(hd->fd); free(hd); io->io_Device = NULL;
    }
}

BYTE DoIO(struct IORequest *io)
{
    struct IOStdReq *req = (struct IOStdReq *)io;
    struct IOExtTD  *td  = (struct IOExtTD *)io;
    struct HostDev  *hd  = io ? (struct HostDev *)io->io_Device : NULL;
    uint64_t off;
    ssize_t  n;

    if (!hd) { if (io) io->io_Error = -1; return -1; }
    req->io_Error = 0;

    switch (req->io_Command) {

    case SHIM_NSCMD_DEVICEQUERY: {
        struct ShimNSDQuery *q = (struct ShimNSDQuery *)req->io_Data;
        if (shim_driver() != SHIM_DRV_WARPATA || !q ||
            req->io_Length < sizeof(*q)) {
            req->io_Error = IOERR_NOCMD;
            return IOERR_NOCMD;
        }
        q->DevQueryFormat    = 0;
        q->SizeAvailable     = sizeof(*q);
        q->DeviceType        = 5;   /* NSDEVTYPE_TRACKDISK */
        q->DeviceSubType     = 0;
        q->SupportedCommands = shim_nsd_cmds;
        req->io_Actual = sizeof(*q);
        return 0;
    }

    case TD_GETGEOMETRY: {
        struct DriveGeometry *dg = (struct DriveGeometry *)req->io_Data;
        /* Report a conventional 512-byte-sector, 16 heads x 63 sectors
           geometry (the same convention the BD_FILE backend synthesizes)
           so a raw device and an image of the same size produce
           identical RDBs.  Linux block I/O is buffered, so 512-byte
           access works regardless of the drive's real sector size. */
        uint64_t sectors = hd->bytes / 512;
        memset(dg, 0, sizeof(*dg));
        dg->dg_SectorSize   = 512;
        /* dg fields are 32-bit; clamp huge disks rather than wrap. */
        dg->dg_TotalSectors = (sectors > 0xFFFFFFFFULL)
                              ? 0xFFFFFFFFUL : (ULONG)sectors;
        dg->dg_Heads        = 16;
        dg->dg_TrackSectors = 63;
        dg->dg_CylSectors   = 16 * 63;
        dg->dg_Cylinders    = dg->dg_TotalSectors / (16 * 63);
        dg->dg_DeviceType   = DG_DIRECT_ACCESS;
        req->io_Actual = sizeof(*dg);
        return 0;
    }

    case TD_READ64:
    case TD_WRITE64:
        /* The NSD-only and "legacy, answers 20" test drivers do not
           implement the old TD64 opcodes, and say so the warpATA way. */
        if (shim_driver() != SHIM_DRV_DEFAULT) { req->io_Error = 20; return 20; }
        goto do_io;
    case SHIM_NSCMD_TD_READ64:
    case SHIM_NSCMD_TD_WRITE64:
        if (shim_driver() != SHIM_DRV_WARPATA) { req->io_Error = IOERR_NOCMD; return IOERR_NOCMD; }
        goto do_io;
    case CMD_READ:
    case CMD_WRITE:
    do_io:
        off = (req->io_Command == CMD_READ || req->io_Command == CMD_WRITE)
              ? (uint64_t)req->io_Offset
              : ((uint64_t)req->io_Actual << 32) | req->io_Offset;
        if (req->io_Command == CMD_READ || req->io_Command == TD_READ64 ||
            req->io_Command == SHIM_NSCMD_TD_READ64) {
            if (shim_fail_read(off, req->io_Length)) { req->io_Error = 20; return 20; }
            if (shim_sync_range(hd->fd, off, req->io_Length) != 0) { req->io_Error = 20; return 20; }
            n = pread(hd->fd, req->io_Data, req->io_Length, (off_t)off);
            if (n != (ssize_t)req->io_Length) { req->io_Error = 20; return 20; }
            req->io_Actual = req->io_Length;
            return 0;
        }
        if (hd->read_only) { req->io_Error = 28; return 28; } /* write protect */
        (void)td;
        if (shim_fail_write(off, req->io_Length)) { req->io_Error = 20; return 20; }
        shim_sync_mark(hd->fd, off, req->io_Length);
        n = pwrite(hd->fd, req->io_Data, req->io_Length, (off_t)off);
        if (n != (ssize_t)req->io_Length) { req->io_Error = 20; return 20; }
        req->io_Actual = req->io_Length;
        return 0;

    default:
        req->io_Error = IOERR_NOCMD;
        return IOERR_NOCMD;
    }
}

struct IORequest *CreateIORequest(struct MsgPort *p, ULONG s) { (void)p;(void)s; return NULL; }
void DeleteIORequest(APTR io) { (void)io; }


BYTE AllocSignal(LONG bit) { (void)bit; return 0; }
void FreeSignal(LONG bit) { (void)bit; }
/* Returned as a struct Process by the GUI's main(): its only field read
   is pr_CLI (first member), non-NULL = started from a shell. */
static void *host_process[4] = { (void *)1 };
APTR FindTask(CONST_STRPTR name) { (void)name; return (APTR)host_process; }
LONG DeleteFile(CONST_STRPTR name) { (void)name; return 0; }

/* ================================================================== */
/* Host-build additions: console I/O, dos misc, and host stubs for    */
/* the Amiga-only mount / quick-format layer.                          */
/* ================================================================== */
#include <unistd.h>

void host_set_ioerr(LONG err) { g_ioerr = err; }
void SetIoErr(LONG err)       { g_ioerr = err; }

void PutStr(CONST_STRPTR s)   { fputs((const char *)s, stdout); }
BPTR Output(void)             { return (BPTR)(size_t)stdout; }
BPTR Input(void)              { return (BPTR)(size_t)stdin; }
LONG Flush(BPTR fh)           { fflush((FILE *)(size_t)fh); return DOSTRUE; }
LONG FGetC(BPTR fh)           { return fgetc((FILE *)(size_t)fh); }
void PrintFault(LONG code, CONST_STRPTR hdr)
{
    fprintf(stderr, "%s: error %ld\n", hdr ? (const char *)hdr : "AmiPart",
            (long)code);
}
BOOL ExamineFH(BPTR fh, struct FileInfoBlock *fib)
{
    FILE *f = (FILE *)(size_t)fh;
    long  pos, sz;
    if (!f || !fib) return FALSE;
    pos = ftell(f);
    if (fseek(f, 0, SEEK_END) != 0) return FALSE;
    sz = ftell(f);
    fseek(f, pos, SEEK_SET);
    /* fib_Size is 32 bits.  Up to 4 GB the bit pattern is the size (what a
       filesystem for large files gives on the Amiga, and what the callers
       expect); above that there is no honest value: fail, so they take
       their "size not known" path instead of a wrapped number. */
    if (sz < 0 || (unsigned long long)sz > 0xFFFFFFFFULL) {
        g_ioerr = 223;                    /* ERROR_OBJECT_TOO_LARGE */
        return FALSE;
    }
    memset(fib, 0, sizeof(*fib));
    fib->fib_Size = (LONG)(ULONG)sz;
    fib->fib_DirEntryType = ST_FILE;
    return TRUE;
}
void  Delay(LONG ticks)       { usleep((useconds_t)ticks * 20000); }
/* Ctrl-C: the copy loops poll SetSignal(0, SIGBREAKF_CTRL_C) to cancel
   cleanly between blocks; a raw SIGINT would kill us mid-write instead. */
#include <signal.h>
static volatile sig_atomic_t g_ctrlc = 0;
static void on_sigint(int s) { (void)s; g_ctrlc = 1; }
ULONG SetSignal(ULONG new_sig, ULONG mask)
{
    static int installed = 0;
    ULONG old;
    if (!installed) { signal(SIGINT, on_sigint); installed = 1; }
    old = g_ctrlc ? SIGBREAKF_CTRL_C : 0;
    if (mask & SIGBREAKF_CTRL_C) g_ctrlc = (new_sig & SIGBREAKF_CTRL_C) ? 1 : 0;
    return old;
}
LONG  Inhibit(CONST_STRPTR name, LONG onoff) { (void)name; (void)onoff; return DOSTRUE; }

/* ---- mount layer: image files are never mounted on the host ---- */
static void host_note(char *errbuf, ULONG errlen, const char *msg)
{
    if (errbuf && errlen) { strncpy(errbuf, msg, errlen - 1); errbuf[errlen - 1] = 0; }
}
UWORD MountedPartitionsOnDevice(struct BlockDev *bd, char *names, ULONG nsz)
{   /* the kernel refuses O_EXCL on a mounted disk, so nothing we open is */
    (void)bd; if (names && nsz) names[0] = 0; return 0;
}
BOOL TakeRangeOffline(struct BlockDev *bd, UQUAD first, UQUAD last,
                      char *errbuf, ULONG errlen)
{   /* nothing is ever mounted on the host */
    (void)bd; (void)first; (void)last;
    if (errbuf && errlen) errbuf[0] = 0;
    return TRUE;
}
BOOL TakeRangeOfflineWhy(struct BlockDev *bd, UQUAD first, UQUAD last,
                         char *who, ULONG whosz, char *why, ULONG whysz)
{
    (void)bd; (void)first; (void)last;
    if (who && whosz) who[0] = 0;
    if (why && whysz) why[0] = 0;
    return TRUE;
}
UWORD MountedOnRange(struct BlockDev *bd, UQUAD first, UQUAD last,
                     char *names, ULONG nsz)
{
    (void)bd; (void)first; (void)last;
    if (names && nsz) names[0] = 0;
    return 0;
}
BOOL DosNameInUse(const char *name) { (void)name; return FALSE; }
BOOL TakePartOffline(struct BlockDev *bd, const struct RDBInfo *rdb,
                     const struct PartInfo *pi, char *errbuf, ULONG errlen)
{
    (void)bd; (void)rdb; (void)pi;
    if (errbuf && errlen) errbuf[0] = 0;
    return TRUE;
}
BOOL QuickFormat_RangeFree(struct BlockDev *bd, const struct RDBInfo *rdb,
                           const struct PartInfo *pi,
                           char *errbuf, ULONG errlen)
{
    (void)bd; (void)rdb; (void)pi;
    if (errbuf && errlen) errbuf[0] = 0;
    return TRUE;
}
BOOL UnmountDevice(const char *name, char *errbuf, ULONG errlen)
{   /* nothing is ever mounted on the host - "already offline" = success */
    (void)name; (void)errbuf; (void)errlen; return TRUE;
}
BOOL UnmountPartition(struct BlockDev *bd, const char *name,
                      UnmountProgressFn progress, void *ud,
                      char *errbuf, ULONG errlen)
{
    (void)bd; (void)name; (void)progress; (void)ud;
    (void)errbuf; (void)errlen; return TRUE;
}
BOOL MountPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                    const struct PartInfo *pi,
                    char *mounted_name, char *errbuf, ULONG errlen)
{
    (void)bd; (void)rdb; (void)pi;
    if (mounted_name) mounted_name[0] = 0;
    host_note(errbuf, errlen, "host build: volumes are not mounted");
    return FALSE;
}
BOOL RemountPartition(struct BlockDev *bd, const struct RDBInfo *rdb,
                      const struct PartInfo *pi,
                      char *mounted_name, char *errbuf, ULONG errlen)
{
    return MountPartition(bd, rdb, pi, mounted_name, errbuf, errlen);
}
void MaterializeVolume(const char *name) { (void)name; }

/* ---- quick-format: needs real filesystem handlers - Amiga only ---- */
BOOL QuickFormat_EnsureHandler(const struct RDBInfo *rdb, ULONG dostype,
                               char *errbuf, ULONG errlen)
{
    (void)rdb; (void)dostype;
    host_note(errbuf, errlen, "quick-format is not available in the host build");
    return FALSE;
}
BOOL QuickFormat_Partition(struct BlockDev *bd, const struct RDBInfo *rdb,
                           const struct PartInfo *pi,
                           char *mounted_name, char *errbuf, ULONG errlen)
{
    (void)bd; (void)rdb; (void)pi;
    if (mounted_name) mounted_name[0] = 0;
    host_note(errbuf, errlen, "quick-format is not available in the host build");
    return FALSE;
}
BOOL QuickFormat_PFS3Tune(const char *mounted_name, ULONG dostype,
                          UWORD deldir_blocks, UWORD fnsize,
                          char *notebuf, ULONG notelen)
{
    (void)mounted_name; (void)dostype; (void)deldir_blocks; (void)fnsize;
    if (notebuf && notelen) notebuf[0] = 0;
    return FALSE;
}

/* ---- device enumeration lives in host_devices.c (sysfs scan) ---- */
void ColdReboot(void)
{
    printf("(host build: REBOOT ignored)\n");
}
