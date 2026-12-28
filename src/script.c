/*
 * script.c - AmiPart script engine.
 *
 * Reads a text file and executes commands one line at a time.
 * All partition/filesystem changes are held in memory; only WRITE
 * commits them to the device.
 *
 * Commands:
 *   OPEN <device> <unit>
 *   INIT NEW [MBR] | NEWGEO
 *   ADDPART NAME=<n> LOW=<cyl|size> HIGH=<cyl> [TYPE=<t>] [BOOTPRI=<n>] [BOOTABLE]
 *           [VOLNAME=<label>]   ; VOLNAME quick-formats the partition after
 *                               ; WRITE (device only); omit/empty = no format
 *   DELPART NAME=<n>
 *   ADDMBR TYPE=<t> START=<cyl> END=<cyl|+size> [ACTIVE]
 *           ; Types: FAT32 FAT32LBA FAT16 LINUX LINUXSWAP
 *           ; Written at once on a disk that has its MBR; after
 *           ; INIT NEW MBR they wait for WRITE.
 *   DELMBR NAME=<MBR1..MBR4>
 *   MBRSHARE NAME=<n> [TYPE=<t>] ; list an Amiga partition in the PC
 *           ; partition table as well (same blocks); WRITE keeps the two
 *           ; entries in step from then on.  ADDPART ... MBRSHARE does it
 *           ; for a new partition.
 *   MBRUNSHARE NAME=<n>         ; take it out of the PC table again
 *   CHECKRDB
 *   VERIFYRDB FILE=<path>
 *   VERIFYEXT FILE=<path>
 *   PARTCLONE <src> TO=<dst> [TODEV=<device>:<unit>]
 *   BACKUP FILE=<path>          ; save the RDSK block to a file
 *   RESTORE FILE=<path>         ; write a single-block backup (RDSK) back to its block
 *   BACKUPEXT FILE=<path>       ; save all RDB blocks (ERDB format)
 *   RESTOREEXT FILE=<path>      ; restore all RDB blocks from an ERDB file
 *   ADDFS TYPE=<t> [VERSION=<hex>] [FILE=<path>] [STACKSIZE=<n>]
 *   RESCUE [DEEP] [REPORT]      ; scan for lost partitions, merge into memory
 *   WRITE
 *   INFO
 *   CLOSE
 *
 * Lines beginning with # or ; are comments.  Blank lines are ignored.
 * TYPE accepts: DOS/PFS/PDS/SFS/AFS + digit (any case), or 0x / $ and exactly
 * 8 hex digits (Arg_DosType).
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include "clib.h"
#include "locale_support.h"
#include "rdb.h"
#include "rdbbe.h"
#include "mbr.h"
#include "clearrdb.h"
#include "partmove.h"
#include "imagecopy.h"
#include "mountlist.h"
#include "quickformat.h"
#include "nativefmt.h"
#include "ffsresize.h"
#include "sfsresize.h"
#include "pfsresize.h"
#include "shrinkinfo.h"
#include "partclone.h"
#include "rescue.h"
#include "script.h"

extern struct ExecBase   *SysBase;
extern struct DosLibrary *DOSBase;

/* ------------------------------------------------------------------ */
/* Script state                                                        */
/* ------------------------------------------------------------------ */

struct ScriptState {
    struct BlockDev *bd;         /* open device, or NULL                 */
    struct RDBInfo   rdb;        /* in-memory RDB modified by commands   */
    BOOL             rdb_ready;  /* TRUE after OPEN or INIT NEW          */
    BOOL             dirty;      /* TRUE when changes not yet written    */
    BOOL             force;      /* suppress overwrite warnings          */
    BOOL             dryrun;     /* suppress actual disk writes          */
    /* Names of partitions deleted since the last WRITE, to unmount after it. */
    char             unmount_names[MAX_PARTITIONS][32];
    /* ...and the device blocks each had (first, last; last < first =
       unknown): the DOS device is looked up by these, so a new partition
       re-using the name does not hide it. */
    UQUAD            unmount_first[MAX_PARTITIONS];
    UQUAD            unmount_last[MAX_PARTITIONS];
    UWORD            unmount_count;
    struct MBRInfo   s_mbr;          /* in-memory MBR (block 0)              */
    /* ADDMBR/DELMBR after INIT NEW MBR but before WRITE: the MBR is not on
       disk yet, so the entries wait in s_mbr and go out with the WRITE. */
    BOOL             mbr_parts_pending;
};

/* ~16 KB (holds an RDBInfo); allocated for the life of script_run() so it
   is not resident while the GUI runs. */
static struct ScriptState *s_st;
static char s_line[256];             /* raw line from file               */
static char s_msg[512];              /* general formatting buffer        */
/* GROW / SHRINK failure: the engine's message (up to ENGINE_ERRBUF_SIZE)
   and the line it is printed in - sized so that nothing is cut */
static char s_diag[ENGINE_ERRBUF_SIZE];
static char s_diagout[ENGINE_ERRBUF_SIZE + 160];
static BOOL sc_read_rdb(struct BlockDev *bd, struct RDBInfo *rdb);   /* RDB_Read + damaged-chain warning */
static BOOL sc_write_rdb(struct BlockDev *bd, struct RDBInfo *rdb);  /* RDB_Write + refusal message */
static char s_ebuf[256];             /* used only inside sc_err/sc_warn  */

/* ------------------------------------------------------------------ */
/* Output helpers                                                      */
/* ------------------------------------------------------------------ */

static void sc_puts(const char *s) { PutStr((CONST_STRPTR)s); }

static void sc_err(ULONG ln, const char *msg)
{
    DP_SNPRINTF(s_ebuf, GS(MSG_SCR_ERROR_LINE_FMT), ln, msg);
    sc_puts(s_ebuf);
}

static void sc_warn(ULONG ln, const char *msg)
{
    DP_SNPRINTF(s_ebuf, GS(MSG_SCR_WARNING_LINE_FMT), ln, msg);
    sc_puts(s_ebuf);
}

/*
 * sc_ask_yn - ask a Y/N question during script execution.
 *
 * With force=TRUE: prints question with "[Y]" and returns TRUE.
 * With force=FALSE: prompts interactively; returns TRUE only for Y/y.
 */
static BOOL sc_ask_yn(const char *question)
{
    LONG c, first = -1;

    if (s_st->force) {
        DP_SNPRINTF(s_ebuf, GS(MSG_SCR_YN_FORCE_FMT), question);
        sc_puts(s_ebuf);
        return TRUE;
    }

    DP_SNPRINTF(s_ebuf, GS(MSG_SCR_YN_PROMPT_FMT), question);
    sc_puts(s_ebuf);
    Flush(Output());

    /* one whole line per question (answers may come from a pipe); end of
       input counts as N */
    for (;;) {
        c = FGetC(Input());
        if (c < 0 || c == '\n') break;
        if (first < 0 && c != ' ' && c != '\t' && c != '\r') first = c;
    }
    return (BOOL)(first == 'Y' || first == 'y');
}

/* Commands that overwrite disk contents at once - not at WRITE - ask first,
   like their command-line twins (FORCE answers Y).  FALSE = do not proceed. */
static BOOL sc_confirm_now(const char *cmd);

/* ADDMBR / DELMBR on a disk that has its MBR write block 0 at once: ask
   first, like sc_confirm_now (FORCE answers Y).  FALSE = do not proceed. */
static BOOL sc_confirm_mbr_now(const char *cmd)
{
    static char q[160];
    DP_SNPRINTF(q, GS(MSG_SCR_MBR_NOW_ASK_FMT), cmd);
    if (sc_ask_yn(q)) return TRUE;
    sc_puts(GS(MSG_SCR_ABORTED));
    return FALSE;
}

static BOOL sc_confirm_now(const char *cmd)
{
    static char q[160];
    DP_SNPRINTF(q, GS(MSG_SCR_DESTROY_NOW_ASK_FMT), cmd);
    if (sc_ask_yn(q)) return TRUE;
    sc_puts(GS(MSG_SCR_ABORTED));
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Line reader                                                         */
/* ------------------------------------------------------------------ */

/* *toolong is set when the line did not fit buf: the rest is NOT kept, and
   the caller must not run a line it has only part of.  A comment (# or ;
   where a word would start, outside double quotes - the rule of tokenize)
   is not put into buf and does not count towards the length. */
static BOOL read_line(BPTR fh, char *buf, UWORD bufsz, BOOL *eof, BOOL *toolong)
{
    UWORD i = 0;
    LONG  c;
    BOOL  any = FALSE, comment = FALSE, quote = FALSE, esc = FALSE, start = TRUE;
    *eof = FALSE;
    *toolong = FALSE;
    for (;;) {
        c = FGetC(fh);
        if (c < 0) { *eof = TRUE; break; }
        any = TRUE;
        if (c == '\n') break;
        if (c == '\r') continue;
        if (comment) continue;
        if (!quote && start && (c == '#' || c == ';')) { comment = TRUE; continue; }
        if (esc)                     esc = FALSE;       /* *" or ** in quotes */
        else if (c == '"')           quote = (BOOL)!quote;
        else if (quote && c == '*')  esc = TRUE;
        start = (BOOL)(!quote && (c == ' ' || c == '\t'));
        if (i < (UWORD)(bufsz - 1)) buf[i++] = (char)c;
        else *toolong = TRUE;
    }
    buf[i] = '\0';
    return (BOOL)(any || !*eof);
}

/* ------------------------------------------------------------------ */
/* Tokenizer                                                           */
/* ------------------------------------------------------------------ */

#define MAX_TOKENS 16
#define TOKENS_OVERFLOW 0xFFFF      /* tokenize: more than MAX_TOKENS words */
#define TOKENS_BADQUOTE 0xFFFE      /* tokenize: a " without its partner    */

/*
 * Split line into whitespace-delimited tokens in-place.
 * Stops at # or ; (comment).  Returns token count, or TOKENS_OVERFLOW when
 * the line has more words than fit (it is then not to be run: the words
 * left out could be the ones that matter).
 * Double quotes, as on the command line (ReadArgs): what is between them
 * belongs to the word, spaces, # and ; included, and the quotes themselves
 * are removed (NAME="DH3" is NAME=DH3, VOLNAME="My Disk" is one word).
 * Inside quotes *" is a quote character and ** a star.  A quote that is
 * not closed gives TOKENS_BADQUOTE.
 * tokens[0] is the command name.
 */
static UWORD tokenize(char *line, char **tokens)
{
    UWORD count = 0;
    char *p     = line;
    while (*p == ' ' || *p == '\t') p++;
    while (*p) {
        BOOL  quote = FALSE;
        char *w;
        if (*p == '#' || *p == ';') break;
        if (count >= MAX_TOKENS) return TOKENS_OVERFLOW;
        tokens[count++] = w = p;
        while (*p && (quote || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') { quote = (BOOL)!quote; p++; continue; }
            if (quote && *p == '*' && (p[1] == '"' || p[1] == '*')) p++;
            *w++ = *p++;
        }
        if (quote) return TOKENS_BADQUOTE;
        if (*p) p++;                    /* the separator */
        *w = '\0';                      /* w is never past it */
        while (*p == ' ' || *p == '\t') p++;
    }
    return count;
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static BOOL ci_eq(const char *a, const char *b)
{
    for (;;) {
        char ca = *a++, cb = *b++;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb)   return FALSE;
        if (ca == '\0') return TRUE;
    }
}

/* Find "KEY=value" in tokens[1..ntok-1].  Key match is case-insensitive. */
static const char *kwarg(char **tok, UWORD ntok, const char *key)
{
    UWORD klen = (UWORD)strlen(key);
    UWORD i;
    for (i = 1; i < ntok; i++) {
        UWORD j;
        BOOL  ok = TRUE;
        for (j = 0; j < klen; j++) {
            char ta = tok[i][j], kb = key[j];
            if (ta >= 'a' && ta <= 'z') ta -= 32;
            if (kb >= 'a' && kb <= 'z') kb -= 32;
            if (ta != kb) { ok = FALSE; break; }
        }
        if (ok && tok[i][klen] == '=') return tok[i] + klen + 1;
    }
    return NULL;
}

/* TRUE if any token[1..] equals flag (case-insensitive, no = needed) */
static BOOL has_flag(char **tok, UWORD ntok, const char *flag)
{
    UWORD i;
    for (i = 1; i < ntok; i++)
        if (ci_eq(tok[i], flag)) return TRUE;
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Shared argument parsers (see script.h) - also used by cli.c          */
/* ------------------------------------------------------------------ */

BOOL Arg_Dec(const char *s, ULONG *out)
{
    UQUAD v = 0;
    const char *p = s;
    if (!p || *p < '0' || *p > '9') return FALSE;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (UQUAD)(*p++ - '0');
        if (v > 0xFFFFFFFFULL) return FALSE;     /* also stops a 64-bit wrap */
    }
    if (*p != '\0') return FALSE;
    *out = (ULONG)v;
    return TRUE;
}

BOOL Arg_Range(const char *s, LONG lo, LONG hi, LONG *out)
{
    BOOL  neg = FALSE;
    ULONG mag;
    LONG  v;
    if (!s) return FALSE;
    if (*s == '-') { neg = TRUE; s++; }
    else if (*s == '+') s++;
    if (!Arg_Dec(s, &mag) || mag > 0x7FFFFFFFUL) return FALSE;
    v = neg ? -(LONG)mag : (LONG)mag;
    if (v < lo || v > hi) return FALSE;
    *out = v;
    return TRUE;
}

/* exactly `mind`..`maxd` hex digits and nothing else */
static BOOL arg_hex(const char *s, UWORD mind, UWORD maxd, ULONG *out)
{
    ULONG v = 0;
    UWORD n = 0;
    for (; *s; s++, n++) {
        char c = *s;
        ULONG dgt;
        if      (c >= '0' && c <= '9') dgt = (ULONG)(c - '0');
        else if (c >= 'A' && c <= 'F') dgt = (ULONG)(c - 'A' + 10);
        else if (c >= 'a' && c <= 'f') dgt = (ULONG)(c - 'a' + 10);
        else return FALSE;
        if (n >= maxd) return FALSE;
        v = (v << 4) | dgt;
    }
    if (n < mind) return FALSE;
    *out = v;
    return TRUE;
}

BOOL Arg_DosType(const char *s, ULONG *out)
{
    static const char known[][4] = { "DOS", "PFS", "PDS", "SFS", "AFS" };
    char  up[3];
    UWORD i;

    if (!s || !s[0]) return FALSE;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) return arg_hex(s + 2, 8, 8, out);
    if (s[0] == '$')                                 return arg_hex(s + 1, 8, 8, out);

    /* three printable ASCII characters and one digit */
    if (strlen(s) != 4 || s[3] < '0' || s[3] > '9') return FALSE;
    for (i = 0; i < 3; i++) {
        char c = s[i];
        if (c < 0x21 || c > 0x7E) return FALSE;
        if (c >= 'a' && c <= 'z') c -= 32;
        up[i] = c;
    }
    /* the well-known names in any case, in their upper-case form ... */
    for (i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (up[0] == known[i][0] && up[1] == known[i][1] && up[2] == known[i][2]) {
            *out = ((ULONG)(UBYTE)up[0] << 24) | ((ULONG)(UBYTE)up[1] << 16)
                 | ((ULONG)(UBYTE)up[2] <<  8) | (ULONG)(s[3] - '0');
            return TRUE;
        }
    }
    /* ... every other name as typed (FAT1, MSD0, muF1, CD01) */
    *out = ((ULONG)(UBYTE)s[0] << 24) | ((ULONG)(UBYTE)s[1] << 16)
         | ((ULONG)(UBYTE)s[2] <<  8) | (ULONG)(s[3] - '0');
    return TRUE;
}

BOOL Arg_Version(const char *s, ULONG *out)
{
    if (!s || !s[0]) return FALSE;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) return arg_hex(s + 2, 1, 8, out);
    if (s[0] == '$')                                 return arg_hex(s + 1, 1, 8, out);
    return Arg_Dec(s, out);
}

BOOL Arg_SizeBytes(const char *s, UQUAD *out)
{
    UQUAD val = 0, mul = 1;
    if (!s || *s < '0' || *s > '9') return FALSE;
    while (*s >= '0' && *s <= '9') {
        UQUAD d = (UQUAD)(*s++ - '0');
        if (val > (0xFFFFFFFFFFFFFFFFULL - d) / 10) return FALSE;   /* would wrap */
        val = val * 10 + d;
    }
    if      (*s == 'K' || *s == 'k') { mul = 1024ULL; s++; }
    else if (*s == 'M' || *s == 'm') { mul = 1024ULL * 1024ULL; s++; }
    else if (*s == 'G' || *s == 'g') { mul = 1024ULL * 1024ULL * 1024ULL; s++; }
    /* Anything left over ("1.5G", "4OM", "10MB") is a typo, not a size. */
    if (*s) return FALSE;
    if (val > 0xFFFFFFFFFFFFFFFFULL / mul) return FALSE;            /* would wrap */
    *out = val * mul;
    return TRUE;
}

BOOL Arg_LowCyl(const char *s, ULONG heads, ULONG sectors, ULONG *out)
{
    const char *p = s;
    UQUAD bytes, cylsize, cyl;

    if (!p || *p < '0' || *p > '9') return FALSE;
    while (*p >= '0' && *p <= '9') p++;
    if (*p == '\0') return Arg_Dec(s, out);      /* bare number: a cylinder */
    if (!Arg_SizeBytes(s, &bytes)) return FALSE;
    cylsize = (UQUAD)heads * sectors * 512UL;
    if (cylsize == 0) return FALSE;
    cyl = bytes / cylsize;
    if (cyl > 0xFFFFFFFFULL) return FALSE;       /* never truncate to 32 bits */
    *out = (ULONG)cyl;
    return TRUE;
}

BOOL Arg_HighCyl(const char *s, ULONG low, ULONG hi_cyl,
                 ULONG heads, ULONG sectors, ULONG *out)
{
    if (!s) return FALSE;
    if ((s[0] == 'E' || s[0] == 'e') && (s[1] == 'N' || s[1] == 'n') &&
        (s[2] == 'D' || s[2] == 'd') && s[3] == '\0') {
        *out = hi_cyl;
        return TRUE;
    }
    if (s[0] == '+') {
        UQUAD bytes, cyls;
        if (!Arg_SizeBytes(s + 1, &bytes)) return FALSE;
        if (heads == 0 || sectors == 0) return FALSE;
        cyls = bytes / ((UQUAD)heads * sectors * 512UL);
        if (cyls == 0) return FALSE;
        /* low + cyls - 1 must stay a 32-bit cylinder number */
        if (cyls - 1 > (UQUAD)(0xFFFFFFFFUL - low)) return FALSE;
        *out = low + (ULONG)(cyls - 1);
        return TRUE;
    }
    return Arg_Dec(s, out);
}

/*
 * parse_low - parse LOW= value.
 *   NEXT      -> first free cylinder after the last existing partition
 *   NNN[KMG]  -> byte offset converted to the cylinder containing it
 *   <n>       -> literal cylinder number
 */
/* Strict decimal parse: the whole token must be 1+ digits with no trailing
   junk, and fit in 32 bits.  Stops a typo like "1O24" parsing silently as 1. */
static BOOL parse_dec_strict(const char *s, ULONG *out)
{
    return Arg_Dec(s, out);
}

static BOOL parse_low(const char *s, struct RDBInfo *rdb,
                      const struct MBRInfo *mbr, ULONG *out)
{
    if (ci_eq(s, "START")) {
        /* First free cylinder from lo_cyl, skipping any existing partitions */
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
    if (ci_eq(s, "NEXT")) {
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

/*
 * parse_high - parse HIGH= value.
 *   END       -> hi_cyl (last usable cylinder on disk)
 *   +NNN[KMG] -> LOW + cylinders_for_NNN - 1
 *   <n>       -> literal cylinder number
 *
 * Returns FALSE if the value is invalid (e.g. +size too small for 1 cyl).
 */
static BOOL parse_high(const char *s, ULONG low, ULONG hi_cyl,
                       ULONG heads, ULONG sectors, ULONG *out)
{
    return Arg_HighCyl(s, low, hi_cyl, heads, sectors, out);
}

/* parse_size_bytes - accept a bare number or n[KMG] suffix as a byte count.
 * Returns 0 on failure (since 0-byte images are also invalid). */
static UQUAD parse_size_bytes(const char *s)
{
    UQUAD val;
    /* Junk ("1.5G", "4OM", "10MB") or a number too large for 64 bits: the
       callers treat 0 as "bad size" rather than act on part of it. */
    return Arg_SizeBytes(s, &val) ? val : 0;
}

/* valid_block_size - TRUE for a power of two in [512, 32768].
 * RDB stores it as DE_SIZEBLOCK = block_size/4. */
static BOOL valid_block_size(ULONG n)
{
    return (n >= 512 && n <= 32768 && (n & (n - 1)) == 0);
}

/* Shared post-open: print size + RDB summary, set s_st bookkeeping. */
/* Per-disk state that must not outlive the disk it was collected for: MBR
   entries queued for WRITE (after INIT NEW MBR), the in-memory MBR, and the
   list of deleted partitions to unmount after the next WRITE. */
static void sc_forget_disk(void)
{
    s_st->mbr_parts_pending = FALSE;
    s_st->unmount_count     = 0;
    memset(&s_st->s_mbr, 0, sizeof(s_st->s_mbr));
}

static void open_finish(ULONG ln)
{
    char szbuf[20];
    (void)ln;

    FormatSize(s_st->bd->total_bytes, szbuf);
    if (s_st->bd->disk_brand[0])
        DP_SNPRINTF(s_msg, GS(MSG_SCR_OPEN_BRAND_SIZE_FMT), s_st->bd->disk_brand, szbuf);
    else
        DP_SNPRINTF(s_msg, GS(MSG_SCR_OPEN_SIZE_FMT), szbuf);
    sc_puts(s_msg);

    memset(&s_st->rdb, 0, sizeof(s_st->rdb));
    if (sc_read_rdb(s_st->bd, &s_st->rdb) && s_st->rdb.valid) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_EXISTING_RDB_FMT),
                (ULONG)s_st->rdb.cylinders,
                (unsigned)s_st->rdb.num_parts,
                (unsigned)s_st->rdb.num_fs);
        sc_puts(s_msg);
    } else {
        sc_puts(GS(MSG_SCR_NO_RDB_FOUND));
        s_st->rdb.valid = FALSE;
    }

    s_st->rdb_ready = TRUE;
    s_st->dirty     = FALSE;

    sc_forget_disk();                 /* nothing carries over from another disk */
    if (!MBR_Read(s_st->bd, &s_st->s_mbr))
        memset(&s_st->s_mbr, 0, sizeof(s_st->s_mbr));
    /* entries that are the PC side of an Amiga partition follow it; WRITE
       works from this copy of block 0's table and keeps it current */
    MBR_MarkMirrors(&s_st->s_mbr, &s_st->rdb);
    s_st->bd->mbr_stage = &s_st->s_mbr;
}

/* Close any currently-open device before a fresh OPEN/CREATE. */
static void open_close_existing(ULONG ln)
{
    if (s_st->bd) {
        if (s_st->dirty)
            sc_warn(ln, GS(MSG_SCR_PREV_UNSAVED));
        RDB_FreeCode(&s_st->rdb);
        BlockDev_Close(s_st->bd);
        s_st->bd = NULL; s_st->rdb_ready = FALSE; s_st->dirty = FALSE;
        sc_forget_disk();
    }
}

/* ------------------------------------------------------------------ */
/* OPEN                                                                */
/*   OPEN <device> <unit>     - exec.device backend                   */
/*   OPEN FILE   <path>       - image file backend                    */
/* ------------------------------------------------------------------ */

/* RDB_Read + truncated-chain warning (rdb.h chain_truncated); FORCE
   acknowledges it so WRITE is allowed to drop the unreadable entries. */
static BOOL sc_read_rdb(struct BlockDev *bd, struct RDBInfo *rdb)
{
    BOOL ok = RDB_Read(bd, rdb);
    if (bd->rdb_block_bytes_bad) {
        /* an RDSK that does not say 512-byte blocks: read as 512 (rdb.c) */
        DP_SNPRINTF(s_msg, GS(MSG_CLI_BLOCKBYTES_FMT),
                    (unsigned long)bd->rdb_block_bytes_blk,
                    (unsigned long)(bd->rdb_block_bytes_bad == 0xFFFFFFFFUL
                                    ? 0 : bd->rdb_block_bytes_bad));
        sc_puts(s_msg);
    }
    if (rdb->read_nomem) {
        /* short of memory: an incomplete table is not worked on (rdb.h) */
        sc_puts(GS(MSG_CLI_RDB_NOMEM));
        return FALSE;
    }
    if (ok && rdb->valid && rdb->chain_truncated) {
        if (rdb->chain_trunc_reason == RDB_TRUNC_DRIVEINIT)
            DP_SNPRINTF(s_msg, GS(MSG_CLI_DRIVEINIT_WARN_FMT),
                        (unsigned long)rdb->chain_trunc_block);
        else
        DP_SNPRINTF(s_msg, GS(MSG_CLI_TRUNC_WARN_FMT),
                    (unsigned long)rdb->chain_trunc_block,
                    RDB_TruncReasonStr(rdb->chain_trunc_reason));
        sc_puts(s_msg);
        rdb->allow_truncated_write = s_st->force;
    }
    return ok;
}
/* Warn when pi, ending at new_hi, is a boot partition Kickstart 3.1 and older
   may not start from (rdb.h RDB_BootLimit) - unless it already was one. */
static void sc_boot_limit(struct PartInfo *pi, ULONG new_hi, BOOL is_new)
{
    ULONG old_hi = pi->high_cyl;
    BOOL  was = (BOOL)(!is_new && RDB_BootLimit(&s_st->rdb, pi));
    const char *lim;
    pi->high_cyl = new_hi;
    lim = RDB_BootLimit(&s_st->rdb, pi);
    pi->high_cyl = old_hi;
    if (!lim || was) return;
    DP_SNPRINTF(s_msg, GS(MSG_BOOTLIM_CLI_FMT), pi->drive_name, lim);
    sc_puts(s_msg);
}

/* GROW / SHRINK change the filesystem first and write the table after.
   Apply RDB_Write's own rules to the NEW table before anything is touched,
   so one that would be refused (overlap, range, metadata room, damaged
   chain) stops the command while filesystem and table still agree. */
static BOOL sc_resize_precheck(struct PartInfo *pi, ULONG new_hi)
{
    static char why[256];
    ULONG old_hi = pi->high_cyl;
    BOOL  ok;

    pi->high_cyl = new_hi;
    ok = RDB_WriteCheck(s_st->bd, &s_st->rdb);
    why[0] = '\0';
    if (!ok) {
        if (s_st->bd->last_write_refused_trunc) {
            strncpy(why, GS(RDB_IS_DRIVEINIT(&s_st->rdb)
                            ? MSG_CLI_DRIVEINIT_REFUSED : MSG_CLI_TRUNC_REFUSED),
                    sizeof(why) - 1);
            why[sizeof(why) - 1] = '\0';
        } else
            RDB_WriteFailText(s_st->bd, &s_st->rdb, why, sizeof(why));
    }
    pi->high_cyl = old_hi;
    if (!ok) {
        DP_SNPRINTF(s_msg, GS(MSG_RESIZE_PRECHECK_FMT), why);
        sc_puts(s_msg);
    }
    return ok;
}

static BOOL sc_write_rdb(struct BlockDev *bd, struct RDBInfo *rdb)
{
    BOOL ok = RDB_Write(bd, rdb);
    if (ok && bd->last_write_badb_lost) {
        static char lost[256];
        DP_SNPRINTF(lost, GS(MSG_CLI_BADB_LOST_FMT),
                    (unsigned long)bd->last_write_badb_lost);
        sc_puts(lost);
    }
    if (!ok) {
        if (bd->last_write_refused_trunc)
            sc_puts(GS(RDB_IS_DRIVEINIT(rdb) ? MSG_CLI_DRIVEINIT_REFUSED
                                             : MSG_CLI_TRUNC_REFUSED));
        else {
            static char why[256];
            RDB_WriteFailText(bd, rdb, why, sizeof(why));
            if (why[0]) sc_puts(why);
        }
    } else if (s_st->mbr_parts_pending && !rdb->mbr_init_pending) {
        /* RDB_Write has just created the empty MBR; add the entries that
           were queued by ADDMBR/DELMBR since INIT NEW MBR. */
        if (!MBR_Write(bd, &s_st->s_mbr)) {
            sc_puts(GS(MSG_SCR_ADDMBR_WRITE_FAIL));
            sc_puts("\n");
            ok = FALSE;
        } else {
            s_st->mbr_parts_pending = FALSE;
        }
    }
    return ok;
}

static LONG do_open(ULONG ln, char **tok, UWORD ntok)
{
    /* OPEN FILE <path> form */
    if (ntok >= 3 && ci_eq(tok[1], "FILE")) {
        const char *path = tok[2];
        open_close_existing(ln);
        DP_SNPRINTF(s_msg, GS(MSG_SCR_OPENING_IMAGE_FMT), path);
        sc_puts(s_msg);
        s_st->bd = BlockDev_OpenFile(path);
        if (!s_st->bd) { sc_err(ln, GS(MSG_SCR_CANNOT_OPEN_IMAGE)); return RETURN_ERROR; }
        open_finish(ln);
        return RETURN_OK;
    }

    if (ntok < 3) {
        sc_err(ln, GS(MSG_SCR_OPEN_USAGE));
        return RETURN_ERROR;
    }

    {
        const char *devname = tok[1];
        ULONG unit;

        /* A mistyped unit (e.g. "foo") must not silently become unit 0,
           which is usually the boot disk. */
        if (!parse_dec_strict(tok[2], &unit)) {
            sc_err(ln, GS(MSG_SCR_OPEN_USAGE));
            return RETURN_ERROR;
        }

        open_close_existing(ln);

        DP_SNPRINTF(s_msg, GS(MSG_SCR_OPENING_DEV_FMT), devname, unit);
        sc_puts(s_msg);

        s_st->bd = BlockDev_Open(devname, unit);
        if (!s_st->bd) { sc_err(ln, GS(MSG_SCR_CANNOT_OPEN_DEV)); return RETURN_ERROR; }
        if (!BlockDev_IsHardDisk(s_st->bd)) {
            ULONG devtype = s_st->bd->device_type;
            BlockDev_Close(s_st->bd);
            s_st->bd = NULL;
            DP_SNPRINTF(s_msg, GS(MSG_SCR_NOT_A_HARDDISK), devtype);
            sc_err(ln, s_msg);
            return RETURN_ERROR;
        }
        open_finish(ln);
        return RETURN_OK;
    }
}

/* ------------------------------------------------------------------ */
/* CREATE                                                              */
/*   CREATE FILE <path> SIZE=<n>[K|M|G]                                */
/* Creates a new image file of the given size and opens it.            */
/* ------------------------------------------------------------------ */

static LONG do_create(ULONG ln, char **tok, UWORD ntok)
{
    const char *path;
    const char *sz_s;
    UQUAD       size_bytes;
    char        szbuf[20];

    if (ntok < 3 || !ci_eq(tok[1], "FILE")) {
        sc_err(ln, GS(MSG_SCR_CREATE_USAGE));
        return RETURN_ERROR;
    }
    path = tok[2];

    sz_s = kwarg(tok, ntok, "SIZE");
    if (!sz_s) { sc_err(ln, GS(MSG_SCR_CREATE_NEED_SIZE)); return RETURN_ERROR; }
    size_bytes = parse_size_bytes(sz_s);
    if (size_bytes < 512) {
        sc_err(ln, GS(MSG_SCR_CREATE_SIZE_MIN));
        return RETURN_ERROR;
    }
    /* dos.library Seek is signed 32-bit. */
#ifndef AMIPART_HOST   /* the host uses 64-bit file I/O - no 2 GB cap */
    if (size_bytes > (UQUAD)0x7FFFFE00UL) {
        sc_err(ln, GS(MSG_SCR_CREATE_SIZE_MAX));
        return RETURN_ERROR;
    }
#endif

    open_close_existing(ln);

    FormatSize(size_bytes, szbuf);
    DP_SNPRINTF(s_msg, GS(MSG_SCR_CREATING_IMAGE_FMT), path, szbuf);
    sc_puts(s_msg);

    /* CREATE erases an existing file.  A dry run must not: it carries on
       with the file as it is (a file that does not exist yet is created, the
       rest of the dry run needs something to open). */
    if (s_st->dryrun) {
        BPTR probe = Open((UBYTE *)path, MODE_OLDFILE);
        if (probe) {
            Close(probe);
            DP_SNPRINTF(s_msg, GS(MSG_SCR_CREATE_EXISTS_DRYRUN_FMT), path);
            sc_puts(s_msg);
            s_st->bd = BlockDev_OpenFile(path);
            if (!s_st->bd) { sc_err(ln, GS(MSG_SCR_CANNOT_OPEN_IMAGE)); return RETURN_ERROR; }
            open_finish(ln);
            return RETURN_OK;
        }
    }

    s_st->bd = BlockDev_CreateFile(path, size_bytes);
    if (!s_st->bd) { sc_err(ln, GS(MSG_SCR_CANNOT_CREATE_IMAGE)); return RETURN_ERROR; }
    open_finish(ln);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* INIT NEW / NEWGEO                                                   */
/* ------------------------------------------------------------------ */

static LONG do_init(ULONG ln, char **tok, UWORD ntok)
{
    if (ntok < 2) { sc_err(ln, GS(MSG_SCR_INIT_USAGE)); return RETURN_ERROR; }
    if (!s_st->bd) { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }

    /* ---- NEW ---- */
    if (ci_eq(tok[1], "NEW")) {
        ULONG cyls, heads, sects;
        char  szbuf[20];
        BOOL  pc_loss;

        /* The whole table is replaced: DOS devices mounted from this disk
           keep the old layout.  Same refusal (and FORCE) as CLEARRDB. */
        { char mn[160];
          if (MountedPartitionsOnDevice(s_st->bd, mn, sizeof(mn))) {
              DP_SNPRINTF(s_msg, GS(MSG_CLI_DST_MOUNTED_FMT), s_st->bd->devname,
                          (unsigned long)s_st->bd->unit, mn);
              sc_puts(s_msg);
              if (!s_st->force) { sc_err(ln, GS(MSG_CLI_DST_MOUNTED_REFUSED)); return RETURN_ERROR; }
          } }

        pc_loss = MBR_LossWarning(s_st->bd, s_msg, sizeof(s_msg));
        if (pc_loss) sc_puts(s_msg);
        if (pc_loss && !s_st->rdb.valid && !s_st->dryrun &&
            !sc_ask_yn(GS(MSG_CLI_INIT_Q_NEW))) {
            sc_puts(GS(MSG_SCR_ABORTED));
            return RETURN_ERROR;
        }
        if (s_st->rdb.valid) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_INIT_EXISTING_RDB_FMT),
                    ln, (ULONG)s_st->rdb.cylinders,
                    (unsigned)s_st->rdb.num_parts);
            sc_puts(s_msg);
            /* DRYRUN writes nothing: no question (it would stop an
               unattended check of the script) */
            if (!s_st->dryrun && !sc_ask_yn(GS(MSG_SCR_INIT_DESTROY_ASK))) {
                sc_puts(GS(MSG_SCR_ABORTED));
                return RETURN_ERROR;
            }
        }
        RDB_FreeCode(&s_st->rdb);

        if (!BlockDev_GetGeometry(s_st->bd, &cyls, &heads, &sects))
            { sc_err(ln, GS(MSG_SCR_CANNOT_READ_GEO)); return RETURN_ERROR; }

        RDB_InitFresh(&s_st->rdb, cyls, heads, sects);
        s_st->dirty = TRUE;

        {
            UQUAD total = (UQUAD)cyls * heads * sects * 512UL;
            FormatSize(total, szbuf);
            DP_SNPRINTF(s_msg, GS(MSG_SCR_RDB_INIT_FMT),
                    cyls, heads, sects, szbuf);
        }
        sc_puts(s_msg);

        /* INIT NEW MBR: place RDB at block 1, write empty MBR at block 0. */
        if (has_flag(tok, ntok, "MBR")) {
            s_st->rdb.rdb_block_lo = 1;
            s_st->rdb.block_num    = 1;
            /* Like everything else INIT does, the empty MBR is only committed
               by WRITE (RDB_Write, rdb.h mbr_init_pending).  The in-memory
               MBR is valid from here on, so ADDMBR works before WRITE - in a
               dry run as well. */
            s_st->rdb.mbr_init_pending = TRUE;
            s_st->mbr_parts_pending    = FALSE;
            memset(&s_st->s_mbr, 0, sizeof(s_st->s_mbr));
            s_st->s_mbr.valid = TRUE;
            sc_puts(GS(s_st->dryrun ? MSG_SCR_INIT_MBR_DRYRUN : MSG_SCR_INIT_MBR_PENDING));
        } else {
            /* Plain INIT NEW: the fresh RDB goes to block 0, which destroys
               any MBR/FAT table when WRITE runs - drop the stale entries so
               later MBR commands don't act on phantom partitions - nor
               WRITE on entries queued after an earlier INIT NEW MBR. */
            memset(&s_st->s_mbr, 0, sizeof(s_st->s_mbr));
            s_st->mbr_parts_pending = FALSE;
        }
        return RETURN_OK;
    }

    /* ---- NEWGEO ---- */
    if (ci_eq(tok[1], "NEWGEO")) {
        ULONG new_cyls;
        char  sold[20], snew[20];

        if (ntok > 2) {                 /* MBR belongs to INIT NEW only */
            DP_SNPRINTF(s_msg, GS(MSG_SCR_UNKNOWN_WORD_FMT), tok[2], "INIT NEWGEO");
            sc_err(ln, s_msg);
            return RETURN_ERROR;
        }

        if (!s_st->rdb.valid)
            { sc_err(ln, GS(MSG_SCR_NO_RDB_INIT)); return RETURN_ERROR; }
        if (s_st->rdb.heads == 0 || s_st->rdb.sectors == 0)
            { sc_err(ln, GS(MSG_SCR_RDB_GEO_INVALID)); return RETURN_ERROR; }
        if (s_st->bd->total_bytes == 0)
            { sc_err(ln, GS(MSG_SCR_CANNOT_DET_SIZE)); return RETURN_ERROR; }

        new_cyls = (ULONG)((s_st->bd->total_bytes / 512UL)
                           / ((UQUAD)s_st->rdb.heads * s_st->rdb.sectors));

        FormatSize((UQUAD)s_st->rdb.cylinders
                   * s_st->rdb.heads * s_st->rdb.sectors * 512UL, sold);
        FormatSize(s_st->bd->total_bytes, snew);

        if (new_cyls <= s_st->rdb.cylinders) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_NEWGEO_NOCHANGE_FMT),
                    (ULONG)s_st->rdb.cylinders, sold, new_cyls, snew);
            sc_puts(s_msg);
            return RETURN_OK;
        }

        DP_SNPRINTF(s_msg, GS(MSG_SCR_NEWGEO_CHANGE_FMT),
                (ULONG)s_st->rdb.cylinders, sold, new_cyls, snew);
        sc_puts(s_msg);

        s_st->rdb.cylinders = new_cyls;
        s_st->rdb.hi_cyl    = new_cyls - 1;
        s_st->dirty = TRUE;
        return RETURN_OK;
    }

    sc_err(ln, GS(MSG_SCR_INIT_UNKNOWN_MODE));
    return RETURN_ERROR;
}

/* ------------------------------------------------------------------ */
/* ADDPART                                                             */
/* ------------------------------------------------------------------ */

static LONG do_addpart(ULONG ln, char **tok, UWORD ntok)
{
    const char     *v;
    struct PartInfo *pi;
    ULONG  low, high;
    ULONG  dostype  = 0x444F5303UL;  /* DOS3 default */
    ULONG  blocksize = 512;          /* default if BLOCKSIZE omitted */
    LONG   bootpri  = 0;
    BOOL   bootable = FALSE;
    BOOL   enforcesize;
    char   name[32];
    UWORD  nlen, i;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_INIT)); return RETURN_ERROR; }
    if (s_st->rdb.num_parts >= MAX_PARTITIONS)
        { sc_err(ln, GS(MSG_SCR_PART_TABLE_FULL)); return RETURN_ERROR; }

    /* NAME (required) */
    v = kwarg(tok, ntok, "NAME");
    if (!v || !v[0]) {
        sc_err(ln, GS(MSG_SCR_ADDPART_NEED_NAME));
        return RETURN_ERROR;
    }
    strncpy(name, v, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) { sc_err(ln, GS(MSG_SCR_ADDPART_NAME_EMPTY)); return RETURN_ERROR; }

    /* LOW (required) - literal cyl or NEXT */
    v = kwarg(tok, ntok, "LOW");
    if (!v) { sc_err(ln, GS(MSG_SCR_ADDPART_NEED_LOW)); return RETURN_ERROR; }
    if (!parse_low(v, &s_st->rdb, &s_st->s_mbr, &low)) {
        sc_err(ln, GS(MSG_SCR_ADDPART_LOW_INVALID));
        return RETURN_ERROR;
    }

    /* HIGH (required) - literal cyl, END, or +NNN[KMG] */
    v = kwarg(tok, ntok, "HIGH");
    if (!v) { sc_err(ln, GS(MSG_SCR_ADDPART_NEED_HIGH)); return RETURN_ERROR; }
    if (!parse_high(v, low, s_st->rdb.hi_cyl,
                    s_st->rdb.heads, s_st->rdb.sectors, &high)) {
        sc_err(ln, GS(MSG_SCR_ADDPART_HIGH_INVALID));
        return RETURN_ERROR;
    }

    /* TYPE (optional) */
    v = kwarg(tok, ntok, "TYPE");
    if (v && !Arg_DosType(v, &dostype)) {
        DP_SNPRINTF(s_msg, GS(MSG_ARG_TYPE_FMT), v);
        sc_err(ln, s_msg); return RETURN_ERROR;
    }

    /* BOOTPRI (optional) - implies BOOTABLE */
    v = kwarg(tok, ntok, "BOOTPRI");
    if (v) {
        if (!Arg_Range(v, -128, 127, &bootpri)) {
            DP_SNPRINTF(s_msg, GS(MSG_ARG_RANGE_FMT), "BOOTPRI", -128L, 127L, v);
            sc_err(ln, s_msg); return RETURN_ERROR;
        }
        bootable = TRUE;
    }

    /* DELDIR / FNSIZE (optional): checked here, before the partition is
       added; applied further down */
    v = kwarg(tok, ntok, "DELDIR");
    if (v) {
        LONG n;
        if (!Arg_Range(v, 0, 32, &n)) {
            DP_SNPRINTF(s_msg, GS(MSG_ARG_RANGE_FMT), "DELDIR", 0L, 32L, v);
            sc_err(ln, s_msg); return RETURN_ERROR;
        }
    }
    v = kwarg(tok, ntok, "FNSIZE");
    if (v) {
        LONG n;
        if (!Arg_Range(v, 30, 107, &n))
            { sc_err(ln, GS(MSG_SCR_FNSIZE_RANGE)); return RETURN_ERROR; }
    }

    /* BOOTABLE flag (optional) - can also be set independently */
    if (has_flag(tok, ntok, "BOOTABLE")) bootable = TRUE;

    /* ENFORCESIZE flag (optional) - error on overlap instead of clamping HIGH */
    enforcesize = has_flag(tok, ntok, "ENFORCESIZE");

    /* BLOCKSIZE (optional) - filesystem block size; defaults to 512 */
    v = kwarg(tok, ntok, "BLOCKSIZE");
    if (v) {
        if (!parse_dec_strict(v, &blocksize)) blocksize = 0;
        if (!valid_block_size(blocksize))
            { sc_err(ln, GS(MSG_SCR_ADDPART_BAD_BLKSIZE)); return RETURN_ERROR; }
    }

    /* Validate range */
    if (low > high)
        { sc_err(ln, GS(MSG_SCR_ADDPART_LOW_GT_HIGH)); return RETURN_ERROR; }
    if (low < s_st->rdb.lo_cyl) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDPART_LOW_RESERVED_FMT),
                low, (ULONG)s_st->rdb.lo_cyl);
        sc_err(ln, s_msg); return RETURN_ERROR;
    }
    if (high > s_st->rdb.hi_cyl) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDPART_HIGH_EXCEEDS_FMT),
                high, (ULONG)s_st->rdb.hi_cyl);
        sc_err(ln, s_msg); return RETURN_ERROR;
    }

    /* Overlap check.  Start cylinder inside an existing partition is a hard
     * error; a later partition starting within our span clamps HIGH to fill
     * the gap, unless ENFORCESIZE was given (then the size must fit). */
    {
        struct PartInfo *clamp_ex = NULL;
        ULONG clamp_to = 0, clamp_hi = 0;
        for (i = 0; i < s_st->rdb.num_parts; i++) {
            struct PartInfo *ex = &s_st->rdb.parts[i];
            ULONG exlo, exhi;
            /* the cylinders of the RDB it covers, by device block: its own
               numbers may count in another geometry / DE_SIZEBLOCK */
            RDB_PartRdbCyls(&s_st->rdb, ex, &exlo, &exhi);
            if (low >= exlo && low <= exhi) {
                DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDPART_OVERLAP_FMT),
                        low, high, ex->drive_name, exlo, exhi);
                sc_err(ln, s_msg); return RETURN_ERROR;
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
                DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDPART_OVERLAP_FMT),
                        low, high, clamp_ex->drive_name,
                        clamp_to, clamp_hi);
                sc_err(ln, s_msg); return RETURN_ERROR;
            }
            high = clamp_to - 1;
            DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDPART_HIGH_CLAMPED_FMT),
                    high, clamp_ex->drive_name, (ULONG)clamp_to);
            sc_warn(ln, s_msg);
        }
    }
    {
        /* The same two rules for PC (MBR) partitions, by device block
           (including entries queued after INIT NEW MBR). */
        ULONG mlo = 0, mhi = 0;
        WORD  ms = MBR_CylRangeHit(&s_st->s_mbr, &s_st->rdb, low, high, &mlo, &mhi);
        if (ms >= 0) {
            if (mlo <= low || enforcesize) {
                DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDPART_OVERLAP_FMT),
                        low, high, s_st->s_mbr.parts[ms].name, mlo, mhi);
                sc_err(ln, s_msg); return RETURN_ERROR;
            }
            high = mlo - 1;
            DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDPART_HIGH_CLAMPED_FMT),
                    high, s_st->s_mbr.parts[ms].name, mlo);
            sc_warn(ln, s_msg);
        }
    }

    for (i = 0; i < s_st->rdb.num_parts; i++)
        if (ci_eq(s_st->rdb.parts[i].drive_name, name)) {
            DP_SNPRINTF(s_msg, GS(MSG_CLI_ADDPART_NAME_USED_FMT), name);
            sc_err(ln, s_msg);
            return RETURN_ERROR;
        }

    pi = &s_st->rdb.parts[s_st->rdb.num_parts];
    memset(pi, 0, sizeof(*pi));
    pi->is_new        = 1;
    strncpy(pi->drive_name, name, 31); pi->drive_name[31] = '\0';
    pi->low_cyl       = low;
    pi->high_cyl      = high;
    pi->dos_type      = dostype;
    pi->boot_pri      = bootpri;
    pi->flags         = bootable ? 0x1UL : 0UL;   /* PBFF_BOOTABLE */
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
    /* heads/sectors=0: RDB_Write falls back to RDB geometry */

    /* VOLNAME (optional) - quick-format this partition after WRITE (empty/absent
       = no format).  Fill geometry now since QuickFormat needs it. */
    v = kwarg(tok, ntok, "VOLNAME");
    if (v && v[0]) {
        strncpy(pi->volume_name, v, sizeof(pi->volume_name) - 1);
        pi->volume_name[sizeof(pi->volume_name) - 1] = '\0';
        pi->want_format = 1;
        pi->heads   = s_st->rdb.heads;
        pi->sectors = s_st->rdb.sectors;
    }

    /* SAFE (optional flag) - format with the OS formatter (the real handler,
       Amiga + real device only) instead of the internal one.  See nativefmt.h. */
    pi->format_safe = has_flag(tok, ntok, "SAFE") ? 1 : 0;
    if (pi->format_safe && !pi->want_format)
        sc_warn(ln, GS(MSG_SCR_SAFE_NEEDS_VOLNAME));

    /* MBRSHARE (optional flag) - list the new partition in the PC partition
       table as well; the entry is written with the table. */
    if (has_flag(tok, ntok, "MBRSHARE")) {
        if (!s_st->s_mbr.valid) {
            sc_err(ln, GS(MSG_MBRSHARE_NO_MBR));
            memset(pi, 0, sizeof(*pi));
            return RETURN_ERROR;
        }
        pi->mbr_mirror = PART_MBR_NEW;
    }

    /* DELDIR (optional) - PFS3 only: deldir blocks to enable after the
       quick-format (needs VOLNAME; 0-32, checked above). */
    v = kwarg(tok, ntok, "DELDIR");
    if (v) {
        LONG n = 0;
        Arg_Range(v, 0, 32, &n);        /* validated above */
        pi->deldir_blocks = (UBYTE)n;
        if (!pi->want_format)
            sc_warn(ln, GS(MSG_SCR_DELDIR_NEEDS_VOLNAME));
    }

    /* FNSIZE (optional) - PFS3 only: maximum filename size to format with,
       30-107 (default 107; needs VOLNAME). */
    v = kwarg(tok, ntok, "FNSIZE");
    if (v) {
        LONG n = 0;
        Arg_Range(v, 30, 107, &n);      /* validated above */
        pi->fnsize = (UBYTE)n;
        if (!pi->want_format)
            sc_warn(ln, GS(MSG_SCR_FNSIZE_NEEDS_VOLNAME));
    }

    s_st->rdb.num_parts++;
    if (pi->mbr_mirror) {
        static char why[200];
        if (!RDB_MirrorCheck(s_st->bd, &s_st->rdb, why, sizeof(why))) {
            s_st->rdb.num_parts--;
            memset(pi, 0, sizeof(*pi));
            sc_err(ln, why);
            return RETURN_ERROR;
        }
    }
    s_st->dirty = TRUE;

    {
        ULONG blks_cyl = (s_st->rdb.heads > 0 && s_st->rdb.sectors > 0)
                         ? s_st->rdb.heads * s_st->rdb.sectors : 1;
        char dtbuf[16], szbuf[20];
        FormatDosType(dostype, dtbuf);
        FormatSize((UQUAD)(high - low + 1) * blks_cyl * 512UL, szbuf);
        DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDPART_ADDED_FMT),
                name, low, high, dtbuf, szbuf);
    }
    sc_puts(s_msg);
    sc_boot_limit(pi, high, TRUE);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* DELPART                                                             */
/* ------------------------------------------------------------------ */

static LONG do_delpart(ULONG ln, char **tok, UWORD ntok)
{
    const char *v;
    char  name[32];
    UWORD nlen, i, j;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN_INIT)); return RETURN_ERROR; }

    v = kwarg(tok, ntok, "NAME");
    if (!v || !v[0]) {
        sc_err(ln, GS(MSG_SCR_DELPART_NEED_NAME));
        return RETURN_ERROR;
    }
    strncpy(name, v, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) { sc_err(ln, GS(MSG_SCR_DELPART_NAME_EMPTY)); return RETURN_ERROR; }

    for (i = 0; i < s_st->rdb.num_parts; i++) {
        if (ci_eq(s_st->rdb.parts[i].drive_name, name)) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_DELPART_DELETED_FMT),
                    s_st->rdb.parts[i].drive_name,
                    (ULONG)s_st->rdb.parts[i].low_cyl,
                    (ULONG)s_st->rdb.parts[i].high_cyl);
            /* Remember for unmount after WRITE (no reboot needed). */
            if (s_st->unmount_count < MAX_PARTITIONS) {
                strncpy(s_st->unmount_names[s_st->unmount_count],
                        s_st->rdb.parts[i].drive_name, 31);
                s_st->unmount_names[s_st->unmount_count][31] = '\0';
                {
                    UQUAD b0 = RDB_PartStartBlock(&s_st->rdb, &s_st->rdb.parts[i]);
                    UQUAD b1 = RDB_PartEndBlock(&s_st->rdb, &s_st->rdb.parts[i]);
                    if (b1 <= b0) { b0 = 1; b1 = 1; }   /* unknown */
                    s_st->unmount_first[s_st->unmount_count] = b0;
                    s_st->unmount_last[s_st->unmount_count]  = b1 - 1;
                }
                s_st->unmount_count++;
            }
            for (j = i; j + 1 < s_st->rdb.num_parts; j++)
                s_st->rdb.parts[j] = s_st->rdb.parts[j + 1];
            s_st->rdb.num_parts--;
            s_st->dirty = TRUE;
            sc_puts(s_msg);
            return RETURN_OK;
        }
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_DELPART_NOT_FOUND_FMT), name);
    sc_err(ln, s_msg);
    return RETURN_ERROR;
}

/* ------------------------------------------------------------------ */
/* CHECKRDB                                                            */
/* ------------------------------------------------------------------ */

static void checkrdb_cb(void *ud, const char *line)
{
    char buf[82];
    (void)ud;
    snprintf(buf, sizeof(buf), "%s\n", line);
    sc_puts(buf);
}

static LONG do_checkrdb(ULONG ln)
{
    ULONG errs;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN_INIT)); return RETURN_ERROR; }

    errs = RDB_IntegrityCheck(s_st->bd, &s_st->rdb, checkrdb_cb, NULL);
    return (errs == 0) ? RETURN_OK : RETURN_WARN;
}

/* ------------------------------------------------------------------ */
/* VERIFYRDB - compare single-block backup file to RDB block on disk  */
/* ------------------------------------------------------------------ */

static LONG do_verifyrdb(ULONG ln, char **tok, UWORD ntok)
{
    const char *path;
    BPTR  fh;
    LONG  fsize;
    UBYTE *fbuf = NULL, *dbuf = NULL;
    ULONG i, diff_count = 0, first_diff = 0xFFFFFFFFUL;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN)); return RETURN_ERROR; }

    path = kwarg(tok, ntok, "FILE");
    if (!path || !path[0])
        { sc_err(ln, GS(MSG_SCR_VERIFYRDB_NEED_FILE)); return RETURN_ERROR; }

    fh = Open((UBYTE *)path, MODE_OLDFILE);
    if (!fh) { sc_err(ln, GS(MSG_SCR_VERIFYRDB_CANT_OPEN)); return RETURN_ERROR; }
    Seek(fh, 0, OFFSET_END);
    fsize = Seek(fh, 0, OFFSET_BEGINNING);

    if (fsize != (LONG)s_st->bd->block_size) {
        Close(fh);
        DP_SNPRINTF(s_msg, GS(MSG_SCR_VERIFYRDB_SIZE_FMT),
                (long)fsize, (unsigned long)s_st->bd->block_size);
        sc_err(ln, s_msg); return RETURN_ERROR;
    }

    fbuf = (UBYTE *)AllocVec(s_st->bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    dbuf = (UBYTE *)AllocVec(s_st->bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!fbuf || !dbuf) {
        Close(fh);
        if (fbuf) FreeVec(fbuf);
        if (dbuf) FreeVec(dbuf);
        return RETURN_ERROR;
    }

    if (Read(fh, fbuf, fsize) != fsize) {
        Close(fh); FreeVec(fbuf); FreeVec(dbuf);
        sc_err(ln, GS(MSG_SCR_VERIFYRDB_READ_ERR)); return RETURN_ERROR;
    }
    Close(fh);

    if (!BlockDev_ReadBlock(s_st->bd, s_st->rdb.block_num, dbuf)) {
        FreeVec(fbuf); FreeVec(dbuf);
        sc_err(ln, GS(MSG_SCR_VERIFYRDB_DISK_ERR)); return RETURN_ERROR;
    }

    for (i = 0; i < s_st->bd->block_size; i++) {
        if (fbuf[i] != dbuf[i]) {
            if (first_diff == 0xFFFFFFFFUL) first_diff = i;
            diff_count++;
        }
    }
    FreeVec(fbuf); FreeVec(dbuf);

    if (diff_count == 0) {
        sc_puts(GS(MSG_SCR_VERIFYRDB_MATCH)); return RETURN_OK;
    } else {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_VERIFYRDB_MISMATCH_FMT),
                (unsigned long)diff_count, (unsigned long)first_diff);
        sc_puts(s_msg);
        return RETURN_WARN;
    }
}

/* ------------------------------------------------------------------ */
/* VERIFYEXT - compare extended backup file to disk blocks            */
/* ------------------------------------------------------------------ */

static LONG do_verifyext(ULONG ln, char **tok, UWORD ntok)
{
    const char *path;
    BPTR   fh;
    ULONG  hdr[8];
    ULONG  block_lo, block_size, num_blocks, blk;
    ULONG  bad_blocks = 0;
    UBYTE *fbuf = NULL, *dbuf = NULL;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }

    path = kwarg(tok, ntok, "FILE");
    if (!path || !path[0])
        { sc_err(ln, GS(MSG_SCR_VERIFYEXT_NEED_FILE)); return RETURN_ERROR; }

    fh = Open((UBYTE *)path, MODE_OLDFILE);
    if (!fh) { sc_err(ln, GS(MSG_SCR_VERIFYEXT_CANT_OPEN)); return RETURN_ERROR; }

    if (Read(fh, hdr, ERDB_HDR_SZ) != ERDB_HDR_SZ ||
        BE32R(hdr[0]) != ERDB_MAGIC || BE32R(hdr[1]) != ERDB_VERSION) {
        Close(fh);
        sc_err(ln, GS(MSG_SCR_VERIFYEXT_BAD_MAGIC));
        return RETURN_ERROR;
    }

    block_lo   = BE32R(hdr[2]);
    block_size = BE32R(hdr[3]);
    num_blocks = BE32R(hdr[4]);

    if (block_size != s_st->bd->block_size) {
        Close(fh);
        DP_SNPRINTF(s_msg, GS(MSG_SCR_VERIFYEXT_BSIZE_FMT),
                (unsigned long)block_size, (unsigned long)s_st->bd->block_size);
        sc_err(ln, s_msg); return RETURN_ERROR;
    }
    if (num_blocks == 0 || num_blocks > 1024) {
        Close(fh);
        sc_err(ln, GS(MSG_SCR_VERIFYEXT_BAD_COUNT));
        return RETURN_ERROR;
    }

    fbuf = (UBYTE *)AllocVec(block_size, MEMF_PUBLIC | MEMF_CLEAR);
    dbuf = (UBYTE *)AllocVec(block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!fbuf || !dbuf) {
        Close(fh);
        if (fbuf) FreeVec(fbuf);
        if (dbuf) FreeVec(dbuf);
        return RETURN_ERROR;
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_VERIFYEXT_CHECKING_FMT),
            (unsigned long)num_blocks, (unsigned long)block_lo);
    sc_puts(s_msg);

    for (blk = 0; blk < num_blocks; blk++) {
        ULONG disk_blk = block_lo + blk;
        ULONG i, diff = 0;

        if (Read(fh, fbuf, (LONG)block_size) != (LONG)block_size) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_VERIFYEXT_FILE_RERR_FMT), (unsigned long)disk_blk);
            sc_puts(s_msg); bad_blocks++; break;
        }
        if (!BlockDev_ReadBlock(s_st->bd, disk_blk, dbuf)) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_VERIFYEXT_DISK_RERR_FMT), (unsigned long)disk_blk);
            sc_puts(s_msg); bad_blocks++; continue;
        }
        for (i = 0; i < block_size; i++)
            if (fbuf[i] != dbuf[i]) diff++;

        if (diff == 0) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_VERIFYEXT_BLK_MATCH_FMT), (unsigned long)disk_blk);
        } else {
            ULONG first = 0;
            for (first = 0; first < block_size; first++)
                if (fbuf[first] != dbuf[first]) break;
            DP_SNPRINTF(s_msg, GS(MSG_SCR_VERIFYEXT_BLK_MISMATCH_FMT),
                    (unsigned long)disk_blk, (unsigned long)diff, (unsigned long)first);
            bad_blocks++;
        }
        sc_puts(s_msg);
    }
    Close(fh);
    FreeVec(fbuf); FreeVec(dbuf);

    if (bad_blocks == 0) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_VERIFYEXT_PASS_FMT),
                (unsigned long)num_blocks);
        sc_puts(s_msg); return RETURN_OK;
    } else {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_VERIFYEXT_FAIL_FMT),
                (unsigned long)bad_blocks, (unsigned long)num_blocks);
        sc_puts(s_msg); return RETURN_WARN;
    }
}

/* ------------------------------------------------------------------ */
/* BACKUP - save the single RDSK block to a file                      */
/*   BACKUP FILE=<path>                                               */
/* ------------------------------------------------------------------ */

static LONG do_backup(ULONG ln, char **tok, UWORD ntok)
{
    const char *path;
    UBYTE *buf;
    BPTR   fh;
    LONG   rc = RETURN_ERROR;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN)); return RETURN_ERROR; }

    path = kwarg(tok, ntok, "FILE");
    if (!path || !path[0])
        { sc_err(ln, GS(MSG_SCR_BACKUP_NEED_FILE)); return RETURN_ERROR; }

    if (s_st->dryrun) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_BACKUP_DRYRUN_FMT), path);
        sc_puts(s_msg);
        return RETURN_OK;
    }

    buf = (UBYTE *)AllocVec(s_st->bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) return RETURN_ERROR;

    if (!BlockDev_ReadBlock(s_st->bd, s_st->rdb.block_num, buf)) {
        FreeVec(buf);
        sc_err(ln, GS(MSG_SCR_BACKUP_DISK_ERR)); return RETURN_ERROR;
    }

    fh = Open((UBYTE *)path, MODE_NEWFILE);
    if (!fh) {
        FreeVec(buf);
        sc_err(ln, GS(MSG_SCR_BACKUP_CANT_CREATE)); return RETURN_ERROR;
    }
    if (Write(fh, buf, (LONG)s_st->bd->block_size) != (LONG)s_st->bd->block_size) {
        sc_err(ln, GS(MSG_SCR_BACKUP_WRITE_ERR));
    } else {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_BACKUP_OK_FMT),
                (unsigned long)s_st->rdb.block_num);
        sc_puts(s_msg);
        rc = RETURN_OK;
    }
    Close(fh);
    FreeVec(buf);
    return rc;
}

/* ------------------------------------------------------------------ */
/* After a restore the on-disk RDB is authoritative: drop the         */
/* in-memory copy (including any unwritten edits) and re-read it.     */
/* ------------------------------------------------------------------ */

static void restore_reload_rdb(void)
{
    RDB_FreeCode(&s_st->rdb);
    memset(&s_st->rdb, 0, sizeof(s_st->rdb));
    if (!(sc_read_rdb(s_st->bd, &s_st->rdb) && s_st->rdb.valid))
        s_st->rdb.valid = FALSE;
    s_st->rdb_ready = TRUE;
    s_st->dirty     = FALSE;
    /* the edits are gone, and with them the MBR entries queued for WRITE
       and the deletes whose partitions were to be unmounted after it */
    sc_forget_disk();
    if (!MBR_Read(s_st->bd, &s_st->s_mbr))
        memset(&s_st->s_mbr, 0, sizeof(s_st->s_mbr));
    /* entries that are the PC side of an Amiga partition follow it; WRITE
       works from this copy of block 0's table and keeps it current */
    MBR_MarkMirrors(&s_st->s_mbr, &s_st->rdb);
    s_st->bd->mbr_stage = &s_st->s_mbr;
}

/* ------------------------------------------------------------------ */
/* RESTORE - write a single-block backup to block 0                   */
/*   RESTORE FILE=<path>                                              */
/* ------------------------------------------------------------------ */

static LONG do_restore(ULONG ln, char **tok, UWORD ntok)
{
    const char *path;
    UBYTE *buf;
    BPTR   fh;
    LONG   fsize;
    ULONG  home = 0;
    LONG   rc = RETURN_ERROR;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }

    path = kwarg(tok, ntok, "FILE");
    if (!path || !path[0])
        { sc_err(ln, GS(MSG_SCR_RESTORE_NEED_FILE)); return RETURN_ERROR; }

    fh = Open((UBYTE *)path, MODE_OLDFILE);
    if (!fh) { sc_err(ln, GS(MSG_SCR_RESTORE_CANT_OPEN)); return RETURN_ERROR; }
    Seek(fh, 0, OFFSET_END);
    fsize = Seek(fh, 0, OFFSET_BEGINNING);
    if (fsize != (LONG)s_st->bd->block_size) {
        Close(fh);
        DP_SNPRINTF(s_msg, GS(MSG_SCR_RESTORE_SIZE_FMT),
                (long)fsize, (unsigned long)s_st->bd->block_size);
        sc_err(ln, s_msg); return RETURN_ERROR;
    }

    buf = (UBYTE *)AllocVec(s_st->bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) { Close(fh); return RETURN_ERROR; }

    if (Read(fh, buf, fsize) != fsize) {
        Close(fh); FreeVec(buf);
        sc_err(ln, GS(MSG_SCR_RESTORE_READ_ERR)); return RETURN_ERROR;
    }
    Close(fh);

    /* Only an RDSK block goes back, and only to the block RDB_RestoreCheck
       names (checked in DRYRUN too; FORCE does not override it). */
    {
        static char why[200];
        if (!RDB_RestoreCheck(s_st->bd, buf, FALSE, 0, 1, &home,
                              why, sizeof(why))) {
            FreeVec(buf);
            sc_err(ln, why); return RETURN_ERROR;
        }
    }

    if (s_st->dryrun) {
        FreeVec(buf);
        DP_SNPRINTF(s_msg, GS(MSG_SCR_RESTORE_DRYRUN_FMT), (unsigned long)home);
        sc_puts(s_msg);
        return RETURN_OK;
    }
    if (!sc_confirm_now("RESTORE")) { FreeVec(buf); return RETURN_ERROR; }

    if (s_st->dirty)
        sc_warn(ln, GS(MSG_SCR_PREV_UNSAVED));

    {
        /* The RDSK goes back where the disk's RDSK is now (1 on an MBR+RDB
           disk), see RDB_RestoreCheck above. */
        if (!BlockDev_WriteBlock(s_st->bd, home, buf)) {
            sc_err(ln, GS(MSG_SCR_RESTORE_WRITE_ERR));
        } else {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_RESTORE_OK_FMT), (unsigned long)home);
            sc_puts(s_msg);
            restore_reload_rdb();
            rc = RETURN_OK;
        }
    }
    FreeVec(buf);
    return rc;
}

/* ------------------------------------------------------------------ */
/* BACKUPEXT - save all RDB blocks (ERDB format)                      */
/*   BACKUPEXT FILE=<path>                                            */
/* ------------------------------------------------------------------ */

static LONG do_backupext(ULONG ln, char **tok, UWORD ntok)
{
    const char *path;
    struct RigidDiskBlock *rdsk;
    UBYTE *buf;
    ULONG  hdr[8];
    ULONG  block_lo, block_hi, num_blocks, blk;
    BPTR   fh;
    LONG   rc = RETURN_ERROR;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN)); return RETURN_ERROR; }

    path = kwarg(tok, ntok, "FILE");
    if (!path || !path[0])
        { sc_err(ln, GS(MSG_SCR_BACKUPEXT_NEED_FILE)); return RETURN_ERROR; }

    if (s_st->dryrun) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_BACKUPEXT_DRYRUN_FMT), path);
        sc_puts(s_msg);
        return RETURN_OK;
    }

    buf = (UBYTE *)AllocVec(s_st->bd->block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) return RETURN_ERROR;

    if (!BlockDev_ReadBlock(s_st->bd, s_st->rdb.block_num, buf)) {
        FreeVec(buf);
        sc_err(ln, GS(MSG_SCR_BACKUPEXT_RDSK_ERR)); return RETURN_ERROR;
    }
    rdsk = (struct RigidDiskBlock *)buf;
    block_lo  = s_st->rdb.rdb_block_lo;
    block_hi  = BE32R(rdsk->rdb_HighRDSKBlock);
    if (block_hi == RDB_END_MARK || block_hi < block_lo) block_hi = block_lo;
    /* never less than the PART/FSHD/LSEG/BADB blocks actually seen (some
       tools leave HighRDSKBlock at 0); RESTOREEXT caps at 1024 blocks */
    { ULONG meta = RDB_LastMetaBlock(&s_st->rdb);
      if (meta > block_hi) block_hi = meta;
      if (block_hi - block_lo + 1 > 1024) block_hi = block_lo + 1023; }
    num_blocks = block_hi - block_lo + 1;

    fh = Open((UBYTE *)path, MODE_NEWFILE);
    if (!fh) {
        FreeVec(buf);
        sc_err(ln, GS(MSG_SCR_BACKUPEXT_CANT_CREATE)); return RETURN_ERROR;
    }

    BE32W(hdr[0], ERDB_MAGIC);  BE32W(hdr[1], ERDB_VERSION);
    BE32W(hdr[2], block_lo);    BE32W(hdr[3], s_st->bd->block_size);
    BE32W(hdr[4], num_blocks);  hdr[5] = hdr[6] = hdr[7] = 0;
    if (Write(fh, hdr, ERDB_HDR_SZ) != ERDB_HDR_SZ) {
        sc_err(ln, GS(MSG_SCR_BACKUPEXT_WRITE_ERR));
        goto backupext_done;
    }

    for (blk = block_lo; blk <= block_hi; blk++) {
        ULONG k;
        if (!BlockDev_ReadBlock(s_st->bd, blk, buf))
            for (k = 0; k < s_st->bd->block_size; k++) buf[k] = 0;
        if (Write(fh, buf, (LONG)s_st->bd->block_size) !=
            (LONG)s_st->bd->block_size) {
            sc_err(ln, GS(MSG_SCR_BACKUPEXT_WRITE_ERR));
            goto backupext_done;
        }
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_BACKUPEXT_OK_FMT),
            (unsigned long)num_blocks,
            (unsigned long)block_lo, (unsigned long)block_hi);
    sc_puts(s_msg);
    rc = RETURN_OK;

backupext_done:
    Close(fh);
    FreeVec(buf);
    return rc;
}

/* ------------------------------------------------------------------ */
/* RESTOREEXT - restore all RDB blocks from an ERDB file              */
/*   RESTOREEXT FILE=<path>                                           */
/* ------------------------------------------------------------------ */

static LONG do_restoreext(ULONG ln, char **tok, UWORD ntok)
{
    const char *path;
    UBYTE *buf;
    ULONG  hdr[8];
    ULONG  block_lo, block_size, num_blocks, blk;
    BPTR   fh;
    LONG   fsize;
    LONG   rc = RETURN_ERROR;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }

    path = kwarg(tok, ntok, "FILE");
    if (!path || !path[0])
        { sc_err(ln, GS(MSG_SCR_RESTOREEXT_NEED_FILE)); return RETURN_ERROR; }

    fh = Open((UBYTE *)path, MODE_OLDFILE);
    if (!fh) { sc_err(ln, GS(MSG_SCR_RESTOREEXT_CANT_OPEN)); return RETURN_ERROR; }
    Seek(fh, 0, OFFSET_END);
    fsize = Seek(fh, 0, OFFSET_BEGINNING);

    if (fsize < ERDB_HDR_SZ ||
        Read(fh, hdr, ERDB_HDR_SZ) != ERDB_HDR_SZ ||
        BE32R(hdr[0]) != ERDB_MAGIC || BE32R(hdr[1]) != ERDB_VERSION) {
        Close(fh);
        sc_err(ln, GS(MSG_SCR_RESTOREEXT_BAD_MAGIC)); return RETURN_ERROR;
    }
    block_lo   = BE32R(hdr[2]);
    block_size = BE32R(hdr[3]);
    num_blocks = BE32R(hdr[4]);

    if (block_size != s_st->bd->block_size) {
        Close(fh);
        DP_SNPRINTF(s_msg, GS(MSG_SCR_RESTOREEXT_BSIZE_FMT),
                (unsigned long)block_size,
                (unsigned long)s_st->bd->block_size);
        sc_err(ln, s_msg); return RETURN_ERROR;
    }
    /* Cap before the size check: num_blocks * block_size is a 32-bit
       product and a crafted huge count could wrap to match a small
       fsize, bypassing the corruption check (same cap as VERIFYEXT). */
    if (num_blocks == 0 || num_blocks > 1024) {
        Close(fh);
        sc_err(ln, GS(MSG_SCR_RESTOREEXT_BAD_COUNT)); return RETURN_ERROR;
    }
    if (fsize != (LONG)(ERDB_HDR_SZ + num_blocks * block_size)) {
        Close(fh);
        sc_err(ln, GS(MSG_SCR_RESTOREEXT_SIZE_MISMATCH)); return RETURN_ERROR;
    }

    /* The header's block numbers are only believed when the saved RDSK
       itself agrees with them (FORCE does not override this).  Then: does
       the backup belong to THIS disk?  Compare its RDSK geometry and
       product string with the open RDB; FORCE overrides a mismatch. */
    {
        UBYTE *first = (UBYTE *)AllocVec(block_size, MEMF_PUBLIC | MEMF_CLEAR);
        static char why[200];
        if (!first) { Close(fh); return RETURN_ERROR; }
        if (Read(fh, first, (LONG)block_size) != (LONG)block_size) {
            FreeVec(first); Close(fh);
            sc_err(ln, GS(MSG_SCR_RESTORE_READ_ERR)); return RETURN_ERROR;
        }
        if (!RDB_RestoreCheck(s_st->bd, first, TRUE, block_lo, num_blocks,
                              NULL, why, sizeof(why))) {
            FreeVec(first); Close(fh);
            sc_err(ln, why); return RETURN_ERROR;
        }
        {
            BOOL same = TRUE;
            if (s_st->rdb_ready && s_st->rdb.valid)
                same = RDB_SameDisk(first, &s_st->rdb);
            Seek(fh, ERDB_HDR_SZ, OFFSET_BEGINNING);
            FreeVec(first);
            if (!same) {
                if (!s_st->force) {
                    Close(fh);
                    sc_err(ln, GS(MSG_SCR_RESTOREEXT_OTHER_DISK)); return RETURN_ERROR;
                }
                sc_warn(ln, GS(MSG_SCR_RESTOREEXT_OTHER_DISK));
            }
        }
    }

    if (s_st->dryrun) {
        Close(fh);
        DP_SNPRINTF(s_msg, GS(MSG_SCR_RESTOREEXT_DRYRUN_FMT),
                (unsigned long)num_blocks, (unsigned long)block_lo);
        sc_puts(s_msg);
        return RETURN_OK;
    }
    if (!sc_confirm_now("RESTOREEXT")) { Close(fh); return RETURN_ERROR; }

    buf = (UBYTE *)AllocVec(block_size, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) { Close(fh); return RETURN_ERROR; }

    if (s_st->dirty)
        sc_warn(ln, GS(MSG_SCR_PREV_UNSAVED));

    for (blk = 0; blk < num_blocks; blk++) {
        if (Read(fh, buf, (LONG)block_size) != (LONG)block_size) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_RESTOREEXT_FILE_RERR_FMT),
                    (unsigned long)(block_lo + blk));
            sc_err(ln, s_msg);
            goto restoreext_done;
        }
        if (!BlockDev_WriteBlock(s_st->bd, block_lo + blk, buf)) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_RESTOREEXT_WRITE_ERR_FMT),
                    (unsigned long)(block_lo + blk));
            sc_err(ln, s_msg);
            goto restoreext_done;
        }
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_RESTOREEXT_OK_FMT),
            (unsigned long)num_blocks);
    sc_puts(s_msg);
    restore_reload_rdb();
    rc = RETURN_OK;

restoreext_done:
    Close(fh);
    FreeVec(buf);
    return rc;
}

/* ------------------------------------------------------------------ */
/* PARTCLONE - clone a partition into an existing one, optionally on  */
/* a second device.                                                   */
/*   PARTCLONE <src> TO=<dst> [TODEV=<device>:<unit>]                 */
/* ------------------------------------------------------------------ */

static void script_move_progress(void *ud, ULONG done, ULONG total,
                                 const char *phase);
static struct PartInfo *sc_find_part(const char *name_s, char *namebuf);

/* Destination RDB for a cross-device clone (too big for the stack). */
/* Destination RDB for a cross-disk clone (~14 KB; allocated only when needed). */

static LONG do_partclone(ULONG ln, char **tok, UWORD ntok)
{
    struct PartInfo *src, *dst = NULL;
    struct BlockDev *dbd = NULL;
    struct RDBInfo  *drdb;
    const char *dst_s, *todev_s;
    char  sname[32], err[256], ddevname[64];
    ULONG dunit = 0;
    BOOL  cross;
    LONG  rc = RETURN_ERROR;

    if (!s_st->bd)  { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN_INIT)); return RETURN_ERROR; }
    if (ntok < 2) { sc_puts(GS(MSG_SCR_PARTCLONE_USAGE)); return RETURN_ERROR; }

    src = sc_find_part(tok[1], sname);
    if (!src) { DP_SNPRINTF(s_msg, GS(MSG_PC_NOT_FOUND_FMT), sname);
                sc_puts(s_msg); return RETURN_ERROR; }
    if (!src->heads)   src->heads   = s_st->rdb.heads;
    if (!src->sectors) src->sectors = s_st->rdb.sectors;

    dst_s = kwarg(tok, ntok, "TO");
    if (!dst_s || !dst_s[0])
        { sc_puts(GS(MSG_SCR_PARTCLONE_USAGE)); return RETURN_ERROR; }
    todev_s = kwarg(tok, ntok, "TODEV");
    cross = (todev_s && todev_s[0]) ? TRUE : FALSE;

    if (cross) {
        const char *colon = NULL;
        const char *p;
        for (p = todev_s; *p; p++) if (*p == ':') { colon = p; break; }

        if (colon) {
            UWORD l = (UWORD)(colon - todev_s);
            if (l > 63) l = 63;
            memcpy(ddevname, todev_s, l); ddevname[l] = '\0';
            if (!parse_dec_strict(colon + 1, &dunit)) {
                sc_puts(GS(MSG_SCR_PARTCLONE_USAGE)); return RETURN_ERROR;
            }
        } else {
            strncpy(ddevname, todev_s, 63); ddevname[63] = '\0';
        }

        /* TODEV naming the open disk itself = a same-disk clone (as on the
           command line): a second handle and a second copy of the table
           would defeat the src == dst check below and leave the script's
           own table stale. */
        if (ci_eq(ddevname, s_st->bd->devname) && dunit == s_st->bd->unit)
            cross = FALSE;
    }
    /* A same-disk clone commits by writing the WHOLE in-memory table.  With
       edits pending that would put those on disk too, without the WRITE
       confirmation (see run_line).  Checked here, where it is known that
       TODEV does not name another disk. */
    if (!cross && s_st->dirty) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_PENDING_WRITE_FIRST_FMT), "PARTCLONE");
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }

    if (s_st->dryrun) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_PARTCLONE_DRYRUN_FMT),
                src->drive_name, dst_s);
        sc_puts(s_msg);
        return RETURN_OK;
    }
    if (!sc_confirm_now("PARTCLONE")) return RETURN_ERROR;

    if (cross) {
        dbd = BlockDev_Open(ddevname, dunit);
        if (!dbd) { sc_err(ln, GS(MSG_SCR_PARTCLONE_TODEV_ERR)); return RETURN_ERROR; }
        drdb = (struct RDBInfo *)AllocVec(sizeof(*drdb), MEMF_PUBLIC | MEMF_CLEAR);
        if (!drdb) {
            sc_err(ln, GS(MSG_RDBC_OUT_OF_MEMORY));
            BlockDev_Close(dbd); return RETURN_ERROR;
        }
        if (!sc_read_rdb(dbd, drdb) || !drdb->valid) {
            sc_err(ln, GS(MSG_SCR_PARTCLONE_NO_RDB_DEST));
            FreeVec(drdb); BlockDev_Close(dbd); return RETURN_ERROR;
        }
        { UWORD i, l; char tmp[32];
          strncpy(tmp, dst_s, 30); tmp[30] = 0;
          l = (UWORD)strlen(tmp); if (l && tmp[l-1] == ':') tmp[l-1] = 0;
          for (i = 0; i < drdb->num_parts; i++)
              if (ci_eq(drdb->parts[i].drive_name, tmp))
                  { dst = &drdb->parts[i]; break; }
        }
    } else {
        char dname[32];
        dbd  = s_st->bd;
        drdb = &s_st->rdb;
        dst  = sc_find_part(dst_s, dname);
    }
    if (!dst) { DP_SNPRINTF(s_msg, GS(MSG_PC_NOT_FOUND_FMT), dst_s);
                sc_puts(s_msg); goto clone_cleanup; }
    if (dbd == s_st->bd && src == dst)
        { sc_puts(GS(MSG_PC_CLONE_SAME)); goto clone_cleanup; }

    err[0] = '\0';
    /* The engine takes the destination offline and unmounts the source for
       the copy; a source that is in use is refused (no live_src_fn). */
    if (!PartClone_PartToPart(s_st->bd, &s_st->rdb, src, dbd, drdb, dst,
                              NULL, NULL,
                              script_move_progress, NULL, err, sizeof(err))) {
        sc_puts(err); goto clone_cleanup;
    }
    if (err[0]) sc_puts(err);        /* a note on success (ends in \n) */
    /* Bring the filesystem driver along if the destination lacks it. */
    if (cross && PartClone_DestNeedsFS(&s_st->rdb, drdb, src->dos_type) == 1) {
        char dt[16];
        if (PartClone_CopyFS(&s_st->rdb, drdb, src->dos_type, err, sizeof(err))) {
            FormatDosType(src->dos_type, dt);
            DP_SNPRINTF(s_msg, GS(MSG_PC_FS_COPIED_FMT), dt);
            sc_puts(s_msg);
        } else {
            sc_puts(err);   /* non-fatal - clone still written */
        }
    }
    sc_puts(GS(MSG_SCR_WRITING_RDB));
    if (!sc_write_rdb(dbd, drdb)) { sc_puts(GS(MSG_SCR_FAILED)); goto clone_cleanup; }
    sc_puts(GS(MSG_SCR_OK_DOT));
    if (!cross) s_st->dirty = FALSE;
    DP_SNPRINTF(s_msg, GS(MSG_SCR_PARTCLONE_OK_FMT),
            src->drive_name, dst->drive_name);
    sc_puts(s_msg);
    rc = RETURN_OK;

clone_cleanup:
    if (cross && dbd) { RDB_FreeCode(drdb); FreeVec(drdb); BlockDev_Close(dbd); }
    return rc;
}

/* ------------------------------------------------------------------ */
/* ADDFS                                                               */
/* ------------------------------------------------------------------ */

static LONG do_addfs(ULONG ln, char **tok, UWORD ntok)
{
    const char    *v;
    struct FSInfo *fi;
    ULONG  dostype;
    ULONG  version    = 0;
    ULONG  stack_size = 4096;
    UBYTE *new_code = NULL;
    ULONG  new_code_size = 0;
    WORD   repl;
    char   dtbuf[16];

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_INIT)); return RETURN_ERROR; }

    /* TYPE (required) */
    v = kwarg(tok, ntok, "TYPE");
    if (!v)
        { sc_err(ln, GS(MSG_SCR_ADDFS_NEED_TYPE)); return RETURN_ERROR; }
    if (!Arg_DosType(v, &dostype)) {
        DP_SNPRINTF(s_msg, GS(MSG_ARG_TYPE_FMT), v);
        sc_err(ln, s_msg); return RETURN_ERROR;
    }

    /* VERSION (optional) */
    v = kwarg(tok, ntok, "VERSION");
    if (v && !Arg_Version(v, &version)) {
        DP_SNPRINTF(s_msg, GS(MSG_ARG_VERSION_FMT), v);
        sc_err(ln, s_msg); return RETURN_ERROR;
    }

    /* STACKSIZE (optional).  A 0 stack would stop the filesystem handler
       from starting, and a mistyped one must not quietly become the
       default. */
    v = kwarg(tok, ntok, "STACKSIZE");
    if (v) {
        LONG ss;
        if (!Arg_Range(v, 1, 0x7FFFFFFFL, &ss)) {
            DP_SNPRINTF(s_msg, GS(MSG_ARG_RANGE_FMT), "STACKSIZE", 1L, 0x7FFFFFFFL, v);
            sc_err(ln, s_msg); return RETURN_ERROR;
        }
        stack_size = (ULONG)ss;
    }

    /* "Add or replace": an entry of this DosType that is already there is
       replaced where it stands - two entries of one type would leave it to
       the boot ROM which handler it loads. */
    repl = RDB_FindFS(&s_st->rdb, dostype);
    if (repl < 0 && s_st->rdb.num_fs >= MAX_FILESYSTEMS)
        { sc_err(ln, GS(MSG_SCR_FS_TABLE_FULL)); return RETURN_ERROR; }

    /* FILE (optional) - load filesystem binary */
    v = kwarg(tok, ntok, "FILE");
    if (v && v[0]) {
        BPTR   fh;
        LONG   fsize;
        UBYTE *buf;

        DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDFS_LOADING_FMT), v);
        sc_puts(s_msg);

        fh = Open((STRPTR)v, MODE_OLDFILE);
        if (!fh) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDFS_CANT_OPEN_FMT), v);
            sc_err(ln, s_msg); return RETURN_ERROR;
        }

        Seek(fh, 0, OFFSET_END);
        fsize = Seek(fh, 0, OFFSET_BEGINNING);
        if (fsize <= 0) {
            Close(fh);
            sc_err(ln, GS(MSG_SCR_ADDFS_EMPTY));
            return RETURN_ERROR;
        }
        if (fsize > (LONG)MAX_FS_CODE_SIZE) {
            Close(fh);
            sc_err(ln, GS(MSG_SCR_ADDFS_TOO_BIG));
            return RETURN_ERROR;
        }

        buf = (UBYTE *)AllocVec((ULONG)fsize, MEMF_PUBLIC | MEMF_CLEAR);
        if (!buf) {
            Close(fh);
            sc_err(ln, GS(MSG_SCR_ADDFS_NOMEM));
            return RETURN_ERROR;
        }

        if (Read(fh, buf, fsize) != fsize) {
            FreeVec(buf); Close(fh);
            sc_err(ln, GS(MSG_SCR_ADDFS_READ_ERR));
            return RETURN_ERROR;
        }
        Close(fh);
        if (!RDB_IsLoadFile(buf, (ULONG)fsize)) {
            FreeVec(buf);
            sc_err(ln, GS(MSG_ADDFS_NOT_LOADFILE));
            return RETURN_ERROR;
        }

        new_code      = buf;
        new_code_size = (ULONG)fsize;

        {
            char szbuf[20];
            FormatSize((UQUAD)fsize, szbuf);
            DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDFS_LOADED_FMT), szbuf);
            sc_puts(s_msg);
        }
    }

    FormatDosType(dostype, dtbuf);
    if (repl >= 0) {
        /* keep the entry's place and what the line does not give: its other
           header fields, and its code when there is no FILE */
        fi = &s_st->rdb.filesystems[repl];
        DP_SNPRINTF(s_msg, GS(MSG_ADDFS_REPLACING_FMT), dtbuf);
        sc_puts(s_msg);
        if (new_code) {
            if (fi->code) FreeVec(fi->code);
            fi->code      = new_code;
            fi->code_size = new_code_size;
            fi->version   = version;
        } else {
            sc_puts(GS(MSG_ADDFS_KEEP_CODE));
            if (kwarg(tok, ntok, "VERSION")) fi->version = version;
        }
        if (kwarg(tok, ntok, "STACKSIZE")) fi->stack_size = stack_size;
        fi->patch_flags |= 0x180UL;   /* enable stack/priority fields */
        /* 0x100 patches GlobalVec: the entry must then say -1 (a C
           handler), not a 0 another tool left there (0 = BCPL startup) */
        fi->global_vec   = -1L;
    } else {
        fi = &s_st->rdb.filesystems[s_st->rdb.num_fs];
        memset(fi, 0, sizeof(*fi));
        fi->dos_type     = dostype;
        fi->version      = version;
        fi->patch_flags  = 0x180UL;   /* enable stack/priority fields */
        fi->stack_size   = stack_size;
        fi->priority     = 0;
        fi->global_vec   = (ULONG)-1L;
        fi->seg_list_blk = RDB_END_MARK;
        fi->code         = new_code;
        fi->code_size    = new_code_size;
        s_st->rdb.num_fs++;
    }
    s_st->dirty = TRUE;

    if (version)
        DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDFS_ADDED_VER_FMT),
                dtbuf,
                (ULONG)(version >> 16), (ULONG)(version & 0xFFFF));
    else
        DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDFS_ADDED_FMT), dtbuf);
    sc_puts(s_msg);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* GROW                                                                */
/*                                                                     */
/*   GROW <drive> <size[KMG]|END>                                      */
/*                                                                     */
/* Extend an existing FFS/SFS/PFS partition and grow its filesystem to */
/* match - all in one step.  <size> is the amount to ADD (e.g. 100M);  */
/* if it exceeds the free space after the partition it is clamped to    */
/* the maximum.  END uses all the free space.  Each step is narrated    */
/* so a script run shows exactly what the tool is doing, and the RDB is */
/* written immediately after a successful grow so the on-disk geometry  */
/* and the filesystem never disagree.                                   */
/* ------------------------------------------------------------------ */

enum { GROW_FS_NONE, GROW_FS_FFS, GROW_FS_SFS, GROW_FS_PFS };

/* Progress callback: indent and print each step the grow reports. */
static void script_grow_progress(void *ud, const char *msg)
{
    /* room for a whole engine message (see cli_grow_progress) */
    static char buf[ENGINE_ERRBUF_SIZE + 16];
    (void)ud;
    DP_SNPRINTF(buf, GS(MSG_SCR_GROW_STEP_FMT), msg);
    sc_puts(buf);
}

static LONG do_grow(ULONG ln, char **tok, UWORD ntok)
{
    struct PartInfo *pi = NULL;
    const char *sizestr;
    char  name[32];
    char  szbuf[20], step[80], rmerr[80], mnt[40];
    UWORD nlen, i;
    ULONG heads, sectors, blks_cyl;
    ULONG gap_max, old_hi, new_hi;
    int   fskind;
    BOOL  to_end, ok;
    BOOL  no_unmount = FALSE;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN_INIT)); return RETURN_ERROR; }

    /* Positional: tok[1] = drive, tok[2] = size.  Optional trailing
       NOUNMOUNT keyword grows the volume in place (boot partition / any
       volume with open files) and requires a reboot afterwards. */
    if (ntok < 3) { sc_puts(GS(MSG_SCR_GROW_USAGE)); return RETURN_ERROR; }
    for (i = 3; i < ntok; i++)
        if (ci_eq(tok[i], "NOUNMOUNT")) no_unmount = TRUE;

    strncpy(name, tok[1], 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) { sc_puts(GS(MSG_SCR_GROW_USAGE)); return RETURN_ERROR; }
    sizestr = tok[2];

    /* Find the partition. */
    for (i = 0; i < s_st->rdb.num_parts; i++) {
        if (ci_eq(s_st->rdb.parts[i].drive_name, name)) { pi = &s_st->rdb.parts[i]; break; }
    }
    if (!pi) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_NOT_FOUND_FMT), name);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }

    /* Filesystem must be one we can grow. */
    if      (FFS_IsSupportedType(pi->dos_type)) fskind = GROW_FS_FFS;
    else if (SFS_IsSupportedType(pi->dos_type)) fskind = GROW_FS_SFS;
    else if (PFS_IsSupportedType(pi->dos_type)) fskind = GROW_FS_PFS;
    else {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_UNSUPPORTED_FMT), pi->drive_name);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }

    /* Geometry (fall back to RDB geometry when the part fields are 0). */
    heads    = pi->heads   > 0 ? pi->heads   : s_st->rdb.heads;
    sectors  = pi->sectors > 0 ? pi->sectors : s_st->rdb.sectors;
    /* 512-byte DEVICE blocks per cylinder: a partition with DE_SIZEBLOCK
       1024+ (the OS 3.2 tools on large disks) counts its heads x sectors in
       blocks of that size. */
    blks_cyl = heads * sectors
               * ((pi->block_size >= 1024) ? (pi->block_size / 512) : 1);
    if (blks_cyl == 0) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_BAD_SIZE_FMT), sizestr);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }

    /* Highest cylinder we may grow into: the disk end, capped by the start
       of any partition that begins after this one (found by device block -
       the neighbours may count other cylinders). */
    gap_max = MBR_PartMaxHighCyl(&s_st->s_mbr, &s_st->rdb, pi, pi->low_cyl);
    /* (...and by the next PC partition in the MBR) */
    if (gap_max <= pi->high_cyl) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_NO_SPACE_FMT), pi->drive_name);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }

    old_hi = pi->high_cyl;
    to_end = (ci_eq(sizestr, "END") || ci_eq(sizestr, "MAX"));
    if (to_end) {
        new_hi = gap_max;
    } else {
        UQUAD bytes = parse_size_bytes(sizestr);
        UQUAD add_cyls;                 /* 64 bit: never cut to 32 and wrapped */
        if (bytes == 0) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_BAD_SIZE_FMT), sizestr);
            sc_puts(s_msg);
            return RETURN_ERROR;
        }
        add_cyls = bytes / ((UQUAD)blks_cyl * 512UL);
        if (add_cyls == 0) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_BAD_SIZE_FMT), sizestr);
            sc_puts(s_msg);
            return RETURN_ERROR;
        }
        if (add_cyls <= (UQUAD)(gap_max - old_hi)) {
            new_hi = old_hi + (ULONG)add_cyls;
        } else {
            /* Requested more than there is - clamp to the maximum. */
            new_hi = gap_max;
            FormatSize((UQUAD)(new_hi - old_hi) * blks_cyl * 512UL, szbuf);
            DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_CLAMP_FMT), szbuf);
            sc_puts(s_msg);
        }
    }

    /* Announce the plan: drive, old -> new cylinder, amount added. */
    FormatSize((UQUAD)(new_hi - old_hi) * blks_cyl * 512UL, szbuf);
    DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_PLAN_FMT),
            pi->drive_name, (ULONG)old_hi, (ULONG)new_hi, szbuf);
    sc_puts(s_msg);

    if (!sc_resize_precheck(pi, new_hi)) return RETURN_ERROR;
    sc_boot_limit(pi, new_hi, FALSE);

    if (s_st->dryrun) {
        sc_puts(GS(MSG_SCR_GROW_DRYRUN));
        return RETURN_OK;
    }

    sc_puts(GS(MSG_RESIZE_NO_WARRANTY)); sc_puts("\n");
    DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_ASK), pi->drive_name);
    if (!sc_ask_yn(s_msg)) { sc_puts(GS(MSG_SCR_ABORTED)); return RETURN_ERROR; }

    /* Commit the new size in memory, then run the grow offline. */
    rmerr[0] = '\0';
    pi->high_cyl = new_hi;

    /* Unmount first - the grow writes filesystem blocks directly and must not
       run under a live handler.  NOUNMOUNT skips this (the per-FS grow still
       Inhibit()s its writes); the live handler keeps the old DosEnvec, so a
       reboot is required and we never remount. */
    if (!no_unmount) {
        DP_SNPRINTF(step, GS(MSG_GROW_PROG_UNMOUNTING_FMT), pi->drive_name);
        script_grow_progress(NULL, step);
    }
    /* By the blocks the partition has on disk, not by its name; a grow also
       clears the cylinders it takes over (partmove.h PART_ResizeGate). */
    {
        int gate = PART_ResizeGate(s_st->bd, &s_st->rdb, pi, old_hi,
                                   no_unmount, s_msg);
        if (gate == PART_RSZ_BUSY || gate == PART_RSZ_REFUSED) {
            pi->high_cyl = old_hi;                 /* undo */
            sc_puts(s_msg); sc_puts("\n");
            sc_puts(GS(MSG_SCR_ABORTED));
            return RETURN_ERROR;
        }
    }

    s_msg[0] = '\0';      /* what the engine leaves here is its message */
    switch (fskind) {
        case GROW_FS_SFS:
            ok = SFS_GrowPartition(s_st->bd, &s_st->rdb, pi, old_hi, 0,
                                   s_msg, script_grow_progress, NULL);
            break;
        case GROW_FS_PFS:
            ok = PFS_GrowPartition(s_st->bd, &s_st->rdb, pi, old_hi,
                                   s_msg, script_grow_progress, NULL);
            break;
        default:
            ok = FFS_GrowPartition(s_st->bd, &s_st->rdb, pi, old_hi, 0,
                                   s_msg, script_grow_progress, NULL);
            break;
    }

    if (!ok) {
        /* Grow failed - restore the size and remount so the user keeps a
           working volume.  s_msg holds the diagnostic from the grow. */
        strncpy(s_diag, s_msg, sizeof(s_diag) - 1); s_diag[sizeof(s_diag) - 1] = '\0';
        pi->high_cyl = old_hi;
        /* Only remount if we unmounted; NOUNMOUNT only Inhibited (already
           released by the grow routine). */
        if (!no_unmount)
            RemountPartition(s_st->bd, &s_st->rdb, pi, mnt, rmerr, sizeof(rmerr));
        DP_SNPRINTF(s_diagout, GS(MSG_SCR_GROW_FAIL_FMT), s_diag);
        sc_puts(s_diagout);
        return RETURN_ERROR;
    }
    /* Success can come with a message: the engine's summary and any
       WARNING about a step after its commit point (see cli.c). */
    if (s_msg[0]) { sc_puts(s_msg); sc_puts("\n"); }

    /* Write the RDB now so the on-disk geometry matches the grown FS. */
    script_grow_progress(NULL, GS(MSG_GROW_PROG_WRITING_RDB));
    sc_puts(GS(MSG_SCR_WRITING_RDB));
    /* Filesystem already resized on disk: retry once, then print the exact
       recovery (see cli.c) - the table must not stay out of step. */
    if (!sc_write_rdb(s_st->bd, &s_st->rdb) && !sc_write_rdb(s_st->bd, &s_st->rdb)) {
        sc_puts(GS(MSG_SCR_FAILED));
        DP_SNPRINTF(s_msg, GS(MSG_CLI_RESIZE_RDBFAIL_FMT),
                    pi->drive_name,
                    (unsigned long)pi->low_cyl, (unsigned long)pi->high_cyl,
                    (unsigned long)pi->low_cyl, (unsigned long)old_hi,
                    pi->drive_name, (unsigned long)pi->high_cyl);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }
    sc_puts(GS(MSG_SCR_OK_DOT));
    s_st->dirty = FALSE;

    /* FFS can remount live (no reboot); SFS/PFS leave the volume inhibited.
       NOUNMOUNT always needs a reboot (handler still on the old DosEnvec). */
    if (fskind == GROW_FS_FFS && !no_unmount) {
        DP_SNPRINTF(step, GS(MSG_GROW_PROG_REMOUNTING_FMT), pi->drive_name);
        script_grow_progress(NULL, step);
        if (RemountPartition(s_st->bd, &s_st->rdb, pi, mnt, rmerr, sizeof(rmerr))) {
            MaterializeVolume(mnt);
            DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_REMOUNTED_FMT), pi->drive_name);
            sc_puts(s_msg);
            return RETURN_OK;
        }
    }

    /* NOUNMOUNT: FFS released its Inhibit after the grow, so the live handler
       could write to the volume again - with the OLD root/DosEnvec, which now
       diverges from the relocated on-disk root.  Re-inhibit and leave it
       locked until the mandatory reboot (matches the SFS/PFS pending-reboot
       state; idempotent for those). */
    /* Only a real device has a live handler of that name; for an image
       file "DH0:" would be the running system's own volume. */
    if (no_unmount && s_st->bd->backend == BD_DEVICE) {
        char inh[40];
        DP_SNPRINTF(inh, "%s:", pi->drive_name);
        Inhibit((STRPTR)inh, DOSTRUE);
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_REBOOT_FMT), pi->drive_name);
    sc_puts(s_msg);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* SHRINK - shrink a partition + its filesystem                       */
/*   SHRINK <drive> <size[KMG]|MIN> [NOUNMOUNT]                       */
/*                                                                     */
/* size = amount to REMOVE (mirrors GROW's amount-to-add); MIN takes  */
/* the partition down to the scan floor.  FFS only for now (PFS/SFS    */
/* follow filesystem by filesystem).  Same offline model as GROW:     */
/* unmount -> FS surgery -> RDB write -> remount (or NOUNMOUNT +      */
/* mandatory reboot).                                                  */
/* ------------------------------------------------------------------ */

static LONG do_shrink(ULONG ln, char **tok, UWORD ntok)
{
    struct PartInfo *pi = NULL;
    struct ShrinkReport rep;
    const char *sizestr;
    char  name[32], szbuf[20], step[80], rmerr[80], mnt[40];
    char  scanerr[ENGINE_ERRBUF_SIZE];
    UWORD nlen, i;
    ULONG heads, sectors, blks_cyl, ncyl, bpc_fs, min_cyls, min_high;
    ULONG old_hi, new_hi;
    BOOL  to_min, ok, no_unmount = FALSE;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN_INIT)); return RETURN_ERROR; }
    if (ntok < 3) { sc_puts(GS(MSG_SHR_USAGE)); return RETURN_ERROR; }
    for (i = 3; i < ntok; i++)
        if (ci_eq(tok[i], "NOUNMOUNT")) no_unmount = TRUE;

    strncpy(name, tok[1], 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) { sc_puts(GS(MSG_SHR_USAGE)); return RETURN_ERROR; }
    sizestr = tok[2];

    for (i = 0; i < s_st->rdb.num_parts; i++)
        if (ci_eq(s_st->rdb.parts[i].drive_name, name)) { pi = &s_st->rdb.parts[i]; break; }
    if (!pi) {
        DP_SNPRINTF(s_msg, GS(MSG_SHR_NOT_FOUND_FMT), name);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }

    int fskind;
    if      (FFS_IsSupportedType(pi->dos_type)) fskind = GROW_FS_FFS;
    else if (PFS_IsSupportedType(pi->dos_type)) fskind = GROW_FS_PFS;
    else if (SFS_IsSupportedType(pi->dos_type)) fskind = GROW_FS_SFS;
    else {
        DP_SNPRINTF(s_msg, GS(MSG_SHR_UNSUPPORTED_FMT),
                pi->drive_name, (unsigned long)pi->dos_type);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }

    heads    = pi->heads   > 0 ? pi->heads   : s_st->rdb.heads;
    sectors  = pi->sectors > 0 ? pi->sectors : s_st->rdb.sectors;
    /* 512-byte DEVICE blocks per cylinder: a partition with DE_SIZEBLOCK
       1024+ (the OS 3.2 tools on large disks) counts its heads x sectors in
       blocks of that size. */
    blks_cyl = heads * sectors
               * ((pi->block_size >= 1024) ? (pi->block_size / 512) : 1);
    ncyl     = pi->high_cyl - pi->low_cyl + 1;
    if (blks_cyl == 0 || ncyl == 0) {
        DP_SNPRINTF(s_msg, GS(MSG_SHR_BAD_SIZE_FMT), sizestr);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }

    sc_puts(GS(MSG_SHR_SCANNING));
    memset(&rep, 0, sizeof(rep)); scanerr[0] = '\0';
    if (!((fskind == GROW_FS_PFS)
          ? PFS_ShrinkInfo(s_st->bd, &s_st->rdb, pi, &rep, scanerr)
          : (fskind == GROW_FS_SFS)
          ? SFS_ShrinkInfo(s_st->bd, &s_st->rdb, pi, &rep, scanerr)
          : FFS_ShrinkInfo(s_st->bd, &s_st->rdb, pi, &rep, scanerr))) {
        DP_SNPRINTF(s_msg, GS(MSG_SHR_FAIL_FMT), scanerr);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }
    bpc_fs = (rep.total_blocks >= ncyl) ? rep.total_blocks / ncyl : 0;
    if (bpc_fs == 0) {
        DP_SNPRINTF(s_msg, GS(MSG_SHR_BAD_SIZE_FMT), sizestr);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }
    min_cyls = (rep.min_blocks + bpc_fs - 1) / bpc_fs;
    if (min_cyls == 0) min_cyls = 1;
    min_high = pi->low_cyl + min_cyls - 1;

    old_hi = pi->high_cyl;
    if (min_high >= old_hi) {
        DP_SNPRINTF(s_msg, GS(MSG_SHR_NOTHING_FMT), pi->drive_name);
        sc_puts(s_msg);
        return RETURN_OK;
    }

    /* Size semantics: bare value = TARGET size ("make it 30M"),
       leading '-' = relative ("shrink by 30M"), MIN = down to the floor. */
    to_min = ci_eq((char *)sizestr, "MIN");
    if (to_min) {
        new_hi = min_high;
    } else {
        BOOL  relative = (sizestr[0] == '-');
        UQUAD bytes    = parse_size_bytes(relative ? sizestr + 1 : sizestr);
        UQUAD cylbytes = (UQUAD)blks_cyl * 512UL;
        /* A target below one cylinder is a forgotten suffix ("SIZE=40"),
           not a wish to shrink to the minimum - that is spelled MIN. */
        if (bytes == 0 || (!relative && bytes < cylbytes)) {
            DP_SNPRINTF(s_msg, GS(MSG_SHR_BAD_SIZE_FMT), sizestr);
            sc_puts(s_msg);
            return RETURN_ERROR;
        }
        if (relative) {
            UQUAD rem_cyls = bytes / cylbytes;      /* 64 bit: no truncation */
            if (rem_cyls == 0) {
                DP_SNPRINTF(s_msg, GS(MSG_SHR_BAD_SIZE_FMT), sizestr);
                sc_puts(s_msg);
                return RETURN_ERROR;
            }
            new_hi = (rem_cyls < (UQUAD)(old_hi - pi->low_cyl))
                     ? old_hi - (ULONG)rem_cyls : min_high;
        } else {
            UQUAD new_ncyl = bytes / cylbytes + ((bytes % cylbytes) ? 1 : 0);
            if (new_ncyl == 0) new_ncyl = 1;
            /* a target at or above the present size (also one too large
               for 32 bits) is not a shrink */
            if (new_ncyl > (UQUAD)(old_hi - pi->low_cyl))
                new_hi = old_hi;
            else
                new_hi = pi->low_cyl + (ULONG)new_ncyl - 1;
            if (new_hi >= old_hi) {
                DP_SNPRINTF(s_msg, GS(MSG_SHR_NOT_SMALLER_FMT),
                        pi->drive_name);
                sc_puts(s_msg);
                return RETURN_WARN;
            }
        }
        if (new_hi < min_high) {
            new_hi = min_high;
            FormatSize((UQUAD)(old_hi - new_hi) * blks_cyl * 512UL, szbuf);
            DP_SNPRINTF(s_msg, GS(MSG_SHR_CLAMP_FMT), szbuf);
            sc_puts(s_msg);
        }
    }

    FormatSize((UQUAD)(old_hi - new_hi) * blks_cyl * 512UL, szbuf);
    DP_SNPRINTF(s_msg, GS(MSG_SHR_PLAN_FMT),
            pi->drive_name, (ULONG)old_hi, (ULONG)new_hi, szbuf);
    sc_puts(s_msg);

    if (!sc_resize_precheck(pi, new_hi)) return RETURN_ERROR;

    if (s_st->dryrun) {
        sc_puts(GS(MSG_SHR_DRYRUN));
        return RETURN_OK;
    }

    sc_puts(GS(MSG_RESIZE_NO_WARRANTY)); sc_puts("\n");
    DP_SNPRINTF(s_msg, GS(MSG_SHR_ASK), pi->drive_name);
    if (!sc_ask_yn(s_msg)) { sc_puts(GS(MSG_SCR_ABORTED)); return RETURN_ERROR; }

    rmerr[0] = '\0';
    pi->high_cyl = new_hi;

    if (!no_unmount) {
        DP_SNPRINTF(step, GS(MSG_GROW_PROG_UNMOUNTING_FMT), pi->drive_name);
        script_grow_progress(NULL, step);
    }
    /* By the blocks the partition has on disk, not by its name; a grow also
       clears the cylinders it takes over (partmove.h PART_ResizeGate). */
    {
        int gate = PART_ResizeGate(s_st->bd, &s_st->rdb, pi, old_hi,
                                   no_unmount, s_msg);
        if (gate == PART_RSZ_BUSY || gate == PART_RSZ_REFUSED) {
            pi->high_cyl = old_hi;                 /* undo */
            sc_puts(s_msg); sc_puts("\n");
            sc_puts(GS(MSG_SCR_ABORTED));
            return RETURN_ERROR;
        }
    }

    s_msg[0] = '\0';
    ok = (fskind == GROW_FS_PFS)
         ? PFS_ShrinkPartition(s_st->bd, &s_st->rdb, pi, old_hi,
                               s_msg, script_grow_progress, NULL)
         : (fskind == GROW_FS_SFS)
         ? SFS_ShrinkPartition(s_st->bd, &s_st->rdb, pi, old_hi,
                               s_msg, script_grow_progress, NULL)
         : FFS_ShrinkPartition(s_st->bd, &s_st->rdb, pi, old_hi,
                               s_msg, script_grow_progress, NULL);

    if (!ok) {
        strncpy(s_diag, s_msg, sizeof(s_diag) - 1); s_diag[sizeof(s_diag) - 1] = '\0';
        pi->high_cyl = old_hi;
        if (!no_unmount)
            RemountPartition(s_st->bd, &s_st->rdb, pi, mnt, rmerr, sizeof(rmerr));
        DP_SNPRINTF(s_diagout, GS(MSG_SHR_FAIL_FMT), s_diag);
        sc_puts(s_diagout);
        return RETURN_ERROR;
    }
    if (s_msg[0]) { sc_puts(s_msg); sc_puts("\n"); }

    script_grow_progress(NULL, GS(MSG_GROW_PROG_WRITING_RDB));
    sc_puts(GS(MSG_SCR_WRITING_RDB));
    /* Filesystem already resized on disk: retry once, then print the exact
       recovery (see cli.c) - the table must not stay out of step. */
    if (!sc_write_rdb(s_st->bd, &s_st->rdb) && !sc_write_rdb(s_st->bd, &s_st->rdb)) {
        sc_puts(GS(MSG_SCR_FAILED));
        DP_SNPRINTF(s_msg, GS(MSG_CLI_RESIZE_RDBFAIL_FMT),
                    pi->drive_name,
                    (unsigned long)pi->low_cyl, (unsigned long)pi->high_cyl,
                    (unsigned long)pi->low_cyl, (unsigned long)old_hi,
                    pi->drive_name, (unsigned long)pi->high_cyl);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }
    sc_puts(GS(MSG_SCR_OK_DOT));
    s_st->dirty = FALSE;

    /* Live remount is FFS-only, same as GROW - PFS keeps its stale
       in-memory rootblock until a reboot. */
    if (fskind == GROW_FS_FFS && !no_unmount) {
        DP_SNPRINTF(step, GS(MSG_GROW_PROG_REMOUNTING_FMT), pi->drive_name);
        script_grow_progress(NULL, step);
        if (RemountPartition(s_st->bd, &s_st->rdb, pi, mnt, rmerr, sizeof(rmerr))) {
            MaterializeVolume(mnt);
            DP_SNPRINTF(s_msg, GS(MSG_SHR_REMOUNTED_FMT), pi->drive_name);
            sc_puts(s_msg);
            return RETURN_OK;
        }
    }

    /* Only a real device has a live handler of that name; for an image
       file "DH0:" would be the running system's own volume. */
    if (no_unmount && s_st->bd->backend == BD_DEVICE) {
        char inh[40];
        DP_SNPRINTF(inh, "%s:", pi->drive_name);
        Inhibit((STRPTR)inh, DOSTRUE);
    }
    DP_SNPRINTF(s_msg, GS(MSG_SHR_REBOOT_FMT), pi->drive_name);
    sc_puts(s_msg);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* SHRINKINFO - read-only minimum-shrinkable-size report              */
/*   SHRINKINFO <drive>                                               */
/*                                                                     */
/* No dryrun gate: this command never writes, so it runs identically   */
/* in DRYRUN mode (useful for planning a layout change up front).      */
/* ------------------------------------------------------------------ */

static void sc_si_emit(void *ud, const char *line)
{
    (void)ud;
    sc_puts(line);
}

static LONG do_shrinkinfo(ULONG ln, char **tok, UWORD ntok)
{
    struct PartInfo *pi = NULL;
    char  name[32];
    UWORD nlen, i;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN_INIT)); return RETURN_ERROR; }
    if (ntok < 2) { sc_puts(GS(MSG_SI_USAGE)); return RETURN_ERROR; }

    strncpy(name, tok[1], 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) { sc_puts(GS(MSG_SI_USAGE)); return RETURN_ERROR; }

    for (i = 0; i < s_st->rdb.num_parts; i++)
        if (ci_eq(s_st->rdb.parts[i].drive_name, name)) { pi = &s_st->rdb.parts[i]; break; }
    if (!pi) {
        DP_SNPRINTF(s_msg, GS(MSG_SI_NOT_FOUND_FMT), name);
        sc_puts(s_msg);
        return RETURN_ERROR;
    }

    return ShrinkInfo_Run(s_st->bd, &s_st->rdb, pi, sc_si_emit, NULL);
}

/* ------------------------------------------------------------------ */
/* PARTOUT <drive> <file>  - dump a partition to a self-describing file */
/* PARTIN  <file> <drive>  - restore a dump into an existing partition  */
/* ------------------------------------------------------------------ */

static void script_move_progress(void *ud, ULONG done, ULONG total,
                                 const char *phase)
{
    static ULONG last = 0;
    ULONG pct;
    (void)ud;
    if (total == 0) return;
    pct = dp_pct(done, total);
    if (done != total && pct < last + 20) return;
    last = (done == total) ? 0 : pct;
    DP_SNPRINTF(s_msg, GS(MSG_SCR_GROW_STEP_FMT), phase);
    sc_puts(s_msg);
}

static struct PartInfo *sc_find_part(const char *name_s, char *namebuf)
{
    UWORD i, nlen;
    strncpy(namebuf, name_s, 30); namebuf[30] = '\0';
    nlen = (UWORD)strlen(namebuf);
    if (nlen > 0 && namebuf[nlen - 1] == ':') namebuf[--nlen] = '\0';
    if (nlen == 0) return NULL;
    for (i = 0; i < s_st->rdb.num_parts; i++)
        if (ci_eq(s_st->rdb.parts[i].drive_name, namebuf))
            return &s_st->rdb.parts[i];
    return NULL;
}

static LONG do_partout(ULONG ln, char **tok, UWORD ntok)
{
    struct PartInfo *pi;
    char  name[32], err[128], dt[16];

    if (!s_st->bd)  { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN_INIT)); return RETURN_ERROR; }
    if (ntok < 3) { sc_puts(GS(MSG_SCR_PARTOUT_USAGE)); return RETURN_ERROR; }

    pi = sc_find_part(tok[1], name);
    if (!pi) { DP_SNPRINTF(s_msg, GS(MSG_PC_NOT_FOUND_FMT), name); sc_puts(s_msg); return RETURN_ERROR; }
    if (!pi->heads)   pi->heads   = s_st->rdb.heads;
    if (!pi->sectors) pi->sectors = s_st->rdb.sectors;

    if (s_st->dryrun) { sc_puts(GS(MSG_SCR_PARTOUT_DRYRUN)); return RETURN_OK; }

    err[0] = '\0';
    if (!PartClone_DumpToFile(s_st->bd, pi, tok[2],
                              script_move_progress, NULL, err, sizeof(err))) {
        sc_puts(err); return RETURN_ERROR;
    }
    FormatDosType(pi->dos_type, dt);
    DP_SNPRINTF(s_msg, GS(MSG_PC_DUMP_OK_FMT), pi->drive_name, dt, tok[2]);
    sc_puts(s_msg);
    if (err[0]) { sc_puts(err); return RETURN_WARN; }   /* zero-filled holes */
    return RETURN_OK;
}

static LONG do_partin(ULONG ln, char **tok, UWORD ntok)
{
    struct PartInfo *pi;
    char  name[32], err[128];

    if (!s_st->bd)  { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN_INIT)); return RETURN_ERROR; }
    if (ntok < 3) { sc_puts(GS(MSG_SCR_PARTIN_USAGE)); return RETURN_ERROR; }

    pi = sc_find_part(tok[2], name);
    if (!pi) { DP_SNPRINTF(s_msg, GS(MSG_PC_NOT_FOUND_FMT), name); sc_puts(s_msg); return RETURN_ERROR; }

    if (s_st->dryrun) { sc_puts(GS(MSG_SCR_PARTIN_DRYRUN)); return RETURN_OK; }
    if (!sc_confirm_now("PARTIN")) return RETURN_ERROR;

    err[0] = '\0';
    if (!PartClone_RestoreToPart(s_st->bd, &s_st->rdb, pi, tok[1],
                                 script_move_progress, NULL, err, sizeof(err))) {
        sc_puts(err); return RETURN_ERROR;
    }
    script_grow_progress(NULL, GS(MSG_GROW_PROG_WRITING_RDB));
    sc_puts(GS(MSG_SCR_WRITING_RDB));
    if (!sc_write_rdb(s_st->bd, &s_st->rdb)) { sc_puts(GS(MSG_SCR_FAILED)); return RETURN_ERROR; }
    sc_puts(GS(MSG_SCR_OK_DOT));
    s_st->dirty = FALSE;
    DP_SNPRINTF(s_msg, GS(MSG_PC_RESTORE_OK_FMT), name, pi->drive_name);
    sc_puts(s_msg);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* RESCUE [DEEP] [REPORT] - scan for lost partitions (rescue.c)       */
/*   The scan itself only reads.  Unless REPORT is given, what it     */
/*   finds is merged into the in-memory RDB (a fresh one when the     */
/*   disk has none) exactly like ADDPART/ADDFS would: nothing reaches */
/*   the disk before WRITE.  No dryrun gate needed for that reason.   */
/* ------------------------------------------------------------------ */

static BOOL script_prog_cb(void *ud, ULONG cur, ULONG total);
static ULONG s_prog_pct;
static ULONG s_prog_blocks;

static LONG do_rescue(ULONG ln, char **tok, UWORD ntok)
{
    struct RescueResult *res;
    char   err[96];
    BOOL   deep = FALSE, report = FALSE;
    UWORD  i;
    LONG   rc = RETURN_OK;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    for (i = 1; i < ntok; i++) {
        if      (ci_eq(tok[i], "DEEP"))   deep = TRUE;
        else if (ci_eq(tok[i], "REPORT")) report = TRUE;
        else { sc_err(ln, GS(MSG_SCR_RESCUE_USAGE)); return RETURN_ERROR; }
    }

    res = (struct RescueResult *)AllocVec(sizeof(*res), MEMF_PUBLIC | MEMF_CLEAR);
    if (!res) { sc_err(ln, GS(MSG_RDBC_OUT_OF_MEMORY)); return RETURN_ERROR; }

    DP_SNPRINTF(s_msg, GS(MSG_RS_START_FMT),
            (unsigned long)(s_st->bd->block_size
                            ? s_st->bd->total_bytes / s_st->bd->block_size : 0));
    sc_puts(s_msg);

    s_prog_pct = 0; s_prog_blocks = 0;
    if (!Rescue_Scan(s_st->bd, deep, script_prog_cb, NULL, res, err)) {
        sc_puts(err);
        FreeVec(res);
        return RETURN_ERROR;
    }
    Rescue_Report(res, sc_si_emit, NULL);

    if (res->cancelled) {
        /* Half a scan must never become a partition table. */
        sc_puts(GS(MSG_RS_WR_SCAN_CANCELLED));
        rc = RETURN_ERROR;
    } else if (report) {
        sc_puts(GS(MSG_RS_FOOTER));
    } else {
        if (!s_st->rdb_ready || !s_st->rdb.valid) {
            RDB_FreeCode(&s_st->rdb);
            memset(&s_st->rdb, 0, sizeof(s_st->rdb));    /* build a fresh one */
        }
        if (Rescue_Apply(s_st->bd, res, &s_st->rdb, sc_si_emit, NULL) > 0) {
            s_st->rdb_ready = TRUE;
            s_st->dirty     = TRUE;
            sc_puts(GS(MSG_SCR_RESCUE_LOADED));
        } else if (!s_st->rdb.valid) {
            s_st->rdb_ready = FALSE;
        }
    }

    FreeVec(res);
    return rc;
}

/* ------------------------------------------------------------------ */
/* CLEARRDB - zero the RDB / MBR / GPT area so the disk is blank      */
/*   CLEARRDB                                                         */
/* ------------------------------------------------------------------ */

static LONG do_clearrdb(ULONG ln)
{
    struct ClearPlan plan;
    char   err[96];
    ULONG  zeroed = 0;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }

    { char mn[160];
      if (MountedPartitionsOnDevice(s_st->bd, mn, sizeof(mn))) {
          DP_SNPRINTF(s_msg, GS(MSG_CLI_DST_MOUNTED_FMT), s_st->bd->devname,
                      (unsigned long)s_st->bd->unit, mn);
          sc_puts(s_msg);
          if (!s_st->force) { sc_err(ln, GS(MSG_CLI_DST_MOUNTED_REFUSED)); return RETURN_ERROR; }
      } }

    ClearRDB_Plan(s_st->bd, s_st->rdb_ready ? &s_st->rdb : NULL, &s_st->s_mbr, &plan);
    if (plan.superfloppy)    sc_puts(GS(MSG_CLI_CLEARRDB_SUPERFLOPPY));
    if (plan.tail_uncertain) sc_puts(GS(MSG_CLI_CLEARRDB_TAIL_NOTE));
    if (plan.tail_over)      sc_puts(GS(MSG_CLI_CLEARRDB_TAIL_2TB));

    if (s_st->dryrun) {
        snprintf(s_msg, sizeof(s_msg), GS(MSG_SCR_CLEARRDB_DRYRUN_FMT),
                 (unsigned long)(plan.head_blocks - 1),
                 plan.gpt ? GS(MSG_CLI_CLEARRDB_GPT) : "");
        sc_puts(s_msg);
        return RETURN_OK;
    }
    if (!sc_confirm_now("CLEARRDB")) return RETURN_ERROR;

    if (!ClearRDB_Run(s_st->bd, &plan, &zeroed, err)) {
        snprintf(s_msg, sizeof(s_msg), GS(MSG_SCR_CLEARRDB_FAIL_FMT), err);
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }

    /* The disk is blank now: drop the in-memory RDB/MBR so a following
       INIT NEW starts from nothing and a stray WRITE has nothing to put back. */
    RDB_FreeCode(&s_st->rdb);
    memset(&s_st->rdb, 0, sizeof(s_st->rdb));
    memset(&s_st->s_mbr, 0, sizeof(s_st->s_mbr));
    s_st->mbr_parts_pending = FALSE;
    s_st->dirty = FALSE;

    snprintf(s_msg, sizeof(s_msg), GS(MSG_SCR_CLEARRDB_OK_FMT),
             (unsigned long)(plan.head_blocks - 1),
             plan.gpt ? GS(MSG_CLI_CLEARRDB_GPT) : "", (unsigned long)zeroed);
    sc_puts(s_msg);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* ZEROPART - overwrite every block in a partition with zeros         */
/*   ZEROPART NAME=<drive>                                            */
/* ------------------------------------------------------------------ */

static LONG do_zeropart(ULONG ln, char **tok, UWORD ntok)
{
    const char *v;
    char  name[32], err_buf[ENGINE_ERRBUF_SIZE];
    UWORD nlen, i;
    ULONG total_blocks;
    struct PartInfo *pi = NULL;
    BOOL ok;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN_INIT)); return RETURN_ERROR; }

    v = kwarg(tok, ntok, "NAME");
    if (!v || !v[0]) {
        sc_err(ln, GS(MSG_SCR_ZEROPART_NEED_NAME));
        return RETURN_ERROR;
    }
    strncpy(name, v, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    if (nlen == 0) {
        sc_err(ln, GS(MSG_SCR_ZEROPART_NEED_NAME));
        return RETURN_ERROR;
    }

    for (i = 0; i < s_st->rdb.num_parts; i++) {
        if (ci_eq(s_st->rdb.parts[i].drive_name, name)) {
            pi = &s_st->rdb.parts[i]; break;
        }
    }
    if (!pi) {
        snprintf(s_msg, sizeof(s_msg),
                 GS(MSG_SCR_ZEROPART_NOT_FOUND_FMT), name);
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }

    /* device blocks, as PART_Zero counts them */
    total_blocks = (ULONG)(RDB_PartEndBlock(&s_st->rdb, pi) -
                           RDB_PartStartBlock(&s_st->rdb, pi));

    if (s_st->dryrun) {
        snprintf(s_msg, sizeof(s_msg),
                 GS(MSG_SCR_ZEROPART_DRYRUN_FMT),
                 pi->drive_name, (unsigned long)total_blocks);
        sc_puts(s_msg);
        return RETURN_OK;
    }
    if (!sc_confirm_now("ZEROPART")) return RETURN_ERROR;

    ok = PART_Zero(s_st->bd, &s_st->rdb, pi, err_buf, NULL, NULL);

    if (ok) {
        snprintf(s_msg, sizeof(s_msg),
                 GS(MSG_SCR_ZEROPART_OK_FMT),
                 pi->drive_name, (unsigned long)total_blocks);
        sc_puts(s_msg);
    } else {
        snprintf(s_msg, sizeof(s_msg),
                 GS(MSG_SCR_ZEROPART_FAIL_FMT), err_buf);
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* WRITE                                                               */
/* ------------------------------------------------------------------ */

static LONG do_write(ULONG ln)
{
    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_WRITE_NO_DEV)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_WRITE_NO_RDB)); return RETURN_ERROR; }

    if (s_st->dryrun) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_WRITE_DRYRUN_FMT),
                (unsigned)s_st->rdb.num_parts,
                (unsigned)s_st->rdb.num_fs);
        sc_puts(s_msg);
        s_st->dirty = FALSE;
        return RETURN_OK;
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_WRITE_ABOUT_FMT),
            (unsigned)s_st->rdb.num_parts,
            (unsigned)s_st->rdb.num_fs);
    sc_puts(s_msg);
    if (!sc_ask_yn(GS(MSG_SCR_WRITE_ASK))) {
        sc_puts(GS(MSG_SCR_ABORTED));
        return RETURN_ERROR;
    }

    sc_puts(GS(MSG_SCR_WRITING_RDB));
    if (!sc_write_rdb(s_st->bd, &s_st->rdb)) {
        sc_puts(GS(MSG_SCR_FAILED));
        return RETURN_ERROR;
    }
    sc_puts(GS(MSG_SCR_OK_DOT));
    s_st->dirty = FALSE;

    /* Unmount the partitions deleted since the last WRITE - BEFORE any new
       partition is formatted or mounted: the handler of a deleted one must
       not be alive on those blocks.  Found by the blocks the deleted
       partition had, so a new partition with the same name changes nothing;
       a name that is not in the new table is unmounted by name as well. */
    {
        UWORD u, k;
        for (u = 0; u < s_st->unmount_count; u++) {
            const char *nm = s_st->unmount_names[u];
            BOOL re_added = FALSE, ok = TRUE;
            char err[96], who[48];
            if (!nm[0]) continue;
            for (k = 0; k < s_st->rdb.num_parts; k++)
                if (ci_eq(s_st->rdb.parts[k].drive_name, nm)) { re_added = TRUE; break; }
            err[0] = '\0';
            if (s_st->unmount_last[u] >= s_st->unmount_first[u])
                ok = TakeRangeOfflineWhy(s_st->bd, s_st->unmount_first[u],
                                         s_st->unmount_last[u],
                                         who, sizeof(who), err, sizeof(err));
            if (ok && !re_added)
                ok = UnmountPartition(s_st->bd, nm, NULL, NULL, err, sizeof(err));
            if (ok)
                DP_SNPRINTF(s_msg, GS(MSG_SCR_UNMOUNTED_FMT), nm);
            else
                DP_SNPRINTF(s_msg, GS(MSG_SCR_STILL_MOUNTED_FMT),
                        nm, err);
            sc_puts(s_msg);
        }
        s_st->unmount_count = 0;
    }

    /* Quick-format any partition that was given a VOLNAME: internal
       formatter by default, OS formatter with SAFE (see nativefmt.h).  The
       formatters refuse blocks a DOS device still covers (one that could
       not be unmounted above): that partition is reported as not
       formatted and needs a reboot first. */
    BOOL fmt_failed = FALSE;
    {
        UWORD i;
        for (i = 0; i < s_st->rdb.num_parts; i++) {
            struct PartInfo *pi = &s_st->rdb.parts[i];
            char err[200], mounted[40], note[240];
            if (!pi->want_format || pi->volume_name[0] == '\0') continue;
            if (Format_Partition(s_st->bd, &s_st->rdb, pi, pi->format_safe != 0,
                                 mounted, err, sizeof(err), note, sizeof(note))) {
                DP_SNPRINTF(s_msg, GS(MSG_SCR_FORMATTED_FMT),
                        mounted[0] ? mounted : pi->drive_name,
                        pi->volume_name);
            } else {
                DP_SNPRINTF(s_msg, GS(MSG_SCR_FMT_FAILED_FMT),
                        pi->drive_name, err);
                fmt_failed = TRUE;
            }
            sc_puts(s_msg);
            if (note[0]) {
                DP_SNPRINTF(s_msg, "  %s\n", note);
                sc_puts(s_msg);
            }
            pi->want_format = 0;
        }
    }

    /* The table is written, but a script must not carry on (to REBOOT, to
       copying files) as if its new volumes existed. */
    return fmt_failed ? RETURN_ERROR : RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* IMAGEOUT FILE=<path>  - dump open device to a new image file       */
/* IMAGEIN  FILE=<path>  - write image file back to open device       */
/* ------------------------------------------------------------------ */

static BOOL script_prog_cb(void *ud, ULONG cur, ULONG total)
{
    (void)ud;

    if (SetSignal(0, SIGBREAKF_CTRL_C) & SIGBREAKF_CTRL_C) {
        sc_puts(GS(MSG_SCR_CANCELLED));
        return FALSE;
    }

    if (total > 0) {
        ULONG pct = dp_pct(cur, total);
        if (cur != total && pct < s_prog_pct + 5) return TRUE;
        s_prog_pct = pct;
        DP_SNPRINTF(s_msg, GS(MSG_SCR_PROG_PCT_FMT),
                (unsigned long)pct,
                (unsigned long)cur, (unsigned long)total);
    } else {
        if (cur < s_prog_blocks + 102400) return TRUE;   /* every 50 MB */
        s_prog_blocks = cur;
        DP_SNPRINTF(s_msg, GS(MSG_SCR_PROG_BLOCKS_FMT), (unsigned long)cur);
    }
    sc_puts(s_msg);
    Flush(Output());
    return TRUE;
}

static LONG do_imageout(ULONG ln, char **tok, UWORD ntok)
{
    const char *path;
    char  errbuf[160];
    BOOL  ok;

    if (!s_st->bd) { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    path = kwarg(tok, ntok, "FILE");
    if (!path) { sc_err(ln, GS(MSG_SCR_IMAGEOUT_NEED_FILE)); return RETURN_ERROR; }

    if (s_st->dryrun) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_IMAGEOUT_DRYRUN_FMT), path);
        sc_puts(s_msg);
        return RETURN_OK;
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_WRITING_IMAGE_FMT), path);
    sc_puts(s_msg);
    s_prog_pct = 0;
    s_prog_blocks = 0;
    errbuf[0] = '\0';
    ok = ImageCopy_DiskToFile(s_st->bd, path, 0,
                              script_prog_cb, NULL,
                              errbuf, sizeof(errbuf));
    if (!ok) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_DUMP_FAILED_FMT), errbuf[0] ? errbuf : GS(MSG_SCR_UNKNOWN));
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }
    if (errbuf[0]) sc_puts(errbuf);   /* zero-filled holes */
    sc_puts(GS(MSG_SCR_DONE));
    return errbuf[0] ? RETURN_WARN : RETURN_OK;
}

static LONG do_imagein(ULONG ln, char **tok, UWORD ntok)
{
    const char *path;
    char  errbuf[160];
    BOOL  ok;

    if (!s_st->bd) { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    path = kwarg(tok, ntok, "FILE");
    if (!path) { sc_err(ln, GS(MSG_SCR_IMAGEIN_NEED_FILE)); return RETURN_ERROR; }

    /* an image that cannot fit is an error before the question, and in
       DRYRUN too */
    errbuf[0] = '\0';
    if (!ImageCopy_FileFits(s_st->bd, path, errbuf, sizeof(errbuf))) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_RESTORE_FAILED_FMT), errbuf[0] ? errbuf : GS(MSG_SCR_UNKNOWN));
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }

    if (s_st->dryrun) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_IMAGEIN_DRYRUN_FMT), path);
        sc_puts(s_msg);
        return RETURN_OK;
    }

    sc_puts(GS(MSG_SCR_IMAGEIN_WARN));
    if (!sc_ask_yn(GS(MSG_SCR_IMAGEIN_ASK))) {
        sc_puts(GS(MSG_SCR_ABORTED));
        return RETURN_ERROR;
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_READING_IMAGE_FMT), path);
    sc_puts(s_msg);
    { char mn[160];
      if (MountedPartitionsOnDevice(s_st->bd, mn, sizeof(mn))) {
          DP_SNPRINTF(s_msg, GS(MSG_CLI_DST_MOUNTED_FMT), s_st->bd->devname,
                      (unsigned long)s_st->bd->unit, mn);
          sc_puts(s_msg);
          if (!s_st->force) { sc_err(ln, GS(MSG_CLI_DST_MOUNTED_REFUSED)); return RETURN_ERROR; }
      } }
    s_prog_pct = 0;
    s_prog_blocks = 0;
    errbuf[0] = '\0';
    ok = ImageCopy_FileToDisk(s_st->bd, path,
                              script_prog_cb, NULL,
                              errbuf, sizeof(errbuf));
    if (!ok) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_RESTORE_FAILED_FMT), errbuf[0] ? errbuf : GS(MSG_SCR_UNKNOWN));
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }
    sc_puts(GS(MSG_SCR_DONE));
    /* The disk now holds the image: re-read the RDB AND the MBR (the old
       disk's PC partitions and queued MBR entries are gone with it) - the
       same reload RESTORE does. */
    restore_reload_rdb();
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* ADDMBR TYPE=<t> START=<cyl> END=<cyl|+size> [ACTIVE]              */
/* ------------------------------------------------------------------ */

static LONG do_addmbr(ULONG ln, char **tok, UWORD ntok)
{
    const char *v;
    UBYTE       mtype;
    ULONG       lo_cyl, hi_cyl;
    UBYTE       slot;
    ULONG       cyl_secs, lba_start, lba_size;
    BOOL        active = FALSE;
    char        typebuf[12];

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_INIT)); return RETURN_ERROR; }
    if (!s_st->s_mbr.valid)
        { sc_err(ln, GS(MSG_SCR_ADDMBR_NO_MBR)); return RETURN_ERROR; }
    if (!s_st->rdb.valid) {
        /* a plain PC disk: cylinders are the device's, as INFO shows them */
        const char *why = MBR_NoRDBRefusal(s_st->bd, &s_st->s_mbr);
        ULONG c = 0, h = 0, s = 0;
        if (why) { sc_err(ln, why); return RETURN_ERROR; }
        if (BlockDev_GetGeometry(s_st->bd, &c, &h, &s)) {
            s_st->rdb.heads   = h;
            s_st->rdb.sectors = s;
            s_st->rdb.hi_cyl  = MBR_LastCyl(h, s, s_st->bd->total_bytes / 512);
        }
    }
    if (s_st->rdb.heads == 0 || s_st->rdb.sectors == 0)
        { sc_err(ln, GS(MSG_SCR_ADDMBR_GEO_ZERO)); return RETURN_ERROR; }

    /* TYPE= (required) */
    v = kwarg(tok, ntok, "TYPE");
    if (!v || !v[0]) { sc_err(ln, GS(MSG_SCR_ADDMBR_USAGE)); return RETURN_ERROR; }
    mtype = MBR_ParseType(v);
    if (mtype == MBRT_EMPTY) { sc_err(ln, GS(MSG_SCR_ADDMBR_BAD_TYPE)); return RETURN_ERROR; }

    /* START= (required) */
    v = kwarg(tok, ntok, "START");
    if (!v || !parse_dec_strict(v, &lo_cyl))
        { sc_err(ln, GS(MSG_SCR_ADDMBR_BAD_START)); return RETURN_ERROR; }

    /* END= (required) - cylinder or +size */
    v = kwarg(tok, ntok, "END");
    if (!v || !parse_high(v, lo_cyl, s_st->rdb.hi_cyl,
                          s_st->rdb.heads, s_st->rdb.sectors, &hi_cyl))
        { sc_err(ln, GS(MSG_SCR_ADDMBR_BAD_END)); return RETURN_ERROR; }
    if (hi_cyl < lo_cyl)
        { sc_err(ln, GS(MSG_SCR_ADDMBR_BAD_END)); return RETURN_ERROR; }

    /* ACTIVE flag */
    active = has_flag(tok, ntok, "ACTIVE");

    /* Find a free MBR slot */
    for (slot = 0; slot < MBR_MAX_PARTS; slot++)
        if (!s_st->s_mbr.parts[slot].present) break;
    if (slot >= MBR_MAX_PARTS)
        { sc_err(ln, GS(MSG_SCR_ADDMBR_FULL)); return RETURN_ERROR; }
    if (MBR_RangePastEnd(hi_cyl, s_st->rdb.heads, s_st->rdb.sectors,
                         s_st->bd->total_bytes / 512)) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDMBR_PAST_END_FMT),
                    (unsigned long)MBR_LastCyl(s_st->rdb.heads, s_st->rdb.sectors,
                                               s_st->bd->total_bytes / 512));
        sc_err(ln, s_msg); return RETURN_ERROR;
    }
    /* same rules as the GUI: RDB reserved area and RDB partitions too */
    if (MBR_RangeConflicts(lo_cyl, hi_cyl, &s_st->rdb, &s_st->s_mbr, 0xFF))
        { sc_err(ln, GS(MSG_SCR_ADDMBR_OVERLAP)); return RETURN_ERROR; }

    /* Overlap check */
    {
        UBYTE ki;
        for (ki = 0; ki < MBR_MAX_PARTS; ki++) {
            ULONG elo, ehi;
            if (!s_st->s_mbr.parts[ki].present) continue;
            elo = MBR_LBAToCyl(s_st->s_mbr.parts[ki].lba_start,
                                s_st->rdb.heads, s_st->rdb.sectors);
            ehi = MBR_LBAToCyl(s_st->s_mbr.parts[ki].lba_start +
                                s_st->s_mbr.parts[ki].lba_size - 1,
                                s_st->rdb.heads, s_st->rdb.sectors);
            if (lo_cyl <= ehi && hi_cyl >= elo)
                { sc_err(ln, GS(MSG_SCR_ADDMBR_OVERLAP)); return RETURN_ERROR; }
        }
    }

    /* Compute LBA */
    cyl_secs  = s_st->rdb.heads * s_st->rdb.sectors;
    /* An MBR entry holds 32-bit sector numbers: a start or end past 2^32
       sectors must not wrap round to the front of the disk. */
    if ((UQUAD)lo_cyl * s_st->rdb.heads * s_st->rdb.sectors > 0xFFFFFFFFULL ||
        ((UQUAD)hi_cyl + 1) * s_st->rdb.heads * s_st->rdb.sectors > 0x100000000ULL) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDMBR_PAST_END_FMT),
                    (unsigned long)MBR_LastCyl(s_st->rdb.heads, s_st->rdb.sectors,
                                               0xFFFFFFFFULL));
        sc_err(ln, s_msg); return RETURN_ERROR;
    }
    lba_start = lo_cyl * cyl_secs;
    lba_size  = (hi_cyl - lo_cyl + 1) * cyl_secs;

    /* Fill the slot */
    s_st->s_mbr.parts[slot].present   = TRUE;
    s_st->s_mbr.parts[slot].type      = mtype;
    s_st->s_mbr.parts[slot].active    = active;
    s_st->s_mbr.parts[slot].lba_start = lba_start;
    s_st->s_mbr.parts[slot].lba_size  = lba_size;
    snprintf(s_st->s_mbr.parts[slot].name, 8, "MBR%u", (unsigned)(slot + 1));

    if (s_st->dryrun) {
        MBR_TypeName(mtype, typebuf);
        DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDMBR_DRYRUN_FMT),
                s_st->s_mbr.parts[slot].name, typebuf, lo_cyl, hi_cyl);
        sc_puts(s_msg);
        /* The entry stays in the in-memory MBR, as in the real run: the
           lines that follow (ADDPART, GROW, DELMBR) are checked against
           it.  Only the write and the pending flag are left out. */
        return RETURN_OK;
    }

    if (s_st->rdb.mbr_init_pending) {
        s_st->mbr_parts_pending = TRUE;    /* goes to disk with WRITE */
        s_st->dirty = TRUE;
    } else {
        BOOL go = sc_confirm_mbr_now("ADDMBR");
        if (!go || !MBR_Write(s_st->bd, &s_st->s_mbr)) {
            /* declined or not written: the entry is not on the disk, so it
               must not stay in memory either */
            memset(&s_st->s_mbr.parts[slot], 0, sizeof(s_st->s_mbr.parts[slot]));
            snprintf(s_st->s_mbr.parts[slot].name, 8, "MBR%u", (unsigned)(slot + 1));
            if (go) sc_err(ln, GS(MSG_SCR_ADDMBR_WRITE_FAIL));
            return RETURN_ERROR;
        }
    }

    MBR_TypeName(mtype, typebuf);
    DP_SNPRINTF(s_msg, GS(MSG_SCR_ADDMBR_ADDED_FMT),
            s_st->s_mbr.parts[slot].name, lo_cyl, hi_cyl,
            typebuf, active ? "Active" : "");
    sc_puts(s_msg);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* DELMBR NAME=<MBR1..MBR4>                                           */
/* ------------------------------------------------------------------ */

static LONG do_delmbr(ULONG ln, char **tok, UWORD ntok)
{
    const char *v;
    UBYTE slot;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->s_mbr.valid)
        { sc_err(ln, GS(MSG_SCR_DELMBR_NO_MBR)); return RETURN_ERROR; }

    v = kwarg(tok, ntok, "NAME");
    if (!v || !v[0]) { sc_err(ln, GS(MSG_SCR_DELMBR_USAGE)); return RETURN_ERROR; }

    /* Find the named slot */
    slot = 0xFF;
    {
        UBYTE i;
        for (i = 0; i < MBR_MAX_PARTS; i++) {
            if (ci_eq(v, s_st->s_mbr.parts[i].name)) { slot = i; break; }
        }
    }
    if (slot == 0xFF || !s_st->s_mbr.parts[slot].present) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_DELMBR_NOT_FOUND_FMT), v);
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }

    if (s_st->dryrun) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_DELMBR_DRYRUN_FMT), v);
        sc_puts(s_msg);
        /* gone from the in-memory MBR, as in the real run (see ADDMBR) */
        MBR_UnlinkSlot(&s_st->s_mbr, &s_st->rdb, slot);
        memset(&s_st->s_mbr.parts[slot], 0, sizeof(s_st->s_mbr.parts[slot]));
        snprintf(s_st->s_mbr.parts[slot].name, 8, "MBR%u", (unsigned)(slot + 1));
        return RETURN_OK;
    }

    /* Clear the slot and write */
    {
        struct MBRPart keep = s_st->s_mbr.parts[slot];

        memset(&s_st->s_mbr.parts[slot], 0, sizeof(s_st->s_mbr.parts[slot]));
        snprintf(s_st->s_mbr.parts[slot].name, 8, "MBR%u", (unsigned)(slot + 1));

        if (s_st->rdb.mbr_init_pending) {
            s_st->mbr_parts_pending = TRUE;    /* goes to disk with WRITE */
            s_st->dirty = TRUE;
        } else {
            BOOL go = sc_confirm_mbr_now("DELMBR");
            if (!go || !MBR_Write(s_st->bd, &s_st->s_mbr)) {
                /* declined or not written: it is still on the disk */
                s_st->s_mbr.parts[slot] = keep;
                if (go) sc_err(ln, GS(MSG_SCR_DELMBR_WRITE_FAIL));
                return RETURN_ERROR;
            }
        }
    }
    /* It was the PC side of an Amiga partition: that partition is simply
       no longer shared (WRITE must not put the entry back). */
    MBR_UnlinkSlot(&s_st->s_mbr, &s_st->rdb, slot);

    DP_SNPRINTF(s_msg, GS(MSG_SCR_DELMBR_DELETED_FMT), v);
    sc_puts(s_msg);
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* MBRSHARE NAME=<drive> [TYPE=<t>]  /  MBRUNSHARE NAME=<drive>        */
/* ------------------------------------------------------------------ */

static LONG do_mbrshare(ULONG ln, char **tok, UWORD ntok, BOOL on)
{
    const char *v;
    char   name[32], tn[12];
    UWORD  nlen, i;
    struct PartInfo *pi = NULL;
    UBYTE  old_m, old_t, type = 0;

    if (!s_st->bd)
        { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid)
        { sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN_INIT)); return RETURN_ERROR; }

    v = kwarg(tok, ntok, "NAME");
    if (!v || !v[0]) {
        sc_err(ln, GS(on ? MSG_MBRSHARE_USAGE : MSG_MBRUNSHARE_USAGE));
        return RETURN_ERROR;
    }
    strncpy(name, v, 30); name[30] = '\0';
    nlen = (UWORD)strlen(name);
    if (nlen > 0 && name[nlen - 1] == ':') name[--nlen] = '\0';
    for (i = 0; i < s_st->rdb.num_parts; i++)
        if (ci_eq(s_st->rdb.parts[i].drive_name, name)) {
            pi = &s_st->rdb.parts[i];
            break;
        }
    if (!pi) {
        DP_SNPRINTF(s_msg, GS(MSG_MBRSHARE_NOT_FOUND_FMT), name);
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }

    if (!on) {
        if (!pi->mbr_mirror) {
            DP_SNPRINTF(s_msg, GS(MSG_MBRSHARE_NOT_SHARED_FMT), pi->drive_name);
            sc_puts(s_msg); sc_puts("\n");
            return RETURN_OK;
        }
        pi->mbr_mirror = 0;          /* WRITE empties the entry */
        pi->mbr_type   = 0;
        s_st->dirty = TRUE;
        DP_SNPRINTF(s_msg, GS(MSG_MBRUNSHARE_PENDING_FMT), pi->drive_name);
        sc_puts(s_msg); sc_puts("\n");
        return RETURN_OK;
    }

    if (!s_st->s_mbr.valid)
        { sc_err(ln, GS(MSG_MBRSHARE_NO_MBR)); return RETURN_ERROR; }
    v = kwarg(tok, ntok, "TYPE");
    if (v && v[0]) {
        type = MBR_ParseType(v);
        /* Emu68: a whole disk with its own RDB, never one Amiga partition */
        if (type == MBRT_EMU68) type = MBRT_EMPTY;
        if (type == MBRT_EMPTY)
            { sc_err(ln, GS(MSG_MBRSHARE_BAD_TYPE)); return RETURN_ERROR; }
        if (!MBR_MirrorTypeOK(type, pi->dos_type)) {
            MBR_TypeName(type, tn);
            DP_SNPRINTF(s_msg, GS(MSG_MBRSHARE_TYPE_REFUSED_FMT),
                        pi->drive_name, tn);
            sc_err(ln, s_msg);
            return RETURN_ERROR;
        }
    }
    if (pi->mbr_mirror && (!type || type == pi->mbr_type)) {
        DP_SNPRINTF(s_msg, GS(MSG_MBRSHARE_ALREADY_FMT), pi->drive_name);
        sc_puts(s_msg); sc_puts("\n");
        return RETURN_OK;
    }

    old_m = pi->mbr_mirror;
    old_t = pi->mbr_type;
    if (!pi->mbr_mirror) pi->mbr_mirror = PART_MBR_NEW;
    pi->mbr_type = type;             /* 0: derived from DosType and size */
    {
        static char why[200];
        if (!RDB_MirrorCheck(s_st->bd, &s_st->rdb, why, sizeof(why))) {
            pi->mbr_mirror = old_m;
            pi->mbr_type   = old_t;
            sc_err(ln, why);
            return RETURN_ERROR;
        }
    }
    s_st->dirty = TRUE;
    MBR_TypeName(type ? type : MBR_DefaultType(&s_st->rdb, pi), tn);
    DP_SNPRINTF(s_msg, GS(MSG_MBRSHARE_PENDING_FMT), pi->drive_name, tn);
    sc_puts(s_msg); sc_puts("\n");
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* INFO                                                                */
/* ------------------------------------------------------------------ */

static LONG do_info(ULONG ln)
{
    UWORD i;
    char  dtbuf[16], szbuf[20];

    (void)ln;

    if (!s_st->rdb_ready || !s_st->rdb.valid) {
        sc_puts(GS(MSG_SCR_INFO_NO_RDB));
        return RETURN_OK;
    }

    FormatSize((UQUAD)s_st->rdb.cylinders
               * s_st->rdb.heads * s_st->rdb.sectors * 512UL, szbuf);
    DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_GEO_FMT),
            (ULONG)s_st->rdb.cylinders,
            (ULONG)s_st->rdb.heads,
            (ULONG)s_st->rdb.sectors,
            szbuf);
    sc_puts(s_msg);

    if (s_st->rdb.lo_cyl > 0) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_RESERVED_FMT),
                (ULONG)s_st->rdb.lo_cyl - 1);
        sc_puts(s_msg);
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_PARTS_FMT), (unsigned)s_st->rdb.num_parts);
    sc_puts(s_msg);

    for (i = 0; i < s_st->rdb.num_parts; i++) {
        struct PartInfo *pi = &s_st->rdb.parts[i];
        FormatDosType(pi->dos_type, dtbuf);
        /* the blocks it really covers (own heads / sectors / DE_SIZEBLOCK) */
        FormatSize((RDB_PartEndBlock(&s_st->rdb, pi) -
                    RDB_PartStartBlock(&s_st->rdb, pi)) * 512ULL, szbuf);
        DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_PART_ROW_FMT),
                i, pi->drive_name,
                (ULONG)pi->low_cyl, (ULONG)pi->high_cyl,
                dtbuf, (long)pi->boot_pri, szbuf);
        sc_puts(s_msg);
        if (pi->mbr_mirror) {
            /* in step with block 0 already, or only after the WRITE */
            BOOL same = FALSE;
            if (pi->mbr_mirror <= MBR_MAX_PARTS && !s_st->dirty) {
                const struct MBRPart *mp = &s_st->s_mbr.parts[pi->mbr_mirror - 1];
                same = (BOOL)(MBR_PartMirrorsRDB(mp, &s_st->rdb) == (WORD)i);
            }
            DP_SNPRINTF(s_msg, GS(MSG_INFO_MIRROR_NOTE_FMT),
                        same ? "" : GS(MSG_INFO_MIRROR_PENDING));
            sc_puts(s_msg);
        }
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_FS_COUNT_FMT), (unsigned)s_st->rdb.num_fs);
    sc_puts(s_msg);

    for (i = 0; i < s_st->rdb.num_fs; i++) {
        struct FSInfo *fi = &s_st->rdb.filesystems[i];
        FormatDosType(fi->dos_type, dtbuf);
        if (fi->code_size > 0) {
            FormatSize((UQUAD)fi->code_size, szbuf);
            if (fi->version)
                DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_FS_VER_SZ_FMT),
                        i, dtbuf,
                        (ULONG)(fi->version >> 16),
                        (ULONG)(fi->version & 0xFFFF), szbuf);
            else
                DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_FS_SZ_FMT), i, dtbuf, szbuf);
        } else {
            if (fi->version)
                DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_FS_VER_FMT),
                        i, dtbuf,
                        (ULONG)(fi->version >> 16),
                        (ULONG)(fi->version & 0xFFFF));
            else
                DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_FS_FMT), i, dtbuf);
        }
        sc_puts(s_msg);
    }

    /* MBR partitions (if present) */
    if (s_st->s_mbr.valid) {
        UBYTE mi;
        UBYTE mcount = MBR_Count(&s_st->s_mbr);
        char  typebuf[12];
        DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_MBR_HDR_FMT), (unsigned)mcount);
        sc_puts(s_msg);
        for (mi = 0; mi < MBR_MAX_PARTS; mi++) {
            struct MBRPart *mp = &s_st->s_mbr.parts[mi];
            ULONG mlo, mhi;
            if (!mp->present) continue;
            MBR_TypeName(mp->type, typebuf);
            mlo = MBR_LBAToCyl(mp->lba_start,
                                s_st->rdb.heads, s_st->rdb.sectors);
            mhi = MBR_LBAToCyl(mp->lba_start + mp->lba_size - 1,
                                s_st->rdb.heads, s_st->rdb.sectors);
            DP_SNPRINTF(s_msg, GS(MSG_SCR_INFO_MBR_ROW_FMT),
                    mp->name, mlo, mhi, typebuf,
                    mp->active ? "Active" : "");
            sc_puts(s_msg);
        }
    }

    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* CLOSE                                                               */
/* ------------------------------------------------------------------ */

static LONG do_close(ULONG ln)
{
    if (!s_st->bd) { sc_warn(ln, GS(MSG_SCR_WRITE_NO_DEV)); return RETURN_OK; }
    if (s_st->dirty)
        sc_warn(ln, GS(MSG_SCR_CLOSE_UNSAVED));
    RDB_FreeCode(&s_st->rdb);
    BlockDev_Close(s_st->bd);
    s_st->bd = NULL; s_st->rdb_ready = FALSE; s_st->dirty = FALSE;
    sc_forget_disk();
    sc_puts(GS(MSG_SCR_DEVICE_CLOSED));
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* REBOOT                                                              */
/* ------------------------------------------------------------------ */

static LONG do_reboot(ULONG ln)
{
    UWORD i;

    if (s_st->dryrun) {                 /* a dry run must not reboot */
        sc_puts(GS(MSG_SCR_REBOOT_DRYRUN));
        return RETURN_OK;
    }
    if (s_st->dirty)
        sc_warn(ln, GS(MSG_SCR_REBOOT_UNSAVED));
    if (!sc_ask_yn(GS(MSG_SCR_REBOOT_ASK))) {
        sc_puts(GS(MSG_SCR_REBOOT_SKIPPED));
        return RETURN_OK;
    }

    sc_puts(GS(MSG_SCR_REBOOTING));
    Flush(Output());

    for (i = 3; i > 0; i--) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_COUNTDOWN_FMT), (unsigned)i);
        sc_puts(s_msg);
        Flush(Output());
        Delay(50);   /* 50 ticks = 1 second at 50 Hz */
    }

    ColdReboot();
    return RETURN_OK;   /* not reached */
}

/* MOUNTLIST FILE=<path> - export an AmigaDOS MountList from the open RDB. */
static LONG do_mountlist(ULONG ln, char **tok, UWORD ntok)
{
    const char *path;
    BPTR  fh;
    const char *dn;

    if (!s_st->bd) { sc_err(ln, GS(MSG_SCR_NO_DEV_OPEN)); return RETURN_ERROR; }
    if (!s_st->rdb_ready || !s_st->rdb.valid) {
        sc_err(ln, GS(MSG_SCR_NO_RDB_OPEN)); return RETURN_ERROR;
    }
    path = kwarg(tok, ntok, "FILE");
    if (!path) { sc_err(ln, GS(MSG_SCR_MOUNTLIST_NEED_FILE)); return RETURN_ERROR; }

    if (s_st->dryrun) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_MOUNTLIST_DRYRUN_FMT), path);
        sc_puts(s_msg);
        return RETURN_OK;
    }

    DP_SNPRINTF(s_msg, GS(MSG_SCR_MOUNTLIST_WRITING_FMT), path);
    sc_puts(s_msg);

    fh = Open((STRPTR)path, MODE_NEWFILE);
    if (!fh) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_MOUNTLIST_CANT_OPEN), path);
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }
    dn = (s_st->bd->backend == BD_DEVICE) ? s_st->bd->devname : NULL;
    if (!MountList_Write(fh, &s_st->rdb, dn, s_st->bd->unit, NULL)) {
        Close(fh);
        sc_err(ln, GS(MSG_SCR_MOUNTLIST_WRITE_ERR));
        return RETURN_ERROR;
    }
    Close(fh);
    sc_puts(GS(MSG_SCR_DONE));
    return RETURN_OK;
}

/* ------------------------------------------------------------------ */
/* Line dispatcher                                                     */
/* ------------------------------------------------------------------ */

/* What each command takes after its name: `npos` positional words (any
   text: a drive name, a path, a size), then only the words listed - "KEY="
   for KEY=<value>, a bare word for a flag.  Anything else on the line is a
   typing error and stops the script BEFORE the command runs, exactly as the
   command line rejects an unknown argument: "INIT NEW MRB" must not quietly
   become "INIT NEW".  Keep this in step with the kwarg()/has_flag()/tok[n]
   uses of each do_xxx(). */
static const struct ScGrammar {
    const char *cmd;
    UBYTE       npos;
    const char *words;
} sc_grammar[] = {
    { "OPEN",       2, "" },
    { "CREATE",     2, "SIZE=" },
    { "INIT",       1, "MBR" },
    { "ADDPART",    0, "NAME= LOW= HIGH= TYPE= BOOTPRI= BLOCKSIZE= VOLNAME= "
                       "DELDIR= FNSIZE= BOOTABLE ENFORCESIZE SAFE MBRSHARE" },
    { "DELPART",    0, "NAME=" },
    { "ADDMBR",     0, "TYPE= START= END= ACTIVE" },
    { "DELMBR",     0, "NAME=" },
    { "MBRSHARE",   0, "NAME= TYPE=" },
    { "MBRUNSHARE", 0, "NAME=" },
    { "CHECKRDB",   0, "" },
    { "VERIFYRDB",  0, "FILE=" },
    { "VERIFYEXT",  0, "FILE=" },
    { "BACKUP",     0, "FILE=" },
    { "RESTORE",    0, "FILE=" },
    { "BACKUPEXT",  0, "FILE=" },
    { "RESTOREEXT", 0, "FILE=" },
    { "PARTCLONE",  1, "TO= TODEV=" },
    { "ADDFS",      0, "TYPE= VERSION= FILE= STACKSIZE=" },
    { "GROW",       2, "NOUNMOUNT" },
    { "SHRINK",     2, "NOUNMOUNT" },
    { "PARTOUT",    2, "" },
    { "PARTIN",     2, "" },
    { "SHRINKINFO", 1, "" },
    { "CLEARRDB",   0, "" },
    { "RESCUE",     0, "DEEP REPORT" },
    { "ZEROPART",   0, "NAME=" },
    { "WRITE",      0, "" },
    { "INFO",       0, "" },
    { "IMAGEOUT",   0, "FILE=" },
    { "IMAGEIN",    0, "FILE=" },
    { "MOUNTLIST",  0, "FILE=" },
    { "CLOSE",      0, "" },
    { "REBOOT",     0, "" },
    { NULL, 0, NULL }
};

/* Does token t match grammar word w (length wl)?  "KEY=" matches KEY=<any>,
   a bare word matches itself; both case-insensitive. */
static BOOL sc_word_match(const char *t, const char *w, UWORD wl)
{
    UWORD j;
    for (j = 0; j < wl; j++) {
        char a = t[j], b = w[j];
        if (a >= 'a' && a <= 'z') a -= 32;
        if (a != b) return FALSE;
    }
    return (BOOL)(w[wl - 1] == '=' || t[wl] == '\0');
}

/* Every word of the line must belong to the command (see sc_grammar).
   FALSE = error printed; an unknown COMMAND is left to run_line. */
static BOOL sc_check_words(ULONG ln, char **tok, UWORD ntok)
{
    const struct ScGrammar *g;
    UWORD i, k;

    for (g = sc_grammar; g->cmd; g++)
        if (ci_eq(tok[0], g->cmd)) break;
    if (!g->cmd) return TRUE;

    for (i = (UWORD)(1 + g->npos); i < ntok; i++) {
        const char *w = g->words;
        BOOL found = FALSE;
        while (*w && !found) {
            UWORD wl = 0;
            while (w[wl] && w[wl] != ' ') wl++;
            if (wl && sc_word_match(tok[i], w, wl)) {
                found = TRUE;
                /* the same KEY= or flag again: kwarg() would take the
                   first and drop this one */
                for (k = (UWORD)(1 + g->npos); k < i; k++)
                    if (sc_word_match(tok[k], w, wl)) {
                        DP_SNPRINTF(s_msg, GS(MSG_SCR_WORD_TWICE_FMT), tok[i]);
                        if (w[wl - 1] == '=') {     /* show the key only */
                            static char key[24];
                            UWORD n = wl < sizeof(key) ? wl : (UWORD)(sizeof(key) - 1);
                            memcpy(key, w, n); key[n] = '\0';
                            DP_SNPRINTF(s_msg, GS(MSG_SCR_WORD_TWICE_FMT), key);
                        }
                        sc_err(ln, s_msg);
                        return FALSE;
                    }
            }
            w += wl;
            while (*w == ' ') w++;
        }
        if (!found) {
            DP_SNPRINTF(s_msg, GS(MSG_SCR_UNKNOWN_WORD_FMT), tok[i], g->cmd);
            sc_err(ln, s_msg);
            return FALSE;
        }
    }
    return TRUE;
}

static LONG run_line(char *line, ULONG ln)
{
    char *tok[MAX_TOKENS];
    UWORD ntok = tokenize(line, tok);

    if (ntok == 0)                return RETURN_OK;
    if (ntok == TOKENS_OVERFLOW) {
        DP_SNPRINTF(s_msg, GS(MSG_SCR_TOO_MANY_WORDS_FMT), (unsigned long)MAX_TOKENS);
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }
    if (ntok == TOKENS_BADQUOTE) {
        sc_err(ln, GS(MSG_SCR_BAD_QUOTE));
        return RETURN_ERROR;
    }
    if (!sc_check_words(ln, tok, ntok)) return RETURN_ERROR;
    if (ci_eq(tok[0], "OPEN"))    return do_open(ln, tok, ntok);
    if (ci_eq(tok[0], "CREATE"))  return do_create(ln, tok, ntok);
    if (ci_eq(tok[0], "INIT"))    return do_init(ln, tok, ntok);
    if (ci_eq(tok[0], "ADDPART")) return do_addpart(ln, tok, ntok);
    if (ci_eq(tok[0], "DELPART")) return do_delpart(ln, tok, ntok);
    if (ci_eq(tok[0], "ADDMBR"))  return do_addmbr(ln, tok, ntok);
    if (ci_eq(tok[0], "DELMBR"))  return do_delmbr(ln, tok, ntok);
    if (ci_eq(tok[0], "MBRSHARE"))   return do_mbrshare(ln, tok, ntok, TRUE);
    if (ci_eq(tok[0], "MBRUNSHARE")) return do_mbrshare(ln, tok, ntok, FALSE);
    if (ci_eq(tok[0], "CHECKRDB")) return do_checkrdb(ln);
    if (ci_eq(tok[0], "VERIFYRDB")) return do_verifyrdb(ln, tok, ntok);
    if (ci_eq(tok[0], "VERIFYEXT")) return do_verifyext(ln, tok, ntok);
    if (ci_eq(tok[0], "BACKUP"))   return do_backup(ln, tok, ntok);
    if (ci_eq(tok[0], "RESTORE"))  return do_restore(ln, tok, ntok);
    if (ci_eq(tok[0], "BACKUPEXT")) return do_backupext(ln, tok, ntok);
    if (ci_eq(tok[0], "RESTOREEXT")) return do_restoreext(ln, tok, ntok);
    /* These commit on their own by writing the WHOLE in-memory table.  With
       edits pending (ADDPART, DELPART, ... not yet WRITten) that would put
       those on disk too, without the WRITE confirmation - and skip what WRITE
       does after it (formatting new partitions, unmounting deleted ones). */
    if (s_st->dirty &&
        (ci_eq(tok[0], "GROW") || ci_eq(tok[0], "SHRINK") ||
         ci_eq(tok[0], "PARTIN"))) {      /* PARTCLONE: in do_partclone */
        DP_SNPRINTF(s_msg, GS(MSG_SCR_PENDING_WRITE_FIRST_FMT), tok[0]);
        sc_err(ln, s_msg);
        return RETURN_ERROR;
    }
    if (ci_eq(tok[0], "PARTCLONE")) return do_partclone(ln, tok, ntok);
    if (ci_eq(tok[0], "ADDFS"))    return do_addfs(ln, tok, ntok);
    if (ci_eq(tok[0], "GROW"))     return do_grow(ln, tok, ntok);
    if (ci_eq(tok[0], "SHRINK"))   return do_shrink(ln, tok, ntok);
    if (ci_eq(tok[0], "PARTOUT"))  return do_partout(ln, tok, ntok);
    if (ci_eq(tok[0], "PARTIN"))   return do_partin(ln, tok, ntok);
    if (ci_eq(tok[0], "SHRINKINFO")) return do_shrinkinfo(ln, tok, ntok);
    if (ci_eq(tok[0], "CLEARRDB")) return do_clearrdb(ln);
    if (ci_eq(tok[0], "RESCUE"))   return do_rescue(ln, tok, ntok);
    if (ci_eq(tok[0], "ZEROPART")) return do_zeropart(ln, tok, ntok);
    if (ci_eq(tok[0], "WRITE"))   return do_write(ln);
    if (ci_eq(tok[0], "INFO"))    return do_info(ln);
    if (ci_eq(tok[0], "IMAGEOUT"))return do_imageout(ln, tok, ntok);
    if (ci_eq(tok[0], "IMAGEIN")) return do_imagein(ln, tok, ntok);
    if (ci_eq(tok[0], "MOUNTLIST")) return do_mountlist(ln, tok, ntok);
    if (ci_eq(tok[0], "CLOSE"))   return do_close(ln);
    if (ci_eq(tok[0], "REBOOT"))  return do_reboot(ln);

    DP_SNPRINTF(s_msg, GS(MSG_SCR_UNKNOWN_CMD_FMT), tok[0]);
    sc_err(ln, s_msg);
    return RETURN_ERROR;
}

/* ------------------------------------------------------------------ */
/* script_run                                                          */
/* ------------------------------------------------------------------ */

LONG script_run(const char *filename, BOOL dryrun, BOOL force)
{
    BPTR  fh;
    ULONG ln  = 0;
    LONG  rc  = RETURN_OK;
    BOOL  eof = FALSE;

    s_st = (struct ScriptState *)AllocVec(sizeof(*s_st), MEMF_PUBLIC | MEMF_CLEAR);
    if (!s_st) {
        sc_puts(GS(MSG_CLI_OUT_OF_MEMORY));
        return RETURN_ERROR;
    }
    s_st->force  = force;
    s_st->dryrun = dryrun;

    fh = Open((STRPTR)filename, MODE_OLDFILE);
    if (!fh) {
        PrintFault(IoErr(), (STRPTR)GS(MSG_SCR_PRINTFAULT_HDR));
        FreeVec(s_st); s_st = NULL;
        return RETURN_ERROR;
    }

    if (dryrun) sc_puts(GS(MSG_SCR_DRYRUN_SUPPRESSED));
    DP_SNPRINTF(s_msg, GS(MSG_SCR_SCRIPT_HDR_FMT), filename);
    sc_puts(s_msg);

    while (rc == RETURN_OK) {
        BOOL toolong;
        if (!read_line(fh, s_line, sizeof(s_line), &eof, &toolong)) break;
        ln++;
        if (toolong) {
            /* only part of the line is in the buffer: never run that.
               (A comment is not in the buffer and does not count.) */
            DP_SNPRINTF(s_msg, GS(MSG_SCR_LINE_TOO_LONG_FMT),
                        (unsigned long)(sizeof(s_line) - 1));
            sc_err(ln, s_msg);
            rc = RETURN_ERROR;
            continue;
        }
        rc = run_line(s_line, ln);
    }

    Close(fh);

    if (s_st->bd) {
        if (s_st->dirty)
            sc_puts(GS(MSG_SCR_ENDED_UNSAVED));
        RDB_FreeCode(&s_st->rdb);
        BlockDev_Close(s_st->bd);
    }

    sc_puts(rc == RETURN_OK ? GS(MSG_SCR_COMPLETED) : GS(MSG_SCR_ABORTED_RUN));
    FreeVec(s_st); s_st = NULL;
    return rc;
}
