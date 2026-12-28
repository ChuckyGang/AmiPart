/*
 * cli.c - AmiPart CLI mode.
 *
 * Invoked by main() when the program is run from a shell with arguments.
 * ReadArgs() parses the command line; output goes to the current console
 * (redirectable: AmiPart LISTDEV >ram:devs.txt).
 *
 * Adding a new command:
 *   1. Add a keyword to CLI_TEMPLATE + a matching ARG_ enum value.
 *   2. Write a static cmd_xxx() function.
 *   3. Dispatch it from cli_run().
 */

#include <exec/types.h>
#include <exec/errors.h>
#include <dos/dos.h>
#include <dos/rdargs.h>
#include <devices/scsidisk.h>
#include <devices/trackdisk.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include "clib.h"
#include "devices.h"
#include "rdb.h"
#include "rdbbe.h"
#include "mbr.h"
#include "partmove.h"
#include "imagecopy.h"
#include "mountlist.h"
#include "script.h"
#include "quickformat.h"
#include "nativefmt.h"
#include "ffsresize.h"
#include "sfsresize.h"
#include "pfsresize.h"
#include "shrinkinfo.h"
#include "partclone.h"
#include "ataident.h"
#include "atacmd.h"
#include "clearrdb.h"
#include "rescue.h"

/* Progress state shared by the image copiers and partition clone (defined
   here so the clone command handlers above cmd_imageout can use it). */
struct CliProg {
    ULONG last_pct;
    ULONG last_blocks;
};
#include "locale_support.h"
#include "cli.h"

extern struct ExecBase   *SysBase;
extern struct DosLibrary *DOSBase;

/* ------------------------------------------------------------------ */
/* Argument template                                                   */
/* ------------------------------------------------------------------ */

/*
 * To add a new command: append the keyword + type and add an ARG_ enum.
 * Keep ARG_COUNT last; enum order must match template keyword order.
 */
#define CLI_TEMPLATE \
    "LISTDEV/S,UNITS/S,DEV/K,INIT/K,FORCE/S,SCRIPT/K,DRYRUN/S," \
    "INFO/S,SMART/S,"                                             \
    "BACKUP/K,RESTORE/K,BACKUPEXT/K,RESTOREEXT/K,"               \
    "VERIFY/K,VERIFYEXT/K,"                                       \
    "ADDPART/S,ADDFS/S,DELPART/S,CHECK/S,"                        \
    "NAME/K,LOW/K,HIGH/K,TYPE/K,BOOTPRI/K,BOOTABLE/S,ENFORCESIZE/S,BLOCKSIZE/K," \
    "FILE/K,VERSION/K,STACKSIZE/K,"                               \
    "IMAGE/K,CREATE/S,SIZE/K,"                                    \
    "IMAGEOUT/K,IMAGEIN/K,NOWARNING/S,VOLNAME/K,"               \
    "NOUNMOUNT/S,MOUNTLIST/K,"                                    \
    "GROW/M,"                                                     \
    "ZEROPART/S,"                                                  \
    "CLEARRDB/S,"                                                  \
    "LOWCHIP/S,"                                                  \
    "ADDMBR/S,DELMBR/S,MBRTYPE/K,STARTCYL/K,ENDCYL/K,ACTIVE/S,"    \
    "SHRINKINFO/K,SHRINK/K,PARTOUT/K,PARTIN/K,PARTCLONE/K,TO/K,"   \
    "TODEV/K,DELDIR/K,COPYDISK/S,BADBLOCKS/S,SAFE/S,"                \
    "RESCUE/S,DEEP/S,WRITE/S,FNSIZE/K,"                             \
    "MBRSHARE/S,MBRUNSHARE/S"

enum {
    ARG_LISTDEV = 0,
    ARG_UNITS,
    ARG_DEV,
    ARG_INIT,
    ARG_FORCE,
    ARG_SCRIPT,
    ARG_DRYRUN,
    ARG_INFO,
    ARG_SMART,
    ARG_BACKUP,
    ARG_RESTORE,
    ARG_BACKUPEXT,
    ARG_RESTOREEXT,
    ARG_VERIFY,
    ARG_VERIFYEXT,
    ARG_ADDPART,
    ARG_ADDFS,
    ARG_DELPART,
    ARG_CHECK,
    ARG_NAME,
    ARG_LOW,
    ARG_HIGH,
    ARG_TYPE,
    ARG_BOOTPRI,
    ARG_BOOTABLE,
    ARG_ENFORCESIZE,
    ARG_BLOCKSIZE,
    ARG_FILE,
    ARG_VERSION,
    ARG_STACKSIZE,
    ARG_IMAGE,
    ARG_CREATE,
    ARG_SIZE,
    ARG_IMAGEOUT,
    ARG_IMAGEIN,
    ARG_NOWARNING,
    ARG_VOLNAME,
    ARG_NOUNMOUNT,
    ARG_MOUNTLIST,
    ARG_GROW,
    ARG_ZEROPART,
    ARG_CLEARRDB,
    ARG_LOWCHIP,
    ARG_ADDMBR,
    ARG_DELMBR,
    ARG_MBRTYPE,
    ARG_STARTCYL,
    ARG_ENDCYL,
    ARG_ACTIVE,
    ARG_SHRINKINFO,
    ARG_SHRINK,
    ARG_PARTOUT,
    ARG_PARTIN,
    ARG_PARTCLONE,
    ARG_TO,
    ARG_TODEV,
    ARG_DELDIR,
    ARG_COPYDISK,
    ARG_BADBLOCKS,
    ARG_SAFE,
    ARG_RESCUE,
    ARG_DEEP,
    ARG_WRITE,
    ARG_FNSIZE,
    ARG_MBRSHARE,
    ARG_MBRUNSHARE,
    ARG_COUNT
};

static BOOL s_nowarning = FALSE;

static BOOL s_lowchip = FALSE;
BOOL cli_nowarning(void) { return s_nowarning; }
BOOL cli_lowchip(void)   { return s_lowchip; }

/* Start target for the GUI: "AmiPart scsi.device" / "AmiPart scsi.device:0"
   (or DEV=...) with no command.  Kept static: main() reads it after
   cli_run() has returned and freed the ReadArgs data. */
static char  s_start_dev[64];
static ULONG s_start_unit;
static BOOL  s_start_has_unit;

BOOL cli_start_target(const char **devname, ULONG *unit, BOOL *has_unit)
{
    if (!s_start_dev[0]) return FALSE;
    *devname  = s_start_dev;
    *unit     = s_start_unit;
    *has_unit = s_start_has_unit;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Shared statics (too large / too slow to put on stack)              */
/* ------------------------------------------------------------------ */

static char          outbuf[512];
/* GROW / SHRINK failure: the engine's message (up to ENGINE_ERRBUF_SIZE)
   and the line it is printed in - sized so that nothing is cut */
static char s_diag[ENGINE_ERRBUF_SIZE];
static char s_diagout[ENGINE_ERRBUF_SIZE + 160];
/* Shared across all cmd_* functions (~14 KB); allocated for the life of
   cli_run() so it is not resident while the GUI runs. */
static struct RDBInfo *s_rdb;

/* ------------------------------------------------------------------ */
/* Output helper                                                       */
/* ------------------------------------------------------------------ */

static void cli_puts(const char *s)
{
    PutStr((CONST_STRPTR)s);
}

/* ------------------------------------------------------------------ */
/* parse_dev - split "uaehf.device:3" into name + unit               */
/* ------------------------------------------------------------------ */

static BOOL parse_dev(const char *str, char *devname, ULONG *unit)
{
    const char *p = str;
    ULONG len;

    /* Host raw-device path (DEV=/dev/sdb): no Amiga device name starts
       with '/', so take the whole string as the name, unit 0.  On the
       Amiga this branch simply never matches. */
    if (str[0] == '/') {
        len = (ULONG)strlen(str);
        if (len == 0 || len > 63) return FALSE;
        memcpy(devname, str, len + 1);
        *unit = 0;
        return TRUE;
    }

    while (*p && *p != ':') p++;
    len = (ULONG)(p - str);
    if (len == 0 || len > 63) return FALSE;

    memcpy(devname, str, len);
    devname[len] = '\0';
    /* A mistyped unit (e.g. "scsi.device:foo") must not silently become unit 0,
       which is usually the boot disk - reject non-numeric/empty unit fields. */
    if (*p == ':') {
        const char *u = p + 1, *q;
        if (*u < '0' || *u > '9') return FALSE;
        for (q = u; *q >= '0' && *q <= '9'; q++) ;
        if (*q != '\0') return FALSE;
        if (!Arg_Dec(u, unit)) return FALSE;     /* more than 32 bits: no wrap */
    } else {
        *unit = 0;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* parse_size_bytes - bare number or n[KMG] suffix -> byte count        */
/* ------------------------------------------------------------------ */

static UQUAD parse_size_bytes(const char *s)
{
    UQUAD val;
    /* Junk ("1.5G", "4OM", "10MB") or a number too large for 64 bits: the
       callers treat 0 as "bad size" rather than act on part of it. */
    return Arg_SizeBytes(s, &val) ? val : 0;
}

/* valid_block_size - TRUE for a power of two in [512, 32768].
 * RDB stores it as DE_SIZEBLOCK = block_size/4, so it must be a whole
 * number of longwords and a power of two (512, 1024, 2048, ...). */
static BOOL valid_block_size(ULONG n)
{
    return (n >= 512 && n <= 32768 && (n & (n - 1)) == 0);
}

/* ------------------------------------------------------------------ */
/* resolve_target - resolve DEV= / IMAGE= into BlockDev_Open args.    */
/* When IMAGE= is set, synthesises devname = "FILE:<path>", unit=0    */
/* so all cmd_* functions can call BlockDev_Open(devname, unit)       */
/* without needing to know which backend is in use.                   */
/* Returns TRUE on success, FALSE on bad/missing args (already        */
/* printed an error message in that case).                            */
/* ------------------------------------------------------------------ */

static BOOL resolve_target(SIPTR *args, char *devname, ULONG *unit)
{
    if (args[ARG_IMAGE]) {
        const char *path = (const char *)args[ARG_IMAGE];
        ULONG len = 0;
        while (path[len]) len++;
        if (len == 0 || len > 58) {
            cli_puts(GS(MSG_CLI_IMAGE_PATH_BAD));
            return FALSE;
        }
        sprintf(devname, "FILE:%s", path);
        *unit = 0;
        return TRUE;
    }
    if (!args[ARG_DEV]) {
        cli_puts(GS(MSG_CLI_NEED_DEV_OR_IMAGE));
        return FALSE;
    }
    if (!parse_dev((const char *)args[ARG_DEV], devname, unit)) {
        cli_puts(GS(MSG_CLI_DEV_FORMAT_BAD));
        return FALSE;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* cli_open_target - BlockDev_Open + the "cannot open" / "not a hard  */
/* disk" checks shared by every cmd_* that takes a DEVICE=/UNIT= (or  */
/* IMAGE=) target.  Prints an error message itself; caller just needs */
/* to bail out with RETURN_ERROR when this returns NULL.              */
/* ------------------------------------------------------------------ */

static struct BlockDev *cli_open_target(const char *devname, ULONG unit)
{
    struct BlockDev *bd = BlockDev_Open(devname, unit);
    if (!bd) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_CANNOT_OPEN), devname, unit);
        cli_puts(outbuf);
        return NULL;
    }
    if (!BlockDev_IsHardDisk(bd)) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_NOT_A_HARDDISK), (ULONG)bd->device_type);
        cli_puts(outbuf);
        BlockDev_Close(bd);
        return NULL;
    }
    return bd;
}

/* ------------------------------------------------------------------ */
/* maybe_create_image - handle IMAGE=<path> CREATE SIZE=<n> up-front. */
/* Creates the file, immediately closes it, and prints a status line. */
/* Subsequent commands open the now-existing file via FILE: dispatch. */
/* Returns RETURN_OK (created or no-op), or RETURN_ERROR.             */
/* ------------------------------------------------------------------ */

static LONG maybe_create_image(SIPTR *args)
{
    const char     *path;
    UQUAD           size_bytes;
    struct BlockDev *bd;
    char            szbuf[20];

    if (!args[ARG_CREATE]) return RETURN_OK;

    if (!args[ARG_IMAGE]) {
        cli_puts(GS(MSG_CLI_CREATE_NEED_IMAGE));
        return RETURN_ERROR;
    }
    if (!args[ARG_SIZE]) {
        cli_puts(GS(MSG_CLI_CREATE_NEED_SIZE));
        return RETURN_ERROR;
    }

    path       = (const char *)args[ARG_IMAGE];
    size_bytes = parse_size_bytes((const char *)args[ARG_SIZE]);
    if (size_bytes < 512) {
        cli_puts(GS(MSG_CLI_SIZE_MIN));
        return RETURN_ERROR;
    }
    /* dos.library Seek is signed 32-bit. */
#ifndef AMIPART_HOST   /* the host uses 64-bit file I/O - no 2 GB cap */
    if (size_bytes > (UQUAD)0x7FFFFE00UL) {
        cli_puts(GS(MSG_CLI_SIZE_MAX));
        return RETURN_ERROR;
    }
#endif

    FormatSize(size_bytes, szbuf);
    DP_SNPRINTF(outbuf, GS(MSG_CLI_CREATING_IMAGE), path, szbuf);
    cli_puts(outbuf);

    bd = BlockDev_CreateFile(path, size_bytes);
    if (!bd) {
        cli_puts(GS(MSG_CLI_CREATE_IMAGE_FAIL));
        return RETURN_ERROR;
    }
    BlockDev_Close(bd);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* str_eq_ci - case-insensitive strcmp                                 */
/* ------------------------------------------------------------------ */

static BOOL str_eq_ci(const char *a, const char *b)
{
    for (;;) {
        char ca = *a++, cb = *b++;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return FALSE;
        if (ca == '\0') return TRUE;
    }
}

/* ------------------------------------------------------------------ */
/* ERDB extended backup file format (matches partview_rdb.c)          */
/* ------------------------------------------------------------------ */

#define ERDB_MAGIC   0x45524442UL   /* 'ERDB' */
#define ERDB_VERSION 1UL
#define ERDB_HDR_SZ  32             /* 8 longwords */

/* ------------------------------------------------------------------ */
/* cli_parse_dostype - 0xNN, $NN, or DOS3/PFS3/SFS0 style             */
/* ------------------------------------------------------------------ */

static BOOL cli_parse_dostype(const char *s, ULONG *out)
{
    return Arg_DosType(s, out);     /* the script engine's parser: same rules */
}

/* "<KEY> must be a whole number from lo to hi" + newline. */
static void cli_range_err(const char *key, LONG lo, LONG hi, const char *got)
{
    DP_SNPRINTF(outbuf, GS(MSG_ARG_RANGE_FMT), key, (long)lo, (long)hi, got);
    cli_puts(outbuf);
    cli_puts("\n");
}

/* ------------------------------------------------------------------ */
/* cli_parse_low - NEXT / START / NNN[KMG] / literal cylinder          */
/* cli_parse_high - END / +NNN[KMG] / literal cylinder               */
/* ------------------------------------------------------------------ */

/* Strict decimal parse: the whole token must be 1+ digits with no trailing
   junk, and the value must fit in 32 bits.  Returns FALSE otherwise.  This
   stops a typo like "1O24" (letter O) silently parsing as 1. */
static BOOL parse_dec_strict(const char *s, ULONG *out)
{
    return Arg_Dec(s, out);
}

static BOOL cli_parse_low(const char *s, struct RDBInfo *rdb,
                          const struct MBRInfo *mbr, ULONG *out)
{
    if (str_eq_ci(s, "START")) {
        ULONG cyl = rdb->lo_cyl;
        BOOL  hit;
        UWORD i;
        do {
            hit = FALSE;
            for (i = 0; i < rdb->num_parts; i++) {
                /* by device block: the partition's own cylinder numbers
                   may count in another geometry (RDB_PartRdbCyls) */
                ULONG plo, phi;
                RDB_PartRdbCyls(rdb, &rdb->parts[i], &plo, &phi);
                if (cyl >= plo && cyl <= phi) {
                    cyl = phi + 1;
                    hit = TRUE;
                    break;
                }
            }
            if (!hit) {
                /* ...and PC (MBR) partitions, which rarely end on a
                   cylinder boundary */
                ULONG c2 = MBR_FreeCylFrom(mbr, rdb, cyl);
                if (c2 != cyl) { cyl = c2; hit = TRUE; }
            }
        } while (hit);
        *out = cyl;
        return TRUE;
    }
    if (str_eq_ci(s, "NEXT")) {
        ULONG next = rdb->lo_cyl;
        UWORD i;
        for (i = 0; i < rdb->num_parts; i++) {
            ULONG plo, phi;
            RDB_PartRdbCyls(rdb, &rdb->parts[i], &plo, &phi);
            if (phi + 1 > next)
                next = phi + 1;
        }
        next = MBR_CylAfterAll(mbr, rdb, next);   /* PC partitions count too */
        *out = next;
        return TRUE;
    }

    /* NNN[KMG] -> byte offset converted to the cylinder containing it.
     * A bare number (no suffix) stays a literal cylinder, as before. */
    return Arg_LowCyl(s, rdb->heads, rdb->sectors, out);
}

/* INFO's last MBR column: "Active", plus a loud marker for an entry that
   runs past the end of the device (see MBR_Read / mbr.h). */
static const char *mbr_row_flags(const struct MBRPart *mp)
{
    static char f[48];
    DP_SNPRINTF(f, "%s%s%s", mp->active ? "Active" : "",
                (mp->active && mp->past_end) ? ", " : "",
                mp->past_end ? GS(MSG_CLI_INFO_MBR_PAST_END) : "");
    return f;
}

static BOOL cli_parse_high(const char *s, ULONG low, ULONG hi_cyl,
                           ULONG heads, ULONG sectors, ULONG *out)
{
    return Arg_HighCyl(s, low, hi_cyl, heads, sectors, out);
}

/* ------------------------------------------------------------------ */
/* ask_yn - interactive Y/N prompt                                     */
/*                                                                     */
/* With force=TRUE: prints the question with "[Y]" and returns TRUE.  */
/* With force=FALSE: prompts and reads one line from stdin.            */
/* Returns TRUE for Y/y, FALSE for anything else (including errors).  */
/* A command that gets FALSE does nothing and returns RC_DECLINED.     */
/* ------------------------------------------------------------------ */

static BOOL s_force_all = FALSE;   /* FORCE/S on the command line */

/* RDB_Read + the truncated-chain warning (see rdb.h chain_truncated).
   FORCE acknowledges the warning so a later write is allowed. */
static BOOL cli_read_rdb(struct BlockDev *bd, struct RDBInfo *rdb)
{
    BOOL ok = RDB_Read(bd, rdb);
    if (bd->rdb_block_bytes_bad) {
        /* an RDSK that does not say 512-byte blocks: read as 512 (rdb.c) */
        DP_SNPRINTF(outbuf, GS(MSG_CLI_BLOCKBYTES_FMT),
                    (unsigned long)bd->rdb_block_bytes_blk,
                    (unsigned long)(bd->rdb_block_bytes_bad == 0xFFFFFFFFUL
                                    ? 0 : bd->rdb_block_bytes_bad));
        cli_puts(outbuf);
    }
    if (rdb->read_nomem) {
        /* short of memory: an incomplete table is not worked on (rdb.h) */
        cli_puts(GS(MSG_CLI_RDB_NOMEM));
        return FALSE;
    }
    if (ok && rdb->valid && rdb->chain_truncated) {
        if (rdb->chain_trunc_reason == RDB_TRUNC_DRIVEINIT)
            DP_SNPRINTF(outbuf, GS(MSG_CLI_DRIVEINIT_WARN_FMT),
                        (unsigned long)rdb->chain_trunc_block);
        else
        DP_SNPRINTF(outbuf, GS(MSG_CLI_TRUNC_WARN_FMT),
                    (unsigned long)rdb->chain_trunc_block,
                    RDB_TruncReasonStr(rdb->chain_trunc_reason));
        cli_puts(outbuf);
        rdb->allow_truncated_write = s_force_all;
    }
    return ok;
}

/* RDB_Write + the reason when it failed: truncated-chain refusal, or the
   verify mismatch / device error / overflow / refusal text that the GUI
   shows in its requester (every caller prints its own generic FAILED line
   as well). */
/* The PC partition table beside the RDB (block 0, RDSK at block 1+), for the
   commands that place or grow Amiga partitions: none may be put on the
   blocks of a PC partition.  mbr->valid stays FALSE when there is none. */
static void cli_read_mbr(struct BlockDev *bd, const struct RDBInfo *rdb,
                         struct MBRInfo *mbr)
{
    memset(mbr, 0, sizeof(*mbr));
    if (!rdb || !rdb->valid || rdb->block_num == 0) return;
    if (!MBR_Read(bd, mbr)) memset(mbr, 0, sizeof(*mbr));
}

static BOOL cli_write_rdb(struct BlockDev *bd, struct RDBInfo *rdb)
{
    BOOL ok = RDB_Write(bd, rdb);
    if (!ok) {
        if (bd->last_write_refused_trunc)
            cli_puts(GS(RDB_IS_DRIVEINIT(rdb) ? MSG_CLI_DRIVEINIT_REFUSED
                                              : MSG_CLI_TRUNC_REFUSED));
        else {
            static char why[256];
            RDB_WriteFailText(bd, rdb, why, sizeof(why));
            if (why[0]) cli_puts(why);
        }
    } else if (bd->last_write_badb_lost) {
        static char lost[256];
        DP_SNPRINTF(lost, GS(MSG_CLI_BADB_LOST_FMT),
                    (unsigned long)bd->last_write_badb_lost);
        cli_puts(lost);
    }
    return ok;
}

/* Warn when pi, ending at new_hi, is a boot partition Kickstart 3.1 and older
   may not start from (rdb.h RDB_BootLimit) - unless it already was one. */
static void cli_boot_limit(const struct RDBInfo *rdb, struct PartInfo *pi,
                           ULONG new_hi, BOOL is_new)
{
    ULONG old_hi = pi->high_cyl;
    BOOL  was = (BOOL)(!is_new && RDB_BootLimit(rdb, pi));
    const char *lim;
    pi->high_cyl = new_hi;
    lim = RDB_BootLimit(rdb, pi);
    pi->high_cyl = old_hi;
    if (!lim || was) return;
    DP_SNPRINTF(outbuf, GS(MSG_BOOTLIM_CLI_FMT), pi->drive_name, lim);
    cli_puts(outbuf);
}

/* GROW / SHRINK change the filesystem first and write the table after.
   Apply RDB_Write's own rules to the NEW table before anything is touched,
   so one that would be refused (overlap, range, metadata room, damaged
   chain) stops the command while filesystem and table still agree. */
static BOOL cli_resize_precheck(struct BlockDev *bd, struct RDBInfo *rdb,
                                struct PartInfo *pi, ULONG new_hi)
{
    static char why[256];
    ULONG old_hi = pi->high_cyl;
    BOOL  ok;

    pi->high_cyl = new_hi;
    ok = RDB_WriteCheck(bd, rdb);
    why[0] = '\0';
    if (!ok) {
        if (bd->last_write_refused_trunc) {
            strncpy(why, GS(RDB_IS_DRIVEINIT(rdb) ? MSG_CLI_DRIVEINIT_REFUSED
                                                  : MSG_CLI_TRUNC_REFUSED),
                    sizeof(why) - 1);
            why[sizeof(why) - 1] = '\0';
        } else
            RDB_WriteFailText(bd, rdb, why, sizeof(why));
    }
    pi->high_cyl = old_hi;
    if (!ok) {
        DP_SNPRINTF(outbuf, GS(MSG_RESIZE_PRECHECK_FMT), why);
        cli_puts(outbuf);
    }
    return ok;
}

/* Return code of a command whose Y/N question was answered N (or met end
   of input): nothing the question was about has been done.  Not RETURN_OK,
   so a calling script can tell, and so the commands that follow on the same
   command line (INIT ... ADDPART ...) are not run on the old state. */
#define RC_DECLINED RETURN_WARN

static BOOL ask_yn(const char *question, BOOL force)
{
    LONG c, first = -1;
    static char ynbuf[512];   /* question is often outbuf itself - never format into it */

    if (force) {
        DP_SNPRINTF(ynbuf, GS(MSG_CLI_PROMPT_YN_FORCED), question);
        cli_puts(ynbuf);
        return TRUE;
    }

    DP_SNPRINTF(ynbuf, GS(MSG_CLI_PROMPT_YN), question);
    cli_puts(ynbuf);
    Flush(Output());   /* ensure prompt appears before Read() blocks */

    /* One whole line per question, no more: with the answers coming from a
       pipe or a file ("y\ny\n") the next question must find its own line.
       End of input counts as N. */
    for (;;) {
        c = FGetC(Input());
        if (c < 0 || c == '\n') break;
        if (first < 0 && c != ' ' && c != '\t' && c != '\r') first = c;
    }
    return (BOOL)(first == 'Y' || first == 'y');
}

/* ------------------------------------------------------------------ */
/* print_dev_info - one-line device summary                           */
/* ------------------------------------------------------------------ */

static void print_dev_info(struct BlockDev *bd)
{
    char szbuf[20];
    FormatSize(bd->total_bytes, szbuf);
    if (bd->disk_brand[0])
        DP_SNPRINTF(outbuf, GS(MSG_CLI_DEVICE_LINE_BRAND),
                bd->devname, (ULONG)bd->unit, bd->disk_brand, szbuf);
    else
        DP_SNPRINTF(outbuf, GS(MSG_CLI_DEVICE_LINE),
                bd->devname, (ULONG)bd->unit, szbuf);
    cli_puts(outbuf);
}

/* ------------------------------------------------------------------ */
/* LISTDEV                                                             */
/* ------------------------------------------------------------------ */

/* Device + unit lists (~13 KB together) - too big for the stack, so
   allocated per call rather than kept resident. */
struct listdev_scratch {
    struct DevNameList dn;
    struct UnitList    ul;
};

static LONG cmd_listdev(BOOL probe_units)
{
    UWORD i;
    struct listdev_scratch *sc =
        (struct listdev_scratch *)AllocVec(sizeof(*sc), MEMF_PUBLIC | MEMF_CLEAR);
    struct DevNameList *dn;

    if (!sc) { cli_puts(GS(MSG_CLI_OUT_OF_MEMORY)); return RETURN_ERROR; }
    dn = &sc->dn;

    Devices_Scan(dn);

    if (dn->count == 0) {
        cli_puts(GS(MSG_CLI_NO_BLOCK_DEVS));
        FreeVec(sc);
        return RETURN_OK;
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_BLOCK_DEVS_COUNT), (unsigned)dn->count);
    cli_puts(outbuf);

    for (i = 0; i < dn->count; i++) {

        /* The host scan pre-formats display[]; the Amiga scan leaves it
           empty (it is filled later, by the GUI, from font metrics). */
        if (dn->display[i][0])
            DP_SNPRINTF(outbuf, "%s\n", dn->display[i]);
        else if (dn->vers[i] > 0)
            DP_SNPRINTF(outbuf, "%-32s v%u.%u\n",
                    dn->names[i],
                    (unsigned)dn->vers[i],
                    (unsigned)dn->revs[i]);
        else
            DP_SNPRINTF(outbuf, "%s\n", dn->names[i]);
        cli_puts(outbuf);

        if (probe_units) {
            struct UnitList *ul = &sc->ul;
            UWORD j;

            DP_SNPRINTF(outbuf, GS(MSG_CLI_PROBING_UNITS),
                    dn->names[i]);
            cli_puts(outbuf);

            Devices_GetUnitsForName(dn->names[i], ul, NULL, NULL);

            if (ul->count == 0) {
                cli_puts(GS(MSG_CLI_NO_UNITS_FOUND));
            } else {
                for (j = 0; j < ul->count; j++) {
                    DP_SNPRINTF(outbuf, "  %s\n", ul->entries[j].display);
                    cli_puts(outbuf);
                }
            }
            cli_puts("\n");
        }
    }

    FreeVec(sc);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* SMART - read ATA SMART attribute data (atacmd.c)                  */
/* ------------------------------------------------------------------ */


static void cli_emit_line(void *ctx, const char *s)
{
    (void)ctx;
    cli_puts(s);
    cli_puts("\n");
}

static LONG cmd_smart(const char *devname, ULONG unit)
{
    struct BlockDev *bd;
    struct AtaDiag   diag;
    UBYTE *buf;
    int    rc;
    UWORD  revision, i;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);

    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    buf = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) {
        cli_puts(GS(MSG_CLI_OUT_OF_MEMORY));
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    /* WhatIDE-style identification block (ATA IDENTIFY DEVICE) first. */
    {
        struct AtaIdent ident;
        if (ATA_Identify(bd, &ident) == 0) {
            ATA_IdentPrint(&ident, cli_emit_line, NULL);
        } else {
            cli_emit_line(NULL, GS(MSG_ATA_NOT_AVAIL));
        }
        cli_puts("\n");
    }

    /* SMART READ DATA (0xD0) through the driver's ATA pass-through.  A
       drive with SMART switched off aborts it, so enable (0xD8) and ask
       once more. */
    rc = ATA_Command(bd, 0xB0, 0xD0, buf, &diag);
    if (rc == -1) {
        ATA_Command(bd, 0xB0, 0xD8, NULL, NULL);
        memset(buf, 0, 512);
        rc = ATA_Command(bd, 0xB0, 0xD0, buf, &diag);
    }

    if (rc == -2) {
        cli_puts(GS(MSG_CLI_SMART_NO_SCSICMD));
        ATA_DiagPrint(bd, &diag, cli_emit_line, NULL);
        FreeVec(buf); BlockDev_Close(bd);
        return RETURN_ERROR;
    }
    if (rc != 0) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_SMART_CMD_FAILED),
                (int)diag.pt_io_err, (unsigned)diag.pt_status);
        cli_puts(outbuf);
        ATA_DiagPrint(bd, &diag, cli_emit_line, NULL);
        FreeVec(buf); BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    revision = (UWORD)buf[0] | ((UWORD)buf[1] << 8);
    if (bd->disk_brand[0])
        DP_SNPRINTF(outbuf, GS(MSG_CLI_SMART_HDR_BRAND), bd->disk_brand, (unsigned)revision);
    else
        DP_SNPRINTF(outbuf, GS(MSG_CLI_SMART_HDR),
                devname, unit, (unsigned)revision);
    cli_puts(outbuf);

    cli_puts(GS(MSG_CLI_SMART_TABLE_HDR));
    cli_puts(GS(MSG_CLI_SMART_TABLE_SEP));

    for (i = 0; i < 30; i++) {
        UBYTE *a    = buf + 2 + i * 12;   /* 30 × 12-byte records starting at byte 2 */
        UBYTE  id   = a[0];
        UBYTE  val, worst;
        ULONG  raw_lo, raw_hi;
        UWORD  flags;

        if (id == 0) continue;

        flags  = (UWORD)a[1] | ((UWORD)a[2] << 8);
        val    = a[3];
        worst  = a[4];
        raw_lo = (ULONG)a[5]        | ((ULONG)a[6]  << 8)
               | ((ULONG)a[7] << 16) | ((ULONG)a[8] << 24);
        raw_hi = (ULONG)a[9] | ((ULONG)a[10] << 8);

        /* Temperature: the reading is the lowest raw byte; the rest is
           vendor-specific min/max and makes the whole number meaningless. */
        if ((id == 190 || id == 194) && a[5] >= 1 && a[5] <= 150)
            DP_SNPRINTF(outbuf, "%3u %-25s %3u %3u %8lu C%s\n",
                    (unsigned)id, ATA_SmartAttrName(id),
                    (unsigned)val, (unsigned)worst,
                    (unsigned long)a[5],
                    (flags & 0x01) ? GS(MSG_CLI_SMART_PREFAIL) : "");
        else if (raw_hi)
            DP_SNPRINTF(outbuf, "%3u %-25s %3u %3u %04lx%08lx%s\n",
                    (unsigned)id, ATA_SmartAttrName(id),
                    (unsigned)val, (unsigned)worst,
                    (unsigned long)raw_hi, (unsigned long)raw_lo,
                    (flags & 0x01) ? GS(MSG_CLI_SMART_PREFAIL) : "");
        else
            DP_SNPRINTF(outbuf, "%3u %-25s %3u %3u %10lu%s\n",
                    (unsigned)id, ATA_SmartAttrName(id),
                    (unsigned)val, (unsigned)worst,
                    (unsigned long)raw_lo,
                    (flags & 0x01) ? GS(MSG_CLI_SMART_PREFAIL) : "");
        cli_puts(outbuf);
    }

    FreeVec(buf);
    BlockDev_Close(bd);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* CLEARRDB - zero the RDB / MBR / GPT area so the disk is blank      */
/* ------------------------------------------------------------------ */

static LONG cmd_clearrdb(const char *devname, ULONG unit, BOOL force)
{
    struct BlockDev *bd;
    struct MBRInfo   mbr;
    struct ClearPlan plan;
    char   err[96];
    ULONG  zeroed = 0;
    BOOL   ok;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    { char mn[160];
      if (MountedPartitionsOnDevice(bd, mn, sizeof(mn))) {
          DP_SNPRINTF(outbuf, GS(MSG_CLI_DST_MOUNTED_FMT), devname, unit, mn);
          cli_puts(outbuf);
          if (!force) { cli_puts(GS(MSG_CLI_DST_MOUNTED_REFUSED)); BlockDev_Close(bd); return RETURN_ERROR; }
      } }

    memset(s_rdb, 0, sizeof(*s_rdb));
    cli_read_rdb(bd, s_rdb);           /* invalid is fine - still cleared */
    memset(&mbr, 0, sizeof(mbr));
    MBR_Read(bd, &mbr);

    ClearRDB_Plan(bd, s_rdb, &mbr, &plan);
    DP_SNPRINTF(outbuf, GS(MSG_CLI_CLEARRDB_PLAN_FMT),
                (unsigned long)(plan.head_blocks - 1),
                plan.gpt ? GS(MSG_CLI_CLEARRDB_GPT) : "", devname, unit);
    cli_puts(outbuf);
    if (plan.superfloppy)    cli_puts(GS(MSG_CLI_CLEARRDB_SUPERFLOPPY));
    if (plan.tail_uncertain) cli_puts(GS(MSG_CLI_CLEARRDB_TAIL_NOTE));
    if (plan.tail_over)      cli_puts(GS(MSG_CLI_CLEARRDB_TAIL_2TB));

    if (!ask_yn(GS(MSG_CLI_CLEARRDB_CONFIRM), force)) {
        cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RC_DECLINED;
    }

    ok = ClearRDB_Run(bd, &plan, &zeroed, err);
    if (ok)
        DP_SNPRINTF(outbuf, GS(MSG_CLI_CLEARRDB_OK_FMT), (unsigned long)zeroed);
    else
        DP_SNPRINTF(outbuf, GS(MSG_CLI_CLEARRDB_FAIL_FMT), err);
    cli_puts(outbuf);

    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return ok ? RETURN_OK : RETURN_ERROR;
}

/* ------------------------------------------------------------------ */
/* INFO - display RDB, partitions, filesystems                        */
/* ------------------------------------------------------------------ */

static LONG cmd_info(const char *devname, ULONG unit)
{
    struct BlockDev *bd;
    UWORD i;
    char dtbuf[16], szbuf[20];

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);

    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    print_dev_info(bd);

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_FOUND));
        /* Still classify block 0 - a PC/FAT CF card is a common guest.
           Geometry for the cylinder display comes from the device. */
        {
            struct MBRInfo mbr;
            ULONG gc = 0, gh = 0, gs = 0;
            memset(&mbr, 0, sizeof(mbr));
            if (MBR_Read(bd, &mbr)) {
                if (mbr.superfloppy) {
                    cli_puts(GS(MSG_CLI_FAT_SUPERFLOPPY));
                } else if (mbr.valid) {
                    UBYTE mi;
                    char  typebuf[12];
                    BlockDev_GetGeometry(bd, &gc, &gh, &gs);
                    DP_SNPRINTF(outbuf, GS(MSG_CLI_INFO_MBR_HDR_FMT),
                            (unsigned)MBR_Count(&mbr));
                    cli_puts(outbuf);
                    for (mi = 0; mi < MBR_MAX_PARTS; mi++) {
                        struct MBRPart *mp = &mbr.parts[mi];
                        ULONG mlo, mhi;
                        if (!mp->present) continue;
                        MBR_TypeName(mp->type, typebuf);
                        mlo = MBR_LBAToCyl(mp->lba_start, gh, gs);
                        mhi = MBR_LBAToCyl(mp->lba_start + mp->lba_size - 1,
                                           gh, gs);
                        DP_SNPRINTF(outbuf, GS(MSG_CLI_INFO_MBR_ROW_FMT),
                                mp->name, mlo, mhi, typebuf,
                                mbr_row_flags(mp));
                        cli_puts(outbuf);
                    }
                }
            }
        }
        BlockDev_Close(bd);
        return RETURN_OK;
    }

    FormatSize((UQUAD)s_rdb->cylinders * s_rdb->heads * s_rdb->sectors * 512UL, szbuf);
    DP_SNPRINTF(outbuf, GS(MSG_CLI_INFO_GEOMETRY),
            (ULONG)s_rdb->cylinders, (ULONG)s_rdb->heads,
            (ULONG)s_rdb->sectors, szbuf);
    cli_puts(outbuf);
    DP_SNPRINTF(outbuf, GS(MSG_CLI_INFO_RDB_BLOCKS),
            s_rdb->rdb_block_lo, s_rdb->rdb_block_hi,
            (ULONG)s_rdb->lo_cyl, (ULONG)s_rdb->hi_cyl);
    cli_puts(outbuf);

    DP_SNPRINTF(outbuf, GS(MSG_CLI_INFO_PARTITIONS), (unsigned)s_rdb->num_parts);
    cli_puts(outbuf);
    for (i = 0; i < s_rdb->num_parts; i++) {
        struct PartInfo *pi = &s_rdb->parts[i];
        ULONG blks = (pi->heads > 0 && pi->sectors > 0)
                     ? pi->heads * pi->sectors
                     : s_rdb->heads * s_rdb->sectors;
        FormatDosType(pi->dos_type, dtbuf);
        /* blks counts blocks of the partition's own DE_SIZEBLOCK (HDToolBox
           3.2 writes 1024 with a halved BlocksPerTrack for large disks) */
        FormatSize((UQUAD)(pi->high_cyl - pi->low_cyl + 1) * blks
                   * (pi->block_size >= 1024 ? pi->block_size : 512UL), szbuf);
        DP_SNPRINTF(outbuf, GS(MSG_CLI_INFO_PART_ROW),
                (unsigned)i, pi->drive_name,
                (ULONG)pi->low_cyl, (ULONG)pi->high_cyl,
                dtbuf, (long)pi->boot_pri, szbuf);
        cli_puts(outbuf);
        if (PFS_IsSupportedType(pi->dos_type)) {
            /* Where the Edit dialog's "Max. name length" comes from, and
               whether it can be raised from here. */
            struct PFS3FNState fs;
            char  num[12], how[160];
            PFS3_QueryFNSize(bd, s_rdb, pi, &fs);
            if (fs.disk > 0) DP_SNPRINTF(num, "%ld", (long)fs.disk);
            else             DP_SNPRINTF(num, "%s", "?");
            switch (fs.state) {
            case PFS3FN_LIVE:
                DP_SNPRINTF(how, GS(MSG_CLI_INFO_PFSFN_LIVE_FMT), fs.name, (long)fs.live);
                break;
            case PFS3FN_OTHER:
                DP_SNPRINTF(how, GS(MSG_CLI_INFO_PFSFN_OTHER_FMT), pi->drive_name, fs.via);
                break;
            case PFS3FN_NO_ANSWER:
                DP_SNPRINTF(how, GS(MSG_CLI_INFO_PFSFN_NO_ANSWER_FMT), fs.name, (long)fs.err);
                break;
            default:
                DP_SNPRINTF(how, "%s", GS(MSG_CLI_INFO_PFSFN_NOT_MOUNTED));
                break;
            }
            DP_SNPRINTF(outbuf, GS(MSG_CLI_INFO_PFSFN_FMT), num, how);
            cli_puts(outbuf);
        }
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_INFO_FILESYSTEMS), (unsigned)s_rdb->num_fs);
    cli_puts(outbuf);
    for (i = 0; i < s_rdb->num_fs; i++) {
        struct FSInfo *fi = &s_rdb->filesystems[i];
        FormatDosType(fi->dos_type, dtbuf);
        if (fi->code_size > 0) {
            FormatSize((UQUAD)fi->code_size, szbuf);
            if (fi->version)
                DP_SNPRINTF(outbuf, "  %2u: %-8s  v%lu.%lu  %s\n",
                        (unsigned)i, dtbuf,
                        (unsigned long)(fi->version >> 16),
                        (unsigned long)(fi->version & 0xFFFF), szbuf);
            else
                DP_SNPRINTF(outbuf, "  %2u: %-8s  %s\n", (unsigned)i, dtbuf, szbuf);
        } else {
            if (fi->version)
                DP_SNPRINTF(outbuf, "  %2u: %-8s  v%lu.%lu\n",
                        (unsigned)i, dtbuf,
                        (unsigned long)(fi->version >> 16),
                        (unsigned long)(fi->version & 0xFFFF));
            else
                DP_SNPRINTF(outbuf, "  %2u: %-8s\n", (unsigned)i, dtbuf);
        }
        cli_puts(outbuf);
    }

    /* MBR partitions (if present) */
    {
        struct MBRInfo mbr;
        memset(&mbr, 0, sizeof(mbr));
        if (MBR_Read(bd, &mbr) && mbr.valid) {
            UBYTE mi;
            char  typebuf[12];
            BOOL  on_rdb = FALSE;
            DP_SNPRINTF(outbuf, GS(MSG_CLI_INFO_MBR_HDR_FMT),
                    (unsigned)MBR_Count(&mbr));
            cli_puts(outbuf);
            for (mi = 0; mi < MBR_MAX_PARTS; mi++) {
                struct MBRPart *mp = &mbr.parts[mi];
                ULONG mlo, mhi;
                if (!mp->present) continue;
                MBR_TypeName(mp->type, typebuf);
                mlo = MBR_LBAToCyl(mp->lba_start, s_rdb->heads, s_rdb->sectors);
                mhi = MBR_LBAToCyl(mp->lba_start + mp->lba_size - 1,
                                    s_rdb->heads, s_rdb->sectors);
                {
                    /* an entry on the blocks of an Amiga partition is a
                       leftover from before the RDB - say which one */
                    static char fl[96];
                    const char *base = mbr_row_flags(mp);
                    WORD ov = MBR_PartOverlapsRDB(mp, s_rdb);
                    WORD mir = MBR_PartMirrorsRDB(mp, s_rdb);
                    if (mir >= 0) ov = mir;
                    if (ov >= 0) {
                        /* the same partition in both tables is meant to
                           be there: name it, without the warning */
                        char tag[48];
                        DP_SNPRINTF(tag, GS(mir >= 0
                                            ? MSG_CLI_INFO_MBR_SHARED_FMT
                                            : MSG_CLI_INFO_MBR_OVERLAP_FMT),
                                    s_rdb->parts[ov].drive_name);
                        DP_SNPRINTF(fl, "%s%s%s", base, base[0] ? ", " : "", tag);
                        base = fl;
                    } else if (MBR_PartOnRDBBlocks(mp, s_rdb)) {
                        /* on the RDB's own blocks: worse still */
                        DP_SNPRINTF(fl, "%s%s%s", base, base[0] ? ", " : "",
                                    GS(MSG_CLI_INFO_MBR_ON_RDB));
                        base = fl;
                        on_rdb = TRUE;
                    }
                    DP_SNPRINTF(outbuf, GS(MSG_CLI_INFO_MBR_ROW_FMT),
                            mp->name, mlo, mhi, typebuf, base);
                }
                cli_puts(outbuf);
            }
            if (on_rdb)
                cli_puts(GS(MSG_CLI_INFO_MBR_ON_RDB_WARN));
            {
                UBYTE k, stale = 0;
                for (k = 0; k < MBR_MAX_PARTS; k++)
                    if (MBR_PartOverlapsRDB(&mbr.parts[k], s_rdb) >= 0 &&
                        MBR_PartMirrorsRDB(&mbr.parts[k], s_rdb) < 0) stale = 1;
                if (stale) cli_puts(GS(MSG_CLI_INFO_MBR_OVERLAP_WARN));
            }
        }
    }

    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* BACKUP - save single RDSK block to file                            */
/* ------------------------------------------------------------------ */

static LONG cmd_backup(const char *devname, ULONG unit, const char *path)
{
    struct BlockDev *bd;
    UBYTE *buf;
    BPTR   fh;
    LONG   rc = RETURN_ERROR;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);

    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_NOTHING_BACKUP));
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    buf = (UBYTE *)AllocVec(bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) { cli_puts(GS(MSG_CLI_OUT_OF_MEMORY)); BlockDev_Close(bd); return RETURN_ERROR; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_READING_RDB_BLOCK), s_rdb->block_num);
    cli_puts(outbuf);
    if (!BlockDev_ReadBlock(bd, s_rdb->block_num, buf)) {
        cli_puts(GS(MSG_CLI_FAILED));
        goto backup_done;
    }
    cli_puts(GS(MSG_CLI_OK));

    DP_SNPRINTF(outbuf, GS(MSG_CLI_SAVING_TO), path);
    cli_puts(outbuf);
    fh = Open((STRPTR)path, MODE_NEWFILE);
    if (!fh) { cli_puts(GS(MSG_CLI_FAILED_CREATE_FILE)); goto backup_done; }
    if (Write(fh, buf, (LONG)bd->block_size) != (LONG)bd->block_size)
        cli_puts(GS(MSG_CLI_FAILED_WRITE_ERROR));
    else
        { cli_puts(GS(MSG_CLI_OK)); rc = RETURN_OK; }
    Close(fh);

backup_done:
    FreeVec(buf);
    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* MOUNTLIST - write an AmigaDOS MountList describing the RDB partitions */
/* ------------------------------------------------------------------ */

static LONG cmd_mountlist(const char *devname, ULONG unit, const char *path)
{
    struct BlockDev *bd;
    BPTR   fh;
    LONG   rc = RETURN_ERROR;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);

    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_FOUND));
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_SAVING_TO), path);
    cli_puts(outbuf);
    fh = Open((STRPTR)path, MODE_NEWFILE);
    if (!fh) {
        cli_puts(GS(MSG_CLI_FAILED_CREATE_FILE));
    } else {
        const char *dn = (bd->backend == BD_DEVICE) ? bd->devname : NULL;
        if (MountList_Write(fh, s_rdb, dn, bd->unit, NULL))
            { cli_puts(GS(MSG_CLI_OK)); rc = RETURN_OK; }
        else
            cli_puts(GS(MSG_CLI_FAILED_WRITE_ERROR));
        Close(fh);
    }

    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* RESTORE - restore single block to block 0 (two Y/N confirmations) */
/* ------------------------------------------------------------------ */

static LONG cmd_restore(const char *devname, ULONG unit,
                        const char *path, BOOL force)
{
    struct BlockDev *bd;
    UBYTE *buf;
    BPTR   fh;
    LONG   fsize;
    ULONG  home = 0;
    LONG   rc = RETURN_ERROR;

    cli_puts(GS(MSG_CLI_RESTORE_WARNING));
    if (!ask_yn(GS(MSG_CLI_ASK_RESTORE), force))
        return RC_DECLINED;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (!fh) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_CANNOT_OPEN_FILE), path);
        cli_puts(outbuf);
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }
    Seek(fh, 0, OFFSET_END);
    fsize = Seek(fh, 0, OFFSET_BEGINNING);
    if (fsize != (LONG)bd->block_size) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_FILESIZE_NE_BLOCKSIZE),
                (long)fsize, bd->block_size);
        cli_puts(outbuf);
        Close(fh); BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    buf = (UBYTE *)AllocVec(bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) { cli_puts(GS(MSG_CLI_OUT_OF_MEMORY)); Close(fh); BlockDev_Close(bd); return RETURN_ERROR; }

    if (Read(fh, buf, fsize) != fsize) {
        cli_puts(GS(MSG_CLI_FILE_READ_ERROR));
        goto restore_done;
    }
    Close(fh); fh = 0;

    /* Only an RDSK block goes back, and only to the block RDB_RestoreCheck
       names (where the disk's RDSK is now). */
    {
        static char why[200];
        if (!RDB_RestoreCheck(bd, buf, FALSE, 0, 1, &home, why, sizeof(why))) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_RESTORE_REFUSED_FMT), why);
            cli_puts(outbuf);
            goto restore_done;
        }
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_LAST_CHANCE_BLOCKN_FMT),
            (unsigned long)home, devname, unit);
    if (!ask_yn(outbuf, force)) { cli_puts(GS(MSG_CLI_ABORTED)); rc = RC_DECLINED; goto restore_done; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_WRITING_BLOCKN_FMT), (unsigned long)home);
    cli_puts(outbuf);
    if (!BlockDev_WriteBlock(bd, home, buf))
        cli_puts(GS(MSG_CLI_FAILED));
    else {
        cli_puts(GS(MSG_CLI_OK));
        cli_puts(GS(MSG_CLI_RDB_RESTORED_REBOOT));
        rc = RETURN_OK;
    }

restore_done:
    if (fh) Close(fh);
    FreeVec(buf);
    BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* BACKUPEXT - save all RDB blocks (ERDB format)                      */
/* ------------------------------------------------------------------ */

static LONG cmd_backupext(const char *devname, ULONG unit, const char *path)
{
    struct BlockDev      *bd;
    struct RigidDiskBlock *rdsk;
    UBYTE *buf;
    ULONG  hdr[8];
    ULONG  block_lo, block_hi, num_blocks, blk;
    BPTR   fh;
    LONG   rc = RETURN_ERROR;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_NOTHING_BACKUP));
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    buf = (UBYTE *)AllocVec(bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) { cli_puts(GS(MSG_CLI_OUT_OF_MEMORY)); BlockDev_Close(bd); return RETURN_ERROR; }

    if (!BlockDev_ReadBlock(bd, s_rdb->block_num, buf)) {
        cli_puts(GS(MSG_CLI_CANNOT_READ_RDSK)); goto backupext_done;
    }
    rdsk = (struct RigidDiskBlock *)buf;
    block_lo  = s_rdb->rdb_block_lo;
    block_hi  = BE32R(rdsk->rdb_HighRDSKBlock);
    if (block_hi == RDB_END_MARK || block_hi < block_lo) block_hi = block_lo;
    /* Some tools leave HighRDSKBlock at 0: never back up less than the
       PART/FSHD/LSEG/BADB blocks actually seen.  RESTOREEXT caps at 1024. */
    { ULONG meta = RDB_LastMetaBlock(s_rdb);
      if (meta > block_hi) block_hi = meta;
      if (block_hi - block_lo + 1 > 1024) block_hi = block_lo + 1023; }
    num_blocks = block_hi - block_lo + 1;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_BACKING_UP_BLOCKS),
            num_blocks, block_lo, block_hi, path);
    cli_puts(outbuf);

    fh = Open((STRPTR)path, MODE_NEWFILE);
    if (!fh) { cli_puts(GS(MSG_CLI_CANNOT_CREATE_FILE)); goto backupext_done; }

    BE32W(hdr[0], ERDB_MAGIC); BE32W(hdr[1], ERDB_VERSION);
    BE32W(hdr[2], block_lo);   BE32W(hdr[3], bd->block_size);
    BE32W(hdr[4], num_blocks); hdr[5]=hdr[6]=hdr[7]=0;
    if (Write(fh, hdr, ERDB_HDR_SZ) != ERDB_HDR_SZ) {
        cli_puts(GS(MSG_CLI_WRITE_ERROR_HEADER)); Close(fh); goto backupext_done;
    }

    for (blk = block_lo; blk <= block_hi; blk++) {
        ULONG k;
        if (!BlockDev_ReadBlock(bd, blk, buf))
            for (k = 0; k < bd->block_size; k++) buf[k] = 0;
        if (Write(fh, buf, (LONG)bd->block_size) != (LONG)bd->block_size) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_WRITE_ERROR_AT_BLOCK), blk);
            cli_puts(outbuf);
            Close(fh); goto backupext_done;
        }
    }
    Close(fh);

    DP_SNPRINTF(outbuf, GS(MSG_CLI_EXT_BACKUP_SAVED),
            num_blocks, block_lo, block_hi);
    cli_puts(outbuf);
    rc = RETURN_OK;

backupext_done:
    FreeVec(buf);
    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* RESTOREEXT - restore all RDB blocks from ERDB file                 */
/* ------------------------------------------------------------------ */

static LONG cmd_restoreext(const char *devname, ULONG unit,
                           const char *path, BOOL force)
{
    struct BlockDev *bd;
    UBYTE *buf;
    ULONG  hdr[8];
    ULONG  block_lo, block_size, num_blocks, blk;
    BPTR   fh;
    LONG   fsize;
    LONG   rc = RETURN_ERROR;

    cli_puts(GS(MSG_CLI_RESTOREEXT_WARNING));
    if (!ask_yn(GS(MSG_CLI_ASK_RESTORE), force))
        return RC_DECLINED;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (!fh) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_CANNOT_OPEN_FILE), path);
        cli_puts(outbuf);
        BlockDev_Close(bd); return RETURN_ERROR;
    }
    Seek(fh, 0, OFFSET_END);
    fsize = Seek(fh, 0, OFFSET_BEGINNING);

    if (fsize < ERDB_HDR_SZ ||
        Read(fh, hdr, ERDB_HDR_SZ) != ERDB_HDR_SZ ||
        BE32R(hdr[0]) != ERDB_MAGIC || BE32R(hdr[1]) != ERDB_VERSION) {
        cli_puts(GS(MSG_CLI_NOT_VALID_EXT_BACKUP));
        goto restoreext_done;
    }
    block_lo   = BE32R(hdr[2]);
    block_size = BE32R(hdr[3]);
    num_blocks = BE32R(hdr[4]);

    if (block_size != bd->block_size) {
        cli_puts(GS(MSG_CLI_BLOCKSIZE_MISMATCH_ABORT)); goto restoreext_done;
    }
    /* Sanity-cap before the size check below: num_blocks * block_size is a
       32-bit product and a crafted huge count could wrap to match a small
       fsize, bypassing the corruption check.  Mirror VERIFYEXT's cap. */
    if (num_blocks == 0 || num_blocks > 1024) {
        cli_puts(GS(MSG_CLI_UNREASONABLE_BLOCK_COUNT));
        goto restoreext_done;
    }
    if (fsize != (LONG)(ERDB_HDR_SZ + num_blocks * block_size)) {
        cli_puts(GS(MSG_CLI_FILESIZE_MISMATCH_CORRUPT));
        goto restoreext_done;
    }

    /* Does this backup belong to THIS disk?  Compare the saved RDSK's
       geometry and product string with what is on the disk now. */
    {
        UBYTE *first = (UBYTE *)AllocVec(block_size, MEMF_PUBLIC | MEMF_CLEAR);
        if (!first) { cli_puts(GS(MSG_CLI_OUT_OF_MEMORY)); goto restoreext_done; }
        {
            BOOL same = TRUE;
            static char why[200];
            /* The header's block numbers are only believed when the saved
               RDSK itself agrees with them (FORCE does not change that). */
            if (Read(fh, first, (LONG)block_size) != (LONG)block_size) {
                cli_puts(GS(MSG_CLI_FILE_READ_ERROR));
                FreeVec(first); goto restoreext_done;
            }
            if (!RDB_RestoreCheck(bd, first, TRUE, block_lo, num_blocks,
                                  NULL, why, sizeof(why))) {
                DP_SNPRINTF(outbuf, GS(MSG_CLI_RESTORE_REFUSED_FMT), why);
                cli_puts(outbuf);
                FreeVec(first); goto restoreext_done;
            }
            {
                if (cli_read_rdb(bd, s_rdb) && s_rdb->valid)
                    same = RDB_SameDisk(first, s_rdb);
                RDB_FreeCode(s_rdb);
            }
            Seek(fh, ERDB_HDR_SZ, OFFSET_BEGINNING);
            if (!same) {
                const struct RigidDiskBlock *r = (const struct RigidDiskBlock *)first;
                char prod[17];
                memcpy(prod, r->rdb_DiskProduct, 16); prod[16] = '\0';
                DP_SNPRINTF(outbuf, GS(MSG_CLI_RESTOREEXT_OTHER_DISK_FMT),
                            (unsigned long)BE32R(r->rdb_Cylinders),
                            (unsigned long)BE32R(r->rdb_Heads),
                            (unsigned long)BE32R(r->rdb_Sectors), prod,
                            (unsigned long)s_rdb->cylinders,
                            (unsigned long)s_rdb->heads,
                            (unsigned long)s_rdb->sectors, s_rdb->disk_product);
                cli_puts(outbuf);
                if (!ask_yn(GS(MSG_CLI_ASK_RESTORE_ANYWAY), force)) {
                    FreeVec(first);
                    cli_puts(GS(MSG_CLI_ABORTED)); rc = RC_DECLINED; goto restoreext_done;
                }
            }
            FreeVec(first);
        }
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_LAST_CHANCE_BLOCKS),
            num_blocks, block_lo, block_lo + num_blocks - 1, devname, unit);
    if (!ask_yn(outbuf, force)) { cli_puts(GS(MSG_CLI_ABORTED)); rc = RC_DECLINED; goto restoreext_done; }

    buf = (UBYTE *)AllocVec(bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) { cli_puts(GS(MSG_CLI_OUT_OF_MEMORY)); goto restoreext_done; }

    for (blk = 0; blk < num_blocks; blk++) {
        if (Read(fh, buf, (LONG)block_size) != (LONG)block_size) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_READ_ERROR_AT_OFFSET), blk);
            cli_puts(outbuf);
            FreeVec(buf); goto restoreext_done;
        }
        if (!BlockDev_WriteBlock(bd, block_lo + blk, buf)) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_WRITE_FAILED_AT_BLOCK), block_lo + blk);
            cli_puts(outbuf);
            FreeVec(buf); goto restoreext_done;
        }
    }
    FreeVec(buf);

    DP_SNPRINTF(outbuf, GS(MSG_CLI_EXT_RESTORE_COMPLETE), num_blocks);
    cli_puts(outbuf);
    cli_puts(GS(MSG_CLI_REBOOT_TO_TAKE_EFFECT));
    rc = RETURN_OK;

restoreext_done:
    Close(fh);
    BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* ADDPART - add one partition, then write RDB                        */
/* ------------------------------------------------------------------ */

/* ADDPART ... MBRSHARE (set by the dispatcher) */
static BOOL s_addpart_mbrshare = FALSE;

static LONG cmd_addpart(const char *devname, ULONG unit, BOOL force,
                        const char *name_s,    const char *low_s,
                        const char *high_s,    const char *type_s,
                        const char *bootpri_s, BOOL bootable,
                        const char *volname_s, BOOL enforcesize,
                        const char *blocksize_s, const char *deldir_s,
                        BOOL safe, const char *fnsize_s)
{
    struct BlockDev *bd;
    struct PartInfo *pi;
    struct MBRInfo   mbr;
    ULONG  low, high;
    ULONG  dostype  = 0x444F5303UL;   /* DOS3 default */
    ULONG  blocksize = 512;           /* default if BLOCKSIZE omitted */
    LONG   bootpri  = 0;
    char   name[32];
    UWORD  nlen, i;
    LONG   rc;

    /* FNSIZE: PFS3 maximum filename size for the quick-format (30-107). */
    if (fnsize_s) {
        ULONG n = 0;
        if (!parse_dec_strict(fnsize_s, &n) || n < 30 || n > 107) {
            cli_puts(GS(MSG_CLI_FNSIZE_RANGE));
            return RETURN_WARN;
        }
    }

    if (!name_s || !name_s[0])
        { cli_puts(GS(MSG_CLI_ADDPART_NEED_NAME)); return RETURN_WARN; }
    strncpy(name, name_s, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) { cli_puts(GS(MSG_CLI_ADDPART_NAME_EMPTY)); return RETURN_WARN; }

    if (!low_s)  { cli_puts(GS(MSG_CLI_ADDPART_NEED_LOW));  return RETURN_WARN; }
    if (!high_s) { cli_puts(GS(MSG_CLI_ADDPART_NEED_HIGH)); return RETURN_WARN; }

    if (type_s && !cli_parse_dostype(type_s, &dostype)) {
        DP_SNPRINTF(outbuf, GS(MSG_ARG_TYPE_FMT), type_s);
        cli_puts(outbuf); cli_puts("\n");
        return RETURN_WARN;
    }
    if (bootpri_s) {
        if (!Arg_Range(bootpri_s, -128, 127, &bootpri))
            { cli_range_err("BOOTPRI", -128, 127, bootpri_s); return RETURN_WARN; }
        bootable = TRUE;
    }
    if (deldir_s) {
        LONG n;
        if (!Arg_Range(deldir_s, 0, 32, &n))
            { cli_range_err("DELDIR", 0, 32, deldir_s); return RETURN_WARN; }
    }
    if (blocksize_s) {
        if (!parse_dec_strict(blocksize_s, &blocksize)) blocksize = 0;
        if (!valid_block_size(blocksize))
            { cli_puts(GS(MSG_CLI_ADDPART_BAD_BLKSIZE)); return RETURN_WARN; }
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_RUN_INIT));
        BlockDev_Close(bd); return RETURN_ERROR;
    }
    if (s_rdb->num_parts >= MAX_PARTITIONS) {
        cli_puts(GS(MSG_CLI_PART_TABLE_FULL));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    cli_read_mbr(bd, s_rdb, &mbr);
    if (!cli_parse_low(low_s, s_rdb, &mbr, &low)) {
        cli_puts(GS(MSG_CLI_LOW_INVALID));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    if (!cli_parse_high(high_s, low, s_rdb->hi_cyl,
                        s_rdb->heads, s_rdb->sectors, &high)) {
        cli_puts(GS(MSG_CLI_HIGH_INVALID));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    if (low > high)
        { cli_puts(GS(MSG_CLI_LOW_GT_HIGH)); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR; }
    if (low < s_rdb->lo_cyl) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_LOW_BELOW_RESERVED),
                low, (ULONG)s_rdb->lo_cyl);
        cli_puts(outbuf); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    if (high > s_rdb->hi_cyl) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_HIGH_EXCEEDS_DISK),
                high, (ULONG)s_rdb->hi_cyl);
        cli_puts(outbuf); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    {
        /* Overlap handling.  If our start cylinder is already inside an
         * existing partition we can't help it (hard error).  Otherwise, if a
         * later partition begins within our requested span, clamp HIGH to one
         * cylinder before it ("fill up to the overlap") -- unless ENFORCESIZE
         * was given, in which case the requested size must fit or we error. */
        struct PartInfo *clamp_ex = NULL;
        ULONG clamp_to = 0, clamp_hi = 0;
        for (i = 0; i < s_rdb->num_parts; i++) {
            struct PartInfo *ex = &s_rdb->parts[i];
            ULONG exlo, exhi;
            /* the cylinders of the RDB it covers, by device block: its own
               numbers may count in another geometry / DE_SIZEBLOCK */
            RDB_PartRdbCyls(s_rdb, ex, &exlo, &exhi);
            if (low >= exlo && low <= exhi) {
                DP_SNPRINTF(outbuf, GS(MSG_CLI_CYLS_OVERLAP),
                        low, high, ex->drive_name, exlo, exhi);
                cli_puts(outbuf); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
            }
            if (exlo > low && exlo <= high &&
                (!clamp_ex || exlo < clamp_to)) {
                clamp_ex = ex;
                clamp_to = exlo;
                clamp_hi = exhi;
            }
        }
        if (clamp_ex) {
            if (enforcesize) {
                DP_SNPRINTF(outbuf, GS(MSG_CLI_CYLS_OVERLAP),
                        low, high, clamp_ex->drive_name,
                        clamp_to, clamp_hi);
                cli_puts(outbuf); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
            }
            high = clamp_to - 1;
            DP_SNPRINTF(outbuf, GS(MSG_CLI_HIGH_CLAMPED),
                    high, clamp_ex->drive_name, (ULONG)clamp_to);
            cli_puts(outbuf);
        }
    }
    {
        /* The same two rules for PC (MBR) partitions, by device block: a
         * start on one is an error, one that begins further up clamps HIGH
         * (or is an error with ENFORCESIZE). */
        ULONG mlo = 0, mhi = 0;
        WORD  ms = MBR_CylRangeHit(&mbr, s_rdb, low, high, &mlo, &mhi);
        if (ms >= 0) {
            if (mlo <= low || enforcesize) {
                DP_SNPRINTF(outbuf, GS(MSG_CLI_CYLS_OVERLAP),
                        low, high, mbr.parts[ms].name, mlo, mhi);
                cli_puts(outbuf); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
            }
            high = mlo - 1;
            DP_SNPRINTF(outbuf, GS(MSG_CLI_HIGH_CLAMPED),
                    high, mbr.parts[ms].name, mlo);
            cli_puts(outbuf);
        }
    }

    for (i = 0; i < s_rdb->num_parts; i++)
        if (str_eq_ci(s_rdb->parts[i].drive_name, name)) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_ADDPART_NAME_USED_FMT), name);
            cli_puts(outbuf);
            RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }

    pi = &s_rdb->parts[s_rdb->num_parts];
    memset(pi, 0, sizeof(*pi));
    pi->is_new        = 1;
    strncpy(pi->drive_name, name, 31); pi->drive_name[31] = '\0';
    pi->low_cyl       = low;
    pi->high_cyl      = high;
    pi->dos_type      = dostype;
    pi->boot_pri      = bootpri;
    pi->flags         = bootable ? 0x1UL : 0UL;
    pi->reserved_blks = 2;
    pi->max_transfer  = 0x1FE00UL;      /* same defaults as the GUI Add dialog: */
    pi->mask          = 0x7FFFFFFEUL;   /* safe on IDE and SCSI alike            */
    pi->num_buffer    = 30;
    /* BLOCKSIZE is the FILESYSTEM block size.  Keep DE_SIZEBLOCK at 512
       (AmiPart only supports 512-byte device sectors) and express a larger
       FS block through DE_SECSPERBLK, exactly like the GUI's Add dialog.
       Writing DE_SIZEBLOCK=1024+ instead would make the handler address the
       partition in 1024-byte units, i.e. physically overlap its neighbours
       while every cylinder-based overlap check still passes. */
    pi->block_size    = 512;
    pi->sectors_per_block = blocksize / 512;
    if (pi->sectors_per_block == 0) pi->sectors_per_block = 1;
    /* MBRSHARE: also listed in the PC partition table; written with the
       table (refused there, before anything is written, if it cannot be) */
    if (s_addpart_mbrshare) pi->mbr_mirror = PART_MBR_NEW;
    s_rdb->num_parts++;

    {
        char dtbuf[16], szbuf[20];
        ULONG blks_cyl = (s_rdb->heads > 0 && s_rdb->sectors > 0)
                         ? s_rdb->heads * s_rdb->sectors : 1;
        FormatDosType(dostype, dtbuf);
        FormatSize((UQUAD)(high - low + 1) * blks_cyl * 512UL, szbuf);
        DP_SNPRINTF(outbuf, GS(MSG_CLI_ADDING_PART),
                name, low, high, dtbuf, szbuf);
        cli_puts(outbuf);
    }
    cli_boot_limit(s_rdb, pi, high, TRUE);

    DP_SNPRINTF(outbuf, GS(MSG_CLI_WRITE_RDB_PROMPT),
            (unsigned)s_rdb->num_parts, (unsigned)s_rdb->num_fs);
    if (!ask_yn(outbuf, force)) {
        cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RC_DECLINED;
    }

    cli_puts(GS(MSG_CLI_WRITING_RDB));
    rc = cli_write_rdb(bd, s_rdb) ? RETURN_OK : RETURN_ERROR;
    cli_puts(rc == RETURN_OK ? GS(MSG_CLI_OK) : GS(MSG_CLI_FAILED));

    /* Quick-format the new partition if VOLNAME was given (empty = no format).
       pi still points at the partition we just added.  Internal formatter by
       default, the OS formatter with SAFE (see nativefmt.h). */
    if (rc == RETURN_OK && volname_s && volname_s[0]) {
        char err[200], mounted[40], note[240];
        strncpy(pi->volume_name, volname_s, sizeof(pi->volume_name) - 1);
        pi->volume_name[sizeof(pi->volume_name) - 1] = '\0';
        if (deldir_s) {                 /* both validated before the device was opened */
            LONG n = 0;
            Arg_Range(deldir_s, 0, 32, &n);
            pi->deldir_blocks = (UBYTE)n;
        }
        if (fnsize_s) {
            LONG n = 0;
            Arg_Range(fnsize_s, 30, 107, &n);
            pi->fnsize = (UBYTE)n;
        }
        pi->format_safe = safe ? 1 : 0;
        if (!pi->heads)   pi->heads   = s_rdb->heads;
        if (!pi->sectors) pi->sectors = s_rdb->sectors;
        if (Format_Partition(bd, s_rdb, pi, safe, mounted,
                             err, sizeof(err), note, sizeof(note))) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_FORMATTED_AS),
                    mounted[0] ? mounted : pi->drive_name, pi->volume_name);
        } else {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_FORMAT_FAILED), err);
            rc = RETURN_ERROR;      /* the partition exists but is NOT formatted */
        }
        cli_puts(outbuf);
        if (note[0]) {
            DP_SNPRINTF(outbuf, "%s\n", note);
            cli_puts(outbuf);
        }
    }

    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* GROW - extend a partition and grow its filesystem, in one step      */
/*   GROW <drive> <size[KMG]|END>                                      */
/* Mirrors the script GROW command (see do_grow in script.c).          */
/* ------------------------------------------------------------------ */

enum { CLI_GROW_FFS = 1, CLI_GROW_SFS, CLI_GROW_PFS };

static void cli_grow_progress(void *ud, const char *msg)
{
    /* room for a whole engine message: a post-commit warning is sent here
       too and must not be cut (static: off the stack) */
    static char buf[ENGINE_ERRBUF_SIZE + 16];
    (void)ud;
    DP_SNPRINTF(buf, GS(MSG_SCR_GROW_STEP_FMT), msg);
    cli_puts(buf);
}

static LONG cmd_grow(const char *devname, ULONG unit, BOOL force,
                     const char *drive_s, const char *size_s, BOOL no_unmount)
{
    struct BlockDev *bd;
    struct PartInfo *pi = NULL;
    char   name[32], szbuf[20], step[80], rmerr[80], mnt[40];
    UWORD  nlen, i;
    ULONG  heads, sectors, blks_cyl, gap_max, old_hi, new_hi;
    int    fskind;
    BOOL   to_end, ok;

    if (!drive_s || !drive_s[0] || !size_s || !size_s[0])
        { cli_puts(GS(MSG_SCR_GROW_USAGE)); return RETURN_WARN; }

    strncpy(name, drive_s, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) { cli_puts(GS(MSG_SCR_GROW_USAGE)); return RETURN_WARN; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_RUN_INIT));
        BlockDev_Close(bd); return RETURN_ERROR;
    }

    for (i = 0; i < s_rdb->num_parts; i++)
        if (str_eq_ci(s_rdb->parts[i].drive_name, name)) { pi = &s_rdb->parts[i]; break; }
    if (!pi) {
        DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_NOT_FOUND_FMT), name);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    if      (FFS_IsSupportedType(pi->dos_type)) fskind = CLI_GROW_FFS;
    else if (SFS_IsSupportedType(pi->dos_type)) fskind = CLI_GROW_SFS;
    else if (PFS_IsSupportedType(pi->dos_type)) fskind = CLI_GROW_PFS;
    else {
        DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_UNSUPPORTED_FMT), pi->drive_name);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    heads    = pi->heads   > 0 ? pi->heads   : s_rdb->heads;
    sectors  = pi->sectors > 0 ? pi->sectors : s_rdb->sectors;
    /* 512-byte DEVICE blocks per cylinder: a partition with DE_SIZEBLOCK
       1024+ (the OS 3.2 tools on large disks) counts its heads x sectors in
       blocks of that size. */
    blks_cyl = heads * sectors
               * ((pi->block_size >= 1024) ? (pi->block_size / 512) : 1);
    if (blks_cyl == 0) {
        DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_BAD_SIZE_FMT), size_s);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    /* Max cylinder we may grow into: disk end, capped by the next partition
       (found by device block - the neighbours may count other cylinders). */
    {
        /* ...and by the next PC (MBR) partition */
        struct MBRInfo mbr;
        cli_read_mbr(bd, s_rdb, &mbr);
        gap_max = MBR_PartMaxHighCyl(&mbr, s_rdb, pi, pi->low_cyl);
    }
    if (gap_max <= pi->high_cyl) {
        DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_NO_SPACE_FMT), pi->drive_name);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    old_hi = pi->high_cyl;
    to_end = (str_eq_ci(size_s, "END") || str_eq_ci(size_s, "MAX"));
    if (to_end) {
        new_hi = gap_max;
    } else {
        UQUAD bytes = parse_size_bytes(size_s);
        UQUAD add_cyls;                 /* 64 bit: never cut to 32 and wrapped */
        if (bytes == 0) {
            DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_BAD_SIZE_FMT), size_s);
            cli_puts(outbuf);
            RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
        add_cyls = bytes / ((UQUAD)blks_cyl * 512UL);
        if (add_cyls == 0) {
            DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_BAD_SIZE_FMT), size_s);
            cli_puts(outbuf);
            RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
        if (add_cyls <= (UQUAD)(gap_max - old_hi)) {
            new_hi = old_hi + (ULONG)add_cyls;
        } else {
            new_hi = gap_max;
            FormatSize((UQUAD)(new_hi - old_hi) * blks_cyl * 512UL, szbuf);
            DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_CLAMP_FMT), szbuf);
            cli_puts(outbuf);
        }
    }

    FormatSize((UQUAD)(new_hi - old_hi) * blks_cyl * 512UL, szbuf);
    DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_PLAN_FMT),
            pi->drive_name, (ULONG)old_hi, (ULONG)new_hi, szbuf);
    cli_puts(outbuf);

    if (!cli_resize_precheck(bd, s_rdb, pi, new_hi)) {
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    cli_boot_limit(s_rdb, pi, new_hi, FALSE);
    cli_puts(GS(MSG_RESIZE_NO_WARRANTY)); cli_puts("\n");
    DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_ASK), pi->drive_name);
    if (!ask_yn(outbuf, force)) {
        cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RC_DECLINED;
    }

    rmerr[0] = '\0';
    pi->high_cyl = new_hi;

    /* NOUNMOUNT: skip the full unmount (ACTION_DIE + RemDosEntry), which
       fails on the boot partition and any volume with open files/locks.
       The FFS/SFS/PFS grow routines still Inhibit() the handler around
       their direct writes, so the writes themselves are safe.  Afterwards
       the live handler keeps the OLD DosEnvec/root, so we never remount and
       re-inhibit the volume (see below) to keep it untouchable until the
       mandatory reboot. */
    if (!no_unmount) {
        DP_SNPRINTF(step, GS(MSG_GROW_PROG_UNMOUNTING_FMT), pi->drive_name);
        cli_grow_progress(NULL, step);
    }
    /* Found by the blocks the partition has on disk, not by its name, and
       (grow) the cylinders taken over are checked as well - see
       PART_ResizeGate in partmove.h.  With NOUNMOUNT the volume stays
       mounted only when the engine's Inhibit by name can reach it. */
    {
        int gate = PART_ResizeGate(bd, s_rdb, pi, old_hi, no_unmount, outbuf);
        if (gate == PART_RSZ_BUSY || gate == PART_RSZ_REFUSED) {
            pi->high_cyl = old_hi;
            cli_puts(outbuf); cli_puts("\n");
            cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
            RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
    }

    outbuf[0] = '\0';     /* what the engine leaves here is its message */
    switch (fskind) {
        case CLI_GROW_SFS:
            ok = SFS_GrowPartition(bd, s_rdb, pi, old_hi, 0,
                                   outbuf, cli_grow_progress, NULL);
            break;
        case CLI_GROW_PFS:
            ok = PFS_GrowPartition(bd, s_rdb, pi, old_hi,
                                   outbuf, cli_grow_progress, NULL);
            break;
        default:
            ok = FFS_GrowPartition(bd, s_rdb, pi, old_hi, 0,
                                   outbuf, cli_grow_progress, NULL);
            break;
    }

    if (!ok) {
        strncpy(s_diag, outbuf, sizeof(s_diag) - 1); s_diag[sizeof(s_diag) - 1] = '\0';
        pi->high_cyl = old_hi;
        /* Only remount if we unmounted; under NOUNMOUNT the handler was
           only Inhibited and has already been released by the grow routine. */
        if (!no_unmount)
            RemountPartition(bd, s_rdb, pi, mnt, rmerr, sizeof(rmerr));
        DP_SNPRINTF(s_diagout, GS(MSG_SCR_GROW_FAIL_FMT), s_diag);
        cli_puts(s_diagout);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    /* Success can come with a message: the engine's summary and any
       WARNING about a step after its commit point.  The resize stands and
       the table is written below - but the user must see it. */
    if (outbuf[0]) { cli_puts(outbuf); cli_puts("\n"); }

    cli_grow_progress(NULL, GS(MSG_GROW_PROG_WRITING_RDB));
    cli_puts(GS(MSG_CLI_WRITING_RDB));
    /* The filesystem is already resized on disk.  Retry the table write
       once, then spell out the exact recovery - the disk must not be used
       with a table that disagrees with the filesystem. */
    if (!cli_write_rdb(bd, s_rdb) && !cli_write_rdb(bd, s_rdb)) {
        cli_puts(GS(MSG_CLI_FAILED));
        DP_SNPRINTF(outbuf, GS(MSG_CLI_RESIZE_RDBFAIL_FMT),
                    pi->drive_name,
                    (unsigned long)pi->low_cyl, (unsigned long)pi->high_cyl,
                    (unsigned long)pi->low_cyl, (unsigned long)old_hi,
                    pi->drive_name, (unsigned long)pi->high_cyl);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    cli_puts(GS(MSG_CLI_OK));

    /* Under NOUNMOUNT the volume is still mounted with the old DosEnvec;
       a live remount is impossible, so fall through to the reboot notice. */
    if (fskind == CLI_GROW_FFS && !no_unmount) {
        DP_SNPRINTF(step, GS(MSG_GROW_PROG_REMOUNTING_FMT), pi->drive_name);
        cli_grow_progress(NULL, step);
        if (RemountPartition(bd, s_rdb, pi, mnt, rmerr, sizeof(rmerr))) {
            MaterializeVolume(mnt);
            DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_REMOUNTED_FMT), pi->drive_name);
            cli_puts(outbuf);
            RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_OK;
        }
    }

    /* NOUNMOUNT: the per-FS grow released its Inhibit, so the live handler
       could be used again - but with the OLD root/DosEnvec, which now
       diverges from the relocated on-disk root.  Re-inhibit and leave the
       volume locked so it can't be written until the mandatory reboot (the
       same pending-reboot state SFS/PFS already use; idempotent for them). */
    /* Only a real device has a live handler of that name; for an image
       file "DH0:" would be the running system's own volume. */
    if (no_unmount && bd->backend == BD_DEVICE) {
        char inh[40];
        DP_SNPRINTF(inh, "%s:", pi->drive_name);
        Inhibit((STRPTR)inh, DOSTRUE);
    }

    DP_SNPRINTF(outbuf, GS(MSG_SCR_GROW_REBOOT_FMT), pi->drive_name);
    cli_puts(outbuf);
    RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* SHRINKINFO - read-only minimum-shrinkable-size report              */
/* ------------------------------------------------------------------ */

static void cli_si_emit(void *ud, const char *line)
{
    (void)ud;
    cli_puts(line);
}

static LONG cmd_shrinkinfo(const char *devname, ULONG unit,
                           const char *drive_s)
{
    struct BlockDev *bd;
    struct PartInfo *pi = NULL;
    char   name[32];
    UWORD  nlen, i;
    LONG   rc;

    if (!drive_s || !drive_s[0])
        { cli_puts(GS(MSG_SI_USAGE)); return RETURN_WARN; }
    strncpy(name, drive_s, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) { cli_puts(GS(MSG_SI_USAGE)); return RETURN_WARN; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_RUN_INIT));
        BlockDev_Close(bd); return RETURN_ERROR;
    }

    for (i = 0; i < s_rdb->num_parts; i++)
        if (str_eq_ci(s_rdb->parts[i].drive_name, name)) { pi = &s_rdb->parts[i]; break; }
    if (!pi) {
        DP_SNPRINTF(outbuf, GS(MSG_SI_NOT_FOUND_FMT), name);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    rc = ShrinkInfo_Run(bd, s_rdb, pi, cli_si_emit, NULL);

    RDB_FreeCode(s_rdb); BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* SHRINK - shrink a partition + its filesystem                       */
/*   SHRINK=<drive> SIZE=<amount[KMG]|MIN> [NOUNMOUNT] [FORCE]        */
/* ------------------------------------------------------------------ */

static LONG cmd_shrink(const char *devname, ULONG unit, BOOL force,
                       const char *drive_s, const char *size_s,
                       BOOL no_unmount)
{
    struct BlockDev *bd;
    struct PartInfo *pi = NULL;
    struct ShrinkReport rep;
    char   name[32], szbuf[20], step[80], rmerr[80], mnt[40];
    char   scanerr[ENGINE_ERRBUF_SIZE];
    UWORD  nlen, i;
    ULONG  heads, sectors, blks_cyl, ncyl, bpc_fs, min_cyls, min_high;
    ULONG  old_hi, new_hi;
    BOOL   to_min, ok;

    if (!drive_s || !drive_s[0] || !size_s || !size_s[0])
        { cli_puts(GS(MSG_SHR_USAGE)); return RETURN_WARN; }

    strncpy(name, drive_s, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) { cli_puts(GS(MSG_SHR_USAGE)); return RETURN_WARN; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_RUN_INIT));
        BlockDev_Close(bd); return RETURN_ERROR;
    }

    for (i = 0; i < s_rdb->num_parts; i++)
        if (str_eq_ci(s_rdb->parts[i].drive_name, name)) { pi = &s_rdb->parts[i]; break; }
    if (!pi) {
        DP_SNPRINTF(outbuf, GS(MSG_SHR_NOT_FOUND_FMT), name);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    /* Full rollout: FFS, PFS3 and SFS - same set as GROW. */
    int fskind;
    if      (FFS_IsSupportedType(pi->dos_type)) fskind = CLI_GROW_FFS;
    else if (PFS_IsSupportedType(pi->dos_type)) fskind = CLI_GROW_PFS;
    else if (SFS_IsSupportedType(pi->dos_type)) fskind = CLI_GROW_SFS;
    else {
        DP_SNPRINTF(outbuf, GS(MSG_SHR_UNSUPPORTED_FMT),
                pi->drive_name, (unsigned long)pi->dos_type);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    heads    = pi->heads   > 0 ? pi->heads   : s_rdb->heads;
    sectors  = pi->sectors > 0 ? pi->sectors : s_rdb->sectors;
    /* 512-byte DEVICE blocks per cylinder: a partition with DE_SIZEBLOCK
       1024+ (the OS 3.2 tools on large disks) counts its heads x sectors in
       blocks of that size. */
    blks_cyl = heads * sectors
               * ((pi->block_size >= 1024) ? (pi->block_size / 512) : 1);
    ncyl     = pi->high_cyl - pi->low_cyl + 1;
    if (blks_cyl == 0 || ncyl == 0) {
        DP_SNPRINTF(outbuf, GS(MSG_SHR_BAD_SIZE_FMT), size_s);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    /* Read-only scan first: establishes the floor and gives the user
       the same numbers SHRINKINFO would.  The engine re-verifies the
       tail under Inhibit anyway (defense in depth). */
    cli_puts(GS(MSG_SHR_SCANNING));
    memset(&rep, 0, sizeof(rep)); scanerr[0] = '\0';
    if (!((fskind == CLI_GROW_PFS)
          ? PFS_ShrinkInfo(bd, s_rdb, pi, &rep, scanerr)
          : (fskind == CLI_GROW_SFS)
          ? SFS_ShrinkInfo(bd, s_rdb, pi, &rep, scanerr)
          : FFS_ShrinkInfo(bd, s_rdb, pi, &rep, scanerr))) {
        DP_SNPRINTF(outbuf, GS(MSG_SHR_FAIL_FMT), scanerr);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    bpc_fs   = (rep.total_blocks >= ncyl) ? rep.total_blocks / ncyl : 0;
    if (bpc_fs == 0) {
        DP_SNPRINTF(outbuf, GS(MSG_SHR_BAD_SIZE_FMT), size_s);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    min_cyls = (rep.min_blocks + bpc_fs - 1) / bpc_fs;
    if (min_cyls == 0) min_cyls = 1;
    min_high = pi->low_cyl + min_cyls - 1;

    old_hi = pi->high_cyl;
    if (min_high >= old_hi) {
        DP_SNPRINTF(outbuf, GS(MSG_SHR_NOTHING_FMT), pi->drive_name);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_OK;
    }

    /* Size semantics: bare value = TARGET size ("make it 30M"),
       leading '-' = relative ("shrink by 30M"), MIN = down to the floor. */
    to_min = str_eq_ci(size_s, "MIN");
    if (to_min) {
        new_hi = min_high;
    } else {
        BOOL  relative = (size_s[0] == '-');
        UQUAD bytes    = parse_size_bytes(relative ? size_s + 1 : size_s);
        UQUAD cylbytes = (UQUAD)blks_cyl * 512UL;
        /* A target below one cylinder is a forgotten suffix ("SIZE=40"),
           not a wish to shrink to the minimum - that is spelled MIN. */
        if (bytes == 0 || (!relative && bytes < cylbytes)) {
            DP_SNPRINTF(outbuf, GS(MSG_SHR_BAD_SIZE_FMT), size_s);
            cli_puts(outbuf);
            RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
        if (relative) {
            UQUAD rem_cyls = bytes / cylbytes;      /* 64 bit: no truncation */
            if (rem_cyls == 0) {
                DP_SNPRINTF(outbuf, GS(MSG_SHR_BAD_SIZE_FMT), size_s);
                cli_puts(outbuf);
                RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
            }
            new_hi = (rem_cyls < (UQUAD)(old_hi - pi->low_cyl))
                     ? old_hi - (ULONG)rem_cyls : min_high;
        } else {
            /* target size, rounded UP to whole cylinders so the partition
               ends up at least as large as requested */
            UQUAD new_ncyl = bytes / cylbytes + ((bytes % cylbytes) ? 1 : 0);
            if (new_ncyl == 0) new_ncyl = 1;
            /* a target at or above the present size (also one too large
               for 32 bits) is not a shrink */
            if (new_ncyl > (UQUAD)(old_hi - pi->low_cyl))
                new_hi = old_hi;
            else
                new_hi = pi->low_cyl + (ULONG)new_ncyl - 1;
            if (new_hi >= old_hi) {
                DP_SNPRINTF(outbuf, GS(MSG_SHR_NOT_SMALLER_FMT),
                        pi->drive_name);
                cli_puts(outbuf);
                RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_WARN;
            }
        }
        if (new_hi < min_high) {
            new_hi = min_high;
            FormatSize((UQUAD)(old_hi - new_hi) * blks_cyl * 512UL, szbuf);
            DP_SNPRINTF(outbuf, GS(MSG_SHR_CLAMP_FMT), szbuf);
            cli_puts(outbuf);
        }
    }

    FormatSize((UQUAD)(old_hi - new_hi) * blks_cyl * 512UL, szbuf);
    DP_SNPRINTF(outbuf, GS(MSG_SHR_PLAN_FMT),
            pi->drive_name, (ULONG)old_hi, (ULONG)new_hi, szbuf);
    cli_puts(outbuf);

    if (!cli_resize_precheck(bd, s_rdb, pi, new_hi)) {
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    cli_puts(GS(MSG_RESIZE_NO_WARRANTY)); cli_puts("\n");
    DP_SNPRINTF(outbuf, GS(MSG_SHR_ASK), pi->drive_name);
    if (!ask_yn(outbuf, force)) {
        cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RC_DECLINED;
    }

    rmerr[0] = '\0';
    pi->high_cyl = new_hi;

    /* Same unmount / NOUNMOUNT model as GROW (see cmd_grow). */
    if (!no_unmount) {
        DP_SNPRINTF(step, GS(MSG_GROW_PROG_UNMOUNTING_FMT), pi->drive_name);
        cli_grow_progress(NULL, step);
    }
    /* Found by the blocks the partition has on disk, not by its name, and
       (grow) the cylinders taken over are checked as well - see
       PART_ResizeGate in partmove.h.  With NOUNMOUNT the volume stays
       mounted only when the engine's Inhibit by name can reach it. */
    {
        int gate = PART_ResizeGate(bd, s_rdb, pi, old_hi, no_unmount, outbuf);
        if (gate == PART_RSZ_BUSY || gate == PART_RSZ_REFUSED) {
            pi->high_cyl = old_hi;
            cli_puts(outbuf); cli_puts("\n");
            cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
            RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
    }

    outbuf[0] = '\0';
    ok = (fskind == CLI_GROW_PFS)
         ? PFS_ShrinkPartition(bd, s_rdb, pi, old_hi,
                               outbuf, cli_grow_progress, NULL)
         : (fskind == CLI_GROW_SFS)
         ? SFS_ShrinkPartition(bd, s_rdb, pi, old_hi,
                               outbuf, cli_grow_progress, NULL)
         : FFS_ShrinkPartition(bd, s_rdb, pi, old_hi,
                               outbuf, cli_grow_progress, NULL);

    if (!ok) {
        strncpy(s_diag, outbuf, sizeof(s_diag) - 1); s_diag[sizeof(s_diag) - 1] = '\0';
        pi->high_cyl = old_hi;
        if (!no_unmount)
            RemountPartition(bd, s_rdb, pi, mnt, rmerr, sizeof(rmerr));
        DP_SNPRINTF(s_diagout, GS(MSG_SHR_FAIL_FMT), s_diag);
        cli_puts(s_diagout);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    /* a WARNING from after the engine's commit point (see cmd_grow) */
    if (outbuf[0]) { cli_puts(outbuf); cli_puts("\n"); }

    cli_grow_progress(NULL, GS(MSG_GROW_PROG_WRITING_RDB));
    cli_puts(GS(MSG_CLI_WRITING_RDB));
    /* The filesystem is already resized on disk.  Retry the table write
       once, then spell out the exact recovery - the disk must not be used
       with a table that disagrees with the filesystem. */
    if (!cli_write_rdb(bd, s_rdb) && !cli_write_rdb(bd, s_rdb)) {
        cli_puts(GS(MSG_CLI_FAILED));
        DP_SNPRINTF(outbuf, GS(MSG_CLI_RESIZE_RDBFAIL_FMT),
                    pi->drive_name,
                    (unsigned long)pi->low_cyl, (unsigned long)pi->high_cyl,
                    (unsigned long)pi->low_cyl, (unsigned long)old_hi,
                    pi->drive_name, (unsigned long)pi->high_cyl);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    cli_puts(GS(MSG_CLI_OK));

    /* Live remount is FFS-only, same as GROW - PFS keeps its stale
       in-memory rootblock until a reboot. */
    if (fskind == CLI_GROW_FFS && !no_unmount) {
        DP_SNPRINTF(step, GS(MSG_GROW_PROG_REMOUNTING_FMT), pi->drive_name);
        cli_grow_progress(NULL, step);
        if (RemountPartition(bd, s_rdb, pi, mnt, rmerr, sizeof(rmerr))) {
            MaterializeVolume(mnt);
            DP_SNPRINTF(outbuf, GS(MSG_SHR_REMOUNTED_FMT), pi->drive_name);
            cli_puts(outbuf);
            RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_OK;
        }
    }

    /* NOUNMOUNT (or remount failed): lock the volume until reboot,
       exactly like GROW - the live handler still has the OLD geometry. */
    /* Only a real device has a live handler of that name; for an image
       file "DH0:" would be the running system's own volume. */
    if (no_unmount && bd->backend == BD_DEVICE) {
        char inh[40];
        DP_SNPRINTF(inh, "%s:", pi->drive_name);
        Inhibit((STRPTR)inh, DOSTRUE);
    }
    DP_SNPRINTF(outbuf, GS(MSG_SHR_REBOOT_FMT), pi->drive_name);
    cli_puts(outbuf);
    RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* PARTOUT - dump a partition to a self-describing file                */
/*   PARTOUT=<drive> FILE=<path>                                       */
/* PARTIN  - restore a dump into an existing partition (overwrite)     */
/*   PARTIN=<path> NAME=<drive>                                        */
/* ------------------------------------------------------------------ */

static void cli_move_progress(void *ud, ULONG done, ULONG total,
                              const char *phase)
{
    struct CliProg *p = (struct CliProg *)ud;
    if (total == 0) return;
    {
        ULONG pct = dp_pct(done, total);
        if (done != total && pct < p->last_pct + 10) return;
        p->last_pct = pct;
        DP_SNPRINTF(outbuf, "  %s: %lu%%\n", phase, (unsigned long)pct);
        cli_puts(outbuf);
        Flush(Output());
    }
}

static struct PartInfo *cli_find_part(const char *name_s, char *namebuf)
{
    UWORD i, nlen;
    strncpy(namebuf, name_s, 30); namebuf[30] = '\0';
    nlen = (UWORD)strlen(namebuf);
    if (nlen > 0 && namebuf[nlen - 1] == ':') namebuf[--nlen] = '\0';
    if (nlen == 0) return NULL;
    for (i = 0; i < s_rdb->num_parts; i++)
        if (str_eq_ci(s_rdb->parts[i].drive_name, namebuf))
            return &s_rdb->parts[i];
    return NULL;
}

static LONG cmd_partout(const char *devname, ULONG unit,
                        const char *drive_s, const char *file_s)
{
    struct BlockDev *bd;
    struct PartInfo *pi;
    struct CliProg prog;
    char   name[32], err[80], szbuf[20];

    if (!file_s || !file_s[0]) { cli_puts(GS(MSG_SCR_PARTOUT_USAGE)); return RETURN_WARN; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_RUN_INIT));
        BlockDev_Close(bd); return RETURN_ERROR;
    }
    pi = cli_find_part(drive_s, name);
    if (!pi) {
        DP_SNPRINTF(outbuf, GS(MSG_PC_NOT_FOUND_FMT), name);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    if (!pi->heads)   pi->heads   = s_rdb->heads;
    if (!pi->sectors) pi->sectors = s_rdb->sectors;

    prog.last_pct = 0; prog.last_blocks = 0; err[0] = '\0';
    if (!PartClone_DumpToFile(bd, pi, file_s,
                              cli_move_progress, &prog, err, sizeof(err))) {
        cli_puts(err);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    FormatDosType(pi->dos_type, szbuf);
    DP_SNPRINTF(outbuf, GS(MSG_PC_DUMP_OK_FMT), pi->drive_name, szbuf, file_s);
    cli_puts(outbuf);
    if (err[0]) { cli_puts(err); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_WARN; }
    RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_OK;
}

static LONG cmd_partin(const char *devname, ULONG unit, BOOL force,
                       const char *file_s, const char *name_s)
{
    struct BlockDev *bd;
    struct PartInfo *pi;
    struct CliProg prog;
    char   name[32], err[128];

    if (!name_s || !name_s[0]) { cli_puts(GS(MSG_SCR_PARTIN_USAGE)); return RETURN_WARN; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_RUN_INIT));
        BlockDev_Close(bd); return RETURN_ERROR;
    }
    pi = cli_find_part(name_s, name);
    if (!pi) {
        DP_SNPRINTF(outbuf, GS(MSG_PC_NOT_FOUND_FMT), name);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    DP_SNPRINTF(outbuf, GS(MSG_PC_RESTORE_ASK), pi->drive_name);
    if (!ask_yn(outbuf, force)) {
        cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RC_DECLINED;
    }

    prog.last_pct = 0; prog.last_blocks = 0; err[0] = '\0';
    if (!PartClone_RestoreToPart(bd, s_rdb, pi, file_s,
                                 cli_move_progress, &prog, err, sizeof(err))) {
        cli_puts(err);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    cli_puts(GS(MSG_CLI_WRITING_RDB));
    if (!cli_write_rdb(bd, s_rdb)) {
        cli_puts(GS(MSG_CLI_FAILED));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    cli_puts(GS(MSG_CLI_OK));
    DP_SNPRINTF(outbuf, GS(MSG_PC_RESTORE_OK_FMT), name, pi->drive_name);
    cli_puts(outbuf);
    RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* PARTCLONE - clone one partition onto another (same disk)           */
/*   PARTCLONE=<src> TO=<dst>                                          */
/* ------------------------------------------------------------------ */

/* Second RDB for a cross-disk clone (~14 KB; allocated only when needed). */

static LONG cmd_partclone(const char *devname, ULONG unit, BOOL force,
                          const char *src_s, const char *dst_s,
                          const char *todev_s)
{
    struct BlockDev *bd, *dbd;
    struct PartInfo *src, *dst;
    struct RDBInfo  *drdb;
    struct CliProg prog;
    char   sname[32], dname[32], err[256], ddevname[64];
    ULONG  dunit = 0;
    BOOL   cross = (todev_s && todev_s[0]);
    LONG   rc = RETURN_ERROR;

    if (!dst_s || !dst_s[0]) { cli_puts(GS(MSG_PC_CLONE_USAGE)); return RETURN_WARN; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_RUN_INIT));
        BlockDev_Close(bd); return RETURN_ERROR;
    }
    src = cli_find_part(src_s, sname);
    if (!src) { DP_SNPRINTF(outbuf, GS(MSG_PC_NOT_FOUND_FMT), sname); cli_puts(outbuf);
                RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR; }
    if (!src->heads)   src->heads   = s_rdb->heads;
    if (!src->sectors) src->sectors = s_rdb->sectors;

    /* Destination: same disk, or a second device via TODEV=. */
    if (cross) {
        if (!parse_dev(todev_s, ddevname, &dunit)) {
            strncpy(ddevname, todev_s, 63); ddevname[63] = '\0'; dunit = unit;
        }
        /* TODEV naming the source disk itself = a same-disk clone; opening
           the unit twice would defeat the src==dst check below. */
        if (str_eq_ci(ddevname, devname) && dunit == unit) cross = FALSE;
    }
    if (cross) {
        dbd = cli_open_target(ddevname, dunit);
        if (!dbd) { RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR; }
        drdb = (struct RDBInfo *)AllocVec(sizeof(*drdb), MEMF_PUBLIC | MEMF_CLEAR);
        if (!drdb) {
            cli_puts(GS(MSG_CLI_OUT_OF_MEMORY));
            BlockDev_Close(dbd); RDB_FreeCode(s_rdb); BlockDev_Close(bd);
            return RETURN_ERROR;
        }
        if (!cli_read_rdb(dbd, drdb) || !drdb->valid) {
            cli_puts(GS(MSG_CLI_NO_RDB_RUN_INIT));
            FreeVec(drdb);
            BlockDev_Close(dbd); RDB_FreeCode(s_rdb); BlockDev_Close(bd);
            return RETURN_ERROR;
        }
        dst  = NULL;
        { UWORD i, l; char tmp[32];
          strncpy(tmp, dst_s, 30); tmp[30] = 0;
          l = (UWORD)strlen(tmp); if (l && tmp[l-1] == ':') tmp[l-1] = 0;
          for (i = 0; i < drdb->num_parts; i++)
              if (str_eq_ci(drdb->parts[i].drive_name, tmp)) { dst = &drdb->parts[i]; break; }
        }
    } else {
        dbd  = bd;
        drdb = s_rdb;
        dst  = cli_find_part(dst_s, dname);
    }
    if (!dst) { DP_SNPRINTF(outbuf, GS(MSG_PC_NOT_FOUND_FMT), dst_s); cli_puts(outbuf);
                goto cleanup; }
    if (dbd == bd && src == dst) { cli_puts(GS(MSG_PC_CLONE_SAME)); goto cleanup; }

    DP_SNPRINTF(outbuf, GS(MSG_PC_CLONE_ASK), src->drive_name, dst->drive_name);
    if (!ask_yn(outbuf, force)) {
        cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES)); rc = RC_DECLINED; goto cleanup;
    }

    prog.last_pct = 0; prog.last_blocks = 0; err[0] = '\0';
    /* The engine takes the destination offline and unmounts the source for
       the copy; a source that is in use is refused (no live_src_fn). */
    if (!PartClone_PartToPart(bd, s_rdb, src, dbd, drdb, dst, NULL, NULL,
                              cli_move_progress, &prog, err, sizeof(err))) {
        cli_puts(err); goto cleanup;
    }
    if (err[0]) cli_puts(err);       /* a note on success (ends in \n) */
    /* Bring the filesystem driver along if the destination lacks it. */
    if (cross && PartClone_DestNeedsFS(s_rdb, drdb, src->dos_type) == 1) {
        char dt[16];
        if (PartClone_CopyFS(s_rdb, drdb, src->dos_type, err, sizeof(err))) {
            FormatDosType(src->dos_type, dt);
            DP_SNPRINTF(outbuf, GS(MSG_PC_FS_COPIED_FMT), dt);
            cli_puts(outbuf);
        } else {
            cli_puts(err);   /* non-fatal - clone still written */
        }
    }
    cli_puts(GS(MSG_CLI_WRITING_RDB));
    if (!cli_write_rdb(dbd, drdb)) { cli_puts(GS(MSG_CLI_FAILED)); goto cleanup; }
    cli_puts(GS(MSG_CLI_OK));
    DP_SNPRINTF(outbuf, GS(MSG_PC_CLONE_OK_FMT), src->drive_name, dst->drive_name);
    cli_puts(outbuf);
    rc = RETURN_OK;

cleanup:
    if (cross) { RDB_FreeCode(drdb); FreeVec(drdb); BlockDev_Close(dbd); }
    RDB_FreeCode(s_rdb); BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* ADDFS - add filesystem entry, then write RDB                       */
/* ------------------------------------------------------------------ */

static LONG cmd_addfs(const char *devname, ULONG unit, BOOL force,
                      const char *type_s,      const char *file_s,
                      const char *version_s,   const char *stacksize_s)
{
    struct BlockDev *bd;
    struct FSInfo   *fi;
    ULONG  dostype, version = 0, stack_size = 4096;
    UBYTE *new_code = NULL;
    ULONG  new_code_size = 0;
    WORD   repl;
    char   dtbuf[16];
    LONG   rc;

    if (!type_s)
        { cli_puts(GS(MSG_CLI_ADDFS_NEED_TYPE)); return RETURN_WARN; }
    if (!cli_parse_dostype(type_s, &dostype)) {
        DP_SNPRINTF(outbuf, GS(MSG_ARG_TYPE_FMT), type_s);
        cli_puts(outbuf); cli_puts("\n");
        return RETURN_WARN;
    }

    if (version_s && !Arg_Version(version_s, &version)) {
        DP_SNPRINTF(outbuf, GS(MSG_ARG_VERSION_FMT), version_s);
        cli_puts(outbuf); cli_puts("\n");
        return RETURN_WARN;
    }
    if (stacksize_s) {
        /* A 0 stack would stop the filesystem handler from starting, and a
           mistyped one must not quietly become the default. */
        LONG ss;
        if (!Arg_Range(stacksize_s, 1, 0x7FFFFFFFL, &ss))
            { cli_range_err("STACKSIZE", 1, 0x7FFFFFFFL, stacksize_s); return RETURN_WARN; }
        stack_size = (ULONG)ss;
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_RUN_INIT));
        BlockDev_Close(bd); return RETURN_ERROR;
    }
    /* "Add or replace": an entry of this DosType that is already there is
       replaced where it stands - two entries of one type would leave it to
       the boot ROM which handler it loads. */
    repl = RDB_FindFS(s_rdb, dostype);
    if (repl < 0 && s_rdb->num_fs >= MAX_FILESYSTEMS) {
        cli_puts(GS(MSG_CLI_FS_TABLE_FULL));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    if (file_s && file_s[0]) {
        BPTR   fh;
        LONG   fsize;
        UBYTE *buf;

        DP_SNPRINTF(outbuf, GS(MSG_CLI_LOADING), file_s);
        cli_puts(outbuf);
        fh = Open((STRPTR)file_s, MODE_OLDFILE);
        if (!fh) {
            cli_puts(GS(MSG_CLI_FAILED_OPEN_FILE));
            RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
        Seek(fh, 0, OFFSET_END);
        fsize = Seek(fh, 0, OFFSET_BEGINNING);
        if (fsize <= 0) {
            cli_puts(GS(MSG_CLI_FAILED_EMPTY_SEEK));
            Close(fh); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
        if (fsize > (LONG)MAX_FS_CODE_SIZE) {
            cli_puts(GS(MSG_CLI_ADDFS_TOO_BIG));
            Close(fh); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
        buf = (UBYTE *)AllocVec((ULONG)fsize, MEMF_PUBLIC | MEMF_CLEAR);
        if (!buf) {
            cli_puts(GS(MSG_CLI_FAILED_OUT_OF_MEMORY));
            Close(fh); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
        if (Read(fh, buf, fsize) != fsize) {
            cli_puts(GS(MSG_CLI_FAILED_READ_ERROR));
            FreeVec(buf); Close(fh); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
        Close(fh);
        if (!RDB_IsLoadFile(buf, (ULONG)fsize)) {
            cli_puts(GS(MSG_CLI_FAILED));
            cli_puts(GS(MSG_ADDFS_NOT_LOADFILE)); cli_puts("\n");
            FreeVec(buf); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
        }
        new_code      = buf;
        new_code_size = (ULONG)fsize;
        { char szbuf[20]; FormatSize((UQUAD)fsize, szbuf);
          DP_SNPRINTF(outbuf, GS(MSG_CLI_OK_SIZE), szbuf); cli_puts(outbuf); }
    }

    FormatDosType(dostype, dtbuf);
    if (repl >= 0) {
        /* keep the entry's place and what the command line does not give:
           its other header fields, and its code when there is no FILE */
        fi = &s_rdb->filesystems[repl];
        DP_SNPRINTF(outbuf, GS(MSG_ADDFS_REPLACING_FMT), dtbuf);
        cli_puts(outbuf);
        if (new_code) {
            if (fi->code) FreeVec(fi->code);
            fi->code      = new_code;
            fi->code_size = new_code_size;
            fi->version   = version;
        } else {
            cli_puts(GS(MSG_ADDFS_KEEP_CODE));
            if (version_s) fi->version = version;
        }
        if (stacksize_s) fi->stack_size = stack_size;
        fi->patch_flags |= 0x180UL;
        /* 0x100 patches GlobalVec: the entry must then say -1 (a C
           handler), not a 0 another tool left there (0 = BCPL startup) */
        fi->global_vec   = -1L;
    } else {
        fi = &s_rdb->filesystems[s_rdb->num_fs];
        memset(fi, 0, sizeof(*fi));
        fi->dos_type     = dostype;
        fi->version      = version;
        fi->patch_flags  = 0x180UL;
        fi->stack_size   = stack_size;
        fi->priority     = 0;
        fi->global_vec   = (ULONG)-1L;
        fi->seg_list_blk = RDB_END_MARK;
        fi->code         = new_code;
        fi->code_size    = new_code_size;
        s_rdb->num_fs++;
    }

    if (version)
        DP_SNPRINTF(outbuf, GS(MSG_CLI_ADDING_FS_VER), dtbuf,
                (ULONG)(version >> 16), (ULONG)(version & 0xFFFF));
    else
        DP_SNPRINTF(outbuf, GS(MSG_CLI_ADDING_FS), dtbuf);
    cli_puts(outbuf);

    DP_SNPRINTF(outbuf, GS(MSG_CLI_WRITE_RDB_PROMPT),
            (unsigned)s_rdb->num_parts, (unsigned)s_rdb->num_fs);
    if (!ask_yn(outbuf, force)) {
        cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RC_DECLINED;
    }

    cli_puts(GS(MSG_CLI_WRITING_RDB));
    rc = cli_write_rdb(bd, s_rdb) ? RETURN_OK : RETURN_ERROR;
    cli_puts(rc == RETURN_OK ? GS(MSG_CLI_OK) : GS(MSG_CLI_FAILED));

    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* CHECK - RDB integrity check                                         */
/* ------------------------------------------------------------------ */

static void check_cli_cb(void *ud, const char *line)
{
    char buf[82];
    (void)ud;
    snprintf(buf, sizeof(buf), "%s\n", line);
    PutStr((CONST_STRPTR)buf);
}

static LONG cmd_check(const char *devname, ULONG unit)
{
    struct BlockDev *bd;
    ULONG errs;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_ERR_NO_RDB_FOUND));
        BlockDev_Close(bd); return RETURN_ERROR;
    }

    errs = RDB_IntegrityCheck(bd, s_rdb, check_cli_cb, NULL);

    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return (errs == 0) ? RETURN_OK : RETURN_WARN;
}

/* ------------------------------------------------------------------ */
/* VERIFY / VERIFYEXT - compare backup file to live disk              */
/* ------------------------------------------------------------------ */

static LONG cmd_verify(const char *devname, ULONG unit, const char *path)
{
    struct BlockDev *bd;
    BPTR  fh;
    LONG  fsize;
    UBYTE *fbuf = NULL, *dbuf = NULL;
    ULONG i, diff_count = 0, first_diff = 0xFFFFFFFFUL;

    if (!path || !path[0]) {
        cli_puts(GS(MSG_CLI_VERIFY_NEED_FILE)); return RETURN_WARN;
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_ERR_NO_RDB_FOUND));
        BlockDev_Close(bd); return RETURN_ERROR;
    }

    fh = Open((UBYTE *)path, MODE_OLDFILE);
    if (!fh) {
        cli_puts(GS(MSG_CLI_CANNOT_OPEN_BACKUP));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    Seek(fh, 0, OFFSET_END);
    fsize = Seek(fh, 0, OFFSET_BEGINNING);

    if (fsize != (LONG)bd->block_size) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_FILESIZE_NE_BLOCKSIZE2),
                (long)fsize, (unsigned long)bd->block_size);
        cli_puts(outbuf);
        Close(fh); RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    fbuf = (UBYTE *)AllocVec(bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    dbuf = (UBYTE *)AllocVec(bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!fbuf || !dbuf) {
        Close(fh);
        if (fbuf) FreeVec(fbuf);
        if (dbuf) FreeVec(dbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    if (Read(fh, fbuf, fsize) != fsize) {
        cli_puts(GS(MSG_CLI_FILE_READ_ERROR));
        Close(fh); FreeVec(fbuf); FreeVec(dbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }
    Close(fh);

    if (!BlockDev_ReadBlock(bd, s_rdb->block_num, dbuf)) {
        cli_puts(GS(MSG_CLI_CANNOT_READ_RDB_DISK));
        FreeVec(fbuf); FreeVec(dbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    for (i = 0; i < bd->block_size; i++) {
        if (fbuf[i] != dbuf[i]) {
            if (first_diff == 0xFFFFFFFFUL) first_diff = i;
            diff_count++;
        }
    }

    FreeVec(fbuf); FreeVec(dbuf);
    RDB_FreeCode(s_rdb); BlockDev_Close(bd);

    if (diff_count == 0) {
        cli_puts(GS(MSG_CLI_VERIFY_MATCH));
        return RETURN_OK;
    } else {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_VERIFY_MISMATCH),
                (unsigned long)diff_count, (unsigned long)first_diff);
        cli_puts(outbuf);
        return RETURN_WARN;
    }
}

static LONG cmd_verifyext(const char *devname, ULONG unit, const char *path)
{
    struct BlockDev *bd;
    BPTR   fh;
    ULONG  hdr[8];
    ULONG  block_lo, block_size, num_blocks, blk;
    ULONG  bad_blocks = 0;
    UBYTE *fbuf = NULL, *dbuf = NULL;

    if (!path || !path[0]) {
        cli_puts(GS(MSG_CLI_VERIFYEXT_NEED_FILE)); return RETURN_WARN;
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    fh = Open((UBYTE *)path, MODE_OLDFILE);
    if (!fh) {
        cli_puts(GS(MSG_CLI_CANNOT_OPEN_BACKUP));
        BlockDev_Close(bd); return RETURN_ERROR;
    }

    if (Read(fh, hdr, ERDB_HDR_SZ) != ERDB_HDR_SZ ||
        BE32R(hdr[0]) != ERDB_MAGIC || BE32R(hdr[1]) != ERDB_VERSION) {
        Close(fh); BlockDev_Close(bd);
        cli_puts(GS(MSG_CLI_NOT_VALID_ERDB));
        return RETURN_ERROR;
    }

    block_lo   = BE32R(hdr[2]);
    block_size = BE32R(hdr[3]);
    num_blocks = BE32R(hdr[4]);

    if (block_size != bd->block_size) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_BLOCKSIZE_MISMATCH_DETAIL),
                (unsigned long)block_size, (unsigned long)bd->block_size);
        cli_puts(outbuf);
        Close(fh); BlockDev_Close(bd); return RETURN_ERROR;
    }
    if (num_blocks == 0 || num_blocks > 1024) {
        cli_puts(GS(MSG_CLI_UNREASONABLE_BLOCK_COUNT));
        Close(fh); BlockDev_Close(bd); return RETURN_ERROR;
    }

    fbuf = (UBYTE *)AllocVec(block_size, MEMF_PUBLIC | MEMF_CLEAR);
    dbuf = (UBYTE *)AllocVec(block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!fbuf || !dbuf) {
        Close(fh);
        if (fbuf) FreeVec(fbuf);
        if (dbuf) FreeVec(dbuf);
        BlockDev_Close(bd); return RETURN_ERROR;
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_VERIFYING_BLOCKS),
            (unsigned long)num_blocks, (unsigned long)block_lo);
    cli_puts(outbuf);

    for (blk = 0; blk < num_blocks; blk++) {
        ULONG disk_blk = block_lo + blk;
        ULONG i, diff = 0;

        if (Read(fh, fbuf, (LONG)block_size) != (LONG)block_size) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_BLK_FILE_READ_ERROR), (unsigned long)disk_blk);
            cli_puts(outbuf); bad_blocks++; break;
        }
        if (!BlockDev_ReadBlock(bd, disk_blk, dbuf)) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_BLK_DISK_READ_ERROR), (unsigned long)disk_blk);
            cli_puts(outbuf); bad_blocks++; continue;
        }
        for (i = 0; i < block_size; i++)
            if (fbuf[i] != dbuf[i]) diff++;

        if (diff == 0) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_BLK_MATCH), (unsigned long)disk_blk);
        } else {
            ULONG first = 0;
            for (first = 0; first < block_size; first++)
                if (fbuf[first] != dbuf[first]) break;
            DP_SNPRINTF(outbuf, GS(MSG_CLI_BLK_MISMATCH),
                    (unsigned long)disk_blk,
                    (unsigned long)diff,
                    (unsigned long)first);
            bad_blocks++;
        }
        cli_puts(outbuf);
    }
    Close(fh);
    FreeVec(fbuf); FreeVec(dbuf);
    BlockDev_Close(bd);

    if (bad_blocks == 0) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_VERIFY_PASS),
                (unsigned long)num_blocks);
        cli_puts(outbuf);
        return RETURN_OK;
    } else {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_VERIFY_FAIL),
                (unsigned long)bad_blocks, (unsigned long)num_blocks);
        cli_puts(outbuf);
        return RETURN_WARN;
    }
}

/* ------------------------------------------------------------------ */
/* ZEROPART - overwrite every block in a partition with zeros         */
/*   ZEROPART NAME=<drive> [FORCE]                                    */
/* ------------------------------------------------------------------ */

static LONG cmd_zeropart(const char *devname, ULONG unit, BOOL force,
                         const char *name_s)
{
    struct BlockDev *bd;
    struct PartInfo *pi = NULL;
    char   name[32], err_buf[ENGINE_ERRBUF_SIZE];
    UWORD  nlen, i;
    ULONG  total_blocks;
    BOOL   ok;

    if (!name_s || !name_s[0])
        { cli_puts(GS(MSG_CLI_ZEROPART_NEED_NAME)); return RETURN_WARN; }
    strncpy(name, name_s, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0)
        { cli_puts(GS(MSG_CLI_ZEROPART_NEED_NAME)); return RETURN_WARN; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_ERR_NO_RDB_FOUND));
        BlockDev_Close(bd); return RETURN_ERROR;
    }

    for (i = 0; i < s_rdb->num_parts; i++)
        if (str_eq_ci(s_rdb->parts[i].drive_name, name)) { pi = &s_rdb->parts[i]; break; }

    if (!pi) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_ZEROPART_NOT_FOUND_FMT), name);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RETURN_ERROR;
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_ZEROPART_CONFIRM_FMT),
                pi->drive_name,
                (unsigned long)pi->low_cyl,
                (unsigned long)pi->high_cyl);
    if (!ask_yn(outbuf, force)) {
        cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RC_DECLINED;
    }

    /* device blocks, as PART_Zero counts them */
    total_blocks = (ULONG)(RDB_PartEndBlock(s_rdb, pi) -
                           RDB_PartStartBlock(s_rdb, pi));

    DP_SNPRINTF(outbuf, GS(MSG_CLI_ZEROPART_WRITING_FMT),
                pi->drive_name, (unsigned long)total_blocks);
    cli_puts(outbuf);

    ok = PART_Zero(bd, s_rdb, pi, err_buf, NULL, NULL);

    if (ok) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_ZEROPART_OK_FMT),
                    pi->drive_name, (unsigned long)total_blocks);
        cli_puts(outbuf);
    } else {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_ZEROPART_FAIL_FMT), err_buf);
        cli_puts(outbuf);
    }

    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return ok ? RETURN_OK : RETURN_ERROR;
}

/* ------------------------------------------------------------------ */
/* DELPART - delete a partition by name, then write RDB               */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* MBRSHARE / MBRUNSHARE NAME=<drive> [MBRTYPE=<t>]                    */
/* List an Amiga partition in the PC partition table as well (same     */
/* blocks), or take it out again.  RDB_Write keeps the two in step.    */
/* ------------------------------------------------------------------ */

static LONG cmd_mbrshare(const char *devname, ULONG unit, BOOL force,
                         const char *name_s, const char *type_s, BOOL on)
{
    struct BlockDev *bd;
    struct PartInfo *pi = NULL;
    char   name[32], tn[12];
    UWORD  nlen, i;
    UBYTE  type = 0;
    LONG   rc;

    if (!name_s || !name_s[0]) {
        cli_puts(GS(on ? MSG_MBRSHARE_USAGE : MSG_MBRUNSHARE_USAGE));
        cli_puts("\n");
        return RETURN_WARN;
    }
    strncpy(name, name_s, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (on && type_s && type_s[0]) {
        type = MBR_ParseType(type_s);
        /* Emu68: a whole disk with its own RDB, never one Amiga partition */
        if (type == MBRT_EMU68) type = MBRT_EMPTY;
        if (type == MBRT_EMPTY) {
            cli_puts(GS(MSG_MBRSHARE_BAD_TYPE)); cli_puts("\n");
            return RETURN_WARN;
        }
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_ERR_NO_RDB_FOUND));
        BlockDev_Close(bd); return RETURN_ERROR;
    }
    for (i = 0; i < s_rdb->num_parts; i++)
        if (str_eq_ci(s_rdb->parts[i].drive_name, name)) {
            pi = &s_rdb->parts[i];
            break;
        }
    rc = RETURN_ERROR;
    if (!pi) {
        DP_SNPRINTF(outbuf, GS(MSG_MBRSHARE_NOT_FOUND_FMT), name);
        cli_puts(outbuf); cli_puts("\n");
    } else if (!on && !pi->mbr_mirror) {
        DP_SNPRINTF(outbuf, GS(MSG_MBRSHARE_NOT_SHARED_FMT), pi->drive_name);
        cli_puts(outbuf); cli_puts("\n");
        rc = RETURN_OK;
    } else if (on && pi->mbr_mirror && (!type || type == pi->mbr_type)) {
        DP_SNPRINTF(outbuf, GS(MSG_MBRSHARE_ALREADY_FMT), pi->drive_name);
        cli_puts(outbuf); cli_puts("\n");
        rc = RETURN_OK;
    } else if (on && type && !MBR_MirrorTypeOK(type, pi->dos_type)) {
        MBR_TypeName(type, tn);
        DP_SNPRINTF(outbuf, GS(MSG_MBRSHARE_TYPE_REFUSED_FMT),
                    pi->drive_name, tn);
        cli_puts(outbuf); cli_puts("\n");
    } else {
        static char why[200];
        if (on) {
            if (!pi->mbr_mirror) pi->mbr_mirror = PART_MBR_NEW;
            pi->mbr_type = type;         /* 0: derived from DosType and size */
        } else {
            pi->mbr_mirror = 0;
            pi->mbr_type   = 0;
        }
        MBR_TypeName(type ? type : MBR_DefaultType(s_rdb, pi), tn);
        if (on && !RDB_MirrorCheck(bd, s_rdb, why, sizeof(why))) {
            cli_puts(why); cli_puts("\n");
        } else {
            if (on) DP_SNPRINTF(outbuf, GS(MSG_MBRSHARE_CONFIRM_FMT),
                                pi->drive_name, tn);
            else    DP_SNPRINTF(outbuf, GS(MSG_MBRUNSHARE_CONFIRM_FMT),
                                pi->drive_name);
            if (!ask_yn(outbuf, force)) {
                cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
                RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RC_DECLINED;
            }
            cli_puts(GS(MSG_CLI_WRITING_RDB));
            rc = cli_write_rdb(bd, s_rdb) ? RETURN_OK : RETURN_ERROR;
            cli_puts(rc == RETURN_OK ? GS(MSG_CLI_OK) : GS(MSG_CLI_FAILED));
            if (rc == RETURN_OK) {
                if (on) DP_SNPRINTF(outbuf, GS(MSG_MBRSHARE_DONE_FMT),
                                    pi->drive_name, tn);
                else    DP_SNPRINTF(outbuf, GS(MSG_MBRUNSHARE_DONE_FMT),
                                    pi->drive_name);
                cli_puts(outbuf); cli_puts("\n");
            }
        }
    }
    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return rc;
}

static LONG cmd_delpart(const char *devname, ULONG unit, BOOL force,
                        const char *name_s)
{
    struct BlockDev *bd;
    char   name[32];
    UWORD  nlen, i, j;
    LONG   rc;
    UQUAD  del_first, del_end;

    if (!name_s || !name_s[0])
        { cli_puts(GS(MSG_CLI_DELPART_NEED_NAME)); return RETURN_WARN; }
    strncpy(name, name_s, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) { cli_puts(GS(MSG_CLI_DELPART_NAME_EMPTY)); return RETURN_WARN; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_ERR_NO_RDB_FOUND));
        BlockDev_Close(bd); return RETURN_ERROR;
    }

    for (i = 0; i < s_rdb->num_parts; i++) {
        if (str_eq_ci(s_rdb->parts[i].drive_name, name)) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_DELETE_CONFIRM),
                    s_rdb->parts[i].drive_name,
                    (ULONG)s_rdb->parts[i].low_cyl,
                    (ULONG)s_rdb->parts[i].high_cyl);
            if (!ask_yn(outbuf, force)) {
                cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
                RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RC_DECLINED;
            }

            /* the blocks it has, to find its DOS device afterwards */
            del_first = RDB_PartStartBlock(s_rdb, &s_rdb->parts[i]);
            del_end   = RDB_PartEndBlock(s_rdb, &s_rdb->parts[i]);

            for (j = i; j + 1 < s_rdb->num_parts; j++)
                s_rdb->parts[j] = s_rdb->parts[j + 1];
            s_rdb->num_parts--;

            cli_puts(GS(MSG_CLI_WRITING_RDB));
            rc = cli_write_rdb(bd, s_rdb) ? RETURN_OK : RETURN_ERROR;
            cli_puts(rc == RETURN_OK ? GS(MSG_CLI_OK) : GS(MSG_CLI_FAILED));

            /* Unmount the deleted device so it's gone without a reboot: by
               the blocks it had (it may be mounted under another name), then
               by name.  If it will not go, its handler lives on with the old
               layout: say so and return WARN, not OK. */
            if (rc == RETURN_OK) {
                char err[96], who[48];
                BOOL ok = TRUE;
                err[0] = '\0';
                if (del_end > del_first)
                    ok = TakeRangeOfflineWhy(bd, del_first, del_end - 1,
                                             who, sizeof(who), err, sizeof(err));
                if (ok)
                    ok = UnmountPartition(bd, name, NULL, NULL, err, sizeof(err));
                if (ok) {
                    DP_SNPRINTF(outbuf, GS(MSG_CLI_UNMOUNTED), name);
                    cli_puts(outbuf);
                } else {
                    DP_SNPRINTF(outbuf, GS(MSG_CLI_STILL_MOUNTED),
                            name, err);
                    cli_puts(outbuf);
                    cli_puts(GS(MSG_CLI_DELPART_REBOOT));
                    rc = RETURN_WARN;
                }
            }

            RDB_FreeCode(s_rdb);
            BlockDev_Close(bd);
            return rc;
        }
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_PART_NOT_FOUND), name);
    cli_puts(outbuf);
    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return RETURN_ERROR;
}

/* ------------------------------------------------------------------ */
/* INIT NEW - create a fresh RDB on a blank or overwrite disk         */
/* ------------------------------------------------------------------ */

static LONG cmd_init_new(struct BlockDev *bd, BOOL force)
{
    ULONG cyls, heads, sects;
    char  szbuf[20];
    const char *question;

    print_dev_info(bd);

    /* Check for existing RDB - affects question wording only */
    memset(s_rdb, 0, sizeof(*s_rdb));
    if (cli_read_rdb(bd, s_rdb) && s_rdb->valid) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_INIT_EXISTING_RDB),
                (ULONG)s_rdb->cylinders, (unsigned)s_rdb->num_parts);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb);
        question = GS(MSG_CLI_INIT_Q_DESTROY);
    } else {
        question = GS(MSG_CLI_INIT_Q_NEW);
    }

    /* Read physical geometry */
    if (!BlockDev_GetGeometry(bd, &cyls, &heads, &sects)) {
        cli_puts(GS(MSG_CLI_CANNOT_READ_GEOMETRY));
        return RETURN_ERROR;
    }

    {
        UQUAD total = (UQUAD)cyls * heads * sects * 512UL;
        FormatSize(total, szbuf);
        DP_SNPRINTF(outbuf, GS(MSG_CLI_GEOMETRY_LINE),
                cyls, heads, sects, szbuf);
        cli_puts(outbuf);
    }

    if (MBR_LossWarning(bd, outbuf, sizeof(outbuf)))
        cli_puts(outbuf);
    if (!ask_yn(question, force))
        return RC_DECLINED;

    RDB_InitFresh(s_rdb, cyls, heads, sects);

    cli_puts(GS(MSG_CLI_WRITING_RDB));
    if (!cli_write_rdb(bd, s_rdb)) {
        cli_puts(GS(MSG_CLI_FAILED));
        return RETURN_ERROR;
    }
    cli_puts(GS(MSG_CLI_OK));
    cli_puts(GS(MSG_CLI_RDB_WRITTEN_NO_PARTS));
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* INIT NEWGEO - expand RDB cylinder count to match actual disk size  */
/* ------------------------------------------------------------------ */

static LONG cmd_init_newgeo(struct BlockDev *bd, BOOL force)
{
    ULONG new_cyls;
    char  szbuf_old[20], szbuf_new[20];

    print_dev_info(bd);

    /* Require an existing RDB */
    memset(s_rdb, 0, sizeof(*s_rdb));
    if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid) {
        cli_puts(GS(MSG_CLI_NO_RDB_USE_INIT));
        return RETURN_ERROR;
    }

    if (s_rdb->heads == 0 || s_rdb->sectors == 0) {
        cli_puts(GS(MSG_CLI_RDB_INVALID_GEOMETRY));
        RDB_FreeCode(s_rdb);
        return RETURN_ERROR;
    }

    if (bd->total_bytes == 0) {
        cli_puts(GS(MSG_CLI_CANNOT_DETERMINE_SIZE));
        RDB_FreeCode(s_rdb);
        return RETURN_ERROR;
    }

    /* New cylinder count: keep existing H/S, re-derive C from actual sectors */
    new_cyls = (ULONG)((bd->total_bytes / 512UL)
                       / ((UQUAD)s_rdb->heads * s_rdb->sectors));

    {
        UQUAD old_size = (UQUAD)s_rdb->cylinders * s_rdb->heads
                         * s_rdb->sectors * 512UL;
        FormatSize(old_size,       szbuf_old);
        FormatSize(bd->total_bytes, szbuf_new);
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_NEWGEO_COMPARE),
            (ULONG)s_rdb->cylinders, szbuf_old,
            new_cyls,               szbuf_new);
    cli_puts(outbuf);

    if (new_cyls <= s_rdb->cylinders) {
        cli_puts(GS(MSG_CLI_NEWGEO_NO_UPDATE));
        RDB_FreeCode(s_rdb);
        return RETURN_OK;
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_NEWGEO_CHANGE),
            (ULONG)s_rdb->cylinders, new_cyls);
    cli_puts(outbuf);

    if (!ask_yn(GS(MSG_CLI_NEWGEO_ASK_UPDATE), force)) {
        RDB_FreeCode(s_rdb);
        return RC_DECLINED;
    }

    s_rdb->cylinders = new_cyls;
    s_rdb->hi_cyl    = new_cyls - 1;
    /* lo_cyl stays the same - partitions are already at their cylinder offsets */

    cli_puts(GS(MSG_CLI_WRITING_UPDATED_RDB));
    if (!cli_write_rdb(bd, s_rdb)) {
        cli_puts(GS(MSG_CLI_FAILED));
        RDB_FreeCode(s_rdb);
        return RETURN_ERROR;
    }
    cli_puts(GS(MSG_CLI_OK));

    DP_SNPRINTF(outbuf, GS(MSG_CLI_RDB_UPDATED_CYLS),
            new_cyls, szbuf_new);
    cli_puts(outbuf);

    RDB_FreeCode(s_rdb);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* INIT NEWMBR - init fresh RDB with MBR at block 0, RDB at block 1  */
/* ------------------------------------------------------------------ */

static LONG cmd_init_newmbr(struct BlockDev *bd, BOOL force)
{
    ULONG cyls, heads, sects;
    char  szbuf[20];
    const char *question;

    print_dev_info(bd);

    memset(s_rdb, 0, sizeof(*s_rdb));
    if (cli_read_rdb(bd, s_rdb) && s_rdb->valid) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_INIT_EXISTING_RDB),
                (ULONG)s_rdb->cylinders, (unsigned)s_rdb->num_parts);
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb);
        question = GS(MSG_CLI_INIT_Q_DESTROY);
    } else {
        question = GS(MSG_CLI_INIT_Q_NEW);
    }

    if (!BlockDev_GetGeometry(bd, &cyls, &heads, &sects)) {
        cli_puts(GS(MSG_CLI_CANNOT_READ_GEOMETRY));
        return RETURN_ERROR;
    }

    {
        UQUAD total = (UQUAD)cyls * heads * sects * 512UL;
        FormatSize(total, szbuf);
        DP_SNPRINTF(outbuf, GS(MSG_CLI_GEOMETRY_LINE),
                cyls, heads, sects, szbuf);
        cli_puts(outbuf);
    }

    if (MBR_LossWarning(bd, outbuf, sizeof(outbuf)))
        cli_puts(outbuf);
    if (!ask_yn(question, force))
        return RC_DECLINED;

    RDB_InitFresh(s_rdb, cyls, heads, sects);
    s_rdb->rdb_block_lo = 1;
    s_rdb->block_num    = 1;
    /* the MBR at block 0 is replaced by an empty one right after this
       write: its old entries must not limit the new table (rdb.h) */
    s_rdb->mbr_init_pending = TRUE;

    cli_puts(GS(MSG_CLI_WRITING_RDB));
    if (!cli_write_rdb(bd, s_rdb)) {
        cli_puts(GS(MSG_CLI_FAILED));
        return RETURN_ERROR;
    }
    if (!MBR_WriteEmpty(bd)) {
        cli_puts(GS(MSG_CLI_FAILED));
        return RETURN_ERROR;
    }
    cli_puts(GS(MSG_CLI_OK));
    cli_puts(GS(MSG_CLI_INIT_MBR_WRITTEN));
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* cmd_init - open device, dispatch NEW / NEWGEO / NEWMBR             */
/* ------------------------------------------------------------------ */

static LONG cmd_init(const char *devname, ULONG unit,
                     const char *mode, BOOL force)
{
    struct BlockDev *bd;
    LONG rc;

    if (!str_eq_ci(mode, "NEW") && !str_eq_ci(mode, "NEWGEO") &&
        !str_eq_ci(mode, "NEWMBR")) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_INIT_UNKNOWN_MODE), mode);
        cli_puts(outbuf);
        return RETURN_WARN;
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);

    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    /* NEW / NEWMBR replace the whole table: DOS devices mounted from this
       disk keep the old layout.  Same refusal (and FORCE) as CLEARRDB.
       NEWGEO keeps every partition where it is. */
    if (!str_eq_ci(mode, "NEWGEO")) {
        char mn[160];
        if (MountedPartitionsOnDevice(bd, mn, sizeof(mn))) {
            DP_SNPRINTF(outbuf, GS(MSG_CLI_DST_MOUNTED_FMT), devname, unit, mn);
            cli_puts(outbuf);
            if (!force) { cli_puts(GS(MSG_CLI_DST_MOUNTED_REFUSED)); BlockDev_Close(bd); return RETURN_ERROR; }
        }
    }

    if (str_eq_ci(mode, "NEW"))
        rc = cmd_init_new(bd, force);
    else if (str_eq_ci(mode, "NEWMBR"))
        rc = cmd_init_newmbr(bd, force);
    else
        rc = cmd_init_newgeo(bd, force);

    BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* IMAGEOUT - dump current target to a new image file                 */
/* IMAGEIN  - write an image file back to current target              */
/* ------------------------------------------------------------------ */

/* CLI progress callback: prints percentage every 5% when total is known,
 * or one line per ~50 MB of data when total is unknown. Also checks
 * Ctrl+C between batches and returns FALSE to cancel the copy. */
static BOOL cli_prog_cb(void *ud, ULONG cur, ULONG total)
{
    struct CliProg *p = (struct CliProg *)ud;

    /* Ctrl+C check - SetSignal(0,...) returns the previous mask and
     * clears the bits we passed in. */
    if (SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) {
        cli_puts(GS(MSG_CLI_CANCELLED));
        return FALSE;
    }

    if (total > 0) {
        ULONG pct = dp_pct(cur, total);
        if (cur != total && pct < p->last_pct + 5) return TRUE;
        p->last_pct = pct;
        DP_SNPRINTF(outbuf, GS(MSG_CLI_PROGRESS_PCT),
                (unsigned long)pct,
                (unsigned long)cur, (unsigned long)total);
    } else {
        if (cur < p->last_blocks + 102400) return TRUE;   /* every 50 MB */
        p->last_blocks = cur;
        DP_SNPRINTF(outbuf, GS(MSG_CLI_PROGRESS_BLOCKS), (unsigned long)cur);
    }
    cli_puts(outbuf);
    Flush(Output());
    return TRUE;
}

static LONG cmd_imageout(const char *devname, ULONG unit, const char *path)
{
    struct BlockDev *bd;
    char  errbuf[160];
    BOOL  rc_warn = FALSE;
    char  szbuf[20];
    BOOL  ok;
    struct CliProg prog;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);

    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    if (bd->total_bytes > IMAGE_LARGE_THRESHOLD) {
        FormatSize(bd->total_bytes, szbuf);
        DP_SNPRINTF(outbuf, GS(MSG_CLI_IMAGEOUT_LARGE_WARN), szbuf);
        cli_puts(outbuf);
    }

    FormatSize(bd->total_bytes, szbuf);
    DP_SNPRINTF(outbuf, GS(MSG_CLI_SOURCE_SIZE), szbuf);
    cli_puts(outbuf);
    DP_SNPRINTF(outbuf, GS(MSG_CLI_WRITING_IMAGE_TO), path);
    cli_puts(outbuf);

    prog.last_pct = 0;
    prog.last_blocks = 0;
    errbuf[0] = '\0';
    ok = ImageCopy_DiskToFile(bd, path, 0,
                              cli_prog_cb, &prog,
                              errbuf, sizeof(errbuf));

    BlockDev_Close(bd);

    if (!ok) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_DUMP_FAILED),
                errbuf[0] ? errbuf : GS(MSG_CLI_UNKNOWN));
        cli_puts(outbuf);
        return RETURN_ERROR;
    }
    if (errbuf[0]) { cli_puts(errbuf); rc_warn = TRUE; }   /* zero-filled holes */
    cli_puts(GS(MSG_CLI_DONE));
    return rc_warn ? RETURN_WARN : RETURN_OK;
}

static LONG cmd_imagein(const char *devname, ULONG unit,
                        const char *path, BOOL force)
{
    struct BlockDev *bd;
    char  errbuf[160];
    BOOL  ok;
    struct CliProg prog;

    cli_puts(GS(MSG_CLI_IMAGEIN_WARNING));
    if (!ask_yn(GS(MSG_CLI_ASK_RESTORE), force))
        return RC_DECLINED;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_READING_IMAGE_FROM), path);
    cli_puts(outbuf);

    { char mn[160];
      if (MountedPartitionsOnDevice(bd, mn, sizeof(mn))) {
          DP_SNPRINTF(outbuf, GS(MSG_CLI_DST_MOUNTED_FMT), devname, unit, mn);
          cli_puts(outbuf);
          if (!force) { cli_puts(GS(MSG_CLI_DST_MOUNTED_REFUSED)); BlockDev_Close(bd); return RETURN_ERROR; }
      } }
    prog.last_pct = 0;
    prog.last_blocks = 0;
    errbuf[0] = '\0';
    ok = ImageCopy_FileToDisk(bd, path,
                              cli_prog_cb, &prog,
                              errbuf, sizeof(errbuf));

    BlockDev_Close(bd);

    if (!ok) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_RESTORE_FAILED),
                errbuf[0] ? errbuf : GS(MSG_CLI_UNKNOWN));
        cli_puts(outbuf);
        return RETURN_ERROR;
    }
    cli_puts(GS(MSG_CLI_DONE_REBOOT));
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* COPYDISK - block-for-block copy of the whole disk to a second      */
/* device (TODEV=<device>:<unit>).  Destination is fully overwritten. */
/* ------------------------------------------------------------------ */

static LONG cmd_copydisk(const char *devname, ULONG unit,
                         const char *todev_s, BOOL force)
{
    struct BlockDev *bd, *dbd;
    struct CliProg prog;
    char   ddevname[64], errbuf[160];
    BOOL   rc_warn = FALSE;
    char   src_size[24], dst_size[24];
    ULONG  dunit;
    BOOL   ok;

    if (!todev_s || !todev_s[0] || !parse_dev(todev_s, ddevname, &dunit)) {
        cli_puts(GS(MSG_CLI_COPYDISK_NEED_TODEV));
        return RETURN_WARN;
    }
    if (str_eq_ci(ddevname, devname) && dunit == unit) {
        cli_puts(GS(MSG_CLI_COPYDISK_SELF));
        return RETURN_ERROR;
    }

    cli_puts(GS(MSG_CLI_COPYDISK_WARNING));
    if (!ask_yn(GS(MSG_CLI_COPYDISK_ASK), force))
        return RC_DECLINED;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), ddevname, dunit);
    cli_puts(outbuf);
    dbd = cli_open_target(ddevname, dunit);
    if (!dbd) { BlockDev_Close(bd); return RETURN_ERROR; }

    FormatSize(bd->total_bytes,  src_size);
    FormatSize(dbd->total_bytes, dst_size);
    DP_SNPRINTF(outbuf, GS(MSG_CLI_COPYDISK_SRCDST_FMT),
            devname, unit, src_size, ddevname, dunit, dst_size);
    cli_puts(outbuf);

    DP_SNPRINTF(outbuf, GS(MSG_CLI_COPYDISK_LAST_CHANCE_FMT),
            ddevname, dunit);
    if (!ask_yn(outbuf, force)) {
        cli_puts(GS(MSG_CLI_ABORTED));
        BlockDev_Close(dbd); BlockDev_Close(bd);
        return RC_DECLINED;
    }

    prog.last_pct = 0; prog.last_blocks = 0; errbuf[0] = '\0';
    { char mn[160];
      if (MountedPartitionsOnDevice(dbd, mn, sizeof(mn))) {
          DP_SNPRINTF(outbuf, GS(MSG_CLI_DST_MOUNTED_FMT), ddevname, dunit, mn);
          cli_puts(outbuf);
          if (!force) {
              cli_puts(GS(MSG_CLI_DST_MOUNTED_REFUSED));
              BlockDev_Close(dbd); BlockDev_Close(bd); return RETURN_ERROR;
          }
      } }
    ok = ImageCopy_DiskToDisk(bd, dbd, cli_prog_cb, &prog,
                              errbuf, sizeof(errbuf));

    /* The copy carries the SOURCE geometry; on a larger destination offer
       to extend the RDB's cylinder count (heads/sectors and partitions
       untouched) so the extra space can be used with GROW / ADDPART. */
    if (ok) {
        struct RDBInfo *drdb = (struct RDBInfo *)AllocVec(sizeof(*drdb), MEMF_PUBLIC | MEMF_CLEAR);
        ULONG oc, nc;
        if (drdb) {
            if (RDB_Read(dbd, drdb) && drdb->valid && !drdb->chain_truncated &&
                RDB_GrowToDevice(drdb, dbd, &oc, &nc)) {
                char  so[20], sn[20];
                ULONG bsz = (drdb->blk_size > 0) ? drdb->blk_size : 512;
                FormatSize((UQUAD)oc * drdb->heads * drdb->sectors * bsz, so);
                FormatSize(dbd->total_bytes, sn);
                DP_SNPRINTF(outbuf, GS(MSG_CLI_COPYDISK_GROW_FMT),
                            (unsigned long)oc, (unsigned long)nc, so, sn);
                cli_puts(outbuf);
                if (ask_yn(GS(MSG_CLI_COPYDISK_GROW_ASK), force)) {
                    drdb->cylinders = nc;
                    drdb->hi_cyl    = nc - 1;
                    if (RDB_Write(dbd, drdb)) {
                        cli_puts(GS(MSG_CLI_COPYDISK_GROW_OK));
                    } else {
                        DP_SNPRINTF(outbuf, GS(MSG_CLI_COPYDISK_GROW_FAIL_FMT), (int)dbd->last_io_err);
                        cli_puts(outbuf); rc_warn = TRUE;
                    }
                } else
                    rc_warn = TRUE;     /* declined: RC_DECLINED, like every N */
            }
            RDB_FreeCode(drdb);
            FreeVec(drdb);
        }
    }

    BlockDev_Close(dbd);
    BlockDev_Close(bd);

    if (ok && errbuf[0]) { cli_puts(errbuf); rc_warn = TRUE; }   /* zero-filled holes */
    if (!ok) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_COPYDISK_FAILED_FMT),
                errbuf[0] ? errbuf : GS(MSG_CLI_UNKNOWN));
        cli_puts(outbuf);
        return RETURN_ERROR;
    }
    cli_puts(GS(MSG_CLI_COPYDISK_DONE));
    return rc_warn ? RETURN_WARN : RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* BADBLOCKS - read every block of the disk, reporting read failures. */
/* Report-only: never writes.  Each bad block is printed as it is     */
/* found so an overnight scan's log is useful even if interrupted.    */
/* ------------------------------------------------------------------ */

static LONG cmd_badblock(const char *devname, ULONG unit)
{
    struct BlockDev *bd;
    struct CliProg prog;
    UBYTE *buf;
    ULONG  total, blk, bad = 0;
    BOOL   cancelled = FALSE;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    if (bd->block_size > 0 &&
        bd->total_bytes / bd->block_size > 0xFFFFFFFFULL) {
        /* a truncated count would scan part of the disk and call it all */
        cli_puts(GS(MSG_IC_OVER_2TB)); cli_puts("\n");
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }
    total = (bd->block_size > 0)
          ? (ULONG)(bd->total_bytes / bd->block_size) : 0;
    if (total == 0) {
        cli_puts(GS(MSG_CLI_BBSCAN_NO_SIZE));
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    buf = (UBYTE *)AllocVec(bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) { cli_puts(GS(MSG_CLI_OUT_OF_MEMORY)); BlockDev_Close(bd); return RETURN_ERROR; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_BBSCAN_START_FMT), (unsigned long)total);
    cli_puts(outbuf);

    prog.last_pct = 0; prog.last_blocks = 0;
    for (blk = 0; blk < total; blk++) {
        if (!cli_prog_cb(&prog, blk, total)) { cancelled = TRUE; break; }
        if (!BlockDev_ReadBlock(bd, blk, buf)) {
            bad++;
            DP_SNPRINTF(outbuf, GS(MSG_CLI_BBSCAN_BAD_FMT),
                    (unsigned long)blk, (unsigned long)blk);
            cli_puts(outbuf);
        }
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_BBSCAN_DONE_FMT),
            (unsigned long)blk, (unsigned long)total, (unsigned long)bad);
    cli_puts(outbuf);
    if (bad == 0 && !cancelled)
        cli_puts(GS(MSG_CLI_BBSCAN_HEALTHY));

    FreeVec(buf);
    BlockDev_Close(bd);
    return (bad || cancelled) ? RETURN_WARN : RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* RESCUE [DEEP] [WRITE] - scan the disk for lost RDB blocks and       */
/* filesystems and report what a partition table could be rebuilt     */
/* from.  Read-only unless WRITE is given: then the findings are      */
/* merged into the RDB (a fresh one when none is readable) and        */
/* written after a Y/N question.  Partition data is never touched.    */
/* ------------------------------------------------------------------ */

static LONG cmd_rescue(const char *devname, ULONG unit, BOOL deep,
                       BOOL write, BOOL force)
{
    struct BlockDev     *bd;
    struct RescueResult *res;
    struct CliProg prog;
    char   err[96];
    LONG   rc = RETURN_OK;

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    res = (struct RescueResult *)AllocVec(sizeof(*res), MEMF_PUBLIC | MEMF_CLEAR);
    if (!res) {
        cli_puts(GS(MSG_CLI_OUT_OF_MEMORY));
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    DP_SNPRINTF(outbuf, GS(MSG_RS_START_FMT),
            (unsigned long)(bd->block_size ? bd->total_bytes / bd->block_size : 0));
    cli_puts(outbuf);

    prog.last_pct = 0; prog.last_blocks = 0;
    if (!Rescue_Scan(bd, deep, cli_prog_cb, &prog, res, err)) {
        cli_puts(err);
        FreeVec(res); BlockDev_Close(bd);
        return RETURN_ERROR;
    }
    Rescue_Report(res, cli_si_emit, NULL);

    if (!write) {
        cli_puts(GS(MSG_RS_FOOTER));
        if (res->cancelled) rc = RETURN_WARN;
    } else if (res->cancelled) {
        /* Half a scan must never become a partition table. */
        cli_puts(GS(MSG_RS_WR_SCAN_CANCELLED));
        rc = RETURN_WARN;
    } else {
        memset(s_rdb, 0, sizeof(*s_rdb));
        if (!cli_read_rdb(bd, s_rdb) || !s_rdb->valid)
            memset(s_rdb, 0, sizeof(*s_rdb));       /* build a fresh one */

        if (Rescue_Apply(bd, res, s_rdb, cli_si_emit, NULL) == 0) {
            cli_puts(GS(MSG_RS_WR_NOT_WRITTEN));
        } else if (!ask_yn(GS(MSG_RS_WR_ASK), force)) {
            cli_puts(GS(MSG_RS_WR_NOT_WRITTEN));
            rc = RC_DECLINED;
        } else {
            cli_puts(GS(MSG_CLI_WRITING_RDB));
            if (!cli_write_rdb(bd, s_rdb)) {
                cli_puts(GS(MSG_CLI_FAILED));
                cli_puts(GS(MSG_RS_WR_NOT_WRITTEN));
                rc = RETURN_ERROR;
            } else {
                cli_puts(GS(MSG_CLI_OK));
                cli_puts(GS(MSG_RS_WR_DONE));
            }
        }
        RDB_FreeCode(s_rdb);
    }

    FreeVec(res);
    BlockDev_Close(bd);
    return rc;
}

/* ------------------------------------------------------------------ */
/* ADDMBR MBRTYPE=<t> STARTCYL=<cyl> ENDCYL=<cyl|+size> [ACTIVE]     */
/* ------------------------------------------------------------------ */

static LONG cmd_addmbr(const char *devname, ULONG unit, BOOL force,
                       const char *mbrtype, const char *startcyl_s,
                       const char *endcyl_s, BOOL active)
{
    struct BlockDev *bd;
    struct MBRInfo   mbr;
    UBYTE  mtype, slot, ki;
    ULONG  lo_cyl, hi_cyl, cyl_secs, lba_start, lba_size;
    char   typebuf[12];

    if (!mbrtype)   { cli_puts(GS(MSG_CLI_ADDMBR_NEED_TYPE));  return RETURN_WARN; }
    if (!startcyl_s){ cli_puts(GS(MSG_CLI_ADDMBR_NEED_START)); return RETURN_WARN; }
    if (!endcyl_s)  { cli_puts(GS(MSG_CLI_ADDMBR_NEED_END));   return RETURN_WARN; }

    mtype = MBR_ParseType(mbrtype);
    if (mtype == MBRT_EMPTY) { cli_puts(GS(MSG_CLI_ADDMBR_BAD_TYPE)); return RETURN_WARN; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(s_rdb, 0, sizeof(*s_rdb));
    cli_read_rdb(bd, s_rdb);

    memset(&mbr, 0, sizeof(mbr));
    if (!MBR_Read(bd, &mbr) || !mbr.valid) {
        cli_puts(GS(MSG_CLI_ADDMBR_NO_MBR));
        RDB_FreeCode(s_rdb);
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }
    if (!s_rdb->valid) {
        /* a plain PC disk: cylinders are the device's, as INFO shows them */
        const char *why = MBR_NoRDBRefusal(bd, &mbr);
        ULONG c = 0, h = 0, s = 0;
        if (why) {
            cli_puts(why); cli_puts("\n");
            BlockDev_Close(bd);
            return RETURN_ERROR;
        }
        if (BlockDev_GetGeometry(bd, &c, &h, &s)) {
            s_rdb->heads   = h;
            s_rdb->sectors = s;
            s_rdb->hi_cyl  = MBR_LastCyl(h, s, bd->total_bytes / 512);
        }
    }
    if (s_rdb->heads == 0 || s_rdb->sectors == 0) {
        cli_puts(GS(MSG_CLI_ADDMBR_GEO_ZERO));
        RDB_FreeCode(s_rdb);
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    if (!parse_dec_strict(startcyl_s, &lo_cyl)) {
        cli_puts(GS(MSG_CLI_ADDMBR_BAD_START));
        RDB_FreeCode(s_rdb);
        BlockDev_Close(bd);
        return RETURN_WARN;
    }
    if (!cli_parse_high(endcyl_s, lo_cyl, s_rdb->hi_cyl,
                        s_rdb->heads, s_rdb->sectors, &hi_cyl) || hi_cyl < lo_cyl) {
        cli_puts(GS(MSG_CLI_ADDMBR_BAD_END));
        RDB_FreeCode(s_rdb);
        BlockDev_Close(bd);
        return RETURN_WARN;
    }

    for (slot = 0; slot < MBR_MAX_PARTS; slot++)
        if (!mbr.parts[slot].present) break;
    if (slot >= MBR_MAX_PARTS) {
        cli_puts(GS(MSG_CLI_ADDMBR_FULL));
        RDB_FreeCode(s_rdb);
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }
    if (MBR_RangePastEnd(hi_cyl, s_rdb->heads, s_rdb->sectors,
                         bd->total_bytes / 512)) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_ADDMBR_PAST_END_FMT),
                    (unsigned long)MBR_LastCyl(s_rdb->heads, s_rdb->sectors,
                                               bd->total_bytes / 512));
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb);
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }
    /* same rules as the GUI: RDB reserved area and RDB partitions too */
    if (MBR_RangeConflicts(lo_cyl, hi_cyl, s_rdb, &mbr, 0xFF)) {
        cli_puts(GS(MSG_CLI_ADDMBR_OVERLAP));
        RDB_FreeCode(s_rdb);
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    for (ki = 0; ki < MBR_MAX_PARTS; ki++) {
        ULONG elo, ehi;
        if (!mbr.parts[ki].present) continue;
        elo = MBR_LBAToCyl(mbr.parts[ki].lba_start, s_rdb->heads, s_rdb->sectors);
        ehi = MBR_LBAToCyl(mbr.parts[ki].lba_start + mbr.parts[ki].lba_size - 1,
                            s_rdb->heads, s_rdb->sectors);
        if (lo_cyl <= ehi && hi_cyl >= elo) {
            cli_puts(GS(MSG_CLI_ADDMBR_OVERLAP));
            RDB_FreeCode(s_rdb);
            BlockDev_Close(bd);
            return RETURN_ERROR;
        }
    }

    cyl_secs  = s_rdb->heads * s_rdb->sectors;
    /* An MBR entry holds 32-bit sector numbers: a start or end past 2^32
       sectors must not wrap round to the front of the disk. */
    if ((UQUAD)lo_cyl * s_rdb->heads * s_rdb->sectors > 0xFFFFFFFFULL ||
        ((UQUAD)hi_cyl + 1) * s_rdb->heads * s_rdb->sectors > 0x100000000ULL) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_ADDMBR_PAST_END_FMT),
                    (unsigned long)MBR_LastCyl(s_rdb->heads, s_rdb->sectors,
                                               0xFFFFFFFFULL));
        cli_puts(outbuf);
        RDB_FreeCode(s_rdb);
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }
    lba_start = lo_cyl * cyl_secs;
    lba_size  = (hi_cyl - lo_cyl + 1) * cyl_secs;

    /* Block 0 is written at once: ask first, like every other command that
       writes without a separate WRITE step (FORCE answers Y). */
    MBR_TypeName(mtype, typebuf);
    DP_SNPRINTF(outbuf, GS(MSG_CLI_ADDMBR_ASK_FMT), typebuf, lo_cyl, hi_cyl);
    if (!ask_yn(outbuf, force)) {
        cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
        RDB_FreeCode(s_rdb); BlockDev_Close(bd); return RC_DECLINED;
    }

    mbr.parts[slot].present   = TRUE;
    mbr.parts[slot].type      = mtype;
    mbr.parts[slot].active    = active;
    mbr.parts[slot].lba_start = lba_start;
    mbr.parts[slot].lba_size  = lba_size;
    snprintf(mbr.parts[slot].name, 8, "MBR%u", (unsigned)(slot + 1));

    if (!MBR_Write(bd, &mbr)) {
        cli_puts(GS(MSG_CLI_ADDMBR_WRITE_FAIL));
        RDB_FreeCode(s_rdb);
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    MBR_TypeName(mtype, typebuf);
    DP_SNPRINTF(outbuf, GS(MSG_CLI_ADDMBR_ADDED_FMT),
            mbr.parts[slot].name, lo_cyl, hi_cyl,
            typebuf, active ? "Active" : "");
    cli_puts(outbuf);

    RDB_FreeCode(s_rdb);
    BlockDev_Close(bd);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* DELMBR NAME=<MBR1..MBR4>                                           */
/* ------------------------------------------------------------------ */

static LONG cmd_delmbr(const char *devname, ULONG unit, BOOL force,
                       const char *name)
{
    struct BlockDev *bd;
    struct MBRInfo   mbr;
    UBYTE  slot, i;

    if (!name) { cli_puts(GS(MSG_CLI_DELMBR_NEED_NAME)); return RETURN_WARN; }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_OPENING), devname, unit);
    cli_puts(outbuf);
    bd = cli_open_target(devname, unit);
    if (!bd) return RETURN_ERROR;

    memset(&mbr, 0, sizeof(mbr));
    if (!MBR_Read(bd, &mbr) || !mbr.valid) {
        cli_puts(GS(MSG_CLI_DELMBR_NO_MBR));
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    slot = 0xFF;
    for (i = 0; i < MBR_MAX_PARTS; i++) {
        if (str_eq_ci(name, mbr.parts[i].name)) { slot = i; break; }
    }
    if (slot == 0xFF || !mbr.parts[slot].present) {
        DP_SNPRINTF(outbuf, GS(MSG_CLI_DELMBR_NOT_FOUND_FMT), name);
        cli_puts(outbuf);
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    /* Block 0 is written at once: ask first (FORCE answers Y). */
    DP_SNPRINTF(outbuf, GS(MSG_CLI_DELMBR_ASK_FMT), mbr.parts[slot].name,
                (unsigned long)mbr.parts[slot].lba_start,
                (unsigned long)(mbr.parts[slot].lba_start +
                                mbr.parts[slot].lba_size - 1));
    if (!ask_yn(outbuf, force)) {
        cli_puts(GS(MSG_CLI_ABORTED_NO_CHANGES));
        BlockDev_Close(bd); return RC_DECLINED;
    }

    memset(&mbr.parts[slot], 0, sizeof(mbr.parts[slot]));
    snprintf(mbr.parts[slot].name, 8, "MBR%u", (unsigned)(slot + 1));

    if (!MBR_Write(bd, &mbr)) {
        cli_puts(GS(MSG_CLI_DELMBR_WRITE_FAIL));
        BlockDev_Close(bd);
        return RETURN_ERROR;
    }

    DP_SNPRINTF(outbuf, GS(MSG_CLI_DELMBR_DELETED_FMT), name);
    cli_puts(outbuf);
    BlockDev_Close(bd);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* cli_run - parse and dispatch                                        */
/* ------------------------------------------------------------------ */

LONG cli_run(void)
{
    SIPTR args[ARG_COUNT];
    struct RDArgs *rdargs;
    LONG rc = RETURN_OK;
    const char *lone_word = NULL;

    memset(args, 0, sizeof(args));

    rdargs = ReadArgs((STRPTR)CLI_TEMPLATE, args, NULL);
    s_force_all = rdargs ? (BOOL)args[ARG_FORCE] : FALSE;
    if (!rdargs) {
        PrintFault(IoErr(), (STRPTR)"AmiPart");
        return RETURN_ERROR;
    }

    s_nowarning = (BOOL)args[ARG_NOWARNING];
    s_lowchip   = (BOOL)args[ARG_LOWCHIP];

    /* DRYRUN is a switch of the script engine.  Anywhere else it would be
       ignored and the command would run for real - refuse the whole line. */
    if (args[ARG_DRYRUN] && !args[ARG_SCRIPT]) {
        cli_puts(GS(MSG_CLI_DRYRUN_NEEDS_SCRIPT));
        FreeArgs(rdargs);
        return RETURN_ERROR;
    }

    /* A single stray word (it lands in GROW/M, the only multi-word slot)
     * with no DEV= is a device name for the GUI, not a GROW command. */
    {
        STRPTR *gv = (STRPTR *)args[ARG_GROW];
        if (gv && gv[0] && !gv[1] && !args[ARG_DEV])
            lone_word = (const char *)gv[0];
    }

    /* No recognised command -> empty command line, caller opens GUI.
     * NOWARNING is not a command on its own, so it falls through too.
     * CREATE counts as a command on its own (creates the image and exits). */
    if (!args[ARG_LISTDEV] && !args[ARG_INIT]         && !args[ARG_SCRIPT]  &&
        !args[ARG_INFO]    && !args[ARG_SMART]         && !args[ARG_BACKUP] &&
        !args[ARG_RESTORE] && !args[ARG_BACKUPEXT]     && !args[ARG_RESTOREEXT] &&
        !args[ARG_VERIFY]  && !args[ARG_VERIFYEXT]    &&
        !args[ARG_ADDPART] && !args[ARG_ADDFS] && !args[ARG_DELPART] &&
        !args[ARG_CHECK]   && !args[ARG_CREATE]   &&
        !args[ARG_IMAGEOUT] && !args[ARG_IMAGEIN] &&
        (!args[ARG_GROW] || lone_word) &&
        !args[ARG_ZEROPART] && !args[ARG_ADDMBR] && !args[ARG_DELMBR] &&
        !args[ARG_MBRSHARE] && !args[ARG_MBRUNSHARE] &&
        !args[ARG_CLEARRDB] &&
        !args[ARG_SHRINKINFO] && !args[ARG_SHRINK] &&
        !args[ARG_PARTOUT] && !args[ARG_PARTIN] && !args[ARG_PARTCLONE] &&
        !args[ARG_COPYDISK] && !args[ARG_BADBLOCKS] && !args[ARG_MOUNTLIST] &&
        !args[ARG_RESCUE]) {
        /* "AmiPart scsi.device[:unit]" or "AmiPart DEV=scsi.device[:unit]":
         * open the GUI straight on that driver (unit list), or on that
         * unit's partition editor when a unit number is given. */
        const char *spec = lone_word ? lone_word : (const char *)args[ARG_DEV];
        if (spec) {
            const char *c = spec;
            if (!parse_dev(spec, s_start_dev, &s_start_unit)) {
                s_start_dev[0] = '\0';
                cli_puts(GS(MSG_CLI_DEV_FORMAT_BAD));
                FreeArgs(rdargs);
                return RETURN_WARN;
            }
            while (*c && *c != ':') c++;
            s_start_has_unit = (BOOL)(*c == ':' || spec[0] == '/');
        }
        FreeArgs(rdargs);
        return CLI_NO_ARGS;
    }

    /* Whole-line checks, BEFORE any command runs: the commands below execute
     * in a fixed order (CLEARRDB and INIT early), so a mistake found later
     * would be reported only after the disk has been wiped. */
    {
        /* GROW/M is the only multi-word slot, so it also collects every stray
         * word on the line ("DEV scsi.device 3", "INIT NEW MBR").  It must
         * hold exactly <drive> <size>. */
        STRPTR *gv = (STRPTR *)args[ARG_GROW];
        if (gv) {
            const char *bad = NULL;
            BOOL  has_eq = FALSE;
            UWORD n;
            /* ReadArgs consumes KEY=value for every keyword it knows, so a
             * stray word with '=' in it is always a mistyped keyword. */
            for (n = 0; gv[n] && !has_eq; n++) {
                const char *c = (const char *)gv[n];
                while (*c && *c != '=') c++;
                if (*c == '=') { bad = (const char *)gv[n]; has_eq = TRUE; }
            }
            if (!has_eq) {
                for (n = 0; gv[n]; n++) ;
                if (n == 1) bad = (const char *)gv[0];
                else if (n > 2) bad = (const char *)gv[2];
            }
            if (bad) {
                DP_SNPRINTF(outbuf, GS(has_eq ? MSG_CLI_UNKNOWN_ARG_FMT
                                              : MSG_CLI_STRAY_ARG_FMT), bad);
                cli_puts(outbuf);
                FreeArgs(rdargs);
                return RETURN_WARN;
            }
        }
        /* A backup on the same line would be taken AFTER the wipe. */
        if ((args[ARG_INIT] || args[ARG_CLEARRDB]) &&
            (args[ARG_BACKUP] || args[ARG_BACKUPEXT] || args[ARG_IMAGEOUT])) {
            cli_puts(GS(MSG_CLI_SAVE_WITH_WIPE));
            FreeArgs(rdargs);
            return RETURN_WARN;
        }
    }

    s_rdb = (struct RDBInfo *)AllocVec(sizeof(*s_rdb), MEMF_PUBLIC | MEMF_CLEAR);
    if (!s_rdb) {
        cli_puts(GS(MSG_CLI_OUT_OF_MEMORY));
        FreeArgs(rdargs);
        return RETURN_FAIL;
    }

    if (args[ARG_LISTDEV])
        rc = cmd_listdev((BOOL)args[ARG_UNITS]);

    /* CREATE IMAGE=<path> SIZE=<n> - runs first so subsequent commands
     * (INIT, ADDPART, ...) on the same line operate on the new file. */
    if (rc == RETURN_OK && args[ARG_CREATE])
        rc = maybe_create_image(args);

    /* CLEARRDB runs BEFORE INIT/RESTORE/ADDPART so that
     * "CLEARRDB INIT NEW ADDPART ..." on one line blanks the disk first and
     * then builds the new table, not the other way round. */
    if (rc == RETURN_OK && args[ARG_CLEARRDB]) {
        char  devname[64];
        ULONG unit;
        if (!resolve_target(args, devname, &unit))
            rc = RETURN_WARN;
        else
            rc = cmd_clearrdb(devname, unit, (BOOL)args[ARG_FORCE]);
    }

    if (rc == RETURN_OK && args[ARG_INIT]) {
        char  devname[64];
        ULONG unit;
        if (!resolve_target(args, devname, &unit)) {
            rc = RETURN_WARN;
        } else {
            rc = cmd_init(devname, unit,
                          (const char *)args[ARG_INIT],
                          (BOOL)args[ARG_FORCE]);
        }
    }

    if (rc == RETURN_OK && args[ARG_SCRIPT])
        rc = script_run((const char *)args[ARG_SCRIPT],
                        (BOOL)args[ARG_DRYRUN],
                        (BOOL)args[ARG_FORCE]);

    /* Commands that all require a target (DEV or IMAGE) */
    if (rc == RETURN_OK &&
        (args[ARG_INFO]      || args[ARG_SMART]      ||
         args[ARG_BACKUP]    || args[ARG_RESTORE]    ||
         args[ARG_BACKUPEXT] || args[ARG_RESTOREEXT] ||
         args[ARG_VERIFY]    || args[ARG_VERIFYEXT] ||
         args[ARG_ADDPART]   || args[ARG_ADDFS]   ||
         args[ARG_DELPART]   || args[ARG_CHECK]   ||
         args[ARG_IMAGEOUT]  || args[ARG_IMAGEIN]  || args[ARG_GROW] ||
         args[ARG_ZEROPART]  || args[ARG_ADDMBR]  || args[ARG_DELMBR] ||
         args[ARG_MBRSHARE]  || args[ARG_MBRUNSHARE] ||
         args[ARG_SHRINKINFO] || args[ARG_SHRINK] ||
         args[ARG_PARTOUT] || args[ARG_PARTIN] || args[ARG_PARTCLONE] ||
         args[ARG_COPYDISK] || args[ARG_BADBLOCKS] || args[ARG_MOUNTLIST] ||
         args[ARG_RESCUE])) {

        char  devname[64];
        ULONG unit;

        if (!resolve_target(args, devname, &unit)) {
            rc = RETURN_WARN;
        } else {
            BOOL force = (BOOL)args[ARG_FORCE];

            if (args[ARG_INFO])
                rc = cmd_info(devname, unit);

            if (rc == RETURN_OK && args[ARG_SMART])
                rc = cmd_smart(devname, unit);

            if (rc == RETURN_OK && args[ARG_BACKUP])
                rc = cmd_backup(devname, unit,
                                (const char *)args[ARG_BACKUP]);

            if (rc == RETURN_OK && args[ARG_RESTORE])
                rc = cmd_restore(devname, unit,
                                 (const char *)args[ARG_RESTORE], force);

            if (rc == RETURN_OK && args[ARG_BACKUPEXT])
                rc = cmd_backupext(devname, unit,
                                   (const char *)args[ARG_BACKUPEXT]);

            if (rc == RETURN_OK && args[ARG_RESTOREEXT])
                rc = cmd_restoreext(devname, unit,
                                    (const char *)args[ARG_RESTOREEXT], force);

            if (rc == RETURN_OK && args[ARG_ADDFS])
                rc = cmd_addfs(devname, unit, force,
                               (const char *)args[ARG_TYPE],
                               (const char *)args[ARG_FILE],
                               (const char *)args[ARG_VERSION],
                               (const char *)args[ARG_STACKSIZE]);

            if (rc == RETURN_OK && args[ARG_ADDPART])
                s_addpart_mbrshare = (BOOL)(args[ARG_MBRSHARE] != 0),
                rc = cmd_addpart(devname, unit, force,
                                 (const char *)args[ARG_NAME],
                                 (const char *)args[ARG_LOW],
                                 (const char *)args[ARG_HIGH],
                                 (const char *)args[ARG_TYPE],
                                 (const char *)args[ARG_BOOTPRI],
                                 (BOOL)args[ARG_BOOTABLE],
                                 (const char *)args[ARG_VOLNAME],
                                 (BOOL)args[ARG_ENFORCESIZE],
                                 (const char *)args[ARG_BLOCKSIZE],
                                 (const char *)args[ARG_DELDIR],
                                 (BOOL)args[ARG_SAFE],
                                 (const char *)args[ARG_FNSIZE]);

            if (rc == RETURN_OK && args[ARG_GROW]) {
                STRPTR *gv = (STRPTR *)args[ARG_GROW];
                const char *drive = gv && gv[0] ? (const char *)gv[0] : NULL;
                const char *size  = gv && gv[0] && gv[1] ? (const char *)gv[1] : NULL;
                if (!drive || !size)
                    { cli_puts(GS(MSG_SCR_GROW_USAGE)); rc = RETURN_WARN; }
                else
                    rc = cmd_grow(devname, unit, force, drive, size,
                                  (BOOL)args[ARG_NOUNMOUNT]);
            }

            if (rc == RETURN_OK && args[ARG_SHRINKINFO])
                rc = cmd_shrinkinfo(devname, unit,
                                    (const char *)args[ARG_SHRINKINFO]);

            if (rc == RETURN_OK && args[ARG_SHRINK])
                rc = cmd_shrink(devname, unit, force,
                                (const char *)args[ARG_SHRINK],
                                (const char *)args[ARG_SIZE],
                                (BOOL)args[ARG_NOUNMOUNT]);

            if (rc == RETURN_OK && args[ARG_PARTOUT])
                rc = cmd_partout(devname, unit,
                                 (const char *)args[ARG_PARTOUT],
                                 (const char *)args[ARG_FILE]);

            if (rc == RETURN_OK && args[ARG_PARTIN])
                rc = cmd_partin(devname, unit, force,
                                (const char *)args[ARG_PARTIN],
                                (const char *)args[ARG_NAME]);

            if (rc == RETURN_OK && args[ARG_PARTCLONE])
                rc = cmd_partclone(devname, unit, force,
                                   (const char *)args[ARG_PARTCLONE],
                                   (const char *)args[ARG_TO],
                                   (const char *)args[ARG_TODEV]);

            if (rc == RETURN_OK && args[ARG_COPYDISK])
                rc = cmd_copydisk(devname, unit,
                                  (const char *)args[ARG_TODEV], force);

            if (rc == RETURN_OK && args[ARG_BADBLOCKS])
                rc = cmd_badblock(devname, unit);

            if (rc == RETURN_OK && args[ARG_RESCUE])
                rc = cmd_rescue(devname, unit, (BOOL)args[ARG_DEEP],
                                (BOOL)args[ARG_WRITE], force);

            if (rc == RETURN_OK && args[ARG_DELPART])
                rc = cmd_delpart(devname, unit, force,
                                 (const char *)args[ARG_NAME]);

            if (rc == RETURN_OK && args[ARG_ZEROPART])
                rc = cmd_zeropart(devname, unit, force,
                                  (const char *)args[ARG_NAME]);

            if (rc == RETURN_OK && args[ARG_VERIFY])
                rc = cmd_verify(devname, unit, (const char *)args[ARG_VERIFY]);

            if (rc == RETURN_OK && args[ARG_VERIFYEXT])
                rc = cmd_verifyext(devname, unit, (const char *)args[ARG_VERIFYEXT]);

            if (rc == RETURN_OK && args[ARG_CHECK])
                rc = cmd_check(devname, unit);

            if (rc == RETURN_OK && args[ARG_IMAGEOUT])
                rc = cmd_imageout(devname, unit,
                                  (const char *)args[ARG_IMAGEOUT]);

            if (rc == RETURN_OK && args[ARG_IMAGEIN])
                rc = cmd_imagein(devname, unit,
                                 (const char *)args[ARG_IMAGEIN], force);

            if (rc == RETURN_OK && args[ARG_MOUNTLIST])
                rc = cmd_mountlist(devname, unit,
                                   (const char *)args[ARG_MOUNTLIST]);

            if (rc == RETURN_OK && args[ARG_ADDMBR])
                rc = cmd_addmbr(devname, unit, force,
                                (const char *)args[ARG_MBRTYPE],
                                (const char *)args[ARG_STARTCYL],
                                (const char *)args[ARG_ENDCYL],
                                (BOOL)args[ARG_ACTIVE]);

            if (rc == RETURN_OK && args[ARG_DELMBR])
                rc = cmd_delmbr(devname, unit, force,
                                (const char *)args[ARG_NAME]);

            /* MBRSHARE beside ADDPART is that command's switch */
            if (rc == RETURN_OK && args[ARG_MBRSHARE] && !args[ARG_ADDPART])
                rc = cmd_mbrshare(devname, unit, force,
                                  (const char *)args[ARG_NAME],
                                  (const char *)args[ARG_MBRTYPE], TRUE);

            if (rc == RETURN_OK && args[ARG_MBRUNSHARE])
                rc = cmd_mbrshare(devname, unit, force,
                                  (const char *)args[ARG_NAME], NULL, FALSE);
        }
    }

    FreeArgs(rdargs);
    FreeVec(s_rdb); s_rdb = NULL;
    return rc;
}
