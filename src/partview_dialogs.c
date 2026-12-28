/*
 * partview_dialogs.c - Partition and geometry dialogs for AmiPart.
 *
 * Contains:
 *   FriendlyDosType, parse helpers (parse_num/long/dostype),
 *   partition_advanced_dialog, partition_dialog,
 *   show_about, geometry_dialog.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <libraries/gadtools.h>
#include <resources/filesysres.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/gadtools.h>
#include "gt_compat.h"

#include "clib.h"
#include "locale_support.h"
#include "guisize.h"
#include "rdb.h"
#include "pfsresize.h"
#include "version.h"
#include "partview_internal.h"
#include "quickformat.h"

extern struct ExecBase      *SysBase;
extern struct DosLibrary    *DOSBase;
extern struct IntuitionBase *IntuitionBase;
extern struct Library       *GadToolsBase;

/* DOS\4/DOS\5 (directory cache) are deliberately absent: FFS V45+
   (OS 3.1.4/3.2) no longer supports creating DC volumes.  DOS\6/DOS\7
   (long filenames) need the V45+ FFS to mount. */
static const struct { const char *name; ULONG dostype; } builtin_fs[] = {
    { "OFS",          0x444F5300UL },
    { "FFS",          0x444F5301UL },
    { "OFS+Intl",     0x444F5302UL },
    { "FFS+Intl",     0x444F5303UL },
    { "OFS+LongName", 0x444F5306UL },
    { "FFS+LongName", 0x444F5307UL },
};
#define NUM_BUILTIN_FS 6

/* PC partition types offered for a NEW partition on a disk that has a PC
   partition table (MBR) beside the RDB.  Such a partition is an ordinary
   RDB partition - so the Amiga side knows its blocks are taken - that is
   also listed in the PC table on the same blocks (PartInfo.mbr_mirror);
   both tables are written by Write.  Nothing is formatted. */
static const struct { const char *name; ULONG dostype; UBYTE mbrtype; } pc_fs[] = {
    { "FAT32 (PC)",      0x46415401UL, MBRT_FAT32LBA },   /* FAT\1 */
    { "FAT16 (PC)",      0x46415401UL, MBRT_FAT16    },
    { "Linux (PC)",      0x4C4E5800UL, MBRT_LINUX    },   /* LNX\0 */
    { "Linux Swap (PC)", 0x53575000UL, MBRT_LINSWAP  },   /* SWP\0 */
};
#define NUM_PC_FS 4

/* Returns a human-readable filesystem name: built-in friendly name if known,
   otherwise falls back to FormatDosType (e.g. "PFS\3").  buf >= 16 bytes. */
void FriendlyDosType(ULONG dostype, char *buf)
{
    UWORD i;
    for (i = 0; i < NUM_BUILTIN_FS; i++) {
        if (builtin_fs[i].dostype == dostype) {
            strncpy(buf, builtin_fs[i].name, 15);
            buf[15] = '\0';
            return;
        }
    }
    FormatDosType(dostype, buf);
}

/* Block size - maps cycle index ↔ bytes value */
static const char * const blocksize_labels[] = {
    "512", "1024", "2048", "4096", "8192", "16384", "32768", NULL
};
static const ULONG blocksize_values[] = {
    512UL, 1024UL, 2048UL, 4096UL, 8192UL, 16384UL, 32768UL
};
#define NUM_BLOCKSIZES 7

static UWORD blocksize_index(ULONG bsz)
{
    UWORD i;
    for (i = 0; i < NUM_BLOCKSIZES; i++)
        if (blocksize_values[i] == bsz) return i;
    return 0;   /* default 512 */
}

/* BufMemType - maps cycle index ↔ MEMF_* value.  Labels are user-facing and
   localized, so they are filled in at runtime (see bufmem_label_ids). */
static const LONG bufmem_label_ids[] = {
    MSG_DLG_BUFMEM_ANY, MSG_DLG_BUFMEM_PUBLIC, MSG_DLG_BUFMEM_CHIP,
    MSG_DLG_BUFMEM_FAST, MSG_DLG_BUFMEM_24BIT_DMA
};
static const ULONG bufmem_values[] = { 0UL, 1UL, 2UL, 4UL, 8UL };
#define NUM_BUFMEM_TYPES 5

static UWORD bufmem_index(ULONG val)
{
    UWORD i;
    for (i = 0; i < NUM_BUFMEM_TYPES; i++)
        if (bufmem_values[i] == val) return i;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Numeric parsing helpers                                             */
/* ------------------------------------------------------------------ */

/* Parse decimal, 0x/0X-prefixed hex, or $-prefixed hex string to ULONG */
ULONG parse_num(const char *s)
{
    ULONG val = 0;
    int   hex = 0;
    while (*s == ' ') s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; hex = 1; }
    else if (s[0] == '$') { s += 1; hex = 1; }
    while (*s) {
        char  c = *s++;
        ULONG digit;
        if (hex) {
            if      (c >= '0' && c <= '9') digit = (ULONG)(c - '0');
            else if (c >= 'a' && c <= 'f') digit = (ULONG)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') digit = (ULONG)(c - 'A' + 10);
            else break;
            if (val > (0xFFFFFFFFUL - digit) / 16UL) return 0xFFFFFFFFUL;
            val = val * 16UL + digit;
        } else {
            if (c >= '0' && c <= '9') digit = (ULONG)(c - '0');
            else break;
            if (val > (0xFFFFFFFFUL - digit) / 10UL) return 0xFFFFFFFFUL;
            val = val * 10UL + digit;
        }
    }
    return val;
}

/*
 * Parse a partition size entered in the "Size (MB)" field, returning MB.
 *   - A bare number ("700") is an absolute size in MB (unchanged behaviour).
 *   - An optional K/M/G suffix scales the number (K rounds up to whole MB,
 *     M = MB, G = 1024 MB). A bare number is treated as MB to match the
 *     field label.
 *   - A leading '+' or '-' makes the value relative to cur_mb, so "+500M"
 *     grows the current partition by 500 MB and "-200" shrinks it by 200 MB.
 * Result is clamped to >= 1 MB (and never underflows below 0).
 */
static ULONG parse_size_mb(const char *s, ULONG cur_mb)
{
    int   sign = 0;            /* 0 = absolute, +1 = add, -1 = subtract */
    UQUAD val  = 0;
    UQUAD mb;

    while (*s == ' ') s++;
    if      (*s == '+') { sign =  1; s++; }
    else if (*s == '-') { sign = -1; s++; }
    while (*s == ' ') s++;

    while (*s >= '0' && *s <= '9') val = val * 10ULL + (UQUAD)(*s++ - '0');

    if      (*s == 'K' || *s == 'k') mb = (val + 1023ULL) / 1024ULL;
    else if (*s == 'G' || *s == 'g') mb = val * 1024ULL;
    else                             mb = val;   /* M or no suffix = MB */

    if (sign == 0) return (ULONG)mb;

    if (sign > 0) {
        mb += (UQUAD)cur_mb;
    } else {
        mb = (mb >= (UQUAD)cur_mb) ? 0ULL : (UQUAD)cur_mb - mb;
    }
    if (mb < 1ULL) mb = 1ULL;
    return (ULONG)mb;
}

/* Parse signed decimal (handles leading '-') */
LONG parse_long(const char *s)
{
    while (*s == ' ') s++;
    if (*s == '-') return -(LONG)parse_num(s + 1);
    return (LONG)parse_num(s);
}

/*
 * Parse a DosType from hex ("0x50465303" or "$50465303") or a 4-char string
 * ("PFS\3").  String rules: up to 4 chars packed big-endian into a ULONG.
 *   \N  (backslash + single decimal digit 0-9) -> byte value N (e.g. \3 -> 0x03).
 *   Any other char -> its ASCII value.
 * Examples: "PFS\3" -> 0x50465303, "DOS\0" -> 0x444F5300, "DOS\1" -> 0x444F5301.
 */
ULONG parse_dostype(const char *s)
{
    ULONG val = 0;
    UBYTE bytes[4];
    UBYTE i, nb;

    while (*s == ' ') s++;

    /* Hex: 0xNNNNNNNN or $NNNNNNNN */
    if ((s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) || s[0] == '$')
        return parse_num(s);

    /*
     * Quoted: "PFS3" - take bytes literally (ASCII '3' = 0x33).
     * Useful when you actually want the ASCII digit in the dostype.
     */
    if (s[0] == '"') {
        s++;
        nb = 0;
        while (*s && *s != '"' && nb < 4)
            bytes[nb++] = (UBYTE)*s++;
        for (i = nb; i < 4; i++) bytes[i] = 0;
        return ((ULONG)bytes[0] << 24) | ((ULONG)bytes[1] << 16) |
               ((ULONG)bytes[2] <<  8) |  (ULONG)bytes[3];
    }

    /*
     * Short name with trailing digit: PFS3, DOS3, SFS0 etc.
     * If the string is exactly 4 chars and the last is 0-9, treat
     * the digit as a binary byte (PFS3 -> 0x50465303, not 0x50465333).
     * This matches what PFS\3 / DOS\3 notation means.
     * Use quotes ("PFS3") to force literal ASCII bytes instead.
     */
    if (s[0] && s[1] && s[2] &&
        s[3] >= '0' && s[3] <= '9' && s[4] == '\0') {
        return ((ULONG)(UBYTE)s[0] << 24) |
               ((ULONG)(UBYTE)s[1] << 16) |
               ((ULONG)(UBYTE)s[2] <<  8) |
                (ULONG)(s[3] - '0');
    }

    /* General string encoding: up to 4 chars, \N escape for binary byte */
    nb = 0;
    while (*s && nb < 4) {
        if (s[0] == '\\' && s[1] >= '0' && s[1] <= '9') {
            bytes[nb++] = (UBYTE)(s[1] - '0');
            s += 2;
        } else {
            bytes[nb++] = (UBYTE)*s++;
        }
    }
    for (i = nb; i < 4; i++) bytes[i] = 0;

    val = ((ULONG)bytes[0] << 24) | ((ULONG)bytes[1] << 16) |
          ((ULONG)bytes[2] <<  8) |  (ULONG)bytes[3];
    return val;
}

/* ------------------------------------------------------------------ */
/* Partition add / edit dialog                                          */
/*                                                                     */
/* Fields (single-column layout):                                      */
/*   Name, Lo Cylinder, Hi Cylinder, Filesystem, Boot Priority,        */
/*   Bootable (checkbox), Buffers, MaxTransfer, Mask                   */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Advanced dialog gadget IDs                                          */
/* ------------------------------------------------------------------ */
#define ADLG_BUFFERS     1
#define ADLG_BUFMEMTYPE  2
#define ADLG_BOOTBLOCKS  3
#define ADLG_MAXTRANSFER 4
#define ADLG_MASK        5
#define ADLG_OK          6
#define ADLG_CANCEL      7
#define ADLG_RESERVED    8
#define ADLG_INTERLEAVE  9
#define ADLG_CONTROL     10
#define ADLG_DEVFLAGS    11
#define ADLG_ROWS        9

/* ------------------------------------------------------------------ */
/* Main dialog gadget IDs                                              */
/* ------------------------------------------------------------------ */
#define PDLG_NAME        1
#define PDLG_SIZEMB      3
#define PDLG_TYPE        4
#define PDLG_BLOCKSIZE   13
#define PDLG_BOOTPRI     5
#define PDLG_BOOTABLE    6
#define PDLG_DIRSCSI     7
#define PDLG_OK          8
#define PDLG_ADVANCED    9
#define PDLG_CANCEL      10
#define PDLG_SYNCSCSI    11
#define PDLG_AUTOMOUNT   12
#define PDLG_VOLNAME     14
#define PDLG_NOFORMAT    15
#define PDLG_DELDIR      16
#define PDLG_OSFORMAT    17
#define PDLG_STARTCYL    18
#define PDLG_ENDCYL      19
#define PDLG_FNSIZE      20

/* Rows: Name, Start+End cyl, Blocks, SizeMB, FS, BlockSize+Max. name length,
   BootPri+Bootable+Automount, DirSCSI+SyncSCSI.  Short fields share a row so
   the Add dialog (11 rows) still fits a 640x200 screen with Topaz 8. */
#define PDLG_ROWS 8
/* New partitions add three more rows: Volume name, Do not format + deldir,
   OS format. */
#define PDLG_NEW_EXTRA_ROWS 3

/* ------------------------------------------------------------------ */
/* Partition dialog: Start / End / Blocks / Size rows                  */
/* ------------------------------------------------------------------ */

/* The four rows show one cylinder range lo..hi and are kept in step: an
   edit of Start, End or Size (on Return/Tab, or at OK) updates the rest. */
struct PDRange {
    struct Gadget *start, *end, *size, *blocks;
    ULONG bpc;                    /* 512-byte blocks per cylinder */
    char  start_s[16], end_s[16], size_s[16], blocks_s[48];
};

/* Strict unsigned decimal (surrounding spaces allowed). */
static BOOL pd_num(const char *s, ULONG *out)
{
    ULONG v = 0;
    BOOL  any = FALSE;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (ULONG)(*s++ - '0'); any = TRUE; }
    while (*s == ' ') s++;
    if (!any || *s) return FALSE;
    *out = v;
    return TRUE;
}

static void pd_range_text(struct PDRange *r, ULONG lo, ULONG hi)
{
    ULONG cyls  = (hi >= lo) ? hi - lo + 1 : 0;
    UQUAD first = (UQUAD)lo * r->bpc;
    UQUAD count = (UQUAD)cyls * r->bpc;
    UQUAD bytes = count * 512;
    ULONG mb    = (ULONG)(bytes / (1024ULL * 1024ULL));
    if (mb == 0 && bytes > 0) mb = 1;
    DP_SNPRINTF(r->start_s, "%lu", (unsigned long)lo);
    DP_SNPRINTF(r->end_s,   "%lu", (unsigned long)hi);
    DP_SNPRINTF(r->size_s,  "%lu", (unsigned long)mb);
    DP_SNPRINTF(r->blocks_s, GS(MSG_DLG_BLOCKS_FMT), (unsigned long)first,
                (unsigned long)(count ? first + count - 1 : first),
                (unsigned long)count);
}

static void pd_range_show(struct PDRange *r, struct Window *win,
                          ULONG lo, ULONG hi)
{
    struct TagItem st[] = { { GTST_String, 0 }, { TAG_DONE, 0 } };
    struct TagItem tt[] = { { GTTX_Text,   0 }, { TAG_DONE, 0 } };
    pd_range_text(r, lo, hi);
    st[0].ti_Data = (IPTR)r->start_s; GT_SetGadgetAttrsA(r->start, win, NULL, st);
    st[0].ti_Data = (IPTR)r->end_s;   GT_SetGadgetAttrsA(r->end,   win, NULL, st);
    st[0].ti_Data = (IPTR)r->size_s;  GT_SetGadgetAttrsA(r->size,  win, NULL, st);
    tt[0].ti_Data = (IPTR)r->blocks_s; GT_SetGadgetAttrsA(r->blocks, win, NULL, tt);
}

/* Highest cylinder the partition starting at lo may grow to: the next
   partition's start - 1, or the RDB's last usable cylinder. */
static ULONG pd_max_hi(const struct RDBInfo *rdb, const struct PartInfo *pi,
                       ULONG lo)
{
    /* in device blocks: the neighbours may count cylinders of another size;
       a PC (MBR) partition is a neighbour too */
    return MBR_PartMaxHighCyl(pv_mbr(), rdb, pi, lo);
}

/* Take one edited field (gid = Start, End or Size) into lo/hi.  A start
   change keeps the end (or the length, if the end would come first); a
   size change moves the end, clamped to the free space (as before). */
static void pd_range_read(struct PDRange *r, UWORD gid,
                          const struct RDBInfo *rdb, const struct PartInfo *pi,
                          ULONG *lo, ULONG *hi)
{
    struct Gadget *g = (gid == PDLG_STARTCYL) ? r->start
                     : (gid == PDLG_ENDCYL)   ? r->end : r->size;
    const char *buf = (const char *)((struct StringInfo *)g->SpecialInfo)->Buffer;
    ULONG v;

    if (gid == PDLG_STARTCYL) {
        if (pd_num(buf, &v)) {
            ULONG len = (*hi >= *lo) ? *hi - *lo : 0;
            *lo = v;
            if (*hi < *lo) *hi = *lo + len;
        }
    } else if (gid == PDLG_ENDCYL) {
        if (pd_num(buf, &v)) *hi = v;
    } else if (r->bpc > 0) {
        ULONG cur_mb  = (ULONG)(((UQUAD)(*hi >= *lo ? *hi - *lo + 1 : 1) * r->bpc)
                                / 2048ULL);
        ULONG size_mb = parse_size_mb(buf, cur_mb);
        UQUAD need    = (UQUAD)size_mb * 2048ULL;          /* in blocks */
        ULONG cyls    = (ULONG)((need + r->bpc - 1) / r->bpc);
        ULONG max_hi  = pd_max_hi(rdb, pi, *lo);
        if (cyls == 0) cyls = 1;
        *hi = *lo + cyls - 1;
        if (*hi > max_hi && max_hi >= *lo) *hi = max_hi;
    }
}

/* Take any field edited without Return/Tab, in Start, End, Size order.
   Which ones were edited is looked up first: taking one changes the text the
   others should show, and an old Size would then undo a new End. */
static void pd_range_sync(struct PDRange *r, const struct RDBInfo *rdb,
                          const struct PartInfo *pi, ULONG *lo, ULONG *hi)
{
    static const UWORD gids[3] = { PDLG_STARTCYL, PDLG_ENDCYL, PDLG_SIZEMB };
    BOOL  edited[3];
    UWORD k;
    for (k = 0; k < 3; k++) {
        struct Gadget *g = (k == 0) ? r->start : (k == 1) ? r->end : r->size;
        const char *shown = (k == 0) ? r->start_s : (k == 1) ? r->end_s : r->size_s;
        edited[k] = (BOOL)(strcmp((const char *)
            ((struct StringInfo *)g->SpecialInfo)->Buffer, shown) != 0);
    }
    for (k = 0; k < 3; k++)
        if (edited[k]) pd_range_read(r, gids[k], rdb, pi, lo, hi);
    pd_range_text(r, *lo, *hi);
}

/* The Block Size a new partition of this type and range gets by itself:
   index for the cycle gadget, which is set too. */
static UWORD pd_auto_blocksize(struct Gadget *gad, struct Window *win,
                               const struct PDRange *r, ULONG dos_type,
                               ULONG lo, ULONG hi)
{
    struct TagItem st[] = { { GTCY_Active, 0 }, { TAG_DONE, 0 } };
    ULONG cyls = (hi >= lo) ? hi - lo + 1 : 1;
    UWORD i    = blocksize_index(recommend_block_size(dos_type,
                                                      (UQUAD)cyls * r->bpc));
    st[0].ti_Data = (ULONG)i;
    GT_SetGadgetAttrsA(gad, win, NULL, st);
    return i;
}


void partition_advanced_dialog(struct PartInfo *pi)
{
    struct Screen  *scr          = NULL;
    APTR            vi           = NULL;
    struct Gadget  *glist        = NULL;
    struct Gadget  *gctx         = NULL;
    struct Gadget  *buffers_gad  = NULL;
    struct Gadget  *bootblks_gad = NULL;
    struct Gadget  *maxtrans_gad = NULL;
    struct Gadget  *mask_gad     = NULL;
    struct Gadget  *reserved_gad = NULL;
    struct Gadget  *interleave_gad = NULL;
    struct Gadget  *control_gad  = NULL;
    struct Gadget  *devflags_gad = NULL;
    struct Window  *win          = NULL;
    UWORD           cur_bufmem   = bufmem_index(pi->buf_mem_type);

    const char *bufmem_labels[NUM_BUFMEM_TYPES + 1];
    UWORD       bl_i;

    char buffers_str[16], bootblks_str[16], maxtrans_str[16], mask_str[16];
    char reserved_str[16], interleave_str[16], control_str[16], devflags_str[16];

    for (bl_i = 0; bl_i < NUM_BUFMEM_TYPES; bl_i++)
        bufmem_labels[bl_i] = GS(bufmem_label_ids[bl_i]);
    bufmem_labels[NUM_BUFMEM_TYPES] = NULL;

    DP_SNPRINTF(buffers_str,    "%lu",     (unsigned long)(pi->num_buffer  > 0 ? pi->num_buffer  : 30));
    DP_SNPRINTF(bootblks_str,   "%lu",     (unsigned long)pi->boot_blocks);
    DP_SNPRINTF(maxtrans_str,   "0x%08lX", (unsigned long)pi->max_transfer);
    DP_SNPRINTF(mask_str,       "0x%08lX", (unsigned long)pi->mask);
    DP_SNPRINTF(reserved_str,   "%lu",     (unsigned long)(pi->reserved_blks > 0 ? pi->reserved_blks : 2));
    DP_SNPRINTF(interleave_str, "%lu",     (unsigned long)pi->interleave);
    DP_SNPRINTF(control_str,    "0x%08lX", (unsigned long)pi->control);
    DP_SNPRINTF(devflags_str,   "0x%08lX", (unsigned long)pi->dev_flags);

    scr = LockPubScreen(NULL);
    if (!scr) goto cleanup;
    vi = GetVisualInfoA(scr, NULL);
    if (!vi) goto cleanup;

    {
        UWORD font_h  = scr->Font->ta_YSize;
        UWORD bor_l   = (UWORD)scr->WBorLeft;
        UWORD bor_t   = (UWORD)scr->WBorTop + font_h + 1;
        UWORD bor_r   = (UWORD)scr->WBorRight;
        UWORD bor_b   = (UWORD)scr->WBorBottom;
        UWORD win_w   = 380;
        UWORD inner_w = win_w - bor_l - bor_r;
        UWORD pad     = 3;
        UWORD row_h   = font_h + 4;
        UWORD lbl_w   = 100;
        UWORD gad_x   = bor_l + lbl_w;
        UWORD gad_w   = inner_w - lbl_w - pad;
        UWORD win_h   = bor_t + pad
                      + (UWORD)ADLG_ROWS * (row_h + pad)
                      + row_h + pad + bor_b;

        {   /* measure labels in the screen font (issue #14/4) */
            static const LONG lids[] = { MSG_DLG_RESERVED_BLKS, MSG_DLG_INTERLEAVE,
                MSG_DLG_BUFFERS, MSG_DLG_BUF_MEM_TYPE, MSG_DLG_BOOT_BLOCKS,
                MSG_DLG_MAXTRANSFER, MSG_DLG_MASK, MSG_DLG_CONTROL, MSG_DLG_DEV_FLAGS };
            UWORD t = GUI_MaxLabelW(scr, lids, 9);
            if (t > lbl_w) lbl_w = t;
            t = (UWORD)(bor_l + lbl_w + GUI_CharW(scr) * 14 + pad + bor_r);
            if (t > win_w) win_w = t;
            win_w   = GUI_FitW(scr, win_w);
            inner_w = win_w - bor_l - bor_r;
            gad_x   = bor_l + lbl_w;
            gad_w   = inner_w - lbl_w - pad;
        }
        gctx = CreateContext(&glist);
        if (!gctx) goto cleanup;

        {
            struct NewGadget ng;
            struct Gadget *prev = gctx;
            UWORD row = 0;
            memset(&ng, 0, sizeof(ng));
            ng.ng_VisualInfo = vi;
            ng.ng_TextAttr   = scr->Font;

#define ROW_Y(r) ((WORD)(bor_t + pad + (r) * (row_h + pad)))
#define STR_GAD(gid, lbl, initstr, maxch, pgad) \
    ng.ng_LeftEdge=gad_x; ng.ng_TopEdge=ROW_Y(row); \
    ng.ng_Width=gad_w; ng.ng_Height=row_h; \
    ng.ng_GadgetText=(lbl); ng.ng_GadgetID=(gid); ng.ng_Flags=PLACETEXT_LEFT; \
    { struct TagItem st_[]={{GTST_String,(IPTR)(initstr)}, \
                            {GTST_MaxChars,(maxch)},{TAG_DONE,0}}; \
      *(pgad)=CreateGadgetA(STRING_KIND,prev,&ng,st_); \
      if (!*(pgad)) { goto cleanup; } prev=*(pgad); } row++;

            STR_GAD(ADLG_RESERVED,    GS(MSG_DLG_RESERVED_BLKS), reserved_str,   6,  &reserved_gad)
            STR_GAD(ADLG_INTERLEAVE,  GS(MSG_DLG_INTERLEAVE),    interleave_str, 6,  &interleave_gad)
            STR_GAD(ADLG_BUFFERS,     GS(MSG_DLG_BUFFERS),       buffers_str,    6,  &buffers_gad)

            /* BufMemType cycle */
            ng.ng_LeftEdge=gad_x; ng.ng_TopEdge=ROW_Y(row);
            ng.ng_Width=gad_w; ng.ng_Height=row_h;
            ng.ng_GadgetText=GS(MSG_DLG_BUF_MEM_TYPE); ng.ng_GadgetID=ADLG_BUFMEMTYPE;
            ng.ng_Flags=PLACETEXT_LEFT;
            { struct TagItem bmt[]={{GTCY_Labels,(IPTR)bufmem_labels},
                                    {GTCY_Active,(ULONG)cur_bufmem},{TAG_DONE,0}};
              prev=CreateGadgetA(CYCLE_KIND,prev,&ng,bmt);
              if (!prev) goto cleanup; }
            row++;

            STR_GAD(ADLG_BOOTBLOCKS,  GS(MSG_DLG_BOOT_BLOCKS),  bootblks_str,  6,  &bootblks_gad)
            STR_GAD(ADLG_MAXTRANSFER, GS(MSG_DLG_MAXTRANSFER),  maxtrans_str, 12, &maxtrans_gad)
            STR_GAD(ADLG_MASK,        GS(MSG_DLG_MASK),         mask_str,     12, &mask_gad)
            STR_GAD(ADLG_CONTROL,     GS(MSG_DLG_CONTROL),      control_str,  12, &control_gad)
            STR_GAD(ADLG_DEVFLAGS,    GS(MSG_DLG_DEV_FLAGS),    devflags_str, 12, &devflags_gad)

#undef STR_GAD
#undef ROW_Y

            /* OK / Cancel */
            {
                UWORD btn_y  = bor_t + pad + (UWORD)ADLG_ROWS * (row_h + pad);
                UWORD half_w = (inner_w - pad * 2 - pad) / 2;
                struct TagItem bt[] = { { TAG_DONE, 0 } };
                ng.ng_TopEdge=btn_y; ng.ng_Height=row_h;
                ng.ng_Width=half_w; ng.ng_Flags=PLACETEXT_IN;
                ng.ng_LeftEdge=bor_l+pad; ng.ng_GadgetText=GS(MSG_OK);
                ng.ng_GadgetID=ADLG_OK;
                prev=CreateGadgetA(BUTTON_KIND,prev,&ng,bt);
                if (!prev) goto cleanup;
                ng.ng_LeftEdge=bor_l+pad+half_w+pad;
                ng.ng_GadgetText=GS(MSG_CANCEL); ng.ng_GadgetID=ADLG_CANCEL;
                prev=CreateGadgetA(BUTTON_KIND,prev,&ng,bt);
                if (!prev) goto cleanup;
            }
        }

        {
            struct TagItem wt[] = {
                { WA_Left,      (ULONG)((scr->Width -win_w)/2) },
                { WA_Top,       (ULONG)((scr->Height-win_h)/2) },
                { WA_Width,     win_w }, { WA_Height, win_h },
                { WA_Title,     (IPTR)GS(MSG_DLG_ADV_TITLE) },
                { WA_Gadgets,   (IPTR)glist },
                { WA_PubScreen, (IPTR)scr },
                { WA_IDCMP,     IDCMP_CLOSEWINDOW|IDCMP_GADGETUP|IDCMP_REFRESHWINDOW },
                { WA_Flags,     WFLG_DRAGBAR|WFLG_DEPTHGADGET|
                                WFLG_CLOSEGADGET|WFLG_ACTIVATE|PV_REFRESH_FLAG },
                { TAG_DONE, 0 }
            };
            win = OpenWindowTagList(NULL, wt);
        }
    }

    UnlockPubScreen(NULL, scr); scr = NULL;
    if (!win) goto cleanup;
    GT_RefreshWindow(win, NULL);

    {
        BOOL running = TRUE;
        while (running) {
            struct IntuiMessage *imsg;
            WaitPort(win->UserPort);
            while ((imsg = GT_GetIMsg(win->UserPort)) != NULL) {
                ULONG iclass = imsg->Class;
                UWORD code   = imsg->Code;
                struct Gadget *gad = (struct Gadget *)imsg->IAddress;
                GT_ReplyIMsg(imsg);
                switch (iclass) {
                case IDCMP_CLOSEWINDOW: running = FALSE; break;
                case IDCMP_GADGETUP:
                    switch (gad->GadgetID) {
                    case ADLG_BUFMEMTYPE: cur_bufmem = (UWORD)code; break;
                    case ADLG_OK: {
                        struct StringInfo *si;
                        si = (struct StringInfo *)reserved_gad->SpecialInfo;
                        pi->reserved_blks = parse_num((char *)si->Buffer);
                        si = (struct StringInfo *)interleave_gad->SpecialInfo;
                        pi->interleave   = parse_num((char *)si->Buffer);
                        si = (struct StringInfo *)buffers_gad->SpecialInfo;
                        pi->num_buffer   = parse_num((char *)si->Buffer);
                        pi->buf_mem_type = bufmem_values[cur_bufmem];
                        si = (struct StringInfo *)bootblks_gad->SpecialInfo;
                        pi->boot_blocks  = parse_num((char *)si->Buffer);
                        si = (struct StringInfo *)maxtrans_gad->SpecialInfo;
                        pi->max_transfer = parse_num((char *)si->Buffer);
                        si = (struct StringInfo *)mask_gad->SpecialInfo;
                        pi->mask         = parse_num((char *)si->Buffer);
                        si = (struct StringInfo *)control_gad->SpecialInfo;
                        pi->control      = parse_num((char *)si->Buffer);
                        si = (struct StringInfo *)devflags_gad->SpecialInfo;
                        pi->dev_flags    = parse_num((char *)si->Buffer);
                        running = FALSE; break;
                    }
                    case ADLG_CANCEL: running = FALSE; break;
                    }
                    break;
                case IDCMP_REFRESHWINDOW:
                    GT_BeginRefresh(win); GT_EndRefresh(win, TRUE); break;
                }
            }
        }
    }

cleanup:
    if (win)   { RemoveGList(win, glist, -1); CloseWindow(win); }
    if (glist)   FreeGadgets(glist);
    if (vi)      FreeVisualInfo(vi);
    if (scr)     UnlockPubScreen(NULL, scr);
}

/* ------------------------------------------------------------------ */
/* Main partition add / edit dialog                                    */
/* ------------------------------------------------------------------ */

BOOL partition_dialog(struct PartInfo *pi, const char *title,
                             const struct RDBInfo *rdb, BOOL is_new,
                             struct BlockDev *bd)
{
    struct Screen  *scr          = NULL;
    APTR            vi           = NULL;
    struct Gadget  *glist        = NULL;
    struct Gadget  *gctx         = NULL;
    struct Gadget  *name_gad     = NULL;
    struct Gadget  *bootpri_gad  = NULL;
    struct Gadget  *boot_gad      = NULL;
    struct Gadget  *automount_gad = NULL;
    struct Gadget  *dirscsi_gad   = NULL;
    struct Gadget  *syncscsi_gad  = NULL;
    struct Gadget  *volname_gad   = NULL;
    struct Gadget  *noformat_gad  = NULL;
    struct Gadget  *deldir_gad    = NULL;
    struct Gadget  *osformat_gad  = NULL;
    struct Gadget  *fnsize_gad    = NULL;
    struct Window  *win          = NULL;
    struct PDRange  rng;                    /* Start / End / Blocks / Size */
    ULONG           cur_lo       = pi->low_cyl;
    ULONG           cur_hi       = pi->high_cyl;
    ULONG           orig_dos_type = pi->dos_type;
    char            orig_name[32];
    LONG            fn_cur       = 0;       /* Edit: PFS3 volume's current value */
    struct PFS3FNState fn_st;               /* Edit: where it came from */
    char            fn_str[12];
    BOOL            result       = FALSE;
    /* Advanced... edits *pi directly; Cancel here must take that back too. */
    struct PartInfo saved_pi     = *pi;
    UWORD           cur_fs       = 1;   /* default FFS */
    UWORD           cur_bsz      = 0;   /* default 512 */
    struct Gadget  *bsz_gad      = NULL;
    BOOL            bsz_auto     = FALSE; /* new: Block Size follows the filesystem */
    /* Extra rows shown only when adding a new partition. */
    UWORD           dlg_rows     = (is_new || pi->is_new)
                                          ? (PDLG_ROWS + PDLG_NEW_EXTRA_ROWS)
                                          : PDLG_ROWS;
    char            volname_str[32];
    /* Edit of a partition added this session and not written yet: it is
       still "new" - no data, nothing mounted - and keeps its format
       request, shown as it was left and open to change. */
    BOOL            re_new       = (BOOL)(!is_new && pi->is_new);

    /* Dynamic filesystem list: built-ins + whatever is in the RDB FSHD list */
#define MAX_DLG_FS (NUM_BUILTIN_FS + MAX_FILESYSTEMS + 1 + NUM_PC_FS)
    char       dlg_fs_names[MAX_DLG_FS][16];
    const char *dlg_fs_labels[MAX_DLG_FS + 1];
    ULONG       dlg_fs_dostypes[MAX_DLG_FS];
    UBYTE       dlg_fs_mbrtype[MAX_DLG_FS];   /* != 0: a PC type (pc_fs[]) */
    UWORD       dlg_num_fs = 0;
    UWORD       dlg_num_amiga_fs;             /* entries before the PC types */
    {
        UWORD bi, fi, k;
        /* Built-in filesystems */
        for (bi = 0; bi < NUM_BUILTIN_FS; bi++) {
            dlg_fs_labels[dlg_num_fs]   = builtin_fs[bi].name;
            dlg_fs_dostypes[dlg_num_fs] = builtin_fs[bi].dostype;
            dlg_num_fs++;
        }
        /* Add filesystems present in the RDB FSHD list */
        for (fi = 0; fi < rdb->num_fs; fi++) {
            ULONG dt = rdb->filesystems[fi].dos_type;
            BOOL dup = FALSE;
            for (k = 0; k < dlg_num_fs; k++)
                if (dlg_fs_dostypes[k] == dt) { dup = TRUE; break; }
            if (!dup && dlg_num_fs < MAX_DLG_FS - 1) {
                FriendlyDosType(dt, dlg_fs_names[dlg_num_fs]);
                dlg_fs_labels[dlg_num_fs]   = dlg_fs_names[dlg_num_fs];
                dlg_fs_dostypes[dlg_num_fs] = dt;
                dlg_num_fs++;
            }
        }
        /* Filesystems resident in FileSystem.resource - ROM PFS3/SFS on
           3.2+, or one registered by an earlier quick-format - so they can
           be picked without first adding a driver to the RDB (issue #13).
           FFS variants are already built in. */
        {
            struct FileSysResource *fsr =
                (struct FileSysResource *)OpenResource((CONST_STRPTR)"FileSystem.resource");
            if (fsr) {
                struct FileSysEntry *fse;
                Forbid();
                for (fse = (struct FileSysEntry *)fsr->fsr_FileSysEntries.lh_Head;
                     fse->fse_Node.ln_Succ;
                     fse = (struct FileSysEntry *)fse->fse_Node.ln_Succ) {
                    ULONG dt  = fse->fse_DosType;
                    BOOL  dup = FALSE;
                    if ((dt & 0xFFFFFF00UL) == 0x444F5300UL) continue;
                    for (k = 0; k < dlg_num_fs; k++)
                        if (dlg_fs_dostypes[k] == dt) { dup = TRUE; break; }
                    if (!dup && dlg_num_fs < MAX_DLG_FS - 1) {
                        FriendlyDosType(dt, dlg_fs_names[dlg_num_fs]);
                        dlg_fs_labels[dlg_num_fs]   = dlg_fs_names[dlg_num_fs];
                        dlg_fs_dostypes[dlg_num_fs] = dt;
                        dlg_num_fs++;
                    }
                }
                Permit();
            }
        }
        /* The partition's own filesystem, even when none of the above knows
           it (e.g. PFS3 loaded from L: and not in the RDB): otherwise the
           cycle falls back to FFS and OK would silently change the type -
           with a "destroys all data" warning for a change never made. */
        if (pi->dos_type != 0 && dlg_num_fs < MAX_DLG_FS - 1) {
            BOOL known = FALSE;
            for (k = 0; k < dlg_num_fs; k++)
                if (dlg_fs_dostypes[k] == pi->dos_type) { known = TRUE; break; }
            if (!known) {
                FriendlyDosType(pi->dos_type, dlg_fs_names[dlg_num_fs]);
                dlg_fs_labels[dlg_num_fs]   = dlg_fs_names[dlg_num_fs];
                dlg_fs_dostypes[dlg_num_fs] = pi->dos_type;
                dlg_num_fs++;
            }
        }
        for (k = 0; k < dlg_num_fs; k++) dlg_fs_mbrtype[k] = 0;
        dlg_num_amiga_fs = dlg_num_fs;
        /* PC types: a new partition, and a PC table to list it in (block 0
           free for it: the RDB starts at block 1 or later) */
        if ((is_new || pi->is_new) && rdb->rdb_block_lo >= 1 &&
            pv_mbr() && pv_mbr()->valid) {
            for (k = 0; k < NUM_PC_FS && dlg_num_fs < MAX_DLG_FS; k++) {
                dlg_fs_labels[dlg_num_fs]   = pc_fs[k].name;
                dlg_fs_dostypes[dlg_num_fs] = pc_fs[k].dostype;
                dlg_fs_mbrtype[dlg_num_fs]  = pc_fs[k].mbrtype;
                dlg_num_fs++;
            }
        }
        dlg_fs_labels[dlg_num_fs] = NULL;
        /* Find index matching current dos_type - for a partition added as a
           PC type and edited again before Write, its PC entry */
        for (k = 0; k < dlg_num_fs; k++)
            if (dlg_fs_dostypes[k] == pi->dos_type) { cur_fs = k; break; }
        if (pi->is_new && pi->mbr_mirror == PART_MBR_NEW && pi->mbr_type)
            for (k = dlg_num_amiga_fs; k < dlg_num_fs; k++)
                if (dlg_fs_dostypes[k] == pi->dos_type &&
                    dlg_fs_mbrtype[k]  == pi->mbr_type) { cur_fs = k; break; }
    }
    {
        /* "Block Size" in the dialog is the FFS LOGICAL block size, i.e.
           pi->block_size * pi->sectors_per_block.  RDB stores the device
           sector size (DE_SIZEBLOCK*4 = 512) and SecsPerBlock separately.
           For a 1024-byte FFS the on-disk values are 512 + spb=2. */
        ULONG dev_bsz_ui = pi->block_size > 0 ? pi->block_size : 512;
        ULONG spb_ui     = pi->sectors_per_block > 0 ? pi->sectors_per_block : 1;
        cur_bsz = blocksize_index(dev_bsz_ui * spb_ui);
    }

    char bootpri_str[16];
    {
        /* Cylinder size in 512-byte blocks (the partition's own geometry,
           falling back to the RDB's). */
        ULONG eff_heads = pi->heads   > 0 ? pi->heads   : rdb->heads;
        ULONG eff_secs  = pi->sectors > 0 ? pi->sectors : rdb->sectors;
        ULONG spb       = (pi->block_size >= 1024) ? pi->block_size / 512 : 1;
        memset(&rng, 0, sizeof(rng));
        rng.bpc = eff_heads * eff_secs * spb;
        pd_range_text(&rng, cur_lo, cur_hi);
    }
    DP_SNPRINTF(bootpri_str, "%ld", (long)pi->boot_pri);
    /* PFS3 maximum filename size: what a new partition gets formatted with,
       or - editing - the mounted volume's current value, which can be
       raised (PFS3 can't lower it).  Blank and ghosted when not available. */
    if (re_new) is_new = TRUE;
    /* Until the user picks a Block Size, a new partition gets the one
       recommended for the chosen filesystem and size (PFS3: always 512). */
    if (is_new && rng.bpc > 0)
        bsz_auto = (BOOL)(blocksize_values[cur_bsz] ==
            recommend_block_size(dlg_fs_dostypes[cur_fs],
                                 (UQUAD)(cur_hi - cur_lo + 1) * rng.bpc));
    strncpy(orig_name, pi->drive_name, sizeof(orig_name) - 1);
    orig_name[sizeof(orig_name) - 1] = '\0';
    fn_str[0] = '\0';
    memset(&fn_st, 0, sizeof(fn_st));
    if (is_new) {
        DP_SNPRINTF(fn_str, "%lu", (unsigned long)(pi->fnsize ? pi->fnsize : 107));
    } else if (bd && PFS_IsSupportedType(pi->dos_type)) {
        /* The mounted volume's answer when it is ours, else what the
           partition's rootblock says (shown, but raising then explains
           why it can't be done). */
        PFS3_QueryFNSize(bd, rdb, pi, &fn_st);
        fn_cur = fn_st.live > 0 ? fn_st.live : fn_st.disk;
        if (fn_cur > 0) DP_SNPRINTF(fn_str, "%ld", (long)fn_cur);
    }
#define FN_ENABLED(k) (is_new ? PFS_IsSupportedType(dlg_fs_dostypes[(k)]) \
                              : (fn_cur > 0 && dlg_fs_dostypes[(k)] == orig_dos_type))
    /* Default volume label for a new partition.  Empty means "do not format";
       prefilling makes quick-format the default (the "Do not format" checkbox
       and clearing this field are the opt-outs).  Prefix the device name
       (e.g. "DH1 - Empty") so several unformatted partitions don't all show
       up as identical "Empty" volumes on Workbench. */
    if (pi->drive_name[0])
        DP_SNPRINTF(volname_str, "%s - %s",
                    pi->drive_name, GS(MSG_DLG_VOLNAME_DEFAULT));
    else
        strncpy(volname_str, GS(MSG_DLG_VOLNAME_DEFAULT), sizeof(volname_str) - 1);
    if (re_new)
        strncpy(volname_str, pi->volume_name, sizeof(volname_str) - 1);
    volname_str[sizeof(volname_str) - 1] = '\0';

    scr = LockPubScreen(NULL);
    if (!scr) goto cleanup;
    vi = GetVisualInfoA(scr, NULL);
    if (!vi) goto cleanup;

    {
        UWORD font_h  = scr->Font->ta_YSize;
        UWORD bor_l   = (UWORD)scr->WBorLeft;
        UWORD bor_t   = (UWORD)scr->WBorTop + font_h + 1;
        UWORD bor_r   = (UWORD)scr->WBorRight;
        UWORD bor_b   = (UWORD)scr->WBorBottom;
        UWORD win_w   = 380;
        UWORD inner_w = win_w - bor_l - bor_r;
        UWORD pad     = 3;
        UWORD row_h   = font_h + 4;
        UWORD lbl_w   = 110;
        UWORD gad_x   = bor_l + lbl_w;
        UWORD gad_w   = inner_w - lbl_w - pad;
        /* Rows with two fields (Start | End, Block size | Max. name length):
           the second field's label takes lbl2 pixels between them. */
        UWORD lbl2, col_w, col2_x, col2_w;
        UWORD cw      = GUI_CharW(scr);
        UWORD boot_tw = GUI_TextW(scr, GS(MSG_DLG_BOOTABLE));
        /* Vertical gap between rows: tightened when the window would not
           fit the screen (large screen font on a 200/256-line screen). */
        UWORD vpad    = pad;
        UWORD win_h;
#define PD_WIN_H() ((UWORD)(bor_t + vpad + (UWORD)dlg_rows * (row_h + vpad) \
                            + row_h + vpad + bor_b))
        win_h = PD_WIN_H();
        if (win_h > (UWORD)scr->Height) { vpad = 1; win_h = PD_WIN_H(); }
#undef PD_WIN_H

        {   /* measure labels in the screen font (issue #14/4) */
            static const LONG lids[] = { MSG_DLG_NAME, MSG_DLG_START_CYL,
                MSG_DLG_BLOCKS, MSG_DLG_SIZE_MB,
                MSG_DLG_FILESYSTEM, MSG_DLG_BLOCK_SIZE,
                MSG_DLG_BOOT_PRIORITY, MSG_DLG_VOLUME_NAME, MSG_DLG_DELDIR };
            UWORD t = GUI_MaxLabelW(scr, lids, 9);
            if (t > lbl_w) lbl_w = t;
            lbl2 = GUI_TextW(scr, GS(MSG_DLG_END_CYL));
            t    = GUI_TextW(scr, GS(MSG_DLG_FNSIZE));
            if (t > lbl2) lbl2 = t;
            lbl2 += cw * 2;
            /* two fields of at least 9 characters each */
            t = (UWORD)(bor_l + lbl_w + lbl2 + cw * 9 * 2 + pad + bor_r);
            if (t > win_w) win_w = t;
            /* Boot priority field + Bootable + Automount on one row */
            t = (UWORD)(bor_l + lbl_w + 8 + 52 + cw * 2
                        + 26 + 6 + boot_tw + cw * 2
                        + 26 + 6 + GUI_TextW(scr, GS(MSG_DLG_AUTOMOUNT))
                        + pad + bor_r);
            if (t > win_w) win_w = t;
            win_w   = GUI_FitW(scr, win_w);
            inner_w = win_w - bor_l - bor_r;
            gad_x   = bor_l + lbl_w;
            gad_w   = inner_w - lbl_w - pad;
            col_w   = (gad_w > lbl2) ? (UWORD)((gad_w - lbl2) / 2) : 0;
            col2_x  = gad_x + col_w + lbl2;
            col2_w  = gad_w - col_w - lbl2;
        }
        gctx = CreateContext(&glist);
        if (!gctx) goto cleanup;

        {
            struct NewGadget ng;
            struct Gadget *prev;
            UWORD row = 0;
            memset(&ng, 0, sizeof(ng));
            ng.ng_VisualInfo = vi;
            ng.ng_TextAttr   = scr->Font;

#define ROW_Y(r) ((WORD)(bor_t + vpad + (r) * (row_h + vpad)))
#define STR_GAD(gid, lbl, initstr, maxch, pgad) \
    ng.ng_LeftEdge=gad_x; ng.ng_TopEdge=ROW_Y(row); \
    ng.ng_Width=gad_w;    ng.ng_Height=row_h; \
    ng.ng_GadgetText=(lbl); ng.ng_GadgetID=(gid); ng.ng_Flags=PLACETEXT_LEFT; \
    { struct TagItem st_[]={ {GTST_String,(IPTR)(initstr)}, \
                             {GTST_MaxChars,(maxch)}, {TAG_DONE,0} }; \
      *(pgad)=CreateGadgetA(STRING_KIND, prev, &ng, st_); \
      if (!*(pgad)) { goto cleanup; } prev=*(pgad); } row++;

            /* Row 0: Name */
            ng.ng_LeftEdge=gad_x; ng.ng_TopEdge=ROW_Y(row);
            ng.ng_Width=gad_w; ng.ng_Height=row_h;
            ng.ng_GadgetText=GS(MSG_DLG_NAME); ng.ng_GadgetID=PDLG_NAME;
            ng.ng_Flags=PLACETEXT_LEFT;
            { struct TagItem st[]={{GTST_String,(IPTR)pi->drive_name},
                                   {GTST_MaxChars,30},{TAG_DONE,0}};
              name_gad=CreateGadgetA(STRING_KIND,gctx,&ng,st);
              if (!name_gad) { goto cleanup; } prev=name_gad; }
            row++;

            /* Start / End cylinder, the blocks they cover, and the size -
               kept in step by pd_range_read()/pd_range_show(). */
            ng.ng_TopEdge=ROW_Y(row); ng.ng_Height=row_h; ng.ng_Flags=PLACETEXT_LEFT;
            { struct TagItem st[]={{GTST_String,(IPTR)rng.start_s},
                                   {GTST_MaxChars,10},{TAG_DONE,0}};
              ng.ng_LeftEdge=gad_x; ng.ng_Width=col_w;
              ng.ng_GadgetText=GS(MSG_DLG_START_CYL); ng.ng_GadgetID=PDLG_STARTCYL;
              rng.start=CreateGadgetA(STRING_KIND,prev,&ng,st);
              if (!rng.start) { goto cleanup; } prev=rng.start;
              st[0].ti_Data=(IPTR)rng.end_s;
              ng.ng_LeftEdge=col2_x; ng.ng_Width=col2_w;
              ng.ng_GadgetText=GS(MSG_DLG_END_CYL); ng.ng_GadgetID=PDLG_ENDCYL;
              rng.end=CreateGadgetA(STRING_KIND,prev,&ng,st);
              if (!rng.end) { goto cleanup; } prev=rng.end; }
            row++;
            ng.ng_LeftEdge=gad_x; ng.ng_TopEdge=ROW_Y(row);
            ng.ng_Width=gad_w; ng.ng_Height=row_h;
            ng.ng_GadgetText=GS(MSG_DLG_BLOCKS); ng.ng_GadgetID=0; ng.ng_Flags=PLACETEXT_LEFT;
            { struct TagItem tt[]={{GTTX_Text,(IPTR)rng.blocks_s},{TAG_DONE,0}};
              rng.blocks=CreateGadgetA(TEXT_KIND,prev,&ng,tt);
              if (!rng.blocks) { goto cleanup; } prev=rng.blocks; }
            row++;

            STR_GAD(PDLG_SIZEMB,  GS(MSG_DLG_SIZE_MB),    rng.size_s,  10, &rng.size)

            /* Filesystem (cycle) */
            ng.ng_LeftEdge=gad_x; ng.ng_TopEdge=ROW_Y(row);
            ng.ng_Width=gad_w; ng.ng_Height=row_h;
            ng.ng_GadgetText=GS(MSG_DLG_FILESYSTEM); ng.ng_GadgetID=PDLG_TYPE;
            ng.ng_Flags=PLACETEXT_LEFT;
            { struct TagItem ct[]={{GTCY_Labels,(IPTR)dlg_fs_labels},
                                   {GTCY_Active,(ULONG)cur_fs},{TAG_DONE,0}};
              prev=CreateGadgetA(CYCLE_KIND,prev,&ng,ct);
              if (!prev) goto cleanup; }
            row++;

            /* Block Size (cycle), with Max. name length next to it */
            ng.ng_LeftEdge=gad_x; ng.ng_TopEdge=ROW_Y(row);
            ng.ng_Width=col_w; ng.ng_Height=row_h;
            ng.ng_GadgetText=GS(MSG_DLG_BLOCK_SIZE); ng.ng_GadgetID=PDLG_BLOCKSIZE;
            ng.ng_Flags=PLACETEXT_LEFT;
            { struct TagItem bs[]={{GTCY_Labels,(IPTR)blocksize_labels},
                                   {GTCY_Active,(ULONG)cur_bsz},{TAG_DONE,0}};
              prev=CreateGadgetA(CYCLE_KIND,prev,&ng,bs);
              if (!prev) goto cleanup;
              bsz_gad=prev; }

            /* Max. name length (PFS3 only; see fn_str above) */
            ng.ng_LeftEdge=col2_x; ng.ng_TopEdge=ROW_Y(row);
            ng.ng_Width=col2_w;   ng.ng_Height=row_h;
            ng.ng_GadgetText=GS(MSG_DLG_FNSIZE); ng.ng_GadgetID=PDLG_FNSIZE;
            ng.ng_Flags=PLACETEXT_LEFT;
            { struct TagItem fst[]={ {GTST_String,(IPTR)fn_str}, {GTST_MaxChars,3},
                                     {GA_Disabled,0}, {TAG_DONE,0} };
              fst[2].ti_Data = (ULONG)!FN_ENABLED(cur_fs);
              fnsize_gad=CreateGadgetA(STRING_KIND,prev,&ng,fst);
              if (!fnsize_gad) { goto cleanup; } prev=fnsize_gad; }
            row++;

            /* Boot priority: narrow fixed-width field, 4 chars max ("-999") */
            ng.ng_LeftEdge=gad_x+8; ng.ng_TopEdge=ROW_Y(row);
            ng.ng_Width=52;       ng.ng_Height=row_h;
            ng.ng_GadgetText=GS(MSG_DLG_BOOT_PRIORITY); ng.ng_GadgetID=PDLG_BOOTPRI;
            ng.ng_Flags=PLACETEXT_LEFT;
            { struct TagItem bpst[]={ {GTST_String,(IPTR)bootpri_str},
                                      {GTST_MaxChars,4}, {TAG_DONE,0} };
              bootpri_gad=CreateGadgetA(STRING_KIND,prev,&ng,bpst);
              if (!bootpri_gad) { goto cleanup; } prev=bootpri_gad; }

            /* ... and on the same row: Bootable [x]   Automount [x] */
            {
                BOOL is_bootable  = (BOOL)((pi->flags & 1) != 0);  /* PBFF_BOOTABLE */
                BOOL is_automount = (BOOL)((pi->flags & 2) == 0);  /* !PBFF_NOMOUNT */
                UWORD cb_x = gad_x + 8 + 52 + cw * 2;
                UWORD half = 26 + 6 + boot_tw + cw * 2;   /* box + label + gap */
                struct TagItem cbt[] = { { GTCB_Checked, 0 }, { TAG_DONE, 0 } };

                cbt[0].ti_Data = (ULONG)is_bootable;
                ng.ng_LeftEdge=cb_x; ng.ng_TopEdge=ROW_Y(row);
                ng.ng_Width=26; ng.ng_Height=row_h;
                ng.ng_GadgetText=GS(MSG_DLG_BOOTABLE); ng.ng_GadgetID=PDLG_BOOTABLE;
                ng.ng_Flags=PLACETEXT_RIGHT;
                boot_gad=CreateGadgetA(CHECKBOX_KIND,prev,&ng,cbt);
                if (!boot_gad) { goto cleanup; } prev=boot_gad;

                cbt[0].ti_Data=(ULONG)is_automount;
                ng.ng_LeftEdge=cb_x+half; ng.ng_TopEdge=ROW_Y(row);
                ng.ng_Width=26; ng.ng_Height=row_h;
                ng.ng_GadgetText=GS(MSG_DLG_AUTOMOUNT); ng.ng_GadgetID=PDLG_AUTOMOUNT;
                ng.ng_Flags=PLACETEXT_RIGHT;
                automount_gad=CreateGadgetA(CHECKBOX_KIND,prev,&ng,cbt);
                if (!automount_gad) { goto cleanup; } prev=automount_gad;
            }
            row++;

            /* Row 6: Direct SCSI [x]   Sync SCSI [x] */
            {
                BOOL is_dirscsi  = (BOOL)((pi->flags & 4) != 0);
                BOOL is_syncscsi = (BOOL)((pi->flags & 8) != 0);
                UWORD half = (inner_w - pad * 3) / 2;
                struct TagItem cbt[] = { { GTCB_Checked, 0 }, { TAG_DONE, 0 } };

                cbt[0].ti_Data=(ULONG)is_dirscsi;
                ng.ng_LeftEdge=bor_l+pad; ng.ng_TopEdge=ROW_Y(row);
                ng.ng_Width=half; ng.ng_Height=row_h;
                ng.ng_GadgetText=GS(MSG_DLG_DIRECT_SCSI); ng.ng_GadgetID=PDLG_DIRSCSI;
                ng.ng_Flags=PLACETEXT_RIGHT;
                dirscsi_gad=CreateGadgetA(CHECKBOX_KIND,prev,&ng,cbt);
                if (!dirscsi_gad) { goto cleanup; } prev=dirscsi_gad;

                cbt[0].ti_Data=(ULONG)is_syncscsi;
                ng.ng_LeftEdge=bor_l+pad+half+pad; ng.ng_TopEdge=ROW_Y(row);
                ng.ng_Width=half; ng.ng_Height=row_h;
                ng.ng_GadgetText=GS(MSG_DLG_SYNC_SCSI); ng.ng_GadgetID=PDLG_SYNCSCSI;
                ng.ng_Flags=PLACETEXT_RIGHT;
                syncscsi_gad=CreateGadgetA(CHECKBOX_KIND,prev,&ng,cbt);
                if (!syncscsi_gad) { goto cleanup; } prev=syncscsi_gad;
            }
            row++;

            /* New partitions only: Volume name + "Do not format" checkbox.
               Format runs after the table is written, on a temporary mount. */
            if (is_new) {
                STR_GAD(PDLG_VOLNAME, GS(MSG_DLG_VOLUME_NAME), volname_str, 31, &volname_gad)
                {
                    UWORD half = (inner_w - pad * 3) / 2;
                    struct TagItem cbt[] = { { GTCB_Checked, 0 }, { TAG_DONE, 0 } };
                    struct TagItem ddt[] = { { GTCB_Checked, 0 }, { GA_Disabled, 0 },
                                             { TAG_DONE, 0 } };
                    cbt[0].ti_Data = (ULONG)FALSE;   /* format by default */
                    if (re_new) {
                        cbt[0].ti_Data = (ULONG)(pi->want_format ? FALSE : TRUE);
                        ddt[0].ti_Data = (ULONG)(pi->deldir_blocks ? TRUE : FALSE);
                    }
                    ng.ng_LeftEdge=bor_l+pad; ng.ng_TopEdge=ROW_Y(row);
                    ng.ng_Width=half; ng.ng_Height=row_h;
                    ng.ng_GadgetText=GS(MSG_DLG_DO_NOT_FORMAT); ng.ng_GadgetID=PDLG_NOFORMAT;
                    ng.ng_Flags=PLACETEXT_RIGHT;
                    noformat_gad=CreateGadgetA(CHECKBOX_KIND,prev,&ng,cbt);
                    if (!noformat_gad) { goto cleanup; } prev=noformat_gad;

                    /* PFS3 only: keep a deleted-file history (deldir).  Greyed
                       out while a non-PFS filesystem is selected. */
                    ddt[1].ti_Data = (ULONG)!PFS_IsSupportedType(dlg_fs_dostypes[cur_fs]);
                    ng.ng_LeftEdge=bor_l+pad+half+pad; ng.ng_TopEdge=ROW_Y(row);
                    ng.ng_Width=half; ng.ng_Height=row_h;
                    ng.ng_GadgetText=GS(MSG_DLG_DELDIR); ng.ng_GadgetID=PDLG_DELDIR;
                    ng.ng_Flags=PLACETEXT_RIGHT;
                    deldir_gad=CreateGadgetA(CHECKBOX_KIND,prev,&ng,ddt);
                    if (!deldir_gad) { goto cleanup; } prev=deldir_gad;
                }
                row++;

                /* "OS format": let the real filesystem handler format the
                   partition (temp-mount + dos.library Format) instead of
                   AmiPart's internal formatter.  See nativefmt.h. */
                {
#ifdef AMIPART_HOST   /* no Amiga filesystem handlers on the host: ghosted */
                    struct TagItem cbt[] = { { GTCB_Checked, 0 }, { GA_Disabled, TRUE }, { TAG_DONE, 0 } };
#else
                    struct TagItem cbt[] = { { GTCB_Checked, 0 }, { TAG_DONE, 0 } };
#endif
                    cbt[0].ti_Data = (ULONG)FALSE;   /* internal formatter by default */
                    if (re_new && pi->format_safe) cbt[0].ti_Data = (ULONG)TRUE;
                    ng.ng_LeftEdge=bor_l+pad; ng.ng_TopEdge=ROW_Y(row);
                    ng.ng_Width=inner_w - pad * 2; ng.ng_Height=row_h;
                    ng.ng_GadgetText=GS(MSG_DLG_OS_FORMAT); ng.ng_GadgetID=PDLG_OSFORMAT;
                    ng.ng_Flags=PLACETEXT_RIGHT;
                    osformat_gad=CreateGadgetA(CHECKBOX_KIND,prev,&ng,cbt);
                    if (!osformat_gad) { goto cleanup; } prev=osformat_gad;
                }
                row++;
            }

#undef STR_GAD
#undef ROW_Y

            /* Three buttons: OK / Advanced... / Cancel */
            {
                UWORD btn_y  = bor_t + vpad + (UWORD)dlg_rows * (row_h + vpad);
                UWORD third  = (inner_w - pad * 2 - pad * 2) / 3;
                struct TagItem bt[] = { { TAG_DONE, 0 } };
                ng.ng_TopEdge=btn_y; ng.ng_Height=row_h;
                ng.ng_Width=third; ng.ng_Flags=PLACETEXT_IN;
                ng.ng_LeftEdge=bor_l+pad;
                ng.ng_GadgetText=GS(MSG_OK); ng.ng_GadgetID=PDLG_OK;
                prev=CreateGadgetA(BUTTON_KIND,prev,&ng,bt); if (!prev) goto cleanup;
                ng.ng_LeftEdge=bor_l+pad+third+pad;
                ng.ng_GadgetText=GS(MSG_DLG_ADVANCED); ng.ng_GadgetID=PDLG_ADVANCED;
                prev=CreateGadgetA(BUTTON_KIND,prev,&ng,bt); if (!prev) goto cleanup;
                ng.ng_LeftEdge=bor_l+pad+(third+pad)*2;
                ng.ng_GadgetText=GS(MSG_CANCEL); ng.ng_GadgetID=PDLG_CANCEL;
                prev=CreateGadgetA(BUTTON_KIND,prev,&ng,bt); if (!prev) goto cleanup;
            }
        }

        {
            struct TagItem wt[] = {
                { WA_Left,      (ULONG)((scr->Width -win_w)/2) },
                { WA_Top,       (ULONG)((scr->Height-win_h)/2) },
                { WA_Width,     win_w }, { WA_Height, win_h },
                { WA_Title,     (IPTR)title },
                { WA_Gadgets,   (IPTR)glist },
                { WA_PubScreen, (IPTR)scr },
                { WA_IDCMP,     IDCMP_CLOSEWINDOW|IDCMP_GADGETUP|IDCMP_REFRESHWINDOW },
                { WA_Flags,     WFLG_DRAGBAR|WFLG_DEPTHGADGET|
                                WFLG_CLOSEGADGET|WFLG_ACTIVATE|PV_REFRESH_FLAG },
                { TAG_DONE, 0 }
            };
            win = OpenWindowTagList(NULL, wt);
        }
    }

    UnlockPubScreen(NULL, scr); scr = NULL;
    if (!win) goto cleanup;

    GT_RefreshWindow(win, NULL);
    ActivateGadget(name_gad, win, NULL);

    {
        BOOL running    = TRUE;
        BOOL need_reboot = FALSE;
        while (running) {
            struct IntuiMessage *imsg;
            WaitPort(win->UserPort);
            while ((imsg = GT_GetIMsg(win->UserPort)) != NULL) {
                ULONG iclass = imsg->Class;
                UWORD code   = imsg->Code;
                struct Gadget *gad = (struct Gadget *)imsg->IAddress;
                GT_ReplyIMsg(imsg);
                switch (iclass) {
                case IDCMP_CLOSEWINDOW: running = FALSE; break;
                case IDCMP_GADGETUP:
                    switch (gad->GadgetID) {
                    case PDLG_TYPE:
                        cur_fs = (UWORD)code;
                        if (deldir_gad) {
                            struct TagItem st[] = { { GA_Disabled, 0 },
                                                    { TAG_DONE, 0 } };
                            st[0].ti_Data = (ULONG)
                                !PFS_IsSupportedType(dlg_fs_dostypes[cur_fs]);
                            GT_SetGadgetAttrsA(deldir_gad, win, NULL, st);
                        }
                        {
                            struct TagItem st[] = { { GA_Disabled, 0 },
                                                    { TAG_DONE, 0 } };
                            st[0].ti_Data = (ULONG)!FN_ENABLED(cur_fs);
                            GT_SetGadgetAttrsA(fnsize_gad, win, NULL, st);
                        }
                        if (bsz_auto) {
                            /* a size typed without Return counts too */
                            pd_range_sync(&rng, rdb, pi, &cur_lo, &cur_hi);
                            pd_range_show(&rng, win, cur_lo, cur_hi);
                            cur_bsz = pd_auto_blocksize(bsz_gad, win, &rng,
                                dlg_fs_dostypes[cur_fs], cur_lo, cur_hi);
                        }
                        /* a PC type is never formatted here */
                        if (volname_gad) {
                            struct TagItem st[] = { { GA_Disabled, 0 },
                                                    { TAG_DONE, 0 } };
                            st[0].ti_Data = (ULONG)(dlg_fs_mbrtype[cur_fs] != 0);
                            GT_SetGadgetAttrsA(volname_gad, win, NULL, st);
                            if (noformat_gad)
                                GT_SetGadgetAttrsA(noformat_gad, win, NULL, st);
                            /* ...and has no Amiga device name (named on OK) */
                            GT_SetGadgetAttrsA(name_gad, win, NULL, st);
                        }
                        break;
                    case PDLG_STARTCYL:
                    case PDLG_ENDCYL:
                    case PDLG_SIZEMB:
                        pd_range_read(&rng, gad->GadgetID, rdb, pi, &cur_lo, &cur_hi);
                        pd_range_show(&rng, win, cur_lo, cur_hi);
                        if (bsz_auto)
                            cur_bsz = pd_auto_blocksize(bsz_gad, win, &rng,
                                dlg_fs_dostypes[cur_fs], cur_lo, cur_hi);
                        break;
                    case PDLG_BLOCKSIZE:
                        cur_bsz  = (UWORD)code;
                        bsz_auto = FALSE;   /* picked by hand: keep it */
                        break;
                    case PDLG_ADVANCED:
                        partition_advanced_dialog(pi);
                        break;
                    case PDLG_OK: {
                        /* Start / End / Size: take unsubmitted edits first,
                           the Block Size may follow them. */
                        pd_range_sync(&rng, rdb, pi, &cur_lo, &cur_hi);
                        pd_range_show(&rng, win, cur_lo, cur_hi);
                        if (bsz_auto)
                            cur_bsz = pd_auto_blocksize(bsz_gad, win, &rng,
                                dlg_fs_dostypes[cur_fs], cur_lo, cur_hi);
                        ULONG old_dos_type   = pi->dos_type;
                        ULONG old_dev_bsz    = pi->block_size > 0 ? pi->block_size : 512;
                        ULONG old_spb        = pi->sectors_per_block > 0
                                               ? pi->sectors_per_block : 1;
                        ULONG old_fs_bsz     = old_dev_bsz * old_spb;
                        ULONG new_dos_type   = dlg_fs_dostypes[cur_fs];
                        ULONG new_fs_bsz     = blocksize_values[cur_bsz];
                        /* A CHANGED block size is stored as device sector
                           512 + spb (spb absorbs the multiple).  An
                           unchanged one leaves DE_SIZEBLOCK / DE_SECSPERBLK
                           exactly as they are - see the commit below. */
                        ULONG new_dev_bsz    = 512;
                        ULONG new_spb        = new_fs_bsz / new_dev_bsz;
                        if (new_spb == 0) new_spb = 1;
                        BOOL  destructive    = !is_new &&
                                               (new_dos_type != old_dos_type ||
                                                new_fs_bsz   != old_fs_bsz);
                        /* Name must be non-empty (after stripping a trailing
                           ':') and unique on this disk - the ROM mounts by
                           name, and two DH0s means one of them never appears. */
                        {
                            struct StringInfo *nsi = (struct StringInfo *)name_gad->SpecialInfo;
                            char *nb = (char *)nsi->Buffer;
                            UWORD nl = (UWORD)strlen(nb), q;
                            BOOL  bad;
                            /* A PC type gets no Amiga device name: it is
                               called MBR<n> like the other PC partitions
                               (the RDB entry needs a name, and a unique one).
                               Kept if it already has such a name. */
                            if (is_new && dlg_fs_mbrtype[cur_fs] &&
                                !(pi->mbr_mirror == PART_MBR_NEW &&
                                  pi->drive_name[0] == 'M' && pi->drive_name[1] == 'B' &&
                                  pi->drive_name[2] == 'R' &&
                                  strcmp(nb, pi->drive_name) == 0)) {
                                const struct MBRInfo *pm = pv_mbr();
                                UWORD n;
                                for (n = 1; n < 100; n++) {
                                    BOOL used = FALSE;
                                    char cand[8];
                                    snprintf(cand, sizeof(cand), "MBR%u", (unsigned)n);
                                    for (q = 0; q < rdb->num_parts; q++)
                                        if (&rdb->parts[q] != pi &&
                                            strcmp(rdb->parts[q].drive_name, cand) == 0)
                                            used = TRUE;
                                    if (pm && pm->valid && n <= MBR_MAX_PARTS &&
                                        pm->parts[n - 1].present &&
                                        !pm->parts[n - 1].mirror)
                                        used = TRUE;
                                    if (!used) { strcpy(nb, cand); break; }
                                }
                                nl = (UWORD)strlen(nb);
                            }
                            while (nl > 0 && nb[nl - 1] == ':') nb[--nl] = '\0';
                            bad = (nl == 0);
                            for (q = 0; q < rdb->num_parts && !bad; q++) {
                                const char *o = rdb->parts[q].drive_name;
                                UWORD m2 = 0;
                                if (&rdb->parts[q] == pi) continue;
                                while (o[m2] && nb[m2]) {
                                    char a = o[m2], b = nb[m2];
                                    if (a >= 'a' && a <= 'z') a = (char)(a - 32);
                                    if (b >= 'a' && b <= 'z') b = (char)(b - 32);
                                    if (a != b) break;
                                    m2++;
                                }
                                if (!o[m2] && !nb[m2]) bad = TRUE;
                            }
                            if (bad) {
                                struct EasyStruct nes;
                                nes.es_StructSize   = sizeof(nes);
                                nes.es_Flags        = 0;
                                nes.es_Title        = (UBYTE *)AMIPART_VERTITLE;
                                nes.es_TextFormat   = (UBYTE *)GS(MSG_DLG_NAME_BAD_BODY);
                                nes.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                                EasyRequest(win, &nes, NULL);
                                { struct TagItem nt[] = {{GTST_String, (IPTR)nb}, {TAG_DONE, 0}};
                                  GT_SetGadgetAttrsA(name_gad, win, NULL, nt); }
                                break;   /* stay in the dialog */
                            }
                        }
                        /* The range must lie in the usable cylinders, clear
                           of the other partitions. */
                        {
                            struct EasyStruct es;
                            const struct PartInfo *hit = NULL;
                            UWORD q;
                            es.es_StructSize   = sizeof(es);
                            es.es_Flags        = 0;
                            es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
                            es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                            /* Checked in DEVICE BLOCKS: this partition
                               counts cylinders of rng.bpc blocks (its own
                               heads / sectors / DE_SIZEBLOCK), the RDB and
                               the other partitions may count in theirs. */
                            UQUAD b_lo  = (UQUAD)cur_lo * rng.bpc;
                            UQUAD b_end = ((UQUAD)cur_hi + 1) * rng.bpc;
                            if (cur_lo > cur_hi ||
                                (rng.bpc > 0 && rdb->heads > 0 && rdb->sectors > 0
                                 ? !RDB_RangeUsable(rdb, b_lo, b_end)
                                 : (cur_lo < rdb->lo_cyl || cur_hi > rdb->hi_cyl))) {
                                es.es_TextFormat = (UBYTE *)GS(MSG_DLG_CYL_RANGE_FMT);
                                EasyRequest(win, &es, NULL, (ULONG)rdb->lo_cyl,
                                            (ULONG)rdb->hi_cyl);
                                break;   /* stay in the dialog */
                            }
                            if (rng.bpc > 0) {
                                WORD h = RDB_FindOverlap(rdb, b_lo, b_end, pi);
                                if (h >= 0) hit = &rdb->parts[h];
                            } else
                            for (q = 0; q < rdb->num_parts && !hit; q++) {
                                const struct PartInfo *o = &rdb->parts[q];
                                if (o == pi) continue;
                                if (cur_lo <= o->high_cyl && o->low_cyl <= cur_hi)
                                    hit = o;
                            }
                            if (hit) {
                                es.es_TextFormat = (UBYTE *)GS(MSG_DLG_CYL_OVERLAP_FMT);
                                EasyRequest(win, &es, NULL, (ULONG)cur_lo,
                                            (ULONG)cur_hi, (IPTR)hit->drive_name,
                                            (ULONG)hit->low_cyl,
                                            (ULONG)hit->high_cyl);
                                break;
                            }
                            /* ...and clear of the PC (MBR) partitions.  One
                               that already lies on this partition (a stale
                               entry, reported when the disk was opened) does
                               not block the edit. */
                            if (rng.bpc > 0) {
                                const struct MBRInfo *m = pv_mbr();
                                WORD ms = MBR_FindOverlap(m, b_lo, b_end,
                                    is_new ? 0 : RDB_PartStartBlock(rdb, pi),
                                    is_new ? 0 : RDB_PartEndBlock(rdb, pi));
                                if (ms >= 0) {
                                    ULONG mlo, mhi;
                                    MBR_PartCyls(&m->parts[ms], rng.bpc,
                                                 &mlo, &mhi, NULL);
                                    es.es_TextFormat = (UBYTE *)GS(MSG_DLG_CYL_OVERLAP_FMT);
                                    EasyRequest(win, &es, NULL, (ULONG)cur_lo,
                                                (ULONG)cur_hi, (IPTR)m->parts[ms].name,
                                                (ULONG)mlo, (ULONG)mhi);
                                    break;
                                }
                            }
                        }
                        /* The internal PFS3 formatter writes 512-byte blocks
                           only: say so now, not after the table is written. */
                        if (is_new && new_fs_bsz != 512 &&
                            PFS_IsSupportedType(new_dos_type) &&
                            !(noformat_gad->Flags & GFLG_SELECTED) &&
                            !(osformat_gad->Flags & GFLG_SELECTED) &&
                            ((struct StringInfo *)volname_gad->SpecialInfo)->Buffer[0]) {
                            struct EasyStruct es;
                            es.es_StructSize   = sizeof(es);
                            es.es_Flags        = 0;
                            es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
                            es.es_TextFormat   = (UBYTE *)GS(MSG_DLG_PFS_BLOCKSIZE);
                            es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                            EasyRequest(win, &es, NULL, TAG_DONE);
                            break;   /* stay in the dialog */
                        }
                        /* Bootable, but too far out for Kickstart 3.1 and
                           older: checked with the values in the dialog. */
                        if (!dlg_fs_mbrtype[cur_fs]) {
                            ULONG k_lo = pi->low_cyl,  k_hi = pi->high_cyl;
                            ULONG k_dt = pi->dos_type, k_fl = pi->flags;
                            BOOL  was  = (BOOL)((!is_new || re_new) &&
                                                RDB_BootLimit(rdb, pi));
                            BOOL  go;
                            pi->low_cyl  = cur_lo;  pi->high_cyl = cur_hi;
                            pi->dos_type = new_dos_type;
                            pi->flags    = (boot_gad->Flags & GFLG_SELECTED)
                                           ? (k_fl | 1UL) : (k_fl & ~1UL);
                            go = pv_boot_limit_ok(win, rdb, pi, (const char *)
                                ((struct StringInfo *)name_gad->SpecialInfo)->Buffer, was);
                            pi->low_cyl  = k_lo;  pi->high_cyl = k_hi;
                            pi->dos_type = k_dt;  pi->flags    = k_fl;
                            if (!go) break;   /* stay in the dialog */
                        }
                        /* A moved start leaves the filesystem behind: its
                           data becomes unreadable.  Move keeps the data. */
                        if (!is_new && cur_lo != pi->low_cyl) {
                            static char mv_title[80]; /* Intuition keeps ptr */
                            struct EasyStruct es;
                            DP_SNPRINTF(mv_title, "%s%s", AMIPART_VERTITLE,
                                    GS(MSG_DLG_WARN_SUFFIX));
                            es.es_StructSize   = sizeof(es);
                            es.es_Flags        = 0;
                            es.es_Title        = (UBYTE *)mv_title;
                            es.es_TextFormat   = (UBYTE *)GS(MSG_DLG_START_MOVED_BODY);
                            es.es_GadgetFormat = (UBYTE *)GS(MSG_DLG_START_MOVED_GADGETS);
                            if (!EasyRequest(win, &es, NULL, (IPTR)orig_name))
                                break; /* cancelled - stay in dialog */
                        }
                        /* Max. name length: 30-107; on an existing volume it
                           can only be raised. */
                        {
                            const char *fb = (const char *)
                                ((struct StringInfo *)fnsize_gad->SpecialInfo)->Buffer;
                            ULONG fv = 0;
                            BOOL  on = (BOOL)FN_ENABLED(cur_fs);
                            BOOL  bad = on && (!pd_num(fb, &fv) || fv < 30 || fv > 107);
                            if (!bad && on && !is_new && (LONG)fv < fn_cur)
                                bad = TRUE;
                            if (bad) {
                                struct EasyStruct es;
                                es.es_StructSize   = sizeof(es);
                                es.es_Flags        = 0;
                                es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
                                es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                                if (!is_new && fn_cur > 0 && pd_num(fb, &fv) &&
                                    fv >= 30 && fv <= 107) {
                                    es.es_TextFormat = (UBYTE *)GS(MSG_DLG_FNSIZE_LOWER_FMT);
                                    EasyRequest(win, &es, NULL, (IPTR)orig_name,
                                                (LONG)fn_cur, (LONG)fn_cur);
                                } else {
                                    es.es_TextFormat = (UBYTE *)GS(MSG_DLG_FNSIZE_RANGE);
                                    EasyRequest(win, &es, NULL);
                                }
                                break;
                            }
                        }
                        if (destructive) {
                            static char warn_title[80]; /* Intuition keeps ptr */
                            struct EasyStruct es;
                            DP_SNPRINTF(warn_title, "%s%s", AMIPART_VERTITLE,
                                    GS(MSG_DLG_WARN_SUFFIX));
                            es.es_StructSize   = sizeof(es);
                            es.es_Flags        = 0;
                            es.es_Title        = (UBYTE *)warn_title;
                            es.es_TextFormat   = (UBYTE *)GS(MSG_DLG_DESTROY_BODY);
                            es.es_GadgetFormat = (UBYTE *)GS(MSG_DLG_DESTROY_GADGETS);
                            if (!EasyRequest(win, &es, NULL,
                                             (IPTR)pi->drive_name, TAG_DONE))
                                break; /* user cancelled - stay in dialog */
                        }
                        /* Editing a mounted PFS3 volume: a raised max. name
                           length is applied to the live volume right away. */
                        if (!is_new && FN_ENABLED(cur_fs)) {
                            const char *fb = (const char *)
                                ((struct StringInfo *)fnsize_gad->SpecialInfo)->Buffer;
                            ULONG fv = 0;
                            if (pd_num(fb, &fv) && (LONG)fv > fn_cur &&
                                fn_st.state != PFS3FN_LIVE) {
                                /* Value known from the disk only: say why
                                   it can't be raised from here. */
                                struct EasyStruct es;
                                es.es_StructSize   = sizeof(es);
                                es.es_Flags        = 0;
                                es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
                                es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                                if (fn_st.state == PFS3FN_OTHER) {
                                    es.es_TextFormat = (UBYTE *)GS(MSG_DLG_FNSIZE_OTHER_FMT);
                                    EasyRequest(win, &es, NULL, (IPTR)orig_name,
                                                (IPTR)fn_st.via);
                                } else if (fn_st.state == PFS3FN_NO_ANSWER) {
                                    es.es_TextFormat = (UBYTE *)GS(MSG_DLG_FNSIZE_NO_ANSWER_FMT);
                                    EasyRequest(win, &es, NULL, (IPTR)orig_name,
                                                (LONG)fn_st.err);
                                } else {
                                    es.es_TextFormat = (UBYTE *)GS(MSG_DLG_FNSIZE_NOT_MOUNTED_FMT);
                                    EasyRequest(win, &es, NULL, (IPTR)orig_name);
                                }
                                break;   /* stay in the dialog */
                            }
                            if (pd_num(fb, &fv) && (LONG)fv > fn_cur) {
                                struct EasyStruct es;
                                LONG ferr = 0;
                                es.es_StructSize   = sizeof(es);
                                es.es_Flags        = 0;
                                es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
                                es.es_TextFormat   = (UBYTE *)GS(MSG_DLG_FNSIZE_CONFIRM_FMT);
                                es.es_GadgetFormat = (UBYTE *)GS(MSG_DLG_FNSIZE_CONFIRM_GADGETS);
                                if (!EasyRequest(win, &es, NULL, (IPTR)orig_name,
                                                 (LONG)fn_cur, (LONG)fv))
                                    break;   /* stay in the dialog */
                                if (!PFS3_SetFNSize(bd, rdb, pi, (LONG)fv, &ferr)) {
                                    es.es_TextFormat   = (UBYTE *)GS(MSG_DLG_FNSIZE_FAIL_FMT);
                                    es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                                    EasyRequest(win, &es, NULL, (IPTR)orig_name,
                                                (LONG)ferr);
                                    break;
                                }
                                fn_cur = (LONG)fv;
                            }
                        }
                        {
                        struct StringInfo *si;
                        si = (struct StringInfo *)name_gad->SpecialInfo;
                        strncpy(pi->drive_name, (char *)si->Buffer,
                                sizeof(pi->drive_name)-1);
                        /* Block size untouched by the user: keep
                           DE_SIZEBLOCK and DE_SECSPERBLK exactly as they
                           are.  A partition written by the OS 3.2 tools has
                           DE_SIZEBLOCK 1024 with a halved BlocksPerTrack;
                           rewriting that as 512 + spb 2 would move and
                           halve it on the disk.  A real change goes to
                           512 + spb, and BlocksPerTrack is scaled so the
                           partition stays on the same device blocks. */
                        if (new_fs_bsz != old_fs_bsz) {
                            if (old_dev_bsz >= 1024) {
                                ULONG secs = pi->sectors > 0 ? pi->sectors
                                                             : rdb->sectors;
                                pi->sectors = secs * (old_dev_bsz / 512);
                            }
                            pi->block_size        = new_dev_bsz;
                            pi->sectors_per_block = new_spb;
                        }
                        /* Start / End as edited (unchanged unless the user
                           touched Start, End or Size - see pd_range_read()) */
                        pi->low_cyl  = cur_lo;
                        pi->high_cyl = cur_hi;
                        si = (struct StringInfo *)bootpri_gad->SpecialInfo;
                        pi->boot_pri = parse_long((char *)si->Buffer);
                        /* only the four bits that have a checkbox; any
                           other flag bit in the PART block is kept */
                        pi->flags &= ~0x0FUL;
                        if (  boot_gad->Flags      & GFLG_SELECTED) pi->flags |= 1UL; /* PBFF_BOOTABLE */
                        if (!(automount_gad->Flags & GFLG_SELECTED)) pi->flags |= 2UL; /* PBFF_NOMOUNT */
                        if (  dirscsi_gad->Flags   & GFLG_SELECTED) pi->flags |= 4UL;
                        if (  syncscsi_gad->Flags  & GFLG_SELECTED) pi->flags |= 8UL;
                        pi->dos_type = new_dos_type;
                        /* Quick-format request: new partitions only, needs a
                           non-empty volume name and "Do not format" unchecked. */
                        pi->volume_name[0] = '\0';
                        pi->want_format    = 0;
                        pi->deldir_blocks  = 0;
                        pi->format_safe    = 0;
                        if (is_new && volname_gad) {
                            BOOL no_format = (noformat_gad &&
                                (noformat_gad->Flags & GFLG_SELECTED));
                            si = (struct StringInfo *)volname_gad->SpecialInfo;
                            strncpy(pi->volume_name, (char *)si->Buffer,
                                    sizeof(pi->volume_name) - 1);
                            pi->volume_name[sizeof(pi->volume_name) - 1] = '\0';
                            pi->want_format = (!no_format &&
                                               pi->volume_name[0] != '\0');
                            pi->format_safe = (osformat_gad &&
                                (osformat_gad->Flags & GFLG_SELECTED)) ? 1 : 0;
                            /* PFS3 deldir: 32 blocks (the maximum) when the
                               checkbox is on and the format will happen. */
                            if (pi->want_format && deldir_gad &&
                                (deldir_gad->Flags & GFLG_SELECTED) &&
                                PFS_IsSupportedType(pi->dos_type))
                                pi->deldir_blocks = 32;
                            /* PFS3 max. filename size (validated above) */
                            pi->fnsize = 0;
                            if (pi->want_format && PFS_IsSupportedType(pi->dos_type)) {
                                ULONG fv = 0;
                                if (pd_num((const char *)((struct StringInfo *)
                                        fnsize_gad->SpecialInfo)->Buffer, &fv))
                                    pi->fnsize = (UBYTE)fv;
                            }
                        }
                        /* PC type: also listed in the PC partition table
                           (Write picks a free entry).  Not formatted, not
                           bootable; mounted by the Amiga only when a
                           filesystem for its DosType is known here -
                           otherwise the RDB entry just reserves the blocks. */
                        if (is_new) {
                            if (dlg_fs_mbrtype[cur_fs]) {
                                BOOL  have_fs = FALSE;
                                UWORD q;
                                for (q = 0; q < dlg_num_amiga_fs; q++)
                                    if (dlg_fs_dostypes[q] == pi->dos_type)
                                        have_fs = TRUE;
                                pi->mbr_mirror  = PART_MBR_NEW;
                                pi->mbr_type    = dlg_fs_mbrtype[cur_fs];
                                pi->want_format = 0;
                                pi->volume_name[0] = '\0';
                                pi->deldir_blocks  = 0;
                                pi->flags &= ~1UL;               /* not bootable */
                                if (!have_fs) pi->flags |= 2UL;  /* PBFF_NOMOUNT */
                            } else if (pi->mbr_mirror == PART_MBR_NEW) {
                                pi->mbr_mirror = 0;   /* changed back to an Amiga type */
                                pi->mbr_type   = 0;
                            }
                        }
                        if (destructive) need_reboot = TRUE;
                        result = TRUE; running = FALSE;
                        }
                        break;
                    }
                    case PDLG_CANCEL: running = FALSE; break;
                    }
                    break;
                case IDCMP_REFRESHWINDOW:
                    GT_BeginRefresh(win); GT_EndRefresh(win, TRUE); break;
                }
            }
        }
        if (need_reboot) {
            struct EasyStruct es;
            es.es_StructSize   = sizeof(es);
            es.es_Flags        = 0;
            es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
            es.es_TextFormat   = (UBYTE *)GS(MSG_DLG_REBOOT_BODY);
            es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
            EasyRequest(win, &es, NULL, TAG_DONE);
        }
    }

#undef FN_ENABLED
cleanup:
    if (win)   { RemoveGList(win, glist, -1); CloseWindow(win); }
    if (glist)   FreeGadgets(glist);
    if (vi)      FreeVisualInfo(vi);
    if (scr)     UnlockPubScreen(NULL, scr);
    if (!result) *pi = saved_pi;
    return result;
}
/* ------------------------------------------------------------------ */

void show_about(struct Window *win)
{
    struct EasyStruct es;
    static char body[1100];        /* static: keep it off the stack */
    ULONG bl;
    static char about_title[80];   /* Intuition keeps the pointer */
    DP_SNPRINTF(body, GS(MSG_DLG_ABOUT_BODY),
        AMIPART_VERSION, AmiPart_BuildStamp);
    bl = strlen(body);
    snprintf(body + bl, sizeof(body) - bl, "%s", GS(MSG_DLG_ABOUT_NOBACKUP));
    bl = strlen(body);
    snprintf(body + bl, sizeof(body) - bl, "%s", GS(MSG_DLG_ABOUT_PFS3AIO));
#ifdef AMIPART_HOST
    /* Linux GUI only, English only: what this build is. */
    bl = strlen(body);
    snprintf(body + bl, sizeof(body) - bl, "%s",
        "\n\nLinux GUI: an experimental wrapper and a fun side project.\n"
        "It runs the Amiga GUI code on Linux through a small\n"
        "compatibility layer, so yes, it looks very Amiga-like,\n"
        "and that is by choice. The main goal of AmiPart is still\n"
        "the Amiga program.");
#endif
    DP_SNPRINTF(about_title, "%s%s", GS(MSG_DLG_ABOUT_PREFIX), AMIPART_VERTITLE);

    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)about_title;
    es.es_TextFormat = (UBYTE *)"%s";
    es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
    EasyRequest(win, &es, NULL, (IPTR)body);
}

/* ------------------------------------------------------------------ */
/* geometry_dialog - manual disk geometry entry                        */
/* Used when TD_GETGEOMETRY fails or user wants to override.           */
/* Returns TRUE (OK with valid values) or FALSE (cancelled).           */
/* ------------------------------------------------------------------ */

#define GDLG_CYLS    1
#define GDLG_HEADS   2
#define GDLG_SECS    3
#define GDLG_OK      4
#define GDLG_CANCEL  5
#define GDLG_SIZE    6
#define GDLG_CALC    7
#define GDLG_ROWS    4   /* 3 CHS rows + 1 size row */

BOOL geometry_dialog(ULONG def_cyls, ULONG def_heads, ULONG def_secs,
                            ULONG *out_cyls, ULONG *out_heads, ULONG *out_secs)
{
    struct Screen  *scr       = NULL;
    APTR            vi        = NULL;
    struct Gadget  *glist     = NULL;
    struct Gadget  *gctx      = NULL;
    struct Gadget  *cyls_gad  = NULL;
    struct Gadget  *heads_gad = NULL;
    struct Gadget  *secs_gad  = NULL;
    struct Gadget  *size_gad  = NULL;
    struct Window  *win       = NULL;
    BOOL            result    = FALSE;
    UWORD           warn_y    = 0;
    UWORD           warn_fh   = 8;
    char  cyls_str[12], heads_str[12], secs_str[12];
    char  size_str[16];

    if (def_cyls  == 0) def_cyls  = 1;
    if (def_heads == 0) def_heads = 1;
    if (def_secs  == 0) def_secs  = 1;

    DP_SNPRINTF(cyls_str,  "%lu", (unsigned long)def_cyls);
    DP_SNPRINTF(heads_str, "%lu", (unsigned long)def_heads);
    DP_SNPRINTF(secs_str,  "%lu", (unsigned long)def_secs);
    size_str[0] = '\0';

    scr = LockPubScreen(NULL);
    if (!scr) goto geom_cleanup;
    vi = GetVisualInfoA(scr, NULL);
    if (!vi) goto geom_cleanup;

    {
        UWORD font_h  = scr->Font->ta_YSize;
        UWORD bor_l   = (UWORD)scr->WBorLeft;
        UWORD bor_t   = (UWORD)scr->WBorTop + font_h + 1;
        UWORD bor_r   = (UWORD)scr->WBorRight;
        UWORD bor_b   = (UWORD)scr->WBorBottom;
        UWORD win_w   = 380;
        UWORD inner_w = win_w - bor_l - bor_r;
        UWORD pad     = 3;
        UWORD row_h   = font_h + 4;
        UWORD lbl_w   = 110;
        UWORD gad_x   = bor_l + lbl_w;
        UWORD gad_w   = inner_w - lbl_w - pad;
        UWORD warn_rh = (UWORD)(font_h + 3);
        UWORD gad_top = bor_t + pad + warn_rh * 2 + pad * 2;
        UWORD win_h   = gad_top
                      + (UWORD)GDLG_ROWS * (row_h + pad)
                      + row_h + pad + bor_b;

        warn_y  = bor_t + pad;
        warn_fh = font_h;

        {   /* measure labels and warning lines in the screen font (issue #14/4) */
            static const LONG lids[] = { MSG_DLG_CYLINDERS, MSG_DLG_HEADS,
                                         MSG_DLG_SECTORS_TRK, MSG_DLG_SIZE_EG };
            UWORD t = GUI_MaxLabelW(scr, lids, 4);
            if (t > lbl_w) lbl_w = t;
            t = (UWORD)(bor_l + lbl_w + GUI_CharW(scr) * 14 + pad + bor_r);
            if (t > win_w) win_w = t;
            t = (UWORD)(bor_l + pad * 2 + GUI_TextW(scr, GS(MSG_DLG_GEOM_WARN1)) + bor_r);
            if (t > win_w) win_w = t;
            t = (UWORD)(bor_l + pad * 2 + GUI_TextW(scr, GS(MSG_DLG_GEOM_WARN2)) + bor_r);
            if (t > win_w) win_w = t;
            win_w   = GUI_FitW(scr, win_w);
            inner_w = win_w - bor_l - bor_r;
            gad_x   = bor_l + lbl_w;
            gad_w   = inner_w - lbl_w - pad;
        }
        gctx = CreateContext(&glist);
        if (!gctx) goto geom_cleanup;

        {
            struct NewGadget ng;
            struct Gadget *prev = gctx;
            UWORD row = 0;
            memset(&ng, 0, sizeof(ng));
            ng.ng_VisualInfo = vi;
            ng.ng_TextAttr   = scr->Font;

#define GROW_Y(r) ((WORD)(gad_top + (r) * (row_h + pad)))
#define GSTR_GAD(gid, lbl, istr, pgad) \
    ng.ng_LeftEdge=(WORD)gad_x; ng.ng_TopEdge=GROW_Y(row); \
    ng.ng_Width=(WORD)gad_w; ng.ng_Height=(WORD)row_h; \
    ng.ng_GadgetText=(lbl); ng.ng_GadgetID=(gid); ng.ng_Flags=PLACETEXT_LEFT; \
    { struct TagItem _gs[]={{GTST_String,(IPTR)(istr)}, \
                            {GTST_MaxChars,10},{TAG_DONE,0}}; \
      *(pgad)=CreateGadgetA(STRING_KIND,prev,&ng,_gs); \
      if (!*(pgad)) { goto geom_cleanup; } prev=*(pgad); } row++;

            GSTR_GAD(GDLG_CYLS,  GS(MSG_DLG_CYLINDERS),   cyls_str,  &cyls_gad)
            GSTR_GAD(GDLG_HEADS, GS(MSG_DLG_HEADS),       heads_str, &heads_gad)
            GSTR_GAD(GDLG_SECS,  GS(MSG_DLG_SECTORS_TRK), secs_str,  &secs_gad)

            /* Row 3: size field + Calc button (fills CHS with H=16 S=63) */
            {
                UWORD calc_w  = (UWORD)(font_h * 5 + 8);  /* ~48px at 8pt */
                UWORD str_w   = gad_w - calc_w - pad;
                WORD  row3_y  = GROW_Y(3);
                { struct TagItem _gs[] = { {GTST_String,(IPTR)size_str},
                                           {GTST_MaxChars,12}, {TAG_DONE,0} };
                  ng.ng_LeftEdge  = (WORD)gad_x;
                  ng.ng_TopEdge   = row3_y;
                  ng.ng_Width     = (WORD)str_w;
                  ng.ng_Height    = (WORD)row_h;
                  ng.ng_GadgetText = GS(MSG_DLG_SIZE_EG);
                  ng.ng_GadgetID  = GDLG_SIZE;
                  ng.ng_Flags     = PLACETEXT_LEFT;
                  size_gad = CreateGadgetA(STRING_KIND, prev, &ng, _gs);
                  if (!size_gad) goto geom_cleanup;
                  prev = size_gad; }
                { struct TagItem _bt[] = { {TAG_DONE,0} };
                  ng.ng_LeftEdge  = (WORD)(gad_x + str_w + pad);
                  ng.ng_TopEdge   = row3_y;
                  ng.ng_Width     = (WORD)calc_w;
                  ng.ng_Height    = (WORD)row_h;
                  ng.ng_GadgetText = GS(MSG_DLG_CALC);
                  ng.ng_GadgetID  = GDLG_CALC;
                  ng.ng_Flags     = PLACETEXT_IN;
                  prev = CreateGadgetA(BUTTON_KIND, prev, &ng, _bt);
                  if (!prev) goto geom_cleanup; }
            }

#undef GSTR_GAD
#undef GROW_Y

            {
                UWORD btn_y  = gad_top + (UWORD)GDLG_ROWS * (row_h + pad);
                UWORD half_w = (inner_w - pad * 2 - pad) / 2;
                struct TagItem bt[] = { { TAG_DONE, 0 } };
                ng.ng_TopEdge=(WORD)btn_y; ng.ng_Height=(WORD)row_h;
                ng.ng_Width=(WORD)half_w; ng.ng_Flags=PLACETEXT_IN;
                ng.ng_LeftEdge=(WORD)(bor_l+pad); ng.ng_GadgetText=GS(MSG_OK);
                ng.ng_GadgetID=GDLG_OK;
                prev=CreateGadgetA(BUTTON_KIND,prev,&ng,bt);
                if (!prev) goto geom_cleanup;
                ng.ng_LeftEdge=(WORD)(bor_l+pad+half_w+pad);
                ng.ng_GadgetText=GS(MSG_CANCEL); ng.ng_GadgetID=GDLG_CANCEL;
                prev=CreateGadgetA(BUTTON_KIND,prev,&ng,bt);
                if (!prev) goto geom_cleanup;
            }
        }

        {
            struct TagItem wt[] = {
                { WA_Left,      (ULONG)((scr->Width  - win_w) / 2) },
                { WA_Top,       (ULONG)((scr->Height - win_h) / 2) },
                { WA_Width,     (ULONG)win_w },
                { WA_Height,    (ULONG)win_h },
                { WA_Title,     (IPTR)GS(MSG_DLG_GEOM_TITLE) },
                { WA_Gadgets,   (IPTR)glist },
                { WA_PubScreen, (IPTR)scr },
                { WA_IDCMP,     IDCMP_CLOSEWINDOW | IDCMP_GADGETUP |
                                IDCMP_REFRESHWINDOW },
                { WA_Flags,     WFLG_DRAGBAR | WFLG_DEPTHGADGET |
                                WFLG_CLOSEGADGET | WFLG_ACTIVATE |
                                PV_REFRESH_FLAG },
                { TAG_DONE, 0 }
            };
            win = OpenWindowTagList(NULL, wt);
        }
    }

    UnlockPubScreen(NULL, scr); scr = NULL;
    if (!win) goto geom_cleanup;
    GT_RefreshWindow(win, NULL);

    /* Draw 2-line warning */
#define GEOM_WARN(win_, y_, fh_, str_) do { \
    struct RastPort *_rp = (win_)->RPort; \
    SetAPen(_rp, 1); \
    Move(_rp, (WORD)((win_)->BorderLeft + 4), \
              (WORD)((y_) + _rp->TxBaseline)); \
    Text(_rp, (str_), (WORD)strlen(str_)); \
} while(0)
    GEOM_WARN(win, warn_y,            warn_fh, GS(MSG_DLG_GEOM_WARN1));
    GEOM_WARN(win, warn_y+warn_fh+3,  warn_fh, GS(MSG_DLG_GEOM_WARN2));

    {
        BOOL running = TRUE;
        while (running) {
            struct IntuiMessage *imsg;
            WaitPort(win->UserPort);
            while ((imsg = GT_GetIMsg(win->UserPort)) != NULL) {
                ULONG iclass = imsg->Class;
                struct Gadget *gad = (struct Gadget *)imsg->IAddress;
                GT_ReplyIMsg(imsg);
                switch (iclass) {
                case IDCMP_CLOSEWINDOW:
                    running = FALSE;
                    break;
                case IDCMP_GADGETUP:
                    switch (gad->GadgetID) {
                    case GDLG_OK: {
                        struct StringInfo *si;
                        ULONG c, h, s;
                        si = (struct StringInfo *)cyls_gad->SpecialInfo;
                        c  = parse_num((char *)si->Buffer);
                        si = (struct StringInfo *)heads_gad->SpecialInfo;
                        h  = parse_num((char *)si->Buffer);
                        si = (struct StringInfo *)secs_gad->SpecialInfo;
                        s  = parse_num((char *)si->Buffer);
                        if (c > 0 && h > 0 && s > 0) {
                            *out_cyls  = c;
                            *out_heads = h;
                            *out_secs  = s;
                            result = TRUE;
                        }
                        running = FALSE;
                        break;
                    }
                    case GDLG_CANCEL:
                        running = FALSE;
                        break;
                    case GDLG_CALC: {
                        /* Parse size string: digits + optional K/M/G suffix.
                           No suffix = MB.  Fills CHS using standard H=16 S=63. */
                        struct StringInfo *si_sz =
                            (struct StringInfo *)size_gad->SpecialInfo;
                        const char *p = (const char *)si_sz->Buffer;
                        ULONG  val = 0;
                        UQUAD  total_bytes;
                        ULONG  new_cyls;
                        ULONG  mult = 1024UL * 1024UL;   /* default: MB */
                        while (*p >= '0' && *p <= '9')
                            val = val * 10 + (ULONG)(*p++ - '0');
                        if      (*p == 'G' || *p == 'g')
                            mult = 1024UL * 1024UL * 1024UL;
                        else if (*p == 'K' || *p == 'k')
                            mult = 1024UL;
                        total_bytes = (UQUAD)val * (UQUAD)mult;
                        new_cyls = (ULONG)(total_bytes / (512ULL * 16ULL * 63ULL));
                        if (new_cyls > 0) {
                            struct TagItem st[2];
                            st[1].ti_Tag = TAG_DONE; st[1].ti_Data = 0;
                            DP_SNPRINTF(cyls_str,  "%lu", new_cyls);
                            st[0].ti_Tag = GTST_String; st[0].ti_Data = (IPTR)cyls_str;
                            GT_SetGadgetAttrsA(cyls_gad,  win, NULL, st);
                            DP_SNPRINTF(heads_str, "16");
                            st[0].ti_Data = (IPTR)heads_str;
                            GT_SetGadgetAttrsA(heads_gad, win, NULL, st);
                            DP_SNPRINTF(secs_str,  "63");
                            st[0].ti_Data = (IPTR)secs_str;
                            GT_SetGadgetAttrsA(secs_gad,  win, NULL, st);
                        }
                        break;
                    }
                    }
                    break;
                case IDCMP_REFRESHWINDOW:
                    GT_BeginRefresh(win);
                    GT_EndRefresh(win, TRUE);
                    GEOM_WARN(win, warn_y,           warn_fh, GS(MSG_DLG_GEOM_WARN1));
                    GEOM_WARN(win, warn_y+warn_fh+3, warn_fh, GS(MSG_DLG_GEOM_WARN2));
                    break;
                }
            }
        }
    }
#undef GEOM_WARN

geom_cleanup:
    if (win)   { RemoveGList(win, glist, -1); CloseWindow(win); }
    if (glist)   FreeGadgets(glist);
    if (vi)      FreeVisualInfo(vi);
    if (scr)     UnlockPubScreen(NULL, scr);
    return result;
}

