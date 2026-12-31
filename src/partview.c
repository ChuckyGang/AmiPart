/*
 * partview.c - Partition view window for AmiPart.
 *
 * Layout mirrors AmigaPart:
 *   ┌─ Disk Information ──────────────────────────────────┐
 *   │ Device / Size / Geometry / Model / RDB status        │
 *   ├─ Disk Map ──────────────────────────────────────────┤
 *   │  [RDB] [DH0────────] [DH1────────] [free  ·····]    │
 *   │  Cyl 0            Free: 250 MB           Cyl 1039   │
 *   ├─ Partitions ────────────────────────────────────────┤
 *   │  Drive    Lo Cyl    Hi Cyl  Filesystem       Size Boot │
 *   │  DH0            1       519  FFS          250 MB    0 │
 *   ├─ Buttons ───────────────────────────────────────────┤
 *   │  [Init RDB] [Add] [Edit] [Delete]          [Back]   │
 *   └─────────────────────────────────────────────────────┘
 *
 * Drag resize: click and drag partition edges in the map to resize.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/lists.h>
#include <exec/nodes.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/filehandler.h>
#include <libraries/asl.h>
#include <intuition/intuition.h>
#include <intuition/screens.h>
#include <graphics/gfxbase.h>
#include <graphics/rastport.h>
#include <devices/scsidisk.h>
#include <exec/errors.h>
#include <libraries/gadtools.h>
#include <workbench/startup.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/asl.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/gadtools.h>
#include "gt_compat.h"
#include <proto/icon.h>

#include "clib.h"
#include "guilv.h"
#include "locale_support.h"
#include "guisize.h"
#include "rdb.h"
#include "mbr.h"
#include "partview.h"
#include "version.h"
#include "ffsresize.h"
#include "pfsresize.h"
#include "sfsresize.h"
#include "partmove.h"
#include "partview_internal.h"
#include "quickformat.h"
#include "nativefmt.h"
#include "mapview.h"
#ifdef AMIPART_HOST
#include <stdlib.h>      /* getenv: AMIPART_GUI_DEPTH, see screen_depth() */
#endif


/* ------------------------------------------------------------------ */
/* External library bases (defined in main.c)                          */
/* ------------------------------------------------------------------ */

extern struct ExecBase      *SysBase;
extern struct DosLibrary    *DOSBase;
extern struct Library       *AslBase;
extern struct IntuitionBase *IntuitionBase;
extern struct GfxBase       *GfxBase;
extern struct Library       *GadToolsBase;
extern struct Library       *IconBase;
extern struct WBStartup     *AmiPart_WBStartup;

/* ------------------------------------------------------------------ */
/* Mouse button codes (from devices/inputevent.h IECODE_* values)     */
/* ------------------------------------------------------------------ */

#ifndef SELECTDOWN
#define SELECTDOWN 0x68
#define SELECTUP   0xE8
#endif

#ifndef IEQUALIFIER_DOUBLECLICK
#define IEQUALIFIER_DOUBLECLICK 0x8000
#endif

/* ------------------------------------------------------------------ */
/* Gadget IDs                                                           */
/* ------------------------------------------------------------------ */

#define GID_PARTLIST  1
#define GID_INITRDB   2
#define GID_ADD       3
#define GID_EDIT      4
#define GID_DELETE    5
#define GID_FILESYS   6
#define GID_WRITE     7
#define GID_BACK      8
#define GID_MOVE      11
#define GID_LASTDISK  9
#define GID_LASTLUN   10
#define GID_ZOOMSCROLL 12
#define GID_ZOOMOUT   13
#define GID_ZOOMIN    14
#define GID_ZOOMFIT   15
#define GID_ZOOMSEL   16
#define GID_QUICK     17

#ifndef NM_WHEEL_UP
#define NM_WHEEL_UP   0x7A   /* NewMouse wheel rawkey codes */
#define NM_WHEEL_DOWN 0x7B
#endif

/* ------------------------------------------------------------------ */
/* Partition colours - match AmigaPart COLORS list                     */
/* ------------------------------------------------------------------ */

#define NUM_PART_COLORS 8
static const UBYTE PART_R[NUM_PART_COLORS]={0x4A,0xE6,0x27,0x8E,0xE7,0x16,0xF3,0x29};
static const UBYTE PART_G[NUM_PART_COLORS]={0x90,0x7E,0xAE,0x44,0x4C,0xA0,0x9C,0x80};
static const UBYTE PART_B[NUM_PART_COLORS]={0xD9,0x22,0x60,0xAD,0x3C,0x85,0x12,0xB9};
#define C32(b) (((ULONG)(b)<<24)|((ULONG)(b)<<16)|((ULONG)(b)<<8)|(ULONG)(b))

/* ------------------------------------------------------------------ */
/* Custom resize pointer sprite - shown when hovering over the map.   */
/* White ↔ arrow, 16px wide × 7 rows.  Hotspot at col 7, row 3.      */
/* Must be copied to chip RAM before use (see partview_run).          */
/* ------------------------------------------------------------------ */

static const UWORD ptr_resize_src[] = {
    0x0000, 0x0000,   /* row 0: blank */
    0x2004, 0x0000,   /* row 1: arrowhead tips */
    0x6006, 0x0000,   /* row 2: arrowhead inner */
    0xFFFE, 0x0000,   /* row 3: shaft (hotspot row) */
    0x6006, 0x0000,   /* row 4: arrowhead inner */
    0x2004, 0x0000,   /* row 5: arrowhead tips */
    0x0000, 0x0000,   /* row 6: blank */
    0x0000, 0x0000,   /* terminator */
};

/* ------------------------------------------------------------------ */
/* Partition listview - proportional-font column renderer              */
/* ------------------------------------------------------------------ */

/* Column indices */
#define LVCOL_MARK  0   /* '>' selection marker        */
#define LVCOL_DRIVE 1   /* drive name (left-aligned)   */
#define LVCOL_LOCYL 2   /* lo cylinder (right-aligned) */
#define LVCOL_HICYL 3   /* hi cylinder (right-aligned) */
#define LVCOL_FS    4   /* filesystem type             */
#define LVCOL_SIZE  5   /* size (right-aligned)        */
#define LVCOL_BOOT  6   /* boot priority               */
#define LVCOL_COUNT 7

/* Width of a GadTools listview's vertical scroller, left out of the columns. */
#define LV_SCROLLER_W 16

/* Column pixel layout - computed in build_gadgets from the actual font */
static struct {
    UWORD x;    /* left edge of column */
    UWORD w;    /* column width (for right-align) */
} lv_cols[LVCOL_COUNT];

/* Header labels - match order of LVCOL_* (message ids; -1 = no label).
   Looked up via GS() at draw time in draw_col_header(). */
static const LONG lv_hdr[LVCOL_COUNT] = {
    -1, MSG_PV_COL_DRIVE, MSG_PV_COL_LOCYL, MSG_PV_COL_HICYL,
    MSG_PV_COL_FILESYSTEM, MSG_PV_COL_SIZE, MSG_PV_COL_BOOT
};

/* Pointer to current RDB and MBR (set by build_part_list) - used by render hook */
static const struct RDBInfo *lv_rdb;
static const struct MBRInfo *lv_mbr;

/* Total list entries = RDB partitions + up to 4 MBR slots */
#define MAX_LIST_ENTRIES (MAX_PARTITIONS + MBR_MAX_PARTS)

/* Forward declarations needed by lv_render (defined later in file) */
static char        part_strs[MAX_LIST_ENTRIES][80];
static struct Node part_nodes[MAX_LIST_ENTRIES];
/* Set by build_part_list: TRUE if the list entry is an MBR partition,
   and which MBR slot (0-3) it corresponds to. */
static BOOL  part_is_mbr  [MAX_LIST_ENTRIES];
static UBYTE part_mbr_slot[MAX_LIST_ENTRIES];

/* Persistent "currently selected" row index for lv_render() - see the
   comment on lvdm_State there. Set by refresh_listview(). */
static WORD g_part_sel = -1;

/* Names of partitions deleted this session, pending an unmount after the next
   RDB write (kept here rather than on the stack - see s_unmount_count reset in
   partview_run). */
static char  s_unmount_names[MAX_PARTITIONS][32];
/* ...and the device blocks each one had when it was deleted (first, last;
   last < first = unknown): the DOS device is looked up by these, so that a
   new partition re-using the name does not hide it. */
static UQUAD s_unmount_first[MAX_PARTITIONS];
static UQUAD s_unmount_last[MAX_PARTITIONS];
static UWORD s_unmount_count;

/* Current MBR (updated whenever MBR is read/written this session). */
static struct MBRInfo *s_mbr;
const struct MBRInfo *pv_mbr(void) { return s_mbr; }

/* An Amiga (RDB) partition that is really a PC one: listed in the PC
   partition table too, with a filesystem that is not an Amiga one (FAT,
   Linux...).  Shown the way PC partitions are. */
static BOOL pv_part_is_pc(const struct PartInfo *pi)
{
    return (BOOL)(pi->mbr_mirror && MBR_MirrorTypeOK(MBRT_FAT32, pi->dos_type));
}

/* Disk map zoom: visible cylinder window (see mapview.h).  s_view_span 0 =
   whole disk.  Kept in cylinders so it survives window resizes. */
static ULONG s_view_lo;
static ULONG s_view_span;

/* First gadget of the zoom row (scroller, then the 4 buttons) - draw_static()
   re-renders the row after a full map redraw. NULL while no gadgets exist. */
static struct Gadget *s_zoom_row;
#define ZOOM_ROW_GADGETS 5

/* Text height the layout must leave room for.  The map, info lines and
   labels are drawn with the window RastPort's font - by default the System
   Default Text font, not the screen font the gadgets use - so size rows for
   whichever is taller, or the map's label strip spills onto the zoom row. */
static UWORD pv_text_h(struct Window *win)
{
    UWORD fh = (UWORD)win->WScreen->Font->ta_YSize;
    if (win->RPort->TxHeight > fh) fh = (UWORD)win->RPort->TxHeight;
    return fh;
}


/* Render hook - AmigaOS calls h_Entry with a0=hook, a1=msg, a2=node.
   Register variables capture those values before GCC can use the regs.
   a0/a1 are caller-saved so GCC never touches them in the prologue;
   a2 is callee-saved so GCC may push it - but PUSH doesn't change the
   register, so the captured value is always the original incoming one. */
static ULONG lv_render(void)
{
#ifdef AMIPART_HOST   /* no registers: the host layer hands them over */
    struct Hook      *h    = (struct Hook *)host_reg_a0;
    struct LVDrawMsg *msg  = (struct LVDrawMsg *)host_reg_a1;
    struct Node      *node = (struct Node *)host_reg_a2;
#else
    register struct Hook      *h    __asm__("a0");
    register struct LVDrawMsg *msg  __asm__("a1");
    register struct Node      *node __asm__("a2");
#endif
    struct Hook      *_h    = h;    /* capture before GCC reuses registers */
    struct LVDrawMsg *_msg  = msg;
    struct Node      *_node = node;
    (void)_h;
#define h    _h
#define msg  _msg
#define node _node

    struct RastPort  *rp;
    struct Rectangle *b;
    BOOL   sel;
    UWORD  bg_pen, fg_pen;
    WORD   idx;
    const  struct PartInfo *pi;
    WORD   base_y;
    char   tmp[24];

    if (msg->lvdm_MethodID != LV_DRAW) return LVCB_OK;

    idx = (WORD)(node - part_nodes);
    /* Guard: must be within the valid range of list entries */
    {
        WORD max_idx = lv_rdb ? (WORD)lv_rdb->num_parts : 0;
        if (lv_mbr && lv_mbr->valid) max_idx += (WORD)MBR_MAX_PARTS;
        if (!lv_rdb || idx < 0 || idx >= max_idx)
            return LVCB_OK;
    }

    rp  = msg->lvdm_RastPort;
    b   = &msg->lvdm_Bounds;
    /* lvdm_State only reports LVR_SELECTED while the mouse button is held
       down over the row (live click-tracking) - it reverts to LVR_NORMAL
       the instant the button is released, on every ROM/platform tested, so
       it can't be used alone to show a persistent "this is the chosen
       item" mark. g_part_sel is set by the event loop on GADGETUP (see
       refresh_listview()) to make the mark persist. */
    sel = (msg->lvdm_State == LVR_SELECTED ||
           msg->lvdm_State == LVR_SELECTEDDISABLED) ||
          (idx == g_part_sel);

    /* Selection is marked by XOR-inverting the whole row at the end of this
       function (COMPLEMENT draw mode) rather than by filling with FILLPEN.
       FILLPEN can be visually indistinguishable from BACKGROUNDPEN on some
       real-hardware Workbench palettes, making pen-based highlighting
       invisible even though it's technically being drawn - COMPLEMENT mode
       works on any screen depth/palette. */
    bg_pen = (UWORD)msg->lvdm_DrawInfo->dri_Pens[BACKGROUNDPEN];
    fg_pen = (UWORD)msg->lvdm_DrawInfo->dri_Pens[TEXTPEN];

    /* Fill background */
    SetAPen(rp, (LONG)bg_pen);
    SetDrMd(rp, JAM2);
    RectFill(rp, b->MinX, b->MinY, b->MaxX, b->MaxY);

    SetAPen(rp, (LONG)fg_pen);
    SetDrMd(rp, JAM1);
    base_y = b->MinY + (WORD)rp->TxBaseline;

/* Text never runs past the row's right edge (b->MaxX): Text() doesn't clip
   to the item bounds, and anything beyond lands on the listview's scroller. */
#define LV_TEXT(col, str, len) do { \
    WORD  _x = (WORD)(b->MinX + (WORD)lv_cols[(col)].x); \
    UWORD _n = (UWORD)(len); \
    while (_n > 0 && _x + (WORD)TextLength(rp, (str), _n) > b->MaxX + 1) _n--; \
    Move(rp, _x, base_y); \
    Text(rp, (str), _n); } while(0)

#define LV_RIGHT(col, str, len) do { \
    WORD  _tw = (WORD)TextLength(rp, (str), (UWORD)(len)); \
    WORD  _rx = (WORD)(b->MinX + (WORD)lv_cols[(col)].x + \
                       (WORD)lv_cols[(col)].w - _tw); \
    UWORD _n  = (UWORD)(len); \
    while (_n > 0 && _rx + (WORD)TextLength(rp, (str), _n) > b->MaxX + 1) _n--; \
    Move(rp, _rx, base_y); \
    Text(rp, (str), _n); } while(0)

    /* Column dividers - vertical line centred in the 6px gap before each
       column from LOCYL onwards.  Drawn before text so glyphs overlay them. */
    {
        UWORD dc;
        SetAPen(rp, (LONG)msg->lvdm_DrawInfo->dri_Pens[SHADOWPEN]);
        SetDrMd(rp, JAM1);
        for (dc = LVCOL_LOCYL; dc < LVCOL_COUNT; dc++) {
            WORD dx = b->MinX + (WORD)lv_cols[dc].x - 3;
            if (dx <= b->MinX || dx >= b->MaxX) continue;
            Move(rp, dx, b->MinY);
            Draw(rp, dx, b->MaxY);
        }
        SetAPen(rp, (LONG)fg_pen);
    }

    /* Selection marker */
    if (sel) { tmp[0] = '>'; LV_TEXT(LVCOL_MARK, tmp, 1); }

    if (part_is_mbr[idx]) {
        /* MBR entry */
        UBYTE slot = part_mbr_slot[idx];
        const struct MBRPart *mp = lv_mbr ? &lv_mbr->parts[slot] : NULL;
        char  tn[12];
        ULONG heads   = lv_rdb ? lv_rdb->heads   : 1;
        ULONG sectors = lv_rdb ? lv_rdb->sectors : 1;
        ULONG lo_cyl  = 0, hi_cyl = 0;
        char  sz[16];
        UQUAD bytes;

        if (!mp) goto lv_done;

        if (heads == 0) heads = 1;
        if (sectors == 0) sectors = 1;
        lo_cyl = MBR_LBAToCyl(mp->lba_start, heads, sectors);
        hi_cyl = MBR_LBAToCyl(mp->lba_start + mp->lba_size - 1, heads, sectors);
        bytes  = (UQUAD)mp->lba_size * 512UL;

        /* Drive name: "MBR1".."MBR4" */
        /* right-aligned: not an Amiga device name */
        LV_RIGHT(LVCOL_DRIVE, mp->name, strlen(mp->name));

        DP_SNPRINTF(tmp, "%lu", (unsigned long)lo_cyl);
        LV_RIGHT(LVCOL_LOCYL, tmp, strlen(tmp));

        DP_SNPRINTF(tmp, "%lu", (unsigned long)hi_cyl);
        LV_RIGHT(LVCOL_HICYL, tmp, strlen(tmp));

        MBR_TypeName(mp->type, tn);
        LV_TEXT(LVCOL_FS, tn, strlen(tn));

        FormatSize(bytes, sz);
        LV_RIGHT(LVCOL_SIZE, sz, strlen(sz));

        /* Boot column: "*" if active flag set (no numeric priority for MBR) */
        if (mp->active) { tmp[0] = '*'; LV_TEXT(LVCOL_BOOT, tmp, 1); }
    } else {
        /* RDB entry */
        pi = &lv_rdb->parts[idx];

        /* Drive name - clip to the column so a long name never runs into Lo Cyl. */
        {
            const char *nm = pi->drive_name[0] ? pi->drive_name : GS(MSG_PV_NONE);
            UWORD len = (UWORD)strlen(nm);
            UWORD cw  = lv_cols[LVCOL_DRIVE].w;
            while (len > 0 && (UWORD)TextLength(rp, nm, len) > cw) len--;
            /* a PC partition's MBR<n>: right-aligned like the PC-only rows */
            if (pv_part_is_pc(pi)) { LV_RIGHT(LVCOL_DRIVE, nm, len); }
            else                   { LV_TEXT(LVCOL_DRIVE, nm, len); }
        }

        /* Lo Cyl */
        DP_SNPRINTF(tmp, "%lu", (unsigned long)pi->low_cyl);
        LV_RIGHT(LVCOL_LOCYL, tmp, strlen(tmp));

        /* Hi Cyl */
        DP_SNPRINTF(tmp, "%lu", (unsigned long)pi->high_cyl);
        LV_RIGHT(LVCOL_HICYL, tmp, strlen(tmp));

        /* Filesystem */
        {
            char dt[16];
            FriendlyDosType(pi->dos_type, dt);
            /* a PC partition in both tables: what a PC calls it */
            if (pv_part_is_pc(pi))
                MBR_TypeName(pi->mbr_type ? pi->mbr_type
                                          : MBR_DefaultType(lv_rdb, pi), dt);
            LV_TEXT(LVCOL_FS, dt, strlen(dt));
        }

        /* Size (right-aligned) */
        {
            char sz[16];
            ULONG cyls  = (pi->high_cyl >= pi->low_cyl)
                          ? pi->high_cyl - pi->low_cyl + 1 : 0;
            ULONG heads = pi->heads   > 0 ? pi->heads   : (lv_rdb ? lv_rdb->heads   : 1);
            ULONG secs  = pi->sectors > 0 ? pi->sectors : (lv_rdb ? lv_rdb->sectors : 1);
            ULONG bsz   = pi->block_size > 0 ? pi->block_size : 512;
            UQUAD bytes = (UQUAD)cyls * heads * secs * bsz;
            FormatSize(bytes, sz);
            LV_RIGHT(LVCOL_SIZE, sz, strlen(sz));
        }

        /* Boot priority - prefix "* " when the partition is bootable. */
        DP_SNPRINTF(tmp, "%s%ld%s", (pi->flags & 1) ? "* " : "", (long)pi->boot_pri,
                    /* also listed in the PC partition table */
                    pi->mbr_mirror ? GS(MSG_PV_MIRROR_TAG) : "");
        /* A PC partition: no boot priority to show, and "-128 +MBR" does
           not fit the column - just say where else it is listed. */
        if (pv_part_is_pc(pi)) DP_SNPRINTF(tmp, "%s", "MBR");
        LV_TEXT(LVCOL_BOOT, tmp, strlen(tmp));
    }

lv_done:

    /* XOR-invert the whole row to mark the selection. Palette-independent,
       unlike filling with FILLPEN (see comment above). */
    if (sel) {
        SetDrMd(rp, COMPLEMENT);
        RectFill(rp, b->MinX, b->MinY, b->MaxX, b->MaxY);
        SetDrMd(rp, JAM1);
    }

#undef LV_TEXT
#undef LV_RIGHT

#undef h
#undef msg
#undef node
    return LVCB_OK;
}

static struct Hook lv_hook;   /* h_Entry set to lv_render in build_gadgets */

static struct List part_list;

static void list_init(struct List *l)
{
    l->lh_Head     = (struct Node *)&l->lh_Tail;
    l->lh_Tail     = NULL;
    l->lh_TailPred = (struct Node *)&l->lh_Head;
}

/* Prompt the user for reboot.  If they accept, sleep ~3 seconds (let any
   pending writes drain, screens close, libraries flush) and ColdReboot. */
static void offer_reboot(struct Window *win, const char *msg)
{
    struct EasyStruct es;
    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
#ifdef AMIPART_HOST
    /* Nothing to reboot here: the disk or image is used by another machine. */
    (void)msg;
    es.es_TextFormat   = (UBYTE *)"Partition table written.\n\n"
                                  "The Amiga (or emulator) sees the change the\n"
                                  "next time it starts with this disk.";
    es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
    EasyRequest(win, &es, NULL);
    return;
#endif
    es.es_TextFormat = (UBYTE *)"%s";
    es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_REBOOT_LATER);
    if (EasyRequest(win, &es, NULL, (IPTR)msg) == 1) {
        /* Show a small window during the settle delay so the pause before the
           machine resets isn't a mystery. */
        struct Screen *scr = win ? win->WScreen : NULL;
        struct Window *rw  = NULL;
        if (scr) {
            UWORD font_h = scr->Font ? scr->Font->ta_YSize : 8;
            UWORD w = 260;
            UWORD h = (UWORD)(scr->WBorTop + font_h + 1 + font_h + 8 + scr->WBorBottom);
            struct TagItem wt[] = {
                { WA_Left,      (ULONG)((scr->Width  - w) / 2) },
                { WA_Top,       (ULONG)((scr->Height - h) / 2) },
                { WA_Width,     (ULONG)w }, { WA_Height, (ULONG)h },
                { WA_Title,     (IPTR)GS(MSG_PV_PLEASE_WAIT) },
                { WA_PubScreen, (IPTR)scr },
                { WA_Flags,     WFLG_DRAGBAR | PV_REFRESH_FLAG },
                { WA_IDCMP,     0 },
                { TAG_DONE,     0 }
            };
            rw = OpenWindowTagList(NULL, wt);
            if (rw) {
                const char *t = GS(MSG_PV_REBOOTING);
                SetAPen(rw->RPort, 1);
                Move(rw->RPort, (WORD)(rw->BorderLeft + 6),
                                (WORD)(rw->BorderTop + font_h));
                Text(rw->RPort, (CONST_STRPTR)t, (LONG)strlen(t));
            }
        }
        Delay(100);      /* ~2 seconds - let the system settle before reboot */
        ColdReboot();
        if (rw) CloseWindow(rw);   /* unreached unless ColdReboot is a no-op */
    }
}

/* Cycle the device open/close after a raw block-level write (RDB restore)
   before re-reading it.  Some drivers (e.g. A3000 scsi.device - see the
   TD_WRITE64 comment in BlockDev_WriteBlock()) keep a read cache tied to
   the open device instance, so re-reading the just-written blocks on the
   SAME still-open handle can silently return the pre-write data; closing
   and reopening the device is what actually drops that cache. */
/* Without an RDB the list and map still need the device geometry (MBR
   entries are shown in cylinders of it).  RDB_Read zeroes the struct, so
   call this after every read that may come back invalid. */
static void fill_geometry_if_no_rdb(struct BlockDev *bd, struct RDBInfo *rdb)
{
    ULONG cyls = 0, heads = 0, secs = 0;
    if (!bd || !rdb || rdb->valid) return;
    if (BlockDev_GetGeometry(bd, &cyls, &heads, &secs)) {
        rdb->cylinders = cyls;
        rdb->heads     = heads;
        rdb->sectors   = secs;
    }
}

BOOL pv_other_edits_pending = FALSE;
UBYTE pv_rdb_result = PV_RDB_NONE;

BOOL pv_refuse_pending(struct Window *win)
{
    struct EasyStruct es;
    if (!pv_other_edits_pending) return FALSE;
    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
    es.es_TextFormat   = (UBYTE *)GS(MSG_PV_RESIZE_PENDING_BODY);
    es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
    EasyRequest(win, &es, NULL);
    return TRUE;
}

/* Init RDB replaces the whole table.  DOS devices mounted from this disk
   keep the old layout: same warning (and the same way on) as Clear RDB.
   TRUE = go on. */
static BOOL init_mounted_ok(struct Window *win, struct BlockDev *bd)
{
    static char body[400];
    char mn[160];
    struct EasyStruct es;

    if (!bd || !MountedPartitionsOnDevice(bd, mn, sizeof(mn))) return TRUE;
    DP_SNPRINTF(body, GS(MSG_PV_INIT_MOUNTED_FMT), mn);
    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)GS(MSG_PV_INIT_TITLE);
    es.es_TextFormat   = (UBYTE *)"%s";
    es.es_GadgetFormat = (UBYTE *)GS(MSG_DC_MOUNTED_GADGETS);
    return (BOOL)(EasyRequest(win, &es, NULL, (IPTR)body) == 1);
}

static struct BlockDev *reopen_after_raw_write(struct BlockDev *bd,
                                                const char *devname, ULONG unit)
{
    if (bd) BlockDev_Close(bd);
    return BlockDev_Open(devname, unit);
}

static void build_part_list(struct RDBInfo *rdb, WORD sel)
{
    UWORD i;
    UWORD n = 0;   /* running count of list entries added */

    lv_rdb = rdb;
    lv_mbr = s_mbr;
    list_init(&part_list);
    memset(part_is_mbr,   0, sizeof(part_is_mbr));
    memset(part_mbr_slot, 0, sizeof(part_mbr_slot));

    /* RDB partitions */
    if (rdb && rdb->valid) {
        for (i = 0; i < rdb->num_parts && n < MAX_LIST_ENTRIES; i++, n++) {
            struct PartInfo *pi = &rdb->parts[i];
            char dt[16], sz[16], boot[12];
            ULONG cyls  = (pi->high_cyl >= pi->low_cyl)
                          ? pi->high_cyl - pi->low_cyl + 1 : 0;
            ULONG heads = pi->heads   > 0 ? pi->heads   : rdb->heads;
            ULONG secs  = pi->sectors > 0 ? pi->sectors : rdb->sectors;
            ULONG bsz   = pi->block_size > 0 ? pi->block_size : 512;
            UQUAD bytes = (UQUAD)cyls * heads * secs * bsz;
            const char *nm = pi->drive_name[0] ? pi->drive_name : GS(MSG_PV_NONE);

            FriendlyDosType(pi->dos_type, dt);
            FormatSize(bytes, sz);
            DP_SNPRINTF(boot, "%s%ld", (pi->flags & 1) ? "*" : "", (long)pi->boot_pri);
            /* A PC partition (FAT, Linux...) listed in both tables: show
               what a PC calls it, and "MBR" where the boot priority would
               be - that means nothing here, and the +MBR tag after it does
               not fit in the row. */
            if (pv_part_is_pc(pi)) {
                MBR_TypeName(pi->mbr_type ? pi->mbr_type
                                          : MBR_DefaultType(rdb, pi), dt);
                DP_SNPRINTF(boot, "%s", "MBR");
            }

            snprintf(part_strs[n], sizeof(part_strs[n]),
                    pv_part_is_pc(pi)
                        ? "%c %7s %9lu %9lu  %-12s  %9s   %4s%s"
                        : "%c %-7s %9lu %9lu  %-12s  %9s   %4s%s",
                    ((WORD)n == sel && gui_gt_v39()) ? '>' : ' ',
                    nm,
                    (unsigned long)pi->low_cyl,
                    (unsigned long)pi->high_cyl,
                    dt, sz, boot,
                    /* also listed in the PC partition table */
                    (pi->mbr_mirror && !pv_part_is_pc(pi))
                        ? GS(MSG_PV_MIRROR_TAG) : "");

            part_is_mbr[n]    = FALSE;
            part_mbr_slot[n]  = 0;
            part_nodes[n].ln_Name = part_strs[n];
            part_nodes[n].ln_Type = NT_USER;
            part_nodes[n].ln_Pri  = 0;
            AddTail(&part_list, &part_nodes[n]);
        }
    }

    /* MBR partitions (if MBR is valid) */
    if (s_mbr && s_mbr->valid) {
        /* no RDB: the device's own (fill_geometry_if_no_rdb) */
        ULONG heads   = (rdb && rdb->heads   > 0) ? rdb->heads   : 1;
        ULONG sectors = (rdb && rdb->sectors > 0) ? rdb->sectors : 1;
        for (i = 0; i < MBR_MAX_PARTS && n < MAX_LIST_ENTRIES; i++) {
            const struct MBRPart *mp = &s_mbr->parts[i];
            char tn[12], sz[16], boot[4];
            ULONG lo_cyl, hi_cyl;
            UQUAD bytes;
            if (!mp->present) continue;
            /* the PC side of an Amiga partition listed in both tables:
               that partition's row stands for both (tagged below) */
            if (mp->mirror) continue;

            lo_cyl = MBR_LBAToCyl(mp->lba_start, heads, sectors);
            hi_cyl = MBR_LBAToCyl(mp->lba_start + mp->lba_size - 1, heads, sectors);
            bytes  = (UQUAD)mp->lba_size * 512UL;
            MBR_TypeName(mp->type, tn);
            FormatSize(bytes, sz);
            boot[0] = mp->active ? '*' : ' '; boot[1] = '\0';

            /* kept although it lies on an Amiga partition: keep saying so.
               The same partition in both tables is marked as shared. */
            snprintf(part_strs[n], sizeof(part_strs[n]),
                    "%c %7s %9lu %9lu  %-12s  %9s   %s%s",
                    ((WORD)n == sel && gui_gt_v39()) ? '>' : ' ',
                    mp->name,
                    (unsigned long)lo_cyl,
                    (unsigned long)hi_cyl,
                    tn, sz, boot,
                    MBR_PartIsStale(mp, rdb)
                        ? GS(MSG_PV_MBR_OVERLAP_TAG)
                        : MBR_PartMirrorsRDB(mp, rdb) >= 0
                            ? GS(MSG_PV_MBR_SHARED_TAG) : "");

            part_is_mbr[n]   = TRUE;
            part_mbr_slot[n] = (UBYTE)i;
            part_nodes[n].ln_Name = part_strs[n];
            part_nodes[n].ln_Type = NT_USER;
            part_nodes[n].ln_Pri  = 0;
            AddTail(&part_list, &part_nodes[n]);
            n++;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Pen allocation                                                       */
/* ------------------------------------------------------------------ */

static LONG part_pens[NUM_PART_COLORS];
static LONG bg_pen;      /* dark navy background for the map  */
static LONG rdb_pen;     /* muted gray for RDB reserved area  */
static LONG mbr_pen;     /* warm orange/tan for MBR partitions */

/* Fallback pen indices used on graphics.library < V39, where ObtainBestPenA
 * does not exist (it was added in V39 / KS 3.0).  These are well-known
 * Workbench palette slots that exist on a default 4- or 8-colour screen. */
static const UBYTE FALLBACK_PART_PENS[NUM_PART_COLORS] =
    { 1, 2, 3, 4, 5, 6, 7, 1 };
#define FALLBACK_BG_PEN  0
#define FALLBACK_RDB_PEN 2
#define FALLBACK_MBR_PEN 6

static BOOL gfx_has_obtainbestpen(void)
{
    return (BOOL)(((struct Library *)GfxBase)->lib_Version >= 39);
}

/* Few-colour screens (4 colours or fewer, e.g. a standard Workbench): the
   eight partition colours and the dark map background collapse onto the
   nearest of the 4 screen colours - several partitions came out black with
   black labels.  Such screens get a plain scheme from the screen's own
   DrawInfo pens instead (so it follows the user's palette): free space
   BACKGROUNDPEN, partitions FILLPEN with SHADOWPEN borders, RDB area
   SHINEPEN, MBR bars hatched FILLPEN.  Label text on any screen picks its
   pen by contrast with the bar it sits on (text_pen_on()). */
static BOOL s_std_pens;       /* the few-colour scheme above is active      */
static BOOL s_pens_obtained;  /* part/bg/rdb/mbr pens are ObtainBestPen()s  */
static LONG s_border_pen = 2; /* lines between partition bars               */
static LONG s_text_cands[4] = { 1, 2, 1, 2 };  /* label pen candidates      */
static LONG s_fill_pen = 3, s_filltext_pen = 2; /* DrawInfo FILL/FILLTEXT   */

/* Bit depth of the screen - the few-colour scheme kicks in at <= 2. */
static UWORD screen_depth(struct Screen *scr)
{
#ifdef AMIPART_HOST
    /* The host layer draws on a 256-pen palette; AMIPART_GUI_DEPTH=2
       tries the few-colour scheme there. */
    const char *e = getenv("AMIPART_GUI_DEPTH");
    (void)scr;
    return (UWORD)(e && *e ? atoi(e) : 8);
#else
    return gfx_has_obtainbestpen()
           ? (UWORD)GetBitMapAttr(scr->RastPort.BitMap, BMA_DEPTH)
           : (UWORD)scr->BitMap.Depth;
#endif
}

static void alloc_pens(struct Screen *scr)
{
    UWORD i, depth;
    LONG  txt = 1, shine = 2, shadow = 1, fillp = 3, filltxt = 2, back = 0;
    struct DrawInfo *dri = GetScreenDrawInfo(scr);

    if (dri) {
        if (dri->dri_NumPens > BACKGROUNDPEN) {
            txt     = dri->dri_Pens[TEXTPEN];
            shine   = dri->dri_Pens[SHINEPEN];
            shadow  = dri->dri_Pens[SHADOWPEN];
            fillp   = dri->dri_Pens[FILLPEN];
            filltxt = dri->dri_Pens[FILLTEXTPEN];
            back    = dri->dri_Pens[BACKGROUNDPEN];
        }
        FreeScreenDrawInfo(scr, dri);
    }
    s_text_cands[0] = txt;
    s_text_cands[1] = shine;
    s_text_cands[2] = shadow;
    s_text_cands[3] = filltxt;
    s_fill_pen      = fillp;
    s_filltext_pen  = filltxt;

    depth = screen_depth(scr);

    s_pens_obtained = FALSE;
    s_border_pen    = 2;
    s_std_pens      = (BOOL)(depth <= 2);

    if (s_std_pens) {
        for (i = 0; i < NUM_PART_COLORS; i++) part_pens[i] = fillp;
        bg_pen       = back;
        rdb_pen      = shine;
        mbr_pen      = fillp;
        s_border_pen = shadow;
    } else if (gfx_has_obtainbestpen()) {
        struct ColorMap *cm = scr->ViewPort.ColorMap;
        struct TagItem   nt[] = { { TAG_DONE, 0 } };
        for (i = 0; i < NUM_PART_COLORS; i++)
            part_pens[i] = ObtainBestPenA(cm,
                C32(PART_R[i]), C32(PART_G[i]), C32(PART_B[i]), nt);
        bg_pen  = ObtainBestPenA(cm, C32(0x2a), C32(0x2a), C32(0x3a), nt);
        rdb_pen = ObtainBestPenA(cm, C32(0x55), C32(0x55), C32(0x66), nt);
        mbr_pen = ObtainBestPenA(cm, C32(0xC8), C32(0x82), C32(0x00), nt);
        s_pens_obtained = TRUE;
    } else {
        /* V37/V38 - use fixed Workbench palette pens. No allocation needed. */
        for (i = 0; i < NUM_PART_COLORS; i++)
            part_pens[i] = (LONG)FALLBACK_PART_PENS[i];
        bg_pen  = FALLBACK_BG_PEN;
        rdb_pen = FALLBACK_RDB_PEN;
        mbr_pen = FALLBACK_MBR_PEN;
    }
}

static void free_pens(struct Screen *scr)
{
    UWORD i;
    if (s_pens_obtained) {
        struct ColorMap *cm = scr->ViewPort.ColorMap;
        for (i = 0; i < NUM_PART_COLORS; i++)
            if (part_pens[i] >= 0) ReleasePen(cm, (ULONG)part_pens[i]);
        if (bg_pen  >= 0) ReleasePen(cm, (ULONG)bg_pen);
        if (rdb_pen >= 0) ReleasePen(cm, (ULONG)rdb_pen);
        if (mbr_pen >= 0) ReleasePen(cm, (ULONG)mbr_pen);
    }
    for (i = 0; i < NUM_PART_COLORS; i++) part_pens[i] = -1;
    bg_pen = rdb_pen = mbr_pen = -1;
    s_pens_obtained = FALSE;
}

/* Perceived brightness 0..255 of a pen's colour on this screen. */
static UWORD pen_lum(struct ColorMap *cm, LONG pen)
{
    ULONG r, g, b;
    if (!cm || pen < 0) return 0;
    if (gfx_has_obtainbestpen()) {
        ULONG rgb[3];
        GetRGB32(cm, (ULONG)pen, 1, rgb);
        r = rgb[0] >> 24; g = rgb[1] >> 24; b = rgb[2] >> 24;
    } else {
        LONG c = GetRGB4(cm, pen);
        if (c < 0) return 0;
        r = ((ULONG)c >> 8 & 15) * 17;
        g = ((ULONG)c >> 4 & 15) * 17;
        b = ((ULONG)c      & 15) * 17;
    }
    return (UWORD)((r * 299 + g * 587 + b * 114) / 1000);
}

/* Label pen with the most contrast against fill (and against fill2 too,
   for hatched bars; pass -1 when there is only one colour underneath). */
static LONG text_pen_on(struct Window *win, LONG fill, LONG fill2)
{
    struct ColorMap *cm = win->WScreen->ViewPort.ColorMap;
    WORD  l1 = (WORD)pen_lum(cm, fill);
    WORD  l2 = (fill2 >= 0) ? (WORD)pen_lum(cm, fill2) : l1;
    LONG  best = s_text_cands[0];
    WORD  best_c = -1;
    UWORD k;
    /* Few-colour scheme: text on FILLPEN is what FILLTEXTPEN is for (on the
       default 4-colour palette black and white contrast about equally with
       the blue, and white is the Workbench convention). */
    if (s_std_pens && fill == s_fill_pen && fill2 < 0) return s_filltext_pen;
    if (!cm) return best;
    for (k = 0; k < 4; k++) {
        WORD lt = (WORD)pen_lum(cm, s_text_cands[k]);
        WORD c1 = lt > l1 ? lt - l1 : l1 - lt;
        WORD c2 = lt > l2 ? lt - l2 : l2 - lt;
        WORD c  = c1 < c2 ? c1 : c2;
        if (c > best_c) { best_c = c; best = s_text_cands[k]; }
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* Disk map zoom viewport                                              */
/* ------------------------------------------------------------------ */

/* Cylinders spanned by the whole map (cylinder 0 .. last). */
static ULONG map_total(const struct RDBInfo *rdb)
{
    if (!rdb) return 1;
    if (rdb->valid) return rdb->hi_cyl + 1;
    return rdb->cylinders > 0 ? rdb->cylinders : 1;
}

/* Current map view for the map box at bx/bw (inner area = 1 px border),
   clamped to this disk and map width; the clamped window is saved back. */
static void pv_view(const struct RDBInfo *rdb, WORD bx, UWORD bw,
                    struct MapView *v)
{
    MapView_Init(v, map_total(rdb), (LONG)bx + 1,
                 bw > 2 ? (ULONG)bw - 2 : 1UL, s_view_lo, s_view_span);
    s_view_lo   = v->lo;
    s_view_span = v->span;
}

static void pv_view_store(const struct MapView *v)
{
    s_view_lo   = v->lo;
    s_view_span = v->span;
}

/* Cylinder range of list entry sel (RDB partition or MBR slot). */
static BOOL sel_cyl_range(const struct RDBInfo *rdb, WORD sel,
                          ULONG *lo, ULONG *hi)
{
    if (!rdb || sel < 0) return FALSE;
    if (sel < (WORD)rdb->num_parts) {
        *lo = rdb->parts[sel].low_cyl;
        *hi = rdb->parts[sel].high_cyl;
        return TRUE;
    }
    if (s_mbr && s_mbr->valid) {
        WORD  list_pos = (WORD)rdb->num_parts;
        ULONG mheads   = rdb->heads   > 0 ? rdb->heads   : 1;
        ULONG msectors = rdb->sectors > 0 ? rdb->sectors : 1;
        UWORD mi;
        for (mi = 0; mi < MBR_MAX_PARTS; mi++) {
            if (!s_mbr->parts[mi].present ||
                s_mbr->parts[mi].mirror) continue;   /* mirror: shown as its Amiga partition */
            if (list_pos == sel) {
                *lo = MBR_LBAToCyl(s_mbr->parts[mi].lba_start, mheads, msectors);
                *hi = MBR_LBAToCyl(s_mbr->parts[mi].lba_start +
                                   s_mbr->parts[mi].lba_size - 1,
                                   mheads, msectors);
                return TRUE;
            }
            list_pos++;
        }
    }
    return FALSE;
}

/* Zoom in/out one step (2x).  The anchor that stays in place is the middle
   of the selected partition when it is on screen, else the view centre. */
static void zoom_step(const struct RDBInfo *rdb, WORD sel,
                      WORD bx, UWORD bw, BOOL zoom_in)
{
    struct MapView v;
    ULONG slo, shi, a;
    pv_view(rdb, bx, bw, &v);
    if (sel_cyl_range(rdb, sel, &slo, &shi) &&
        MapView_Overlaps(&v, slo, shi)) {
        a = slo + (shi - slo) / 2;
        if (a < v.lo) a = v.lo;
        if (a >= v.lo + v.span) a = v.lo + v.span - 1;
    } else {
        a = v.lo + v.span / 2;
    }
    MapView_Zoom(&v, zoom_in, a, MapView_X(&v, a));
    pv_view_store(&v);
}

/* Mouse wheel: zoom around the cylinder under the pointer. */
static void zoom_at(const struct RDBInfo *rdb, WORD bx, UWORD bw,
                    WORD mouse_x, BOOL zoom_in)
{
    struct MapView v;
    pv_view(rdb, bx, bw, &v);
    MapView_Zoom(&v, zoom_in, MapView_Cyl(&v, mouse_x), mouse_x);
    pv_view_store(&v);
}

static void zoom_fit(const struct RDBInfo *rdb, WORD bx, UWORD bw)
{
    struct MapView v;
    pv_view(rdb, bx, bw, &v);
    MapView_Fit(&v);
    pv_view_store(&v);
}

/* "Selected": zoom so the selected partition fills most of the map. */
static void zoom_to_sel(const struct RDBInfo *rdb, WORD sel, WORD bx, UWORD bw)
{
    struct MapView v;
    ULONG slo, shi;
    if (!sel_cyl_range(rdb, sel, &slo, &shi)) return;
    pv_view(rdb, bx, bw, &v);
    MapView_ZoomTo(&v, slo, shi);
    pv_view_store(&v);
}

/* While zoomed, picking a partition in the list pans it into view. */
static void pan_to_sel(const struct RDBInfo *rdb, WORD sel, WORD bx, UWORD bw)
{
    struct MapView v;
    ULONG slo, shi;
    if (!sel_cyl_range(rdb, sel, &slo, &shi)) return;
    pv_view(rdb, bx, bw, &v);
    if (!MapView_IsZoomed(&v)) return;
    MapView_EnsureVisible(&v, slo, shi);
    pv_view_store(&v);
}

/* Values last pushed into the zoom scroller.  The scroller's own events
   update these too, so a pan the user is dragging is never echoed back. */
static ULONG s_sc_top, s_sc_vis, s_sc_tot;

/* Push the current view into the pan scroller when it changed (or always,
   with force, after the gadget was just created). */
static void sync_zoom_scroller(struct Window *win, struct Gadget *g,
                               const struct RDBInfo *rdb, WORD bx, UWORD bw,
                               BOOL force)
{
    struct MapView v;
    ULONG top, vis, tot;
    if (!g) return;
    pv_view(rdb, bx, bw, &v);
    MapView_ScrollerVals(&v, &top, &vis, &tot);
    if (!force && top == s_sc_top && vis == s_sc_vis && tot == s_sc_tot)
        return;
    {
        struct TagItem t[] = {
            { GTSC_Total,   tot },
            { GTSC_Visible, vis },
            { GTSC_Top,     top },
            { TAG_DONE, 0 }
        };
        GT_SetGadgetAttrsA(g, win, NULL, t);
    }
    s_sc_top = top;
    s_sc_vis = vis;
    s_sc_tot = tot;
}

/* The user moved the pan scroller to top. */
static void zoom_scrolled(const struct RDBInfo *rdb, WORD bx, UWORD bw,
                          UWORD top)
{
    struct MapView v;
    pv_view(rdb, bx, bw, &v);
    MapView_SetScrollerTop(&v, top);
    pv_view_store(&v);
    s_sc_top = top;
}

/* Zoom factor text in the zoom row, left of the "-" button.  Its box is
   laid out by build_gadgets(); width 0 = no box (no gadgets yet). */
static WORD  s_zl_x, s_zl_y;
static UWORD s_zl_w, s_zl_h;

static void draw_zoom_label(struct Window *win, const struct RDBInfo *rdb,
                            WORD bx, UWORD bw)
{
    struct RastPort *rp = win->RPort;
    struct MapView v;
    char  buf[32];
    UWORD len;
    WORD  tw;
    ULONG z10;

    if (s_zl_w == 0) return;
    SetAPen(rp, 0);
    SetDrMd(rp, JAM2);
    RectFill(rp, s_zl_x, s_zl_y, s_zl_x + (WORD)s_zl_w - 1,
             s_zl_y + (WORD)s_zl_h - 1);
    if (!rdb) return;

    pv_view(rdb, bx, bw, &v);
    z10 = MapView_ZoomX10(&v);
    DP_SNPRINTF(buf, GS(MSG_PV_ZOOM_FMT),
                (unsigned long)(z10 / 10), (unsigned long)(z10 % 10));
    len = (UWORD)strlen(buf);
    while (len > 0 && (tw = (WORD)TextLength(rp, buf, len)) > (WORD)s_zl_w)
        len--;
    tw = (WORD)TextLength(rp, buf, len);
    SetAPen(rp, 1);
    SetDrMd(rp, JAM1);
    Move(rp, s_zl_x + ((WORD)s_zl_w - tw) / 2,
         s_zl_y + ((WORD)s_zl_h - rp->TxHeight) / 2 + rp->TxBaseline);
    Text(rp, buf, len);
}

/* The Cyl label strip under the map: first/last cylinder at the two ends,
   and a centred text between them - the usage hint (center NULL) or, while
   dragging, the drag info.  A centre text that does not fit between the
   labels is left out, or with must_show gets the whole strip instead (the
   labels are dropped for the duration of the drag). */
static void draw_axis_strip(struct Window *win, const struct RDBInfo *rdb,
                            WORD bx, WORD by, UWORD bw, UWORD bh,
                            const char *center, BOOL must_show)
{
    struct RastPort *rp = win->RPort;
    WORD  fh      = rp->TxHeight;
    WORD  label_y = by + (WORD)bh + 2 + rp->TxBaseline;
    char  lo_str[24], hi_str[24];
    UWORD lolen, hilen, clen;
    WORD  lotw, hitw, ctw, avail;
    ULONG lo, hi;
    struct MapView v;

    /* Erase the label strip before redrawing - prevents ghost text
       when the map is redrawn at a different position after resize. */
    SetAPen(rp, 0);
    SetDrMd(rp, JAM2);
    RectFill(rp, bx, by+(WORD)bh+1, bx+(WORD)bw, by+(WORD)bh+fh+4);
    SetAPen(rp, 1);
    SetDrMd(rp, JAM1);

    if (!center) center = GS(MSG_PV_MAP_HINT);
    clen = (UWORD)strlen(center);
    ctw  = (WORD)TextLength(rp, center, clen);

    /* Zoomed in: the labels show the visible window instead. */
    pv_view(rdb, bx, bw, &v);
    if (MapView_IsZoomed(&v)) {
        lo = v.lo;
        hi = v.lo + v.span - 1;
    } else {
        lo = rdb->lo_cyl;
        hi = rdb->valid ? rdb->hi_cyl : rdb->cylinders - 1;
    }
    DP_SNPRINTF(lo_str, GS(MSG_PV_CYL_FMT), (unsigned long)lo);
    DP_SNPRINTF(hi_str, GS(MSG_PV_CYL_FMT), (unsigned long)hi);
    lolen = (UWORD)strlen(lo_str);
    hilen = (UWORD)strlen(hi_str);
    lotw  = (WORD)TextLength(rp, lo_str, lolen) + 4;
    hitw  = (WORD)TextLength(rp, hi_str, hilen);
    avail = (WORD)bw - lotw - hitw - 8;

    if (ctw <= avail || !must_show) {
        Move(rp, bx, label_y);
        Text(rp, lo_str, lolen);
        Move(rp, bx + (WORD)bw - hitw, label_y);
        Text(rp, hi_str, hilen);
        if (ctw <= avail) {
            Move(rp, bx + lotw + (avail - ctw) / 2, label_y);
            Text(rp, center, clen);
        }
    } else {
        WORD cx = bx + ((WORD)bw - ctw) / 2;
        if (cx < bx) cx = bx;
        Move(rp, cx, label_y);
        Text(rp, center, clen);
    }
}

/* ------------------------------------------------------------------ */
/* Disk map drawing (matches AmigaPart _draw_map style)                */
/* ------------------------------------------------------------------ */

static void draw_map(struct Window *win, struct RDBInfo *rdb, WORD sel,
                     WORD bx, WORD by, UWORD bw, UWORD bh)
{
    struct RastPort *rp  = win->RPort;
    WORD  fh = rp->TxHeight;
    WORD  fb = rp->TxBaseline;
    LONG  fill  = (bg_pen  >= 0) ? bg_pen  : 0;
    LONG  rfill = (rdb_pen >= 0) ? rdb_pen : 2;
    WORD  i;

    draw_zoom_label(win, rdb, bx, bw);

    /* Map inner area - leave 1px border all round */
    WORD  mx  = bx + 1;
    WORD  my  = by + 1;
    UWORD mw  = bw - 2;
    UWORD mh  = bh - 2;

    /* Outer border */
    SetAPen(rp, 2);
    SetDrMd(rp, JAM1);
    Move(rp, bx,          by);     Draw(rp, bx+(WORD)bw, by);
    Draw(rp, bx+(WORD)bw, by+(WORD)bh);
    Draw(rp, bx,          by+(WORD)bh);
    Draw(rp, bx,          by);

    /* Background - free space */
    SetAPen(rp, fill);
    SetDrMd(rp, JAM2);
    RectFill(rp, mx, my, mx+(WORD)mw-1, my+(WORD)mh-1);

    /* No RDB: still draw the MBR partitions (in device-geometry cylinders)
       when block 0 holds a valid table - the list shows them, so must the
       map.  Only a disk with nothing at all gets the "No RDB" banner. */
    if (!rdb || (!rdb->valid &&
                 !(s_mbr && s_mbr->valid && MBR_Count(s_mbr) > 0 &&
                   rdb->cylinders > 0))) {
        const char *msg = GS(MSG_PV_MAP_NO_RDB);
        UWORD mlen = strlen(msg);
        WORD  tw   = rp->TxWidth ? (WORD)(mlen*(UWORD)rp->TxWidth):(WORD)(mlen*8);
        SetAPen(rp, text_pen_on(win, fill, -1));
        SetDrMd(rp, JAM1);
        Move(rp, bx + ((WORD)bw-(WORD)tw)/2, by+((WORD)bh-fh)/2+fb);
        Text(rp, msg, mlen);
        return;
    }

    {
        ULONG lo    = rdb->lo_cyl;
        struct MapView v;   /* visible cylinder window (zoom/pan) */

        pv_view(rdb, bx, bw, &v);

#define MAP_X(cyl) MapView_ClipX(&v, (ULONG)(cyl))

        /* RDB reserved area (cylinder 0 .. lo_cyl-1) */
        if (lo > 0) {
            WORD rx2 = MAP_X(lo);
            if (rx2 > mx + 1) {
                SetAPen(rp, rfill);
                SetDrMd(rp, JAM2);
                RectFill(rp, mx, my, rx2-1, my+(WORD)mh-1);
                if (rx2 - mx > 24) {
                    SetAPen(rp, text_pen_on(win, rfill, -1));
                    SetDrMd(rp, JAM1);
                    Move(rp, mx + (rx2-mx)/2 - 6, by+((WORD)bh-fh)/2+fb);
                    Text(rp, "RDB", 3);
                }
            }
        }

        /* Partition blocks */
        for (i = 0; i < (WORD)rdb->num_parts; i++) {
            struct PartInfo *pi  = &rdb->parts[i];
            WORD  map_right = mx + (WORD)mw;
            WORD  px1 = MAP_X(pi->low_cyl);
            WORD  px2 = MAP_X(pi->high_cyl + 1);
            LONG  pen;
            WORD  pw;

            /* Zoomed in: partitions wholly outside the view aren't drawn. */
            if (!MapView_Overlaps(&v, pi->low_cyl, pi->high_cyl)) continue;

            /* Clip to map area - a partition with high_cyl > rdb->hi_cyl
               (e.g. after a buggy geometry update) must not draw past
               the right edge. */
            if (px1 < mx) px1 = mx;
            if (px1 > map_right) px1 = map_right;
            if (px2 < mx) px2 = mx;
            if (px2 > map_right) px2 = map_right;
            if (px2 < px1 + 2) px2 = (px1 + 2 > map_right) ? map_right : px1 + 2;
            pen = part_pens[i % NUM_PART_COLORS];
            if (pen < 0) pen = (i % 3) + 3;

            SetAPen(rp, pen);
            SetDrMd(rp, JAM2);
            RectFill(rp, px1, my, px2-1, my+(WORD)mh-1);
            /* a PC partition: hatched like the PC-only ones below */
            if (pv_part_is_pc(pi)) {
                WORD yy;
                SetAPen(rp, (bg_pen >= 0) ? bg_pen : 0);
                SetDrMd(rp, JAM1);
                for (yy = my; yy <= my+(WORD)mh-1; yy += 2) {
                    Move(rp, px1, yy);
                    Draw(rp, px2-1, yy);
                }
            }

            /* Border */
            SetAPen(rp, s_border_pen);
            SetDrMd(rp, JAM1);
            Move(rp, px1, my);             Draw(rp, px2-1, my);
            Move(rp, px1, my+(WORD)mh-1);  Draw(rp, px2-1, my+(WORD)mh-1);
            Move(rp, px1, my);             Draw(rp, px1,   my+(WORD)mh-1);
            Move(rp, px2-1, my);           Draw(rp, px2-1, my+(WORD)mh-1);

            /* Drive name + size label */
            pw = px2 - px1;
            if (pw > 12) {
                char  sz[16];
                UWORD slen;
                ULONG cyls2  = (pi->high_cyl >= pi->low_cyl)
                               ? pi->high_cyl - pi->low_cyl + 1 : 0;
                ULONG heads2 = pi->heads   > 0 ? pi->heads   : rdb->heads;
                ULONG secs2  = pi->sectors > 0 ? pi->sectors : rdb->sectors;
                ULONG bsz2   = pi->block_size > 0 ? pi->block_size : 512;
                UQUAD bytes2 = (UQUAD)cyls2 * heads2 * secs2 * bsz2;
                WORD  txw    = rp->TxWidth ? (WORD)rp->TxWidth : 8;
                WORD  max_c  = (pw - 4) / txw;
                char  *nm    = pi->drive_name[0] ? pi->drive_name : GS(MSG_PV_NONE);
                char  pctn[12];
                UWORD nlen;
                WORD  block_top; /* top of two-line text block */

                /* a PC partition: its type, like the PC-only bars */
                if (pv_part_is_pc(pi)) {
                    MBR_TypeName(pi->mbr_type ? pi->mbr_type
                                              : MBR_DefaultType(rdb, pi), pctn);
                    nm = pctn;
                }
                nlen = strlen(nm);

                FormatSize(bytes2, sz);
                slen = strlen(sz);

                if ((WORD)nlen > max_c) nlen = (UWORD)max_c;
                if ((WORD)slen > max_c) slen = (UWORD)max_c;

                /* Centre the two-line block vertically inside the map bar */
                block_top = my + ((WORD)mh - (fh * 2 + 1)) / 2;

                SetAPen(rp, text_pen_on(win, pen, -1));
                SetDrMd(rp, JAM1);

                if (nlen > 0) {
                    WORD tw = (WORD)(nlen * (UWORD)txw);
                    Move(rp, px1 + (pw - tw) / 2, block_top + fb);
                    Text(rp, nm, nlen);
                }
                if (slen > 0 && (WORD)mh >= fh * 2 + 4) {
                    WORD tw = (WORD)(slen * (UWORD)txw);
                    Move(rp, px1 + (pw - tw) / 2, block_top + fh + 1 + fb);
                    Text(rp, sz, slen);
                }
            }
        }

        /* MBR partitions */
        if (s_mbr && s_mbr->valid) {
            ULONG mheads   = rdb->heads   > 0 ? rdb->heads   : 1;
            ULONG msectors = rdb->sectors > 0 ? rdb->sectors : 1;
            UWORD mi;
            LONG  mfill = (mbr_pen >= 0) ? mbr_pen : (LONG)FALLBACK_MBR_PEN;

            for (mi = 0; mi < MBR_MAX_PARTS; mi++) {
                const struct MBRPart *mp = &s_mbr->parts[mi];
                WORD map_right = mx + (WORD)mw;
                WORD px1, px2, pw;
                char tn[12];
                WORD txw = rp->TxWidth ? (WORD)rp->TxWidth : 8;
                WORD max_c, block_top;

                if (!mp->present) continue;
                if (mp->mirror) continue;   /* drawn as its Amiga partition */

                {
                    ULONG lo_cyl = MBR_LBAToCyl(mp->lba_start, mheads, msectors);
                    ULONG hi_cyl = MBR_LBAToCyl(mp->lba_start + mp->lba_size - 1,
                                                 mheads, msectors);
                    if (!MapView_Overlaps(&v, lo_cyl, hi_cyl)) continue;
                    px1 = MAP_X(lo_cyl);
                    px2 = MAP_X(hi_cyl + 1);
                }

                if (px1 < mx) px1 = mx;
                if (px1 > map_right) px1 = map_right;
                if (px2 < mx) px2 = mx;
                if (px2 > map_right) px2 = map_right;
                if (px2 < px1 + 2) px2 = (px1 + 2 > map_right) ? map_right : px1 + 2;

                /* Fill with MBR pen, then hatch every 2nd line with background */
                SetAPen(rp, mfill);
                SetDrMd(rp, JAM2);
                RectFill(rp, px1, my, px2-1, my+(WORD)mh-1);
                {
                    LONG hpen = (bg_pen >= 0) ? bg_pen : 0;
                    WORD yy;
                    SetAPen(rp, hpen);
                    SetDrMd(rp, JAM1);
                    for (yy = my; yy <= my+(WORD)mh-1; yy += 2) {
                        Move(rp, px1, yy);
                        Draw(rp, px2-1, yy);
                    }
                }

                /* Border */
                SetAPen(rp, s_border_pen);
                SetDrMd(rp, JAM1);
                Move(rp, px1, my);             Draw(rp, px2-1, my);
                Move(rp, px1, my+(WORD)mh-1);  Draw(rp, px2-1, my+(WORD)mh-1);
                Move(rp, px1, my);             Draw(rp, px1,   my+(WORD)mh-1);
                Move(rp, px2-1, my);           Draw(rp, px2-1, my+(WORD)mh-1);

                /* Type name label */
                pw = px2 - px1;
                if (pw > 12) {
                    MBR_TypeName(mp->type, tn);
                    max_c = (pw - 4) / txw;
                    {
                        UWORD nlen = strlen(tn);
                        if ((WORD)nlen > max_c) nlen = (UWORD)max_c;
                        block_top = my + ((WORD)mh - fh) / 2;
                        SetAPen(rp, text_pen_on(win, mfill,
                                                (bg_pen >= 0) ? bg_pen : 0));
                        SetDrMd(rp, JAM1);
                        if (nlen > 0) {
                            WORD tw = (WORD)(nlen * (UWORD)txw);
                            Move(rp, px1 + (pw - tw) / 2, block_top + fb);
                            Text(rp, tn, nlen);
                        }
                    }
                }
            }
        }

        /* Selection highlight: 3-px bright frame + dark shadow frame.
           Works for both RDB and MBR selections. */
        {
            WORD  sx1 = -1, sx2 = -1;
            WORD  bsz = 3;
            ULONG slo, shi;

            if (sel_cyl_range(rdb, sel, &slo, &shi) &&
                MapView_Overlaps(&v, slo, shi)) {
                sx1 = MAP_X(slo);
                sx2 = MAP_X(shi + 1);
            }

            if (sx1 >= 0 && sx2 > sx1) {
                if (sx2 < sx1 + 2) sx2 = sx1 + 2;
                SetAPen(rp, 2);
                SetDrMd(rp, JAM2);
                if (sx1 > mx) RectFill(rp, sx1-1, my, sx1-1, my+(WORD)mh-1);
                if (sx2 < mx+(WORD)mw) RectFill(rp, sx2, my, sx2, my+(WORD)mh-1);
                RectFill(rp, sx1, my-1 > my ? my-1 : my, sx2-1, my-1 > my ? my-1 : my);
                SetAPen(rp, 1);
                RectFill(rp, sx1,        my,              sx2-1,        my+bsz-1);
                RectFill(rp, sx1,        my+(WORD)mh-bsz, sx2-1,        my+(WORD)mh-1);
                RectFill(rp, sx1,        my+bsz,          sx1+bsz-1,    my+(WORD)mh-bsz-1);
                RectFill(rp, sx2-bsz,    my+bsz,          sx2-1,        my+(WORD)mh-bsz-1);
            }
        }

#undef MAP_X

        /* Axis labels - lo/hi cylinder + usage hint; free space is shown
           in the info area */
        draw_axis_strip(win, rdb, bx, by, bw, bh, NULL, FALSE);
    }
}

/* ------------------------------------------------------------------ */
/* Drag resize info - replaces axis labels during an active drag       */
/* Shows "DH0: Cyl 1 - 519  (250 MB)" centred below the map bar.     */
/* ------------------------------------------------------------------ */

static void draw_drag_info(struct Window *win, const struct RDBInfo *rdb,
                            WORD drag_part,
                            WORD bx, WORD by, UWORD bw, UWORD bh)
{
    char  info[64];
    const struct PartInfo *pi = &rdb->parts[drag_part];
    ULONG cyls  = pi->high_cyl >= pi->low_cyl
                  ? pi->high_cyl - pi->low_cyl + 1 : 0;
    ULONG di_heads = pi->heads   > 0 ? pi->heads   : rdb->heads;
    ULONG di_secs  = pi->sectors > 0 ? pi->sectors : rdb->sectors;
    ULONG di_bsz   = pi->block_size > 0 ? pi->block_size : 512;
    UQUAD bytes = (UQUAD)cyls * di_heads * di_secs * di_bsz;
    char  sz[16];

    FormatSize(bytes, sz);
    snprintf(info, sizeof(info), GS(MSG_PV_DRAG_INFO_FMT),
            pi->drive_name[0] ? pi->drive_name : GS(MSG_PV_NONE),
            (unsigned long)pi->low_cyl,
            (unsigned long)pi->high_cyl,
            sz);

    /* Between the Cyl labels, in place of the usage hint */
    draw_axis_strip(win, rdb, bx, by, bw, bh, info, TRUE);
}

/* The same line while the end of a PC (MBR) partition is dragged. */
static void draw_mbr_drag_info(struct Window *win, const struct RDBInfo *rdb,
                               UBYTE slot, ULONG lo, ULONG hi,
                               WORD bx, WORD by, UWORD bw, UWORD bh)
{
    char info[64], name[8], sz[16];

    snprintf(name, sizeof(name), "MBR%u", (unsigned)slot + 1);
    FormatSize((UQUAD)s_mbr->parts[slot].lba_size * 512UL, sz);
    snprintf(info, sizeof(info), GS(MSG_PV_DRAG_INFO_FMT),
             name, (unsigned long)lo, (unsigned long)hi, sz);
    draw_axis_strip(win, rdb, bx, by, bw, bh, info, TRUE);
}

/* ------------------------------------------------------------------ */
/* New-partition drag overlay - drawn on top of the map during drag    */
/* ------------------------------------------------------------------ */

static void draw_new_part_overlay(struct Window *win,
                                   ULONG lo, ULONG hi,
                                   const struct RDBInfo *rdb,
                                   WORD bx, WORD by, UWORD bw, UWORD bh)
{
    struct RastPort *rp  = win->RPort;
    WORD  my    = by + 1;
    UWORD mh    = bh - 2;
    struct MapView v;
    WORD  px1, px2, pw;
    char  sz[16], info[64];
    WORD  fb  = rp->TxBaseline;
    WORD  fh  = rp->TxHeight;
    WORD  txw = rp->TxWidth ? (WORD)rp->TxWidth : 8;
    ULONG cyls, bpc;
    UQUAD bytes;
    LONG  pen;

    pv_view(rdb, bx, bw, &v);
    px1 = MapView_ClipX(&v, lo);
    px2 = MapView_ClipX(&v, hi + 1);
    if (px2 < px1 + 2) px2 = px1 + 2;
    pw = px2 - px1;

    cyls  = (hi >= lo) ? (hi - lo + 1) : 1;
    bpc   = rdb->heads * rdb->sectors * ((rdb->blk_size > 0) ? rdb->blk_size : 512UL);
    bytes = (UQUAD)cyls * bpc;
    FormatSize(bytes, sz);

    /* Fill with the color this partition would get when added */
    pen = part_pens[rdb->num_parts % NUM_PART_COLORS];
    if (pen < 0) pen = (LONG)(rdb->num_parts % 3) + 3;
    SetAPen(rp, pen);
    SetDrMd(rp, JAM2);
    RectFill(rp, px1, my, px2-1, my+(WORD)mh-1);

    /* Bright double border */
    SetAPen(rp, 1);
    SetDrMd(rp, JAM1);
    Move(rp, px1,   my);             Draw(rp, px2-1, my);
    Move(rp, px1,   my+(WORD)mh-1);  Draw(rp, px2-1, my+(WORD)mh-1);
    Move(rp, px1,   my);             Draw(rp, px1,   my+(WORD)mh-1);
    Move(rp, px2-1, my);             Draw(rp, px2-1, my+(WORD)mh-1);
    if (pw > 4 && (WORD)mh > 4) {
        Move(rp, px1+1,   my+1);           Draw(rp, px2-2, my+1);
        Move(rp, px1+1,   my+(WORD)mh-2);  Draw(rp, px2-2, my+(WORD)mh-2);
        Move(rp, px1+1,   my+1);           Draw(rp, px1+1, my+(WORD)mh-2);
        Move(rp, px2-2,   my+1);           Draw(rp, px2-2, my+(WORD)mh-2);
    }

    /* Size hint centred inside the box */
    {
        UWORD slen = strlen(sz);
        WORD  tw   = (WORD)(slen * (UWORD)txw);
        SetAPen(rp, text_pen_on(win, pen, -1));
        if (pw > tw + 4) {
            Move(rp, px1 + (pw - tw) / 2, my + ((WORD)mh - fh) / 2 + fb);
            Text(rp, sz, slen);
        }
    }

    /* Info strip below map, between the Cyl labels */
    snprintf(info, sizeof(info), GS(MSG_PV_NEW_INFO_FMT),
            (unsigned long)lo, (unsigned long)hi, sz);
    draw_axis_strip(win, rdb, bx, by, bw, bh, info, TRUE);
}

/* ------------------------------------------------------------------ */
/* Disk information section - drawn as text rows above the map         */
/* ------------------------------------------------------------------ */

static void draw_info(struct Window *win, const char *devname, ULONG unit,
                      struct RDBInfo *rdb, const char *brand,
                      WORD ix, WORD iy, UWORD iw)
{
    struct RastPort *rp = win->RPort;
    char   line1[120], line2[120], line3[120];
    char   sz[16];
    BOOL   have_model = FALSE;
    WORD   fb  = rp->TxBaseline;
    WORD   fh  = rp->TxHeight;
    WORD   txw = rp->TxWidth ? (WORD)rp->TxWidth : 8;
    /* Checkbox gadgets occupy the right side of line 3 - leave a gap there.
       Width formula must match the cbw in build_gadgets. */
    /* Same measure as build_gadgets: box + gap + label + margin, per box. */
    UWORD  cb_res;
    {
        const char *t1 = GS(MSG_PV_CHK_LASTDISK), *t2 = GS(MSG_PV_CHK_LASTLUN);
        cb_res = (UWORD)((26 + 8 + TextLength(rp, t1, (ULONG)strlen(t1)) + 6)
                       + 4 + (26 + 8 + TextLength(rp, t2, (ULONG)strlen(t2)) + 6) + 8);
    }

    /* Erase the full info area (checkboxes on line 3 are redrawn by draw_static) */
    SetAPen(rp, 0);
    SetDrMd(rp, JAM2);
    RectFill(rp, ix, iy, ix+(WORD)iw-1, iy+(WORD)fh*3+8);

    SetAPen(rp, 1);
    SetDrMd(rp, JAM1);

    /* Line 1: device / size / model */
    {
        char model[36];
        model[0] = '\0';
        if (brand && brand[0])
            strncpy(model, brand, 35);
        else if (rdb && (rdb->disk_vendor[0] || rdb->disk_product[0]))
            snprintf(model, sizeof(model), "%s %s",
                     rdb->disk_vendor, rdb->disk_product);
        model[35] = '\0';
        have_model = (BOOL)(model[0] != '\0');

        if (rdb && rdb->cylinders > 0) {
            ULONG bsz = (rdb->blk_size > 0) ? rdb->blk_size : 512;
            FormatSize((UQUAD)rdb->cylinders * rdb->heads * rdb->sectors * bsz, sz);
        } else {
            strncpy(sz, GS(MSG_PV_UNKNOWN), 15); sz[15] = '\0';
        }

        if (model[0])
            snprintf(line1, sizeof(line1), GS(MSG_PV_INFO_LINE1_MODEL),
                     devname, (unsigned long)unit, sz, model);
        else
            snprintf(line1, sizeof(line1), GS(MSG_PV_INFO_LINE1),
                     devname, (unsigned long)unit, sz);
    }

    /* Line 2: full geometry so large cylinder counts never clip */
    if (rdb && rdb->cylinders > 0)
        DP_SNPRINTF(line2, GS(MSG_PV_INFO_GEOMETRY_FMT),
                (unsigned long)rdb->cylinders,
                (unsigned long)rdb->heads,
                (unsigned long)rdb->sectors);
    else
        strncpy(line2, GS(MSG_PV_INFO_GEOM_UNKNOWN), 119);

    /* Line 3: RDB partition / free info (text clipped short; right side
       is occupied by the Last Disk / Last LUN checkbox gadgets) */
    if (rdb && rdb->valid) {
        char fsz[16];
        ULONG free_cyls = rdb->hi_cyl - rdb->lo_cyl + 1;
        UWORD fi;
        for (fi = 0; fi < rdb->num_parts; fi++) {
            ULONG used = rdb->parts[fi].high_cyl - rdb->parts[fi].low_cyl + 1;
            if (free_cyls >= used) free_cyls -= used;
        }
        /* PC-only partitions use cylinders too */
        if (s_mbr && s_mbr->valid && rdb->heads > 0 && rdb->sectors > 0) {
            for (fi = 0; fi < MBR_MAX_PARTS; fi++) {
                ULONG mlo, mhi, used;
                if (!s_mbr->parts[fi].present || s_mbr->parts[fi].mirror ||
                    s_mbr->parts[fi].lba_size == 0) continue;
                MBR_PartCyls(&s_mbr->parts[fi],
                             (UQUAD)rdb->heads * rdb->sectors, &mlo, &mhi, NULL);
                if (mlo < rdb->lo_cyl) mlo = rdb->lo_cyl;
                if (mhi > rdb->hi_cyl) mhi = rdb->hi_cyl;
                if (mhi < mlo) continue;
                used = mhi - mlo + 1;
                if (free_cyls >= used) free_cyls -= used;
            }
        }
        { ULONG bsz = (rdb->blk_size > 0) ? rdb->blk_size : 512;
          FormatSize((UQUAD)free_cyls * rdb->heads * rdb->sectors * bsz, fsz); }
        DP_SNPRINTF(line3, GS(MSG_PV_INFO_RDB_FMT),
                (unsigned)rdb->num_parts,
                rdb->num_parts == 1 ? "" : "s", fsz);
    } else {
        strncpy(line3, GS(MSG_PV_INFO_RDB_NOTFOUND), 119);
    }
    line2[119] = line3[119] = '\0';

    {
        UWORD max_full = (UWORD)((iw - 4) / (UWORD)txw);
        UWORD max_l3   = (cb_res + 4 < iw) ? (UWORD)((iw - 4 - cb_res) / (UWORD)txw) : 0;
        UWORD l;

        l = (UWORD)strlen(line1);
        if (l > max_full && have_model) {
            /* Too long with the model name: drop it rather than clip it. */
            snprintf(line1, sizeof(line1), GS(MSG_PV_INFO_LINE1),
                     devname, (unsigned long)unit, sz);
            l = (UWORD)strlen(line1);
        }
        if (l > max_full) l = max_full;
        Move(rp, ix + 2, iy + fb);
        Text(rp, line1, l);

        l = (UWORD)strlen(line2); if (l > max_full) l = max_full;
        Move(rp, ix + 2, iy + (WORD)(fh + 2) + fb);
        Text(rp, line2, l);

        l = (UWORD)strlen(line3); if (l > max_l3) l = max_l3;
        Move(rp, ix + 2, iy + (WORD)(fh + 2) * 2 + fb);
        Text(rp, line3, l);
    }
}

/* ------------------------------------------------------------------ */
/* Column header - drawn just above the listview gadget                */
/* ------------------------------------------------------------------ */

static void draw_col_header(struct Window *win, WORD hx, WORD hy, UWORD hw)
{
    struct RastPort *rp  = win->RPort;
    WORD  fb  = rp->TxBaseline;
    WORD  fh  = rp->TxHeight;
    UWORD i;

    /* Background strip */
    SetAPen(rp, 2);
    SetDrMd(rp, JAM2);
    RectFill(rp, hx, hy, hx+(WORD)hw-1, hy+fh+1);

    SetAPen(rp, 1);
    SetDrMd(rp, JAM1);

    /* Draw each column label at its computed pixel position */
    for (i = LVCOL_MARK + 1; i < LVCOL_COUNT; i++) {
        const char *label = GS(lv_hdr[i]);
        UWORD llen = strlen(label);
        WORD  lx   = hx + (WORD)lv_cols[i].x;
        /* Skip if column starts beyond the available width */
        if ((WORD)lv_cols[i].x >= (WORD)hw - 4) break;
        /* For right-aligned data columns, right-align the header label too */
        if (i == LVCOL_LOCYL || i == LVCOL_HICYL || i == LVCOL_SIZE) {
            WORD tw = (WORD)TextLength(rp, label, llen);
            lx += (WORD)lv_cols[i].w - tw;
        }
        Move(rp, lx, hy + fb);
        Text(rp, label, llen);
    }

    /* Divider lines - same positions as in lv_render, pen 1 on dark header */
    for (i = LVCOL_LOCYL; i < LVCOL_COUNT; i++) {
        WORD dx = hx + (WORD)lv_cols[i].x - 3;
        if (dx <= hx || dx >= hx + (WORD)hw - 1) continue;
        Move(rp, dx, hy);
        Draw(rp, dx, hy + fh + 1);
    }
}

/* ------------------------------------------------------------------ */
/* Draw all static text elements (called on open and on refresh)       */
/* ------------------------------------------------------------------ */

static void draw_static(struct Window *win, const char *devname, ULONG unit,
                         struct RDBInfo *rdb, const char *brand,
                         WORD ix, WORD iy, UWORD iw,   /* info section */
                         WORD bx, WORD by, UWORD bw, UWORD bh, /* map */
                         WORD hx, WORD hy, UWORD hw,   /* col header */
                         WORD sel,
                         struct Gadget *lastdisk_gad, struct Gadget *lastlun_gad)
{
    draw_info(win, devname, unit, rdb, brand, ix, iy, iw);
    /* draw_info erases the full info area including the checkbox slots -
       refresh those two gadgets so they reappear over the cleared background. */
    if (lastdisk_gad) RefreshGList(lastdisk_gad, win, NULL, lastlun_gad ? 2 : 1);
    draw_map (win, rdb, sel, bx, by, bw, bh);
    draw_col_header(win, hx, hy, hw);
    if (s_zoom_row) RefreshGList(s_zoom_row, win, NULL, ZOOM_ROW_GADGETS);
}

/* ------------------------------------------------------------------ */
/* Listview refresh                                                    */
/* ------------------------------------------------------------------ */

static void refresh_listview(struct Window *win, struct Gadget *lv_gad,
                              struct RDBInfo *rdb, WORD sel)
{
    ULONG top = 0;
    struct TagItem get_top[]  = { { GTLV_Top,    (IPTR)&top       }, { TAG_DONE, 0 } };
    struct TagItem detach[]   = { { GTLV_Labels, ~0UL              }, { TAG_DONE, 0 } };
    struct TagItem reattach[] = { { GTLV_Labels, (IPTR)&part_list }, { TAG_DONE, 0 } };
    struct TagItem restore[]  = { { GTLV_Top,    0                 }, { TAG_DONE, 0 } };

    g_part_sel = sel;
    if (!lv_gad) {
        /* no gadgets (rebuild failed after a resize, low memory): keep the
           row data current for the next successful rebuild */
        build_part_list(rdb, sel);
        return;
    }
    if (!gui_gt_v39()) {
        /* gadtools V37: GT_GetGadgetAttrsA() does not exist and the scroll
           position cannot be read; the list restarts at the top and the
           gadget shows the selection itself. */
        struct TagItem selt[] = { { GTLV_Selected, 0 }, { TAG_DONE, 0 } };
        selt[0].ti_Data = (sel >= 0) ? (ULONG)sel : ~0UL;
        GT_SetGadgetAttrsA(lv_gad, win, NULL, detach);
        build_part_list(rdb, sel);
        GT_SetGadgetAttrsA(lv_gad, win, NULL, reattach);
        GT_SetGadgetAttrsA(lv_gad, win, NULL, selt);
        return;
    }
    /* Detaching/reattaching GTLV_Labels (needed to force a redraw of a
       GTLV_CallBack listview - see gui_force_lv_redraw()) resets the
       scroll position, so save/restore it around the rebuild. Can't use
       gui_force_lv_redraw() directly here since build_part_list() needs to
       run between the detach and reattach. */
    GT_GetGadgetAttrsA(lv_gad, win, NULL, get_top);
    GT_SetGadgetAttrsA(lv_gad, win, NULL, detach);
    build_part_list(rdb, sel);
    GT_SetGadgetAttrsA(lv_gad, win, NULL, reattach);
    restore[0].ti_Data = top;
    GT_SetGadgetAttrsA(lv_gad, win, NULL, restore);
}

/* Lightweight version of refresh_listview() for a plain click: only moves
   the persistent highlight, without re-deriving/reformatting every row's
   display string (build_part_list() calls FriendlyDosType()/FormatSize()/
   snprintf() per row) - real, visible-on-real-hardware work on this
   project's m68000 target for a list that can hold up to MAX_LIST_ENTRIES
   rows. Use refresh_listview() instead whenever the underlying partition
   data actually changed (add/delete/resize/etc). */
static void mark_listview_selection(struct Window *win, struct Gadget *lv_gad, WORD sel)
{
    g_part_sel = sel;
    gui_force_lv_redraw(lv_gad, win, &part_list);
}

/* ------------------------------------------------------------------ */
/* Free cylinder range                                                 */
/* ------------------------------------------------------------------ */

/* Case-insensitive string compare (returns TRUE if equal). */
static BOOL name_eq(const char *a, const char *b)
{
    for (;;) {
        char ca = *a++, cb = *b++;
        if (ca >= 'a' && ca <= 'z') ca = (char)(ca - 32);
        if (cb >= 'a' && cb <= 'z') cb = (char)(cb - 32);
        if (ca != cb) return FALSE;
        if (ca == '\0') return TRUE;
    }
}

/* Find the lowest N such that "DH<N>" is not already used by any partition
   in this RDB *and* is not already present in the AmigaOS DosList.
   Checking the DosList avoids suggesting e.g. DH0 when another disk
   already has a DH0: device mounted. */
void next_drive_name(const struct RDBInfo *rdb, char *buf)
{
    ULONG n;
    for (n = 0; n <= MAX_PARTITIONS; n++) {
        UWORD k;
        BOOL  taken = FALSE;
        char  cand[8];
        DP_SNPRINTF(cand, "DH%lu", n);

        /* Check partitions already in this RDB */
        for (k = 0; k < rdb->num_parts && !taken; k++)
            if (name_eq(cand, rdb->parts[k].drive_name))
                taken = TRUE;

        /* Check AmigaOS DosList (mounted devices from all other disks) */
        if (!taken) {
            struct DosList *dl = LockDosList(LDF_DEVICES | LDF_READ);
            while ((dl = NextDosEntry(dl, LDF_DEVICES)) != NULL) {
                /* dol_Name is a BSTR: BADDR gives ptr where byte 0 is
                   the length and bytes 1..len are the name. */
                const UBYTE *bs = (const UBYTE *)BADDR(dl->dol_Name);
                UBYTE        len = bs[0];
                char         tmp[32];
                UBYTE        i;
                if (len >= sizeof(tmp)) len = (UBYTE)(sizeof(tmp) - 1);
                for (i = 0; i < len; i++) tmp[i] = (char)bs[i + 1];
                tmp[len] = '\0';
                if (name_eq(cand, tmp)) { taken = TRUE; break; }
            }
            UnLockDosList(LDF_DEVICES | LDF_READ);
        }

        if (!taken) { strncpy(buf, cand, 31); buf[31] = '\0'; return; }
    }
    strncpy(buf, "DH0", 31);   /* fallback, shouldn't happen */
}

/* Recommended filesystem block size for a new partition of this many
 * device blocks (512 bytes each).  PFS3 is always 512: pfs3aio 19.2 and
 * the internal formatter write nothing else.  For the others it grows with
 * the partition size (conservative FFS buckets):
 *   <=512 MB -> 512   (spb=1)
 *   <=2 GB   -> 1024  (spb=2)
 *   <=4 GB   -> 2048  (spb=4)
 *   > 4 GB   -> 4096  (spb=8) */
ULONG recommend_block_size(ULONG dos_type, UQUAD blocks)
{
    UQUAD bytes = blocks * 512ULL;

    if (PFS_IsSupportedType(dos_type))                  return 512;
    if (bytes <= (UQUAD)512 * 1024 * 1024)              return 512;
    if (bytes <= (UQUAD)2   * 1024 * 1024 * 1024)       return 1024;
    if (bytes <= (UQUAD)4   * 1024 * 1024 * 1024)       return 2048;
    return 4096;
}

/* Recommend block_size / sectors_per_block / max_transfer / mask for a
 * brand-new partition (pi->dos_type already set).  MaxTransfer/Mask default
 * to safe IDE values (0x1FE00 = 255 sectors, 0x7FFFFFFE).
 * The dialog displays block_size * sectors_per_block as the block size. */
static void recommend_new_part_defaults(const struct RDBInfo *rdb,
                                        ULONG low_cyl, ULONG high_cyl,
                                        struct PartInfo *pi)
{
    ULONG heads   = rdb->heads   > 0 ? rdb->heads   : 1;
    ULONG sectors = rdb->sectors > 0 ? rdb->sectors : 1;
    ULONG cyls    = (high_cyl >= low_cyl) ? (high_cyl - low_cyl + 1) : 1;

    pi->block_size        = 512;
    pi->sectors_per_block = recommend_block_size(pi->dos_type,
                                (UQUAD)cyls * heads * sectors) / 512;
    pi->max_transfer      = 0x0001FE00UL;
    pi->mask              = 0x7FFFFFFEUL;
}

/* Quick Setup (1.1): one click on a disk without any partition table gives
   an RDB, one bootable partition and a formatted volume.
   pv_quick_wanted: is this such a disk?  Only then is the button there.
   A FAT "superfloppy" has no table either but holds a filesystem: not
   offered.  A PC table without any entry counts as unpartitioned. */
static BOOL s_quick_shown;      /* the button row has the Quick Setup button */
static BOOL s_write_noconfirm;  /* pv_do_write: skip the Write / Cancel requester */

static BOOL pv_quick_wanted(const struct BlockDev *bd, const struct RDBInfo *rdb)
{
    UWORD k;
    if (!bd || !rdb || rdb->valid) return FALSE;
    if (rdb->cylinders == 0 || rdb->heads == 0 || rdb->sectors == 0) return FALSE;
    if (s_mbr) {
        if (s_mbr->superfloppy) return FALSE;
        if (s_mbr->valid)
            for (k = 0; k < MBR_MAX_PARTS; k++)
                if (s_mbr->parts[k].present) return FALSE;
    }
    return TRUE;
}

/* Quick Setup asks nothing on a blank disk.  A disk without a table AmiPart
   knows need not be blank, though: a Macintosh partition map, a Linux or
   Atari disk, a filesystem written straight to the disk, a table that was
   damaged.  The first 68 KB tell (that reaches the btrfs superblock at 64 KB);
   blank = one byte value throughout, 0x00 or what an erased card gives. */
#define QUICK_LOOK_BLKS 136

static BOOL pv_disk_blank(struct BlockDev *bd)
{
    ULONG  size = bd->block_size * 8, blk, i;
    UBYTE *buf  = (UBYTE *)AllocVec(size, MEMF_PUBLIC);
    UBYTE  fill = 0;
    BOOL   blank = (BOOL)(buf != NULL), have = FALSE;

    for (blk = 0; blank && blk < QUICK_LOOK_BLKS; blk += 8) {
        if (!BlockDev_ReadBlocks(bd, blk, 8, buf)) { blank = FALSE; break; }
        /* a PC table without any entry (pv_quick_wanted) holds nothing */
        i = (blk == 0 && s_mbr && s_mbr->valid) ? bd->block_size : 0;
        if (!have) { fill = buf[i]; have = TRUE; }
        for (; i < size; i++)
            if (buf[i] != fill) { blank = FALSE; break; }
    }
    if (buf) FreeVec(buf);
    return blank;
}

/* TRUE: the disk is blank, or the user wants it erased all the same. */
static BOOL pv_quick_ok(struct Window *win, struct BlockDev *bd)
{
    struct EasyStruct es;

    if (pv_disk_blank(bd)) return TRUE;
    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)GS(MSG_PV_BTN_QUICK);
    es.es_TextFormat   = (UBYTE *)GS(MSG_PV_QUICK_NOTBLANK_BODY);
    es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_QUICK_NOTBLANK_GADGETS);
    return (BOOL)(EasyRequest(win, &es, NULL) == 1);
}

/* A partition is about to become pi: ask when it is bootable but too far out
   for Kickstart 3.1 and older.  was_past: it already was before this change -
   not asked again.  FALSE = the user wants to go back. */
BOOL pv_boot_limit_ok(struct Window *win, const struct RDBInfo *rdb,
                      const struct PartInfo *pi, const char *name, BOOL was_past)
{
    static char body[320];
    struct EasyStruct es;
    const char *lim = RDB_BootLimit(rdb, pi);

    if (!lim || was_past) return TRUE;
    DP_SNPRINTF(body, GS(MSG_BOOTLIM_BODY_FMT), name, lim);
    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)GS(MSG_BOOTLIM_TITLE);
    es.es_TextFormat   = (UBYTE *)"%s";      /* names may contain '%' */
    es.es_GadgetFormat = (UBYTE *)GS(MSG_BOOTLIM_GADGETS);
    return (BOOL)(EasyRequest(win, &es, NULL, (IPTR)body) == 1);
}

static void find_free_range(const struct RDBInfo *rdb, ULONG *lo, ULONG *hi)
{
    /* Sort partition ranges by low_cyl (insertion sort - n is small),
       then scan for the first gap including holes left by deleted partitions.
       MBR partitions are also included so their cylinder range is not
       offered as free space for new RDB partitions. */
    ULONG  starts[MAX_PARTITIONS + MBR_MAX_PARTS];
    ULONG  ends  [MAX_PARTITIONS + MBR_MAX_PARTS];
    UWORD  n = rdb->num_parts;
    UWORD  i, j;
    ULONG  cursor;

    /* in cylinders of the RDB, by device block: a partition's own numbers
       may count in another geometry / DE_SIZEBLOCK (RDB_PartRdbCyls) */
    for (i = 0; i < rdb->num_parts; i++)
        RDB_PartRdbCyls(rdb, &rdb->parts[i], &starts[i], &ends[i]);

    if (s_mbr && s_mbr->valid) {
        ULONG heads   = (rdb->heads   > 0) ? rdb->heads   : 1;
        ULONG sectors = (rdb->sectors > 0) ? rdb->sectors : 1;
        UWORD k;
        for (k = 0; k < MBR_MAX_PARTS; k++) {
            if (!s_mbr->parts[k].present ||
                s_mbr->parts[k].mirror) continue;   /* mirror: shown as its Amiga partition */
            starts[n] = MBR_LBAToCyl(s_mbr->parts[k].lba_start,
                                      heads, sectors);
            ends[n]   = MBR_LBAToCyl(s_mbr->parts[k].lba_start
                                      + s_mbr->parts[k].lba_size - 1,
                                      heads, sectors);
            n++;
        }
    }

    for (i = 0; i < n; i++) {
        for (j = i + 1; j < n; j++) {
            if (starts[j] < starts[i]) {
                ULONG t;
                t = starts[i]; starts[i] = starts[j]; starts[j] = t;
                t = ends[i];   ends[i]   = ends[j];   ends[j]   = t;
            }
        }
    }

    cursor = rdb->lo_cyl;
    for (i = 0; i < n; i++) {
        if (starts[i] > cursor) {
            *lo = cursor;
            *hi = starts[i] - 1;
            return;
        }
        if (ends[i] + 1 > cursor)
            cursor = ends[i] + 1;
    }
    *lo = cursor;
    *hi = rdb->hi_cyl;
}


/* ------------------------------------------------------------------ */
/* Hit-test: which partition block contains map x-coordinate           */
/* Returns partition index, or -1 if none.                             */
/* ------------------------------------------------------------------ */

static WORD hit_test_partition(const struct RDBInfo *rdb,
                                const struct MapView *v, WORD mouse_x)
{
    UWORD i;
    for (i = 0; i < rdb->num_parts; i++) {
        LONG lx = MapView_X(v, rdb->parts[i].low_cyl);
        LONG rx = MapView_X(v, rdb->parts[i].high_cyl + 1);
        if (mouse_x >= lx && mouse_x < rx) return (WORD)i;
    }
    return -1;
}

/* Hit-test: which MBR partition bar contains map x-coordinate.
   Returns listview index (rdb->num_parts + ordinal-of-present-slot) or -1. */
static WORD hit_test_mbr_partition(const struct RDBInfo *rdb,
                                    const struct MapView *v, WORD mouse_x)
{
    UWORD i, n;
    if (!s_mbr || !s_mbr->valid || !rdb || rdb->heads == 0 || rdb->sectors == 0)
        return -1;
    n = rdb->num_parts;
    for (i = 0; i < MBR_MAX_PARTS; i++) {
        if (!s_mbr->parts[i].present ||
                s_mbr->parts[i].mirror) continue;   /* mirror: shown as its Amiga partition */
        {
            ULONG lo = MBR_LBAToCyl(s_mbr->parts[i].lba_start,
                                     rdb->heads, rdb->sectors);
            ULONG hi = MBR_LBAToCyl(s_mbr->parts[i].lba_start +
                                     s_mbr->parts[i].lba_size - 1,
                                     rdb->heads, rdb->sectors);
            LONG  lx = MapView_X(v, lo);
            LONG  rx = MapView_X(v, hi + 1);
            if (mouse_x >= lx && mouse_x < rx) return (WORD)n;
        }
        n++;
    }
    return -1;
}

/* Hit-test: find which partition edge is at map x-coordinate          */
/*                                                                     */
/* Returns partition index and sets *edge_out (0=left, 1=right),      */
/* or -1 if no edge within tolerance.                                  */
/* ------------------------------------------------------------------ */

#define DRAG_TOL 5   /* pixel tolerance for edge hit */

static WORD hit_test_edge(const struct RDBInfo *rdb,
                           const struct MapView *v,
                           WORD mouse_x, WORD *edge_out)
{
    UWORD i;
    for (i = 0; i < rdb->num_parts; i++) {
        LONG lx = MapView_X(v, rdb->parts[i].low_cyl);
        LONG rx = MapView_X(v, rdb->parts[i].high_cyl + 1);
        LONG dl = mouse_x - lx; if (dl < 0) dl = -dl;
        LONG dr = mouse_x - rx; if (dr < 0) dr = -dr;
        if (dl <= DRAG_TOL) { *edge_out = 0; return (WORD)i; }
        if (dr <= DRAG_TOL) { *edge_out = 1; return (WORD)i; }
    }
    return -1;
}

/* Where in partition blk's bar the pointer is: MAPZONE_RESIZE near the right
   edge, MAPZONE_LEFT near the left edge, MAPZONE_MOVE in the middle.  The
   edge zone is max(DRAG_TOL, visible width / 8) so wide partitions get a
   generous resize handle - measured on the visible part only, so a zoomed-in
   partition whose edge is off-screen doesn't turn the whole view into a
   resize zone for an edge the user can't see. */
#define MAPZONE_MOVE   0
#define MAPZONE_RESIZE 1
#define MAPZONE_LEFT   2

static int map_click_zone(const struct RDBInfo *rdb, const struct MapView *v,
                          WORD blk, WORD mouse_x)
{
    LONG lx_p    = MapView_X(v, rdb->parts[blk].low_cyl);
    LONG rx_p    = MapView_X(v, rdb->parts[blk].high_cyl + 1);
    LONG vis_l   = lx_p < v->mx ? v->mx : lx_p;
    LONG vis_r   = rx_p > v->mx + (LONG)v->mw ? v->mx + (LONG)v->mw : rx_p;
    LONG d_left  = (LONG)mouse_x - lx_p;
    LONG d_right = (rx_p - 1) - (LONG)mouse_x;
    LONG ezone   = (vis_r - vis_l) / 8;
    if (d_left  < 0) d_left  = 0;
    if (d_right < 0) d_right = 0;
    if (ezone < DRAG_TOL) ezone = DRAG_TOL;
    if (d_right <= ezone) return MAPZONE_RESIZE;
    if (d_left  <= ezone) return MAPZONE_LEFT;
    return MAPZONE_MOVE;
}

/* TRUE when the pointer is on the resize handle of the PC partition bar
   lo..hi: the same right-edge zone an Amiga partition has. */
static BOOL mbr_resize_zone(const struct MapView *v, ULONG lo, ULONG hi,
                            WORD mouse_x)
{
    LONG lx_p    = MapView_X(v, lo);
    LONG rx_p    = MapView_X(v, hi + 1);
    LONG vis_l   = lx_p < v->mx ? v->mx : lx_p;
    LONG vis_r   = rx_p > v->mx + (LONG)v->mw ? v->mx + (LONG)v->mw : rx_p;
    LONG d_right = (rx_p - 1) - (LONG)mouse_x;
    LONG ezone   = (vis_r - vis_l) / 8;
    if (d_right < 0) d_right = 0;
    if (ezone < DRAG_TOL) ezone = DRAG_TOL;
    return (BOOL)(d_right <= ezone);
}

/* ------------------------------------------------------------------ */
/* Main window layout - extracted so it can be rebuilt on resize       */
/* ------------------------------------------------------------------ */

struct PartLayout {
    WORD  ix, iy; UWORD iw;
    WORD  bx, by; UWORD bw, bh;
    WORD  hx, hy; UWORD hw;
};

/*
 * Build (or rebuild) the main window gadget list from current window dimensions.
 * vi must remain valid for the gadgets' lifetime.
 * Returns TRUE on success; on failure, frees any partial gadget list internally.
 */
static BOOL build_gadgets(APTR vi,
                           UWORD win_w, UWORD win_h,
                           UWORD bor_l, UWORD bor_t,
                           UWORD bor_r, UWORD bor_b,
                           UWORD font_h,
                           struct TextAttr *font_ta,
                           ULONG rdb_flags,
                           struct Gadget **out_glist,
                           struct Gadget **out_lv_gad,
                           struct Gadget **out_lastdisk_gad,
                           struct Gadget **out_lastlun_gad,
                           struct Gadget **out_zoom_gad,
                           struct PartLayout *lay,
                           BOOL quick)
{
    struct Gadget  *gctx = NULL, *glist = NULL, *lv = NULL, *prev;
    struct Gadget  *ldisk = NULL, *llun = NULL, *zsc = NULL;
    struct NewGadget ng;
    struct TagItem   bt[] = { { TAG_DONE, 0 } };
    UWORD inner_w = win_w - bor_l - bor_r;
    UWORD pad     = 4;
    UWORD info_h  = font_h * 3 + 8;
    UWORD map_h   = 40;
    UWORD lbl_h   = font_h + 4;
    UWORD hdr_h   = font_h + 3;
    UWORD btn_h   = font_h + 6;
    UWORD row_h   = font_h + 2;
    /* Buttons anchored to the bottom; listview fills remaining space */
    UWORD btn_y   = win_h - bor_b - pad - btn_h;
    UWORD lv_top;
    UWORD lv_h;
    UWORD bw[9];                  /* measured button widths (issue #14/4) */
    /* Quick Setup is entry 0 and only there for an unpartitioned disk */
    UWORD b0   = quick ? 0 : 1;   /* first entry of the tables in use */
    UWORD nbtn = quick ? 9 : 8;
    BOOL  have_bw = FALSE;
    UWORD cbw_disk = (UWORD)(font_h * 2 + 82);   /* checkbox + label widths, */
    UWORD cbw_lun  = (UWORD)(font_h * 2 + 82);   /* measured below when possible */
    UWORD btn_rows = 1;
    /* Zoom row under the map: scroller + "-" "+" "Fit" "Selected" buttons */
    static const UWORD zoom_gids[4] = { GID_ZOOMOUT, GID_ZOOMIN,
                                        GID_ZOOMFIT, GID_ZOOMSEL };
    const char *zoom_lbl[4];
    UWORD zbw[4];
    UWORD zlw = (UWORD)(font_h * 7);   /* zoom factor label box width */
    WORD  zoom_y;
    BOOL  row_fit = FALSE;
    UWORD row_slack = 0, row_x = 0;
    static const LONG btn_ids[9] = { MSG_PV_BTN_QUICK,
        MSG_PV_BTN_INITRDB, MSG_PV_BTN_ADD,
        MSG_PV_BTN_EDIT, MSG_PV_BTN_DELETE, MSG_PV_BTN_MOVE,
        MSG_PV_BTN_FILESYS, MSG_PV_BTN_WRITE, MSG_PV_BTN_BACK };
    static const UWORD btn_gids[9] = { GID_QUICK, GID_INITRDB, GID_ADD, GID_EDIT,
        GID_DELETE, GID_MOVE, GID_FILESYS, GID_WRITE, GID_BACK };

    s_quick_shown = quick;

    lay->ix = (WORD)(bor_l + pad);
    lay->iy = (WORD)(bor_t + pad);
    lay->iw = inner_w - pad * 2;
    lay->bx = (WORD)(bor_l + pad);
    lay->by = (WORD)(bor_t + pad + info_h + pad);
    lay->bw = inner_w - pad * 2;
    lay->bh = map_h;
    /* 2 px below the Cyl label strip, which draw_map() erases up to and
       including its last row. */
    zoom_y  = (WORD)(lay->by + map_h + lbl_h + 2);
    lay->hx = (WORD)(bor_l + pad);
    lay->hy = (WORD)(zoom_y + btn_h + pad);
    lay->hw = inner_w - pad * 2;

    zoom_lbl[0] = "-";
    zoom_lbl[1] = "+";
    zoom_lbl[2] = GS(MSG_PV_BTN_ZOOMFIT);
    zoom_lbl[3] = GS(MSG_PV_BTN_ZOOMSEL);
    {
        UWORD k;
        for (k = 0; k < 4; k++)
            zbw[k] = (UWORD)(font_h * (k < 2 ? 2 : 5));   /* unmeasured fallback */
    }

    lv_top = (UWORD)(lay->hy + (WORD)hdr_h);
    lv_h   = (btn_y > lv_top + pad + row_h * 2)
             ? (btn_y - pad - lv_top) : row_h * 2;
    lv_h   = (lv_h / row_h) * row_h;   /* snap to whole rows */

    /* Compute pixel column positions from the actual font metrics.
       Opens font_ta temporarily to measure text widths. */
    {
        struct TextFont *tf = OpenFont(font_ta);
        if (tf) {
            struct RastPort rp;
            UWORD gap = 6;  /* inter-column gap in pixels */
            UWORD cx  = 4;  /* left margin */
            /* Helper: max of two text widths */
#define MAXW(a,al,b,bl) \
    (TextLength(&rp,(a),(al)) > TextLength(&rp,(b),(bl)) \
     ? (UWORD)TextLength(&rp,(a),(al)) : (UWORD)TextLength(&rp,(b),(bl)))

            UWORD markw, drivew, locylw, hicylw, fsw, sizew, bootw;
            UWORD fixed, avail, drive_min;

            InitRastPort(&rp);
            SetFont(&rp, tf);

            markw  = (UWORD)TextLength(&rp, ">", 1);
            locylw = MAXW("9999999", 7, "Lo Cyl", 6);
            hicylw = MAXW("9999999", 7, "Hi Cyl", 6);
            fsw    = MAXW("FFS+IntlOFS ", 12, "FileSystem", 10);
            sizew  = MAXW("1000.0 MB", 9, "Size", 4);
            bootw  = MAXW("* -128", 6, "Boot", 4);

            /* The Drive (partition name) column fills the slack between the
               fixed-width columns and the right edge of the listview, so long
               names get as much room as the window allows and stop overlapping
               the cylinder columns.  build_gadgets() re-runs on IDCMP_NEWSIZE,
               so widening the window widens this column.  Clamped to a sensible
               minimum (old fixed width) when the window is narrow; lv_render()
               additionally truncates names that still don't fit. */
            drive_min = MAXW("DH10    ", 8, "Drive", 5);
            avail = (UWORD)(inner_w - pad * 2);     /* listview gadget width   */
            /* minus frame margin and the listview's own vertical scroller
               (16 px in GadTools) - the Boot column used to end under it */
            avail = (avail > 8 + LV_SCROLLER_W)
                    ? (UWORD)(avail - 8 - LV_SCROLLER_W) : avail;
            fixed = (UWORD)(cx + markw + locylw + hicylw + fsw + sizew + bootw
                            + gap * 6 + 8);
            drivew = (avail > (UWORD)(fixed + drive_min))
                     ? (UWORD)(avail - fixed) : drive_min;

            lv_cols[LVCOL_MARK].x = cx;  lv_cols[LVCOL_MARK].w = markw;
            cx += markw + gap;

            lv_cols[LVCOL_DRIVE].x = cx; lv_cols[LVCOL_DRIVE].w = drivew;
            cx += drivew + gap;

            lv_cols[LVCOL_LOCYL].x = cx; lv_cols[LVCOL_LOCYL].w = locylw;
            cx += locylw + gap;

            lv_cols[LVCOL_HICYL].x = cx; lv_cols[LVCOL_HICYL].w = hicylw;
            cx += hicylw + gap;

            lv_cols[LVCOL_FS].x = cx;    lv_cols[LVCOL_FS].w = fsw;
            cx += fsw + gap;

            lv_cols[LVCOL_SIZE].x = cx;  lv_cols[LVCOL_SIZE].w = sizew;
            cx += sizew + gap + 8;

            lv_cols[LVCOL_BOOT].x = cx;  lv_cols[LVCOL_BOOT].w = bootw;
            {   /* button labels: text + a char each side + bevel */
                UWORD k;
                for (k = 0; k < 9; k++) {
                    const char *t = GS(btn_ids[k]);
                    bw[k] = (UWORD)(TextLength(&rp, t, (ULONG)strlen(t))
                                    + tf->tf_XSize * 2 + 6);
                }
                have_bw = TRUE;
                for (k = 0; k < 4; k++)
                    zbw[k] = (UWORD)(TextLength(&rp, zoom_lbl[k],
                                                (ULONG)strlen(zoom_lbl[k]))
                                     + tf->tf_XSize * 2 + 6);
                {   /* widest likely zoom text, e.g. "Zoom 9999.9x" */
                    char zs[32];
                    DP_SNPRINTF(zs, GS(MSG_PV_ZOOM_FMT), 9999UL, 9UL);
                    zlw = (UWORD)(TextLength(&rp, zs, (ULONG)strlen(zs))
                                  + tf->tf_XSize);
                }
                /* CHECKBOX_KIND is a fixed 26-px image with the label to its
                   right: box + gap + text + margin. */
                {
                    const char *t = GS(MSG_PV_CHK_LASTDISK);
                    cbw_disk = (UWORD)(26 + 8 + TextLength(&rp, t, (ULONG)strlen(t)) + 6);
                    t = GS(MSG_PV_CHK_LASTLUN);
                    cbw_lun  = (UWORD)(26 + 8 + TextLength(&rp, t, (ULONG)strlen(t)) + 6);
                }
            }

#undef MAXW
            CloseFont(tf);
        }
    }

    /* Set up the render hook - lv_render() captures a0/a1/a2 via
       register-variable declarations at function entry */
    lv_hook.h_Entry    = (HOOKFUNC)lv_render;
    lv_hook.h_SubEntry = NULL;
    lv_hook.h_Data     = NULL;

    /* When the labels do not fit one row at this width, use two rows
       instead of squeezing the text (bare 640-px ADF boot). */
    if (have_bw) {
        UWORD avail = (UWORD)(inner_w - pad * 2 - pad * (nbtn - 1)), sum = 0, k;
        for (k = 0; k < nbtn; k++) sum += bw[b0 + k];
        if (sum > avail) {
            btn_rows = 2;
            btn_y = (UWORD)(win_h - bor_b - pad - btn_h * 2 - pad);
            lv_h  = (btn_y > lv_top + pad + row_h * 2)
                    ? (btn_y - pad - lv_top) : row_h * 2;
            lv_h  = (lv_h / row_h) * row_h;
        }
    }

    gctx = CreateContext(&glist);
    if (!gctx) return FALSE;

    memset(&ng, 0, sizeof(ng));
    ng.ng_VisualInfo = vi;
    ng.ng_TextAttr   = font_ta;

    /* Partition listview - render hook draws columns at computed pixel positions */
    {
        struct TagItem lt[] = {
            { GTLV_Labels,   (IPTR)&part_list  },
            { GUI_LV_SELTAG(&lv_hook) },
            { TAG_DONE, 0 }
        };
        ng.ng_LeftEdge   = bor_l + pad;
        ng.ng_TopEdge    = (WORD)lv_top;
        ng.ng_Width      = inner_w - pad * 2;
        ng.ng_Height     = lv_h;
        ng.ng_GadgetText = NULL;
        ng.ng_GadgetID   = GID_PARTLIST;
        ng.ng_Flags      = 0;
        lv = CreateGadgetA(LISTVIEW_KIND, gctx, &ng, lt);
        if (!lv) { FreeGadgets(glist); return FALSE; }
    }
    prev = lv;

    /* Button row: each button as wide as its label when all of them fit,
       with the slack shared out; equal shares only as the fallback.  Two
       rows: 4 + 4, or 5 + 4 with Quick Setup. */
    {
        UWORD per_row = (btn_rows == 2) ? (UWORD)((nbtn + 1) / 2) : nbtn;
        UWORD avail   = 0, equal = 0;
        UWORD k;
        ng.ng_Height = btn_h;
        for (k = 0; k < nbtn; k++) {
            UWORD col = k % per_row, rowi = k / per_row;
            UWORD w;
            if (col == 0) {
                /* start of a row: measured widths + shared slack if they fit */
                UWORD cnt = (UWORD)((nbtn - k < per_row) ? nbtn - k : per_row);
                UWORD sum = 0, j;
                avail = (UWORD)(inner_w - pad * 2 - pad * (cnt - 1));
                equal = avail / cnt;
                if (have_bw) for (j = 0; j < cnt; j++) sum += bw[b0 + k + j];
                row_fit   = (BOOL)(have_bw && sum <= avail);
                row_slack = row_fit ? (UWORD)((avail - sum) / cnt) : 0;
                row_x     = (UWORD)(bor_l + pad);
            }
            w = row_fit ? (UWORD)(bw[b0 + k] + row_slack) : equal;
            ng.ng_LeftEdge   = (WORD)row_x;
            ng.ng_TopEdge    = (WORD)(btn_y + rowi * (btn_h + pad));
            ng.ng_Width      = w;
            ng.ng_GadgetText = GS(btn_ids[b0 + k]);
            ng.ng_GadgetID   = btn_gids[b0 + k];
            prev = CreateGadgetA(BUTTON_KIND, prev, &ng, bt);
            if (!prev) { FreeGadgets(glist); return FALSE; }
            row_x += w + pad;
        }
    }

    /* Last Disk / Last LUN checkboxes - right-aligned on info line 3 */
    {
        struct TagItem cbt[] = { { GTCB_Checked, 0 }, { TAG_DONE, 0 } };
        /* cbw must match the formula used in draw_info for the clip margin */
        WORD  chk_y = (WORD)(bor_t + pad + (WORD)(font_h + 2) * 2);
        UWORD chk_h = (UWORD)(font_h + 2);
        WORD  cb_right = (WORD)(bor_l + inner_w - pad); /* right edge of iw */

        cbt[0].ti_Data = (rdb_flags & RDBFF_LAST) ? 1UL : 0UL;
        ng.ng_LeftEdge   = cb_right - (WORD)(cbw_lun + pad + cbw_disk);
        ng.ng_TopEdge    = chk_y;
        ng.ng_Width      = 26;
        ng.ng_Height     = chk_h;
        ng.ng_GadgetText = GS(MSG_PV_CHK_LASTDISK);
        ng.ng_GadgetID   = GID_LASTDISK;
        ng.ng_Flags      = PLACETEXT_RIGHT;
        ldisk = CreateGadgetA(CHECKBOX_KIND, prev, &ng, cbt);
        if (!ldisk) { FreeGadgets(glist); return FALSE; }
        prev = ldisk;

        cbt[0].ti_Data = (rdb_flags & RDBFF_LASTLUN) ? 1UL : 0UL;
        ng.ng_LeftEdge   = cb_right - (WORD)cbw_lun;
        ng.ng_TopEdge    = chk_y;
        ng.ng_Width      = 26;
        ng.ng_Height     = chk_h;
        ng.ng_GadgetText = GS(MSG_PV_CHK_LASTLUN);
        ng.ng_GadgetID   = GID_LASTLUN;
        ng.ng_Flags      = PLACETEXT_RIGHT;
        llun = CreateGadgetA(CHECKBOX_KIND, prev, &ng, cbt);
        if (!llun) { FreeGadgets(glist); return FALSE; }
        prev = llun;
    }

    /* Zoom row: buttons right-aligned, the pan scroller fills the rest.
       sync_zoom_scroller() sets the real Top/Total/Visible after AddGList. */
    {
        struct TagItem st[] = {
            { GTSC_Top,     0 },
            { GTSC_Total,   1 },
            { GTSC_Visible, 1 },
            { GTSC_Arrows,  (ULONG)(font_h + 6) },
            { PGA_Freedom,  LORIENT_HORIZ },
            { GA_RelVerify, TRUE },
            { GA_Immediate, TRUE },
            { TAG_DONE, 0 }
        };
        WORD  left  = (WORD)(bor_l + pad);
        WORD  x     = (WORD)(bor_l + inner_w - pad);
        WORD  sc_w;
        UWORD k;

        ng.ng_TopEdge    = zoom_y;
        ng.ng_Height     = btn_h;
        ng.ng_Flags      = 0;
        for (k = 0; k < 4; k++) x -= (WORD)(zbw[k] + pad);
        x -= (WORD)(zlw + pad);                   /* zoom factor label */
        if (x - left < 40) {                      /* narrow: drop the label */
            x += (WORD)(zlw + pad);
            zlw = 0;
        }
        sc_w = (WORD)(x - left);
        if (sc_w < 40) sc_w = 40;

        ng.ng_LeftEdge   = left;
        ng.ng_Width      = (UWORD)sc_w;
        ng.ng_GadgetText = NULL;
        ng.ng_GadgetID   = GID_ZOOMSCROLL;
        zsc = CreateGadgetA(SCROLLER_KIND, prev, &ng, st);
        if (!zsc) { FreeGadgets(glist); return FALSE; }
        prev = zsc;

        /* Label box between scroller and buttons, drawn by draw_zoom_label() */
        s_zl_x = (WORD)(left + sc_w + pad);
        s_zl_y = zoom_y;
        s_zl_w = zlw;
        s_zl_h = btn_h;

        x = (WORD)(s_zl_x + (zlw ? zlw + pad : 0));
        for (k = 0; k < 4; k++) {
            ng.ng_LeftEdge   = x;
            ng.ng_Width      = zbw[k];
            ng.ng_GadgetText = (UBYTE *)zoom_lbl[k];
            ng.ng_GadgetID   = zoom_gids[k];
            prev = CreateGadgetA(BUTTON_KIND, prev, &ng, bt);
            if (!prev) { FreeGadgets(glist); return FALSE; }
            x += (WORD)(zbw[k] + pad);
        }
    }

    *out_glist        = glist;
    *out_lv_gad       = lv;
    *out_lastdisk_gad = ldisk;
    *out_lastlun_gad  = llun;
    *out_zoom_gad     = zsc;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* partview_run                                                         */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* Advanced menu - Backup / Restore RDB block                          */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */

static struct NewMenu partview_menu_def[] = {
    /* Menu 0 - application */
    { NM_TITLE, AMIPART_VERTITLE,        NULL,         0, 0, NULL },
    { NM_ITEM,  "About...",              NULL,         0, 0, NULL },  /* ITEM 0 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 1 */
    { NM_ITEM,  "Undo All Changes...",   "Z",          0, 0, NULL },  /* ITEM 2 */
    /* Menu 1 - Advanced: backup / restore operations */
    { NM_TITLE, "Advanced",              NULL,         0, 0, NULL },
    { NM_ITEM,  "Backup RDB Block",      NULL,         0, 0, NULL },  /* ITEM 0 */
    { NM_ITEM,  "Restore RDB Block",     NULL,         0, 0, NULL },  /* ITEM 1 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 2 */
    { NM_ITEM,  "Extended Backup...",    NULL,         0, 0, NULL },  /* ITEM 3 */
    { NM_ITEM,  "Extended Restore...",   NULL,         0, 0, NULL },  /* ITEM 4 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 5 */
    { NM_ITEM,  "Verify RDB Block...",   NULL,         0, 0, NULL },  /* ITEM 6 */
    { NM_ITEM,  "Verify Extended...",    NULL,         0, 0, NULL },  /* ITEM 7 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 8 */
    { NM_ITEM,  "RDB Integrity Check",   NULL,         0, 0, NULL },  /* ITEM 9 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 10 */
    { NM_ITEM,  "Dump Disk to Image...", NULL,         0, 0, NULL },  /* ITEM 11 */
    { NM_ITEM,  "Restore Image to Disk...",NULL,       0, 0, NULL },  /* ITEM 12 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 13 */
    { NM_ITEM,  "Export MountList...",   NULL,         0, 0, NULL },  /* ITEM 14 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 15 */
    { NM_ITEM,  "Zero Partition...",     NULL,         0, 0, NULL },  /* ITEM 16 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 17 */
    { NM_ITEM,  "Add MBR Partition...", NULL,         0, 0, NULL },  /* ITEM 18 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 19 */
    { NM_ITEM,  "Copy Whole Disk to Another Disk...", NULL, 0, 0, NULL },  /* ITEM 20 */
    { NM_ITEM,  "Copy Partition to Another Disk...",  NULL, 0, 0, NULL },  /* ITEM 21 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 22 */
    { NM_ITEM,  "Shrink Report...",      NULL,         0, 0, NULL },  /* ITEM 23 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 24 */
    { NM_ITEM,  "Dump Partition to File...",   NULL,   0, 0, NULL },  /* ITEM 25 */
    { NM_ITEM,  "Restore Partition from File...", NULL, 0, 0, NULL }, /* ITEM 26 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 27 */
    { NM_ITEM,  "Clear RDB and MBR...",  NULL,         0, 0, NULL },  /* ITEM 28 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 29 */
    { NM_ITEM,  "Rescue Lost Partitions...", NULL,     0, 0, NULL },  /* ITEM 30 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 31 */
    { NM_ITEM,  "List in PC Table (MBR)...", NULL,     0, 0, NULL },  /* ITEM 32 */
    /* Menu 2 - Health: disk diagnostics */
    { NM_TITLE, "Health",                NULL,         0, 0, NULL },
    { NM_ITEM,  "SMART Status",          NULL,         0, 0, NULL },  /* ITEM 0 */
    { NM_ITEM,  "Bad Block Scan...",     NULL,         0, 0, NULL },  /* ITEM 1 */
    /* Menu 3 - Debug: low-level inspection tools */
    { NM_TITLE, "Debug",                 NULL,         0, 0, NULL },
    { NM_ITEM,  "View RDB Block",        NULL,         0, 0, NULL },  /* ITEM 0 */
    { NM_ITEM,  "Raw Block Scan...",     NULL,         0, 0, NULL },  /* ITEM 1 */
    { NM_ITEM,  "Hex Dump Blocks...",    NULL,         0, 0, NULL },  /* ITEM 2 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 3 */
    { NM_ITEM,  "Raw Disk Read...",      NULL,         0, 0, NULL },  /* ITEM 4 */
    { NM_ITEM,  NM_BARLABEL,             NULL,         0, 0, NULL },  /* ITEM 5 */
    { NM_ITEM,  "Check FFS Root...",     NULL,         0, 0, NULL },  /* ITEM 6 */
    { NM_END,   NULL,                    NULL,         0, 0, NULL },
};

/* Replace the built-in English nm_Label strings above with their localized
   forms before the menu is created.  NM_TITLE for menu 0 keeps AMIPART_VERTITLE
   (a version constant); NM_BARLABEL separators and the NM_END terminator are
   left alone.  The message ids are listed in the same order as the table. */
static void localize_partview_menu(void)
{
    static const LONG ids[] = {
        -1,                          /* AMIPART_VERTITLE (menu 0 title)   */
        MSG_PV_MENU_ABOUT,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_UNDO,
        MSG_PV_MENU_ADVANCED,
        MSG_PV_MENU_BACKUP_RDB,
        MSG_PV_MENU_RESTORE_RDB,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_EXT_BACKUP,
        MSG_PV_MENU_EXT_RESTORE,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_VERIFY_RDB,
        MSG_PV_MENU_VERIFY_EXT,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_INTEGRITY,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_DUMP_IMAGE,
        MSG_PV_MENU_RESTORE_IMAGE,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_EXPORT_ML,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_ZERO_PART,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_MBR_ADD,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_COPY_WHOLE_DISK,
        MSG_PV_MENU_COPY_PARTITION,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_SHRINKINFO,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_DUMP_PART,
        MSG_PV_MENU_RESTORE_PART,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_CLEAR_RDB,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_RESCUE,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_MBRSHARE,
        MSG_PV_MENU_HEALTH,
        MSG_PV_MENU_SMART,
        MSG_PV_MENU_BADBLOCK,
        MSG_PV_MENU_DEBUG,
        MSG_PV_MENU_VIEW_RDB,
        MSG_PV_MENU_RAW_SCAN,
        MSG_PV_MENU_HEX_DUMP,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_RAW_READ,
        -1,                          /* NM_BARLABEL */
        MSG_PV_MENU_CHECK_FFS,
    };
    UWORD i;
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
        if (ids[i] >= 0)
            partview_menu_def[i].nm_Label = GS(ids[i]);
}

/* ------------------------------------------------------------------ */
/* format_pending_partitions - after a successful RDB write, quick-format */
/* any newly created partition the user opted to format (want_format).    */
/* left mounted so no reboot is needed.  Reports the outcome once.        */
/* Returns TRUE if any pending partition could NOT be mounted live (format  */
/* skipped or failed) - the caller should then still require a reboot.      */
/* ------------------------------------------------------------------ */
#define PV_FMT_NOTE_MAX 6   /* more formats than this: one line each */
static BOOL format_pending_partitions(struct Window *win, struct BlockDev *bd,
                                      struct RDBInfo *rdb)
{
    /* Static: one line (or two, with the formatter's note) per partition.
       The old 512-byte stack buffer held three OS-formatted PFS3 entries,
       so the fourth was formatted but never listed (issue #18). */
    static char report[6144];
    ULONG rlen = 0;
    UWORD i, pending = 0;
    int   any  = 0;
    BOOL  need_reboot = FALSE;
    BOOL  cut  = FALSE;

    /* Many partitions at once: leave out the per-partition note so the
       requester still fits a 200-line screen. */
    for (i = 0; i < rdb->num_parts; i++)
        if (rdb->parts[i].want_format && rdb->parts[i].volume_name[0] != '\0')
            pending++;

    report[0] = '\0';
    for (i = 0; i < rdb->num_parts; i++) {
        struct PartInfo *pi = &rdb->parts[i];
        char line[240];

        if (!pi->want_format || pi->volume_name[0] == '\0') continue;
        any = 1;

        {
            /* Internal formatter by default, OS formatter when the "OS
               format" checkbox was set (see nativefmt.h). */
            char err[200], mounted[40], note[240];
            if (bd && Format_Partition(bd, rdb, pi, pi->format_safe != 0, mounted,
                                       err, sizeof(err), note, sizeof(note))) {
                ULONG ll;
                DP_SNPRINTF(line, GS(MSG_PV_FMT_FORMATTED),
                        mounted[0] ? mounted : pi->drive_name, pi->volume_name);
                if (note[0] && pending <= PV_FMT_NOTE_MAX) {
                    ll = strlen(line);
                    snprintf(line + ll, sizeof(line) - ll, "%s\n", note);
                }
                if (!mounted[0]) need_reboot = TRUE;   /* in the RDB, not mounted */
            } else {
                DP_SNPRINTF(line, GS(MSG_PV_FMT_FAILED), pi->drive_name,
                            bd ? err : "no device");
                need_reboot = TRUE;   /* not mounted - reboot to pick it up */
            }
        }
        if (rlen + strlen(line) < sizeof(report) - 5)
            rlen += (ULONG)sprintf(report + rlen, "%s", line);
        else if (!cut) {
            /* never drop entries silently */
            rlen += (ULONG)sprintf(report + rlen, "...\n");
            cut = TRUE;
        }
        pi->want_format = 0;   /* handled - don't retry on the next write */
    }

    if (any) {
        struct EasyStruct es;
        es.es_StructSize   = sizeof(es);
        es.es_Flags        = 0;
        es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
        es.es_TextFormat   = (UBYTE *)"%s";   /* names may contain '%' */
        es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequest(win, &es, NULL, (IPTR)report);
    }
    return need_reboot;
}

/* Redraw all gadgets (incl. the bottom button row) - call after an operation
   opened sub-windows/requesters over the main window. */
static void refresh_all_gadgets(struct Window *win, struct Gadget *glist)
{
    if (glist) {
        RefreshGList(glist, win, NULL, -1);
        GT_RefreshWindow(win, NULL);
    }
}

/* Device name for the title bar.  An image target is "FILE:<path>" and the
   path can be 255 chars, so shorten long names in the middle ("FILE:Work:Em...
   /Disk.hdf") - the title buffers are fixed-size statics. */
#define PV_TITLE_DEV_MAX 44
static const char *pv_title_devname(const char *devname, char *out, ULONG outsz)
{
    ULONG len = (ULONG)strlen(devname);
    ULONG head, tail;
    if (len < outsz && len <= PV_TITLE_DEV_MAX) return devname;
    if (outsz < 8) { out[0] = '\0'; return out; }
    head = (outsz - 4) / 2;            /* room for "..." + NUL */
    tail = outsz - 4 - head;
    memcpy(out, devname, head);
    memcpy(out + head, "...", 3);
    memcpy(out + head + 3, devname + len - tail, tail);
    out[head + 3 + tail] = '\0';
    return out;
}

/* Update the window titlebar to flag unsaved (pending-write) changes. */
static void set_title_dirty(struct Window *win, const char *devname, ULONG unit,
                            BOOL dirty)
{
    static char t[160];
    char dn[PV_TITLE_DEV_MAX + 1];
    int n = DP_SNPRINTF(t, "%s", AMIPART_VERTITLE);
    snprintf(t + n, sizeof(t) - (size_t)n, GS(MSG_PV_TITLE_UNIT_FMT),
             pv_title_devname(devname, dn, sizeof(dn)), (unsigned long)unit,
             dirty ? GS(MSG_PV_TITLE_UNSAVED) : "");
    SetWindowTitles(win, (UBYTE *)t, (UBYTE *)~0UL);  /* leave screen title */
}

/* RDB_Write progress hook: shows "Writing/Verifying block N/M" in the
   titlebar while a write is in progress. Installed for the lifetime of the
   window (see partview_run) so a long ADDFS write - which can touch well
   over a hundred LSEG blocks on real hardware - is visible rather than
   looking like a hang, and so the last block shown pinpoints a stall. */
static BOOL s_title_progress;   /* the titlebar shows write progress: put
                                   the normal title back after the action */
static void write_progress_title(void *ud, ULONG done, ULONG total,
                                 const char *phase)
{
    struct Window *win = (struct Window *)ud;
    static char t[96];
    DP_SNPRINTF(t, "%s block %lu/%lu...", phase,
                (unsigned long)done, (unsigned long)total);
    SetWindowTitles(win, (UBYTE *)t, (UBYTE *)~0UL);
    s_title_progress = TRUE;
}

/* Case-insensitive equality for drive names. */
static BOOL name_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return FALSE;
    }
    return (*a == '\0' && *b == '\0');
}

/* ------------------------------------------------------------------ */
/* unmount_deleted_partitions - after a successful RDB write, unmount any   */
/* partition deleted this session so the change takes effect without a      */
/* reboot.  Call it BEFORE format_pending_partitions: a new partition must  */
/* not be formatted or mounted while the handler of a deleted one is still  */
/* alive on its blocks.  The device is found by the blocks the deleted      */
/* partition had, so re-using its name for a new partition changes nothing; */
/* a name that was not re-used is unmounted by name as well.  Returns TRUE  */
/* if any device could not be unmounted (in use) - the caller should still  */
/* require a reboot (and the formatters refuse those blocks themselves).    */
/* ------------------------------------------------------------------ */
static BOOL unmount_deleted_partitions(struct Window *win, struct BlockDev *bd, struct RDBInfo *rdb)
{
    static char report[2048];   /* one line per deleted partition */
    ULONG rlen = 0;
    UWORD i, k;
    int   any = 0;
    BOOL  need_reboot = FALSE;
    BOOL  cut = FALSE;

#ifdef AMIPART_HOST
    /* Nothing from this disk is mounted on the host: no report. */
    (void)win; (void)bd; (void)rdb; (void)i; (void)k; (void)any; (void)rlen; (void)report; (void)cut;
    s_unmount_count = 0;
    if (!need_reboot) return FALSE;
#endif
    report[0] = '\0';
    for (i = 0; i < s_unmount_count; i++) {
        const char *nm = s_unmount_names[i];
        char  line[200], err[96], who[48];
        BOOL  re_added = FALSE, ok;

        if (!nm[0]) continue;
        for (k = 0; k < rdb->num_parts; k++)
            if (name_eq_ci(rdb->parts[k].drive_name, nm)) { re_added = TRUE; break; }

        any = 1;
        err[0] = '\0';
        /* By the blocks it had - whatever it is mounted as, and whether or
           not the name is in use again.  Then by name (device+unit
           qualified: a same-named DH0 on another disk is left alone), unless
           a partition of the new table carries that name now. */
        ok = TRUE;
        if (s_unmount_last[i] >= s_unmount_first[i])
            ok = TakeRangeOfflineWhy(bd, s_unmount_first[i], s_unmount_last[i],
                                     who, sizeof(who), err, sizeof(err));
        if (ok && !re_added)
            ok = UnmountPartition(bd, nm, NULL, NULL, err, sizeof(err));
        if (ok) {
            DP_SNPRINTF(line, GS(MSG_PV_UNMOUNTED), nm);
        } else {
            DP_SNPRINTF(line, GS(MSG_PV_STILL_MOUNTED), nm, err);
            need_reboot = TRUE;
        }
        if (rlen + strlen(line) < sizeof(report) - 5)
            rlen += (ULONG)sprintf(report + rlen, "%s", line);
        else if (!cut) {
            /* never drop entries silently */
            rlen += (ULONG)sprintf(report + rlen, "...\n");
            cut = TRUE;
        }
    }
    s_unmount_count = 0;

    if (any) {
        struct EasyStruct es;
        es.es_StructSize   = sizeof(es);
        es.es_Flags        = 0;
        es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
        es.es_TextFormat   = (UBYTE *)"%s";   /* names may contain '%' */
        es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequest(win, &es, NULL, (IPTR)report);
    }
    return need_reboot;
}

/* ------------------------------------------------------------------ */
/* load_window_geom - read a "WINDOW=left/top/width/height" tooltype   */
/* from the program's own Workbench icon, if launched from Workbench   */
/* and the tooltype is present and well-formed.  Read-only - the user  */
/* sets this by hand via the icon's Information window (same as        */
/* NOWARNING).  Returns FALSE (geometry untouched) on any failure.     */
/* ------------------------------------------------------------------ */
static BOOL load_window_geom(WORD *x, WORD *y, UWORD *w, UWORD *h)
{
    struct DiskObject *dobj;
    BPTR    prev_dir;
    STRPTR  val;
    char   *p, *end;
    long    vals[4];
    int     i;

    if (!IconBase || !AmiPart_WBStartup || AmiPart_WBStartup->sm_NumArgs < 1)
        return FALSE;

    {
        struct WBArg *wa = &AmiPart_WBStartup->sm_ArgList[0];
        prev_dir = CurrentDir(wa->wa_Lock);
        dobj = GetDiskObject((STRPTR)wa->wa_Name);
        CurrentDir(prev_dir);
    }
    if (!dobj) return FALSE;

    val = FindToolType((STRPTR *)dobj->do_ToolTypes, (STRPTR)"WINDOW");
    if (!val) { FreeDiskObject(dobj); return FALSE; }

    p = (char *)val;
    for (i = 0; i < 4; i++) {
        vals[i] = strtol(p, &end, 10);
        if (end == p) break;
        p = end;
        if (*p == '/') p++;
    }
    FreeDiskObject(dobj);
    if (i < 4) return FALSE;

    *x = (WORD)vals[0];
    *y = (WORD)vals[1];
    *w = (UWORD)vals[2];
    *h = (UWORD)vals[3];
    return TRUE;
}

/* quick_double_click() / LIST_DBLCLICK_MAX_US now live in guilv.h/guilv.c,
   shared with main.c's device-select and unit-select windows. */

/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* check_ffs_root - show what FFS would find at the expected root      */
/* block position for the selected partition.  Useful post-reboot to   */
/* verify the grown filesystem structure is intact on disk.            */
/* RDB_Write went through, but had to let go of the bad-block list
   (rdb.h last_write_badb_lost): say so, once. */
static void pv_badb_lost_note(struct Window *win, struct BlockDev *bd)
{
    struct EasyStruct es;
    static char body[200];
    if (!bd || !bd->last_write_badb_lost) return;
    DP_SNPRINTF(body, GS(MSG_PV_BADB_LOST_BODY_FMT),
                (unsigned long)bd->last_write_badb_lost);
    bd->last_write_badb_lost = 0;
    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
    es.es_TextFormat   = (UBYTE *)"%s";
    es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
    EasyRequest(win, &es, NULL, (IPTR)body);
}

/* The partition table as RDB_Write would put it on disk is the one the user
   sees: write it, say why when it is refused or fails, then run the steps
   that follow a successful write (unmount deleted partitions, format new
   ones, offer to erase a foreign MBR, offer the reboot).  The Write button
   and the Write answer of the Back / Close "unsaved changes" requesters all
   come here.  ask: show the Write / Cancel confirmation first (the Write
   button); without it the confirmation is still shown when the write can
   cost data.  Returns TRUE when the table was written. */
static char wfmt[512];   /* formatted write-fail message - static: off stack */
static BOOL s_fs_ahead;  /* see partview_internal.h pv_rdb_result */

static BOOL pv_do_write(struct Window *win, struct BlockDev *bd,
                        struct RDBInfo *rdb, BOOL ask,
                        BOOL *dirty, BOOL *needs_reboot)
{
    struct EasyStruct es;
    BOOL write_ok;
    BOOL keeps = (BOOL)(bd && RDB_WriteKeepsData(bd, rdb));

    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
    if (s_fs_ahead) {
        /* A resize or move is already on the disk and only the table is
           missing: NOT writing is what loses data here.  No "all data may
           be lost" - that warning would talk the user out of the one thing
           that saves the partition.  pv_exit_ok has asked already; the
           Write button asks with a text that says what is going on. */
        if (ask) {
            es.es_TextFormat   = (UBYTE *)GS(MSG_PV_WRITE_FS_AHEAD_BODY);
            es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_WRITE_CANCEL);
            if (EasyRequest(win, &es, NULL) != 1) return FALSE;
        }
    } else if ((ask || !keeps) && !s_write_noconfirm) {
        /* Only warn about data loss when the new table really differs
           from the one on the disk in a way that can cost data - not for
           a Last Disk / Last LUN toggle, a rename, a new partition in
           free space ... */
        es.es_TextFormat   = (UBYTE *)GS(keeps ? MSG_PV_WRITE_CONFIRM_SAFE_BODY
                                               : MSG_PV_WRITE_CONFIRM_BODY);
        es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_WRITE_CANCEL);
        if (EasyRequest(win, &es, NULL) != 1) return FALSE;
    }

    write_ok = (bd != NULL) && RDB_Write(bd, rdb);

    if (!write_ok && bd && bd->last_write_refused_trunc) {
        /* refused: damaged chain not acknowledged */
        es.es_TextFormat   = (UBYTE *)GS(RDB_IS_DRIVEINIT(rdb)
                                         ? MSG_PV_DRIVEINIT_REFUSED_BODY
                                         : MSG_PV_TRUNC_REFUSED_BODY);
        es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequest(win, &es, NULL);
    } else if (!write_ok && bd && bd->last_io_err == 0 &&
               bd->last_write_fail != RDBW_OVERFLOW) {
        /* Refused before any block was written: say why instead
           of the old catch-all "metadata overflow" (issue #14/3). */
        char why[200];
        switch (bd->last_write_fail) {
        case RDBW_INVALID: strncpy(why, GS(MSG_RDBW_INVALID), sizeof(why)-1); break;
        case RDBW_COUNTS:  strncpy(why, GS(MSG_RDBW_COUNTS),  sizeof(why)-1); break;
        case RDBW_NOMEM:   strncpy(why, GS(MSG_RDBW_NOMEM),   sizeof(why)-1); break;
        case RDBW_RANGE: {
            const struct PartInfo *rp = &rdb->parts[bd->last_write_fail_part];
            DP_SNPRINTF(why, GS(MSG_RDBW_RANGE_FMT), rp->drive_name,
                (unsigned long)rp->low_cyl, (unsigned long)rp->high_cyl,
                (unsigned long)rdb->lo_cyl, (unsigned long)rdb->hi_cyl);
            break; }
        case RDBW_OVERLAP:
            DP_SNPRINTF(why, GS(MSG_RDBW_OVERLAP_FMT),
                rdb->parts[bd->last_write_fail_part].drive_name,
                rdb->parts[bd->last_write_fail_part2].drive_name);
            break;
        case RDBW_MIRROR:
            RDB_MirrorFailText(bd, rdb, why, sizeof(why));
            break;
        default:           strncpy(why, GS(MSG_RDBW_UNKNOWN), sizeof(why)-1); break;
        }
        why[sizeof(why)-1] = '\0';
        DP_SNPRINTF(wfmt, GS(MSG_PV_WRITE_REFUSED_FMT), why);
        es.es_TextFormat = (UBYTE *)"%s";
        es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequest(win, &es, NULL, (IPTR)wfmt);
    } else if (!write_ok && bd && bd->last_io_err == 0 &&
               bd->last_overflow_mbr) {
        /* The RDB's blocks would run into a PC partition:
           a larger reserved area does not help here. */
        DP_SNPRINTF(wfmt, GS(MSG_PV_OVERFLOW_MBR_FMT),
            (unsigned long)bd->last_overflow_need,
            (unsigned long)bd->last_overflow_mbr,
            (unsigned long)bd->last_overflow_avail);
        es.es_TextFormat = (UBYTE *)"%s";
        es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequest(win, &es, NULL, (IPTR)wfmt);
    } else if (!write_ok && bd && bd->last_io_err == 0) {
        /* Metadata overflow - try to offer a lo_cyl increase */
        ULONG blks_per_cyl = rdb->heads * rdb->sectors;
        ULONG new_lo       = (blks_per_cyl > 0)
            ? (bd->last_overflow_need + blks_per_cyl - 1) / blks_per_cyl
            : 0;
        WORD  blk_part     = -1;
        UWORD j;

        for (j = 0; j < rdb->num_parts; j++) {
            if (new_lo > 0 && rdb->parts[j].low_cyl < new_lo) {
                blk_part = (WORD)j; break;
            }
        }

        if (new_lo > rdb->lo_cyl && blk_part < 0) {
            /* Safe: no partition starts inside the new reserved area */
            DP_SNPRINTF(wfmt, GS(MSG_PV_OVERFLOW_INCREASE_BODY),
                (unsigned long)bd->last_overflow_need,
                (unsigned long)bd->last_overflow_avail,
                (unsigned long)rdb->lo_cyl,
                (unsigned long)blks_per_cyl,
                (unsigned long)new_lo);
            es.es_TextFormat = (UBYTE *)"%s";
            es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_OVERFLOW_INCREASE_GADGETS);
            if (EasyRequest(win, &es, NULL, (IPTR)wfmt) == 1) {
                rdb->lo_cyl = new_lo;
                *dirty      = TRUE;
                write_ok    = RDB_Write(bd, rdb);
                if (!write_ok) {
                    DP_SNPRINTF(wfmt, GS(MSG_PV_WRITE_FAILED_LOCYL),
                        (int)bd->last_io_err);
                    es.es_TextFormat = (UBYTE *)"%s";
                    es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                    EasyRequest(win, &es, NULL, (IPTR)wfmt);
                }
            }
        } else if (blk_part >= 0) {
            /* A partition blocks the expansion */
            DP_SNPRINTF(wfmt, GS(MSG_PV_OVERFLOW_BLOCKED),
                (unsigned long)new_lo,
                rdb->parts[blk_part].drive_name,
                (unsigned long)rdb->parts[blk_part].low_cyl,
                rdb->parts[blk_part].drive_name,
                (unsigned long)new_lo);
            es.es_TextFormat = (UBYTE *)"%s";
            es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
            EasyRequest(win, &es, NULL, (IPTR)wfmt);
        } else {
            DP_SNPRINTF(wfmt, GS(MSG_PV_OVERFLOW_PLAIN),
                (unsigned long)bd->last_overflow_need,
                (unsigned long)bd->last_overflow_avail);
            es.es_TextFormat = (UBYTE *)"%s";
            es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
            EasyRequest(win, &es, NULL, (IPTR)wfmt);
        }
    } else if (!write_ok) {
        if (bd && bd->last_verify_fail == 2)
            DP_SNPRINTF(wfmt, GS(MSG_PV_VERIFY_FAIL_FMT),
                (unsigned long)bd->last_verify_block,
                (unsigned long)bd->last_verify_off,
                bd->last_wrote[0], bd->last_wrote[1],
                bd->last_wrote[2], bd->last_wrote[3],
                bd->last_read[0],  bd->last_read[1],
                bd->last_read[2],  bd->last_read[3]);
        else
            DP_SNPRINTF(wfmt, GS(MSG_PV_WRITE_FAILED_FMT),
                bd ? (int)bd->last_io_err : 0);
        es.es_TextFormat = (UBYTE *)"%s";
        es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequest(win, &es, NULL, (IPTR)wfmt);
    }

    if (write_ok) pv_badb_lost_note(win, bd);
    if (write_ok) {
        *dirty = FALSE;
        s_fs_ahead = FALSE;
        /* deleted ones first: see unmount_deleted_partitions */
        if (unmount_deleted_partitions(win, bd, rdb))
            *needs_reboot = TRUE;
        if (format_pending_partitions(win, bd, rdb))
            *needs_reboot = TRUE;
        /* Only offer to erase an MBR that we didn't put there
           ourselves (s_mbr->valid means we wrote/read it).
           A FAT superfloppy (boot sector, no partition
           table) gets its own honest wording. */
        if (!(s_mbr && s_mbr->valid) && BlockDev_HasMBR(bd)) {
            es.es_TextFormat = (UBYTE *)
                ((s_mbr && s_mbr->superfloppy)
                 ? GS(MSG_PV_FAT_FOUND_BODY)
                 : GS(MSG_PV_MBR_FOUND_BODY));
            es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_MBR_ERASE_KEEP);
            if (EasyRequest(win, &es, NULL) == 1)
                BlockDev_EraseMBR(bd);
        }
        if (*needs_reboot) {
            offer_reboot(win, GS(MSG_PV_REBOOT_WRITTEN));
            *needs_reboot = FALSE;
        }
    }
    return write_ok;
}

/* ------------------------------------------------------------------ */
/* After Edit changed a partition, offer the matching filesystem grow or
   shrink - only when its start stayed put.  A moved start means the
   filesystem is no longer where the partition begins, so there is nothing
   left to resize (and resizing would write at the wrong place). */
static int offer_resize_after_edit(struct Window *win, struct BlockDev *bd,
                                   struct RDBInfo *rdb, struct PartInfo *pi,
                                   ULONG old_lo, ULONG old_hi)
{
    int g;
    if (pi->low_cyl != old_lo) return GROW_NONE;
    /* Created this session and not written yet: there is no filesystem on
       disk to grow or shrink - the new size is simply the size it will be
       created with. */
    if (pi->is_new) return GROW_NONE;
    g = offer_ffs_grow(win, bd, rdb, pi, old_hi);
    if (g == GROW_NONE) g = offer_pfs_grow(win, bd, rdb, pi, old_hi);
    if (g == GROW_NONE) g = offer_sfs_grow(win, bd, rdb, pi, old_hi);
    if (g == GROW_NONE) g = offer_shrink(win, bd, rdb, pi, old_lo, old_hi);
    return g;
}

/* Edit changed a partition that is on the disk: does the running system
   need a reboot for it?  Bootable, Automount and Boot Priority are only
   read at boot, so nothing is out of date until then.  The rest is what a
   mounted partition was set up with. */
static BOOL pv_edit_needs_reboot(const struct PartInfo *a, const struct PartInfo *b)
{
    const ULONG boot_only = 1UL | 2UL;    /* PBFF_BOOTABLE | PBFF_NOMOUNT */

    return (BOOL)(strcmp(a->drive_name, b->drive_name) != 0 ||
                  a->low_cyl           != b->low_cyl           ||
                  a->high_cyl          != b->high_cyl          ||
                  a->heads             != b->heads             ||
                  a->sectors           != b->sectors           ||
                  a->block_size        != b->block_size        ||
                  a->sectors_per_block != b->sectors_per_block ||
                  a->dos_type          != b->dos_type          ||
                  a->reserved_blks     != b->reserved_blks     ||
                  a->interleave        != b->interleave        ||
                  a->max_transfer      != b->max_transfer      ||
                  a->mask              != b->mask              ||
                  a->num_buffer        != b->num_buffer        ||
                  a->buf_mem_type      != b->buf_mem_type      ||
                  a->boot_blocks       != b->boot_blocks       ||
                  a->baud              != b->baud              ||
                  a->control           != b->control           ||
                  a->dev_flags         != b->dev_flags         ||
                  (a->flags & ~boot_only) != (b->flags & ~boot_only));
}

/* OK in the Edit dialog (button or double-click); old = before the edit. */
static void pv_part_edited(struct Window *win, struct BlockDev *bd,
                           struct RDBInfo *rdb, struct PartInfo *pi,
                           const struct PartInfo *old, struct Gadget *glist,
                           BOOL *dirty, BOOL *needs_reboot)
{
    int g = offer_resize_after_edit(win, bd, rdb, pi, old->low_cyl, old->high_cyl);

    *dirty = TRUE;
    if (pi->is_new) {
        /* not written yet, so not mounted: mounts live only if it will be
           formatted */
        if (!pi->want_format) *needs_reboot = TRUE;
    } else if (g != GROW_REMOUNTED && g != GROW_ABORTED &&
               pv_edit_needs_reboot(old, pi)) {
        /* a clean FFS grow remounts live */
        *needs_reboot = TRUE;
    }
    if (g != GROW_NONE) refresh_all_gadgets(win, glist);
}

/* Opening a disk: warn when the RDB, an RDB partition or an MBR partition
   reaches past the end of the device.  Blocks there can't be read or
   written, so such a partition fails in odd ways.  Typical causes: a layout
   made for a larger disk, or (Emu68) an MBR type 0x76 entry larger than the
   card, which becomes a unit of exactly that oversized length. */
static void warn_past_device_end(struct BlockDev *bd, const struct RDBInfo *rdb,
                                 const struct MBRInfo *mbr)
{
    static char list[640], body[1024];
    char  line[96], sz[16];
    UQUAD dev_blocks;
    ULONG n = 0, len = 0;
    BOOL  emu68_hit = FALSE;
    UWORD i;

    if (!bd || bd->total_bytes == 0) return;
    dev_blocks = bd->total_bytes / 512;
    list[0] = '\0';

#define PE_ADD() do { ULONG l_ = (ULONG)strlen(line); \
        if (len + l_ < sizeof(list)) { strcpy(list + len, line); len += l_; } \
        n++; } while (0)

    if (rdb && rdb->valid && rdb->heads > 0 && rdb->sectors > 0) {
        if (RDB_DiskEndBlock(rdb) > dev_blocks) {
            UQUAD cyls = dev_blocks / ((UQUAD)rdb->heads * rdb->sectors);
            DP_SNPRINTF(line, GS(MSG_PV_PAST_END_RDB_FMT),
                        (unsigned long)rdb->hi_cyl,
                        (unsigned long)(cyls > 0 ? cyls - 1 : 0));
            PE_ADD();
        }
        for (i = 0; i < rdb->num_parts; i++) {
            const struct PartInfo *pi = &rdb->parts[i];
            UQUAD end = RDB_PartEndBlock(rdb, pi);
            if (end <= dev_blocks) continue;
            DP_SNPRINTF(line, GS(MSG_PV_PAST_END_PART_FMT), pi->drive_name,
                        (unsigned long)pi->low_cyl, (unsigned long)pi->high_cyl,
                        (unsigned long)(end - 1));
            PE_ADD();
        }
    }
    if (mbr && mbr->valid) {
        for (i = 0; i < MBR_MAX_PARTS; i++) {
            const struct MBRPart *mp = &mbr->parts[i];
            if (!mp->present || !mp->past_end) continue;
            DP_SNPRINTF(line, GS(MSG_PV_PAST_END_MBR_FMT), mp->name,
                        (unsigned long)mp->type,
                        (unsigned long)mp->lba_start,
                        (unsigned long)(mp->lba_start + mp->lba_size - 1));
            PE_ADD();
            if (mp->type == MBRT_EMU68) emu68_hit = TRUE;
        }
    }
#undef PE_ADD
    if (n == 0) return;

    FormatSize(bd->total_bytes, sz);
    DP_SNPRINTF(body, GS(MSG_PV_PAST_END_BODY_FMT), sz,
                (unsigned long)(dev_blocks - 1), list,
                emu68_hit ? GS(MSG_PV_PAST_END_MBR_HINT) : "");
    {
        struct EasyStruct es;
        es.es_StructSize   = sizeof(es);
        es.es_Flags        = 0;
        es.es_Title        = (UBYTE *)GS(MSG_PV_PAST_END_TITLE);
        es.es_TextFormat   = (UBYTE *)"%s";   /* names may contain '%' */
        es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequest(NULL, &es, NULL, (IPTR)body);
    }
}

/* A GPT disk without an RDB: say what it is and how to make it an Amiga
   disk.  Shown when the disk is opened, and when Add is refused.  Returns
   TRUE if the disk is one.  With an RDB nothing is said: clearing the disk
   would be the wrong advice. */
static BOOL pv_gpt_notice(struct Window *win, const struct RDBInfo *rdb,
                          const struct MBRInfo *mbr)
{
    struct EasyStruct es;
    if (rdb->valid || !MBR_HasGPT(mbr)) return FALSE;
    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)GS(MSG_PV_GPT_TITLE);
    es.es_TextFormat   = (UBYTE *)"%s";
    es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
    EasyRequest(win, &es, NULL, (IPTR)GS(MSG_PV_GPT_BODY));
    return TRUE;
}

/* This session's copy of block 0's partition table has just been read:
   flag the entries that are the PC side of an Amiga partition (they follow
   that partition and are not shown as rows of their own), and hand the copy
   to RDB_Write, which works from it and leaves the table it wrote in it. */
static void pv_adopt_mbr(struct BlockDev *bd, const struct RDBInfo *rdb,
                         struct MBRInfo *store)
{
    if (!store) return;
    MBR_MarkMirrors(store, rdb);
    if (bd) bd->mbr_stage = store;
}

/* Advanced > List in PC Table (MBR): the selected Amiga partition is entered
   in block 0's partition table as well, on the same blocks - or taken out
   again.  Only the table in memory changes; Write puts both on the disk and
   keeps them in step from then on.  TRUE = the table changed. */
/* The partition just appended to rdb was added as a PC type (Add dialog):
   check now that the PC table can take it - a free entry, no PC partition
   on its blocks - rather than at Write.  FALSE: refused, said so, and the
   partition taken out again. */
static BOOL pv_new_pc_part_ok(struct Window *win, struct BlockDev *bd,
                              struct RDBInfo *rdb)
{
    static char body[300];
    char   why[200];
    struct EasyStruct es;
    struct PartInfo *pi;

    if (!rdb || rdb->num_parts == 0) return TRUE;
    pi = &rdb->parts[rdb->num_parts - 1];
    if (pi->mbr_mirror != PART_MBR_NEW) return TRUE;
    if (RDB_MirrorCheck(bd, rdb, why, sizeof(why))) return TRUE;

    rdb->num_parts--;
    DP_SNPRINTF(body, GS(MSG_PV_MIRROR_REFUSED_FMT), why);
    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)GS(MSG_PV_MIRROR_TITLE);
    es.es_TextFormat   = (UBYTE *)"%s";
    es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
    EasyRequest(win, &es, NULL, (IPTR)body);
    return FALSE;
}

static BOOL pv_toggle_mbr_share(struct Window *win, struct BlockDev *bd,
                                struct RDBInfo *rdb, WORD sel)
{
    static char body[700];
    char   tn[12], why[200];
    struct EasyStruct es;
    struct PartInfo *pi;

    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)GS(MSG_PV_MIRROR_TITLE);
    es.es_TextFormat   = (UBYTE *)"%s";      /* names may contain '%' */
    es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);

    if (!bd || !rdb || !rdb->valid || sel < 0 || sel >= (WORD)rdb->num_parts) {
        EasyRequest(win, &es, NULL, (IPTR)GS(MSG_PV_MIRROR_NO_SEL));
        return FALSE;
    }
    pi = &rdb->parts[sel];

    if (pi->mbr_mirror) {
        DP_SNPRINTF(body, GS(MSG_PV_MIRROR_OFF_BODY_FMT), pi->drive_name);
        es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_MIRROR_OFF_GADGETS);
        if (EasyRequest(win, &es, NULL, (IPTR)body) != 1) return FALSE;
        pi->mbr_mirror = 0;                  /* Write empties the entry */
        pi->mbr_type   = 0;
        return TRUE;
    }

    if (!s_mbr || !s_mbr->valid || rdb->rdb_block_lo < 1) {
        EasyRequest(win, &es, NULL, (IPTR)GS(MSG_PV_MIRROR_NO_MBR));
        return FALSE;
    }
    MBR_TypeName(MBR_DefaultType(rdb, pi), tn);
    DP_SNPRINTF(body, GS(MSG_PV_MIRROR_ON_BODY_FMT), pi->drive_name, tn);
    es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_MIRROR_ON_GADGETS);
    if (EasyRequest(win, &es, NULL, (IPTR)body) != 1) return FALSE;

    pi->mbr_mirror = PART_MBR_NEW;           /* Write picks a free entry */
    pi->mbr_type   = 0;
    if (!RDB_MirrorCheck(bd, rdb, why, sizeof(why))) {
        pi->mbr_mirror = 0;
        DP_SNPRINTF(body, GS(MSG_PV_MIRROR_REFUSED_FMT), why);
        es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequest(win, &es, NULL, (IPTR)body);
        return FALSE;
    }
    return TRUE;
}

/* A PC partition table that still lists a partition on the blocks of an
   Amiga partition (a disk that was FAT, then got an RDB beside the old
   table: block 0 untouched, RDSK at block 1+).  Any PC mounts the old FAT
   and writes into the Amiga partition, so say so when the disk is opened
   and offer to take those entries out.  Returns TRUE if block 0 changed. */
static BOOL warn_mbr_overlap(struct BlockDev *bd, const struct RDBInfo *rdb,
                             struct MBRInfo *mbr)
{
    static char list[480], body[1100];
    char  line[128], tn[12];        /* two lines per entry, each with its \n */
    UBYTE mask;
    ULONG len = 0;
    UWORD i;
    struct EasyStruct es;

    if (!bd || !rdb || !mbr) return FALSE;
    mask = MBR_OverlapMask(mbr, rdb);
    if (!mask) return FALSE;

    list[0] = '\0';
    for (i = 0; i < MBR_MAX_PARTS; i++) {
        const struct MBRPart *mp = &mbr->parts[i];
        WORD  ov;
        ULONG l;
        if (!(mask & (1 << i))) continue;
        ov = MBR_PartOverlapsRDB(mp, rdb);
        MBR_TypeName(mp->type, tn);
        DP_SNPRINTF(line, GS(MSG_PV_MBR_OVERLAP_LINE_FMT), mp->name, tn,
                    (unsigned long)mp->lba_start,
                    (unsigned long)(mp->lba_start + mp->lba_size - 1),
                    /* no partition: it lies on the RDB's own blocks */
                    ov >= 0 ? rdb->parts[ov].drive_name
                            : GS(MSG_MBR_ON_RDB_NAME));
        l = (ULONG)strlen(line);
        if (len + l < sizeof(list)) { strcpy(list + len, line); len += l; }
    }
    DP_SNPRINTF(body, GS(MSG_PV_MBR_OVERLAP_BODY_FMT), list);

    es.es_StructSize   = sizeof(es);
    es.es_Flags        = 0;
    es.es_Title        = (UBYTE *)GS(MSG_PV_MBR_OVERLAP_TITLE);
    es.es_TextFormat   = (UBYTE *)"%s";   /* names may contain '%' */
    es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_MBR_OVERLAP_GADGETS);
    if (EasyRequest(NULL, &es, NULL, (IPTR)body) != 1) return FALSE;

    if (!MBR_RemoveEntries(bd, mbr, mask)) {
        es.es_TextFormat   = (UBYTE *)GS(MSG_PV_MBR_OVERLAP_FAILED);
        es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequest(NULL, &es, NULL);
        MBR_Read(bd, mbr);            /* show what is really there */
        MBR_MarkMirrors(mbr, rdb);
        return FALSE;
    }
    return TRUE;
}

/* Show the RDB's Last Disk / Last LUN flags in their checkboxes. */
static void pv_show_flag_boxes(struct Window *win, const struct RDBInfo *rdb,
                               struct Gadget *lastdisk_gad,
                               struct Gadget *lastlun_gad)
{
    struct TagItem st[] = { { GTCB_Checked, 0 }, { TAG_DONE, 0 } };
    if (lastdisk_gad) {
        st[0].ti_Data = (rdb->flags & RDBFF_LAST) ? 1 : 0;
        GT_SetGadgetAttrsA(lastdisk_gad, win, NULL, st);
    }
    if (lastlun_gad) {
        st[0].ti_Data = (rdb->flags & RDBFF_LASTLUN) ? 1 : 0;
        GT_SetGadgetAttrsA(lastlun_gad, win, NULL, st);
    }
}

/* The disk was written behind the table in memory (restore of the RDB
   block or the extended backup, image restore, clear, clone) or the user
   asked to undo: read RDB and MBR again and drop every piece of session
   state that described the old table - unsaved-changes flag, the list of
   deleted partitions waiting to be unmounted, the "filesystem is ahead of
   the table" mark, the geometry shown for a disk without RDB, the Last
   Disk / Last LUN checkboxes and a selection past the end of the list. */
static void pv_reload(struct BlockDev *bd, struct RDBInfo *rdb,
                      struct MBRInfo *mbr_store, struct Window *win,
                      struct Gadget *lastdisk_gad, struct Gadget *lastlun_gad,
                      WORD *sel, BOOL *dirty)
{
    /* "Continue (writes allowed)" for a damaged chain / drive-init code
       was given for this table: it holds for the same table read again. */
    BOOL  ack     = (BOOL)(rdb->valid && rdb->chain_truncated &&
                           rdb->allow_truncated_write);
    ULONG ack_blk = rdb->chain_trunc_block;
    UBYTE ack_why = (UBYTE)rdb->chain_trunc_reason;

    RDB_FreeCode(rdb);
    memset(rdb, 0, sizeof(*rdb));
    s_mbr = NULL;
    if (bd) {
        RDB_Read(bd, rdb);
        if (ack && rdb->valid && rdb->chain_truncated &&
            rdb->chain_trunc_block == ack_blk &&
            (UBYTE)rdb->chain_trunc_reason == ack_why)
            rdb->allow_truncated_write = TRUE;
        fill_geometry_if_no_rdb(bd, rdb);
        if (MBR_Read(bd, mbr_store)) s_mbr = mbr_store;
        pv_adopt_mbr(bd, rdb, mbr_store);
    }
    s_unmount_count = 0;
    s_fs_ahead      = FALSE;
    *dirty          = FALSE;
    pv_show_flag_boxes(win, rdb, lastdisk_gad, lastlun_gad);
    if (*sel >= (WORD)rdb->num_parts) *sel = (WORD)rdb->num_parts - 1;
}

/* Back / close gadget: may the window close?  Unsaved changes are offered
   for writing (the same pv_do_write as the Write button).  When a grow,
   shrink or move has already changed the filesystem or moved the data and
   only the table write failed, there is no Discard: leaving the old table
   on disk loses that partition, so it is Write or stay (Undo All Changes
   remains the deliberate way out).  closing: the close gadget also asks
   "exit?" when there is nothing to save. */
static BOOL pv_exit_ok(struct Window *win, struct BlockDev *bd,
                       struct RDBInfo *rdb, BOOL closing,
                       BOOL *dirty, BOOL *needs_reboot)
{
    struct EasyStruct es;
    LONG r;
    es.es_StructSize = sizeof(es);
    es.es_Flags      = 0;
    es.es_Title      = (UBYTE *)AMIPART_VERTITLE;
    if (*dirty) {
        if (s_fs_ahead) {
            es.es_TextFormat   = (UBYTE *)GS(MSG_PV_FS_AHEAD_BODY);
            es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_WRITE_CANCEL);
            if (EasyRequest(win, &es, NULL) != 1) return FALSE;
            r = 1;
        } else {
            es.es_TextFormat   = (UBYTE *)GS(MSG_PV_UNSAVED_BODY);
            es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_WRITE_DISCARD_CANCEL);
            r = EasyRequest(win, &es, NULL);
            if (r == 0) return FALSE;        /* Cancel - stay */
        }
        if (r == 1 && bd)                    /* Write; r == 2: Discard */
            return pv_do_write(win, bd, rdb, FALSE, dirty, needs_reboot);
    } else if (*needs_reboot) {
        /* RDB was already written outside the dirty path
           (e.g. by Partition Move, which writes RDB itself). */
        offer_reboot(win, GS(MSG_PV_REBOOT_LAYOUT));
        *needs_reboot = FALSE;
    } else if (closing) {
        es.es_TextFormat   = (UBYTE *)GS(MSG_PV_EXIT_BODY);
        es.es_GadgetFormat = (UBYTE *)GS(MSG_YES_NO);
        if (EasyRequest(win, &es, NULL) != 1) return FALSE;
    }
    return TRUE;
}

BOOL partview_run(const char *devname, ULONG unit)
{
    struct BlockDev  *bd       = NULL;
    struct RDBInfo   *rdb      = NULL;
    struct Screen    *scr      = NULL;
    APTR              vi       = NULL;
    struct Gadget    *glist         = NULL;
    struct Gadget    *lv_gad        = NULL;
    struct Gadget    *lastdisk_gad  = NULL;
    struct Gadget    *lastlun_gad   = NULL;
    struct Gadget    *zoom_gad      = NULL;   /* map pan scroller */
    struct Window    *win      = NULL;
    struct Menu      *menu     = NULL;
    WORD              sel      = -1;
    BOOL              dirty        = FALSE;  /* unsaved changes pending */
    BOOL              needs_reboot = FALSE;  /* partition layout changed */
    BOOL              exit_req     = FALSE;
    BOOL              nomem        = FALSE;  /* could not open: say so at cleanup */
    WORD              i;
    static struct MBRInfo mbr_store;        /* MBR data for this session */

    s_unmount_count = 0;     /* no deletes pending unmount yet this session */
    s_fs_ahead = FALSE;
    s_mbr = NULL;            /* no MBR loaded yet */
    s_view_lo = 0;           /* every disk opens showing the whole map */
    s_view_span = 0;
    /* g_part_sel is a static shared across partview_run() sessions (once
       per device/unit opened) - reset unconditionally, before any
       early-return path, so a selection from a previous disk never shows
       highlighted on a freshly-opened one. */
    g_part_sel = -1;
    static char       win_title[160];

    /* Custom pointer - chip RAM copy of ptr_resize_src, NULL if alloc failed */
    UWORD            *ptr_chip   = NULL;
    BOOL              ptr_custom = FALSE;   /* TRUE while SetPointer is active */

    /* Drag resize state */
    WORD  drag_part    = -1;   /* -1 = not dragging */
    WORD  drag_edge    = 0;    /* 0 = left (low_cyl), 1 = right (high_cyl) */
    ULONG drag_min     = 0;
    ULONG drag_max     = 0;
    ULONG drag_orig_lo = 0;   /* saved low_cyl  before drag */
    ULONG drag_orig_hi = 0;   /* saved high_cyl before drag */
    WORD  drag_anchor_x   = 0; /* pixel x where the resize drag began */
    ULONG drag_anchor_cyl = 0; /* dragged edge's cylinder at anchor pixel */

    /* Double-click detection in map - RDB partitions */
    ULONG dbl_sec   = 0;
    ULONG dbl_mic   = 0;
    WORD  dbl_part  = -1;   /* partition clicked last time */

    /* Double-click detection in map - MBR partitions */
    ULONG dbl_mbr_sec = 0;
    ULONG dbl_mbr_mic = 0;
    WORD  dbl_mbr_idx = -1; /* listview index of last-clicked MBR bar */

    /* Double-click detection for the text listview - own item+timing check
       (quick_double_click), not Intuition's IEQUALIFIER_DOUBLECLICK. See
       quick_double_click() above for why. */
    WORD  dbl_list_sel = -1;
    ULONG dbl_list_sec  = 0;
    ULONG dbl_list_mic  = 0;

    /* Drag-move state (move whole partition by dragging its body) */
    WORD  drag_move_part   = -1;   /* -1 = not active */
    ULONG drag_move_orig_lo = 0;
    ULONG drag_move_orig_hi = 0;
    ULONG drag_move_width   = 0;   /* hi - lo, preserved during move */
    ULONG drag_move_min_lo  = 0;   /* minimum allowed lo_cyl */
    ULONG drag_move_max_lo  = 0;   /* maximum allowed lo_cyl */
    WORD  drag_move_anchor_x  = 0; /* pixel x where drag began */
    ULONG drag_move_anchor_cyl = 0; /* cylinder at anchor pixel */

    /* New-partition drag state */
    BOOL  drag_new       = FALSE;
    ULONG drag_new_lo    = 0;
    ULONG drag_new_hi    = 0;
    ULONG drag_new_min   = 0;   /* free-space left boundary */
    ULONG drag_new_max   = 0;   /* free-space right boundary */

    /* PC (MBR) partition end drag.  The entry in s_mbr follows the pointer
       (lba_size) so the map shows it; the old size comes back on release
       and the change is made by offer_resize_mbr_part() after its warning. */
    WORD  drag_mbr_slot      = -1;  /* 0-3, -1 = not dragging */
    ULONG drag_mbr_lo        = 0;   /* its first cylinder (fixed) */
    ULONG drag_mbr_orig_hi   = 0;
    ULONG drag_mbr_cur_hi    = 0;
    ULONG drag_mbr_max_hi    = 0;
    ULONG drag_mbr_orig_size = 0;   /* lba_size before the drag */
    WORD  drag_mbr_anchor_x  = 0;

    /* Layout coordinates filled in below */
    WORD  ix = 0, iy = 0;  UWORD iw = 0;           /* info section  */
    WORD  bx = 0, by = 0;  UWORD bw = 0, bh = 0;   /* map           */
    WORD  hx = 0, hy = 0;  UWORD hw = 0;            /* col header    */

    for (i = 0; i < NUM_PART_COLORS; i++) part_pens[i] = -1;
    bg_pen = rdb_pen = mbr_pen = -1;

    /* ---- Open device, read RDB, get geometry if needed ---- */
#ifdef AMIPART_HOST
    {
        /* The host layer knows why a disk could not be opened (in use, no
           permission) or that it is read-only.  Say so in a requester; an
           unopenable disk goes back to the selector instead of opening an
           empty editor. */
        extern const char *host_open_message(void);
        const char *why;
        bd  = BlockDev_Open(devname, unit);
        why = host_open_message();
        if (!bd || (why && why[0])) {
            struct EasyStruct es;
            static char omsg[400];
            UWORD k;
            DP_SNPRINTF(omsg, "%s", (why && why[0]) ? why : "Cannot open the disk or image file.");
            for (k = 0; omsg[k]; k++) ;                 /* strip the trailing newline */
            if (k && omsg[k - 1] == '\n') omsg[k - 1] = '\0';
            for (k = 60; omsg[k] && strlen(omsg) > 70; k++)   /* fold a long line once or twice */
                if (omsg[k] == ' ') { omsg[k] = '\n'; k += 60; if (k >= strlen(omsg)) break; }
            es.es_StructSize=sizeof(es); es.es_Flags=0;
            es.es_Title=(UBYTE*)AMIPART_VERTITLE;
            es.es_TextFormat=(UBYTE*)"%s";
            es.es_GadgetFormat=(UBYTE*)GS(MSG_OK);
            EasyRequest(NULL, &es, NULL, (IPTR)omsg);
            if (!bd) goto cleanup;
        }
    }
#else
    bd = BlockDev_Open(devname, unit);
#endif

    if (bd && !BlockDev_IsHardDisk(bd)) {
        struct EasyStruct es;
        IPTR fmtargs[1];
        fmtargs[0] = bd->device_type;
        es.es_StructSize=sizeof(es); es.es_Flags=0;
        es.es_Title=(UBYTE*)AMIPART_VERTITLE;
        es.es_TextFormat=(UBYTE*)GS(MSG_PV_NOT_A_HARDDISK);
        es.es_GadgetFormat=(UBYTE*)GS(MSG_OK);
        EasyRequestArgs(NULL, &es, NULL, fmtargs);
        goto cleanup;
    }

    rdb = (struct RDBInfo *)AllocVec(sizeof(*rdb), MEMF_PUBLIC | MEMF_CLEAR);
    if (!rdb) { nomem = TRUE; goto cleanup; }

    if (bd) {
        RDB_Read(bd, rdb);
        /* Short of memory the table in memory is incomplete (filesystem
           code missing): do not open it at all (rdb.h read_nomem). */
        if (rdb->read_nomem) { nomem = TRUE; goto cleanup; }
        /* Damaged chain: entries behind the bad block are missing and a
           Write would drop them.  Say so BEFORE anything can be changed;
           "Continue" acknowledges that writes are allowed (rdb.h). */
        if (bd->rdb_block_bytes_bad) {
            /* an RDSK that does not say 512-byte blocks: read as 512 (rdb.c) */
            struct EasyStruct bes;
            static char bmsg[400];
            char bdn[PV_TITLE_DEV_MAX + 1];
            DP_SNPRINTF(bmsg, GS(MSG_PV_BLOCKBYTES_BODY_FMT),
                        (unsigned long)bd->rdb_block_bytes_blk,
                        pv_title_devname(devname, bdn, sizeof(bdn)),
                        (unsigned long)unit,
                        (unsigned long)(bd->rdb_block_bytes_bad == 0xFFFFFFFFUL
                                        ? 0 : bd->rdb_block_bytes_bad));
            bes.es_StructSize   = sizeof(bes);
            bes.es_Flags        = 0;
            bes.es_Title        = (UBYTE *)AMIPART_VERTITLE;
            bes.es_TextFormat   = (UBYTE *)"%s";
            bes.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
            EasyRequest(NULL, &bes, NULL, (IPTR)bmsg);
        }
        if (rdb->valid && rdb->chain_truncated) {
            struct EasyStruct tes;
            static char tmsg[400];
            BOOL di = (rdb->chain_trunc_reason == RDB_TRUNC_DRIVEINIT);
            char tdn[PV_TITLE_DEV_MAX + 1];
            const char *tdev = pv_title_devname(devname, tdn, sizeof(tdn));
            if (di)
                DP_SNPRINTF(tmsg, GS(MSG_PV_DRIVEINIT_BODY_FMT), tdev,
                            (unsigned long)unit,
                            (unsigned long)rdb->chain_trunc_block);
            else
            DP_SNPRINTF(tmsg, GS(MSG_PV_TRUNC_BODY_FMT), tdev, (unsigned long)unit,
                        (unsigned long)rdb->chain_trunc_block,
                        RDB_TruncReasonStr(rdb->chain_trunc_reason));
            tes.es_StructSize   = sizeof(tes);
            tes.es_Flags        = 0;
            tes.es_Title        = (UBYTE *)GS(di ? MSG_PV_DRIVEINIT_TITLE
                                                 : MSG_PV_TRUNC_TITLE);
            tes.es_TextFormat = (UBYTE *)"%s";
            tes.es_GadgetFormat = (UBYTE *)GS(MSG_PV_TRUNC_GADGETS);
            rdb->allow_truncated_write = (EasyRequest(NULL, &tes, NULL, (IPTR)tmsg) == 1);
        }
        /* nothing extra - names and DosTypes come from disk (PART/FSHD blocks) */
        fill_geometry_if_no_rdb(bd, rdb);
        /* Read MBR (non-fatal - just leaves mbr_store.valid = FALSE). */
        if (MBR_Read(bd, &mbr_store))
            s_mbr = &mbr_store;
        pv_adopt_mbr(bd, rdb, &mbr_store);
        warn_past_device_end(bd, rdb, s_mbr);
        pv_gpt_notice(NULL, rdb, s_mbr);
        if (s_mbr) warn_mbr_overlap(bd, rdb, s_mbr);
    }

    build_part_list(rdb, sel);

    /* ---- Lock screen ---- */
    scr = LockPubScreen(NULL);
    if (!scr) { nomem = TRUE; goto cleanup; }

    vi = GetVisualInfoA(scr, NULL);
    if (!vi) { nomem = TRUE; goto cleanup; }

    alloc_pens(scr);

    /* ---- Open window first (no gadgets) to learn the actual border sizes.
            WFLG_SIZEBBOTTOM expands BorderBottom beyond scr->WBorBottom, so
            we cannot compute correct gadget positions until after open. ---- */
    {
        UWORD font_h  = (GfxBase->DefaultFont &&
                         GfxBase->DefaultFont->tf_YSize > scr->Font->ta_YSize)
                        ? GfxBase->DefaultFont->tf_YSize
                        : scr->Font->ta_YSize;   /* see pv_text_h() */
        UWORD bor_l   = (UWORD)scr->WBorLeft;
        UWORD bor_t   = (UWORD)scr->WBorTop + font_h + 1;
        UWORD bor_r   = (UWORD)scr->WBorRight;
        UWORD pad     = 4;
        UWORD info_h  = font_h * 3 + 8;
        UWORD map_h   = 40;
        UWORD lbl_h   = font_h + 4;
        UWORD hdr_h   = font_h + 3;
        UWORD btn_h   = font_h + 6;
        UWORD row_h   = font_h + 2;
        UWORD win_w   = 560;
        /* Estimate bottom border generously: scr->WBorBottom + font height + a few
           pixels for the size gadget.  Overestimating just gives extra listview
           rows; underestimating would clip the buttons. */
        UWORD bor_b_est = (UWORD)scr->WBorBottom + font_h + 4;
        UWORD fixed_est = bor_t + pad + info_h + pad + map_h + lbl_h
                        + 2 + btn_h                    /* zoom row */
                        + pad + hdr_h + pad + btn_h + pad + bor_b_est;
        UWORD win_h   = fixed_est + row_h * 8;
        UWORD min_w   = bor_l + bor_r + pad * 2 + 7 * (40 + pad) - pad;
        UWORD min_h   = fixed_est + row_h * 2;

        /* Saved tooltype geometry, if present, well-formed, and it actually
           fits the current screen - otherwise keep the centered default. */
        WORD  geom_x, geom_y;
        UWORD geom_w, geom_h;
        ULONG win_left = (ULONG)((scr->Width  - win_w) / 2);
        ULONG win_top  = (ULONG)((scr->Height - win_h) / 2);

        /* The eight-button row must fit the widest labels in the screen
           font (issue #14/4: 560 px split in eighths clipped "Init RDB" on a
           640 px Topaz-8 screen), and the window must fit the screen. */
        {
            static const LONG bids[8] = { MSG_PV_BTN_INITRDB, MSG_PV_BTN_ADD,
                MSG_PV_BTN_EDIT, MSG_PV_BTN_DELETE, MSG_PV_BTN_MOVE,
                MSG_PV_BTN_FILESYS, MSG_PV_BTN_WRITE, MSG_PV_BTN_BACK };
            UWORD need = (UWORD)(bor_l + bor_r + pad * 2 + pad * 7), k;
            for (k = 0; k < 8; k++) need += GUI_BtnW(scr, GS(bids[k]));
            if (need > win_w) win_w = need;
            win_w = GUI_FitW(scr, win_w);
            win_h = GUI_FitH(scr, win_h);
            if (min_w > win_w) min_w = win_w;
            if (min_h > win_h) min_h = win_h;
            win_left = (ULONG)((scr->Width  - win_w) / 2);
            win_top  = (ULONG)((scr->Height - win_h) / 2);
        }
        if (load_window_geom(&geom_x, &geom_y, &geom_w, &geom_h) &&
            geom_x >= 0 && geom_y >= 0 &&
            geom_w >= min_w && geom_h >= min_h &&
            (ULONG)geom_x + geom_w <= (ULONG)scr->Width &&
            (ULONG)geom_y + geom_h <= (ULONG)scr->Height) {
            win_left = (ULONG)geom_x;
            win_top  = (ULONG)geom_y;
            win_w    = geom_w;
            win_h    = geom_h;
        }

        {
            char dn[PV_TITLE_DEV_MAX + 1];
            int n = DP_SNPRINTF(win_title, "%s", AMIPART_VERTITLE);
            snprintf(win_title + n, sizeof(win_title) - (size_t)n,
                     GS(MSG_PV_TITLE_UNIT_FMT),
                     pv_title_devname(devname, dn, sizeof(dn)),
                     (unsigned long)unit, "");
        }

        {
            struct TagItem wt[] = {
                { WA_Left,      win_left },
                { WA_Top,       win_top },
                { WA_Width,     win_w }, { WA_Height, win_h },
                { WA_Title,     (IPTR)win_title },
                { WA_Gadgets,   0 },             /* added after open, see below */
                { WA_PubScreen, (IPTR)scr },
                { WA_MinWidth,  min_w },
                { WA_MinHeight, min_h },
                { WA_MaxWidth,  (ULONG)scr->Width  },
                { WA_MaxHeight, (ULONG)scr->Height },
                /* INTUITICKS: auto-repeat of the zoom scroller's arrows.
                   VANILLAKEY: +/-/0 zoom keys.  RAWKEY: mouse wheel. */
                { WA_IDCMP,     IDCMP_CLOSEWINDOW | IDCMP_GADGETUP |
                                IDCMP_GADGETDOWN  | IDCMP_REFRESHWINDOW |
                                IDCMP_MOUSEBUTTONS | IDCMP_MOUSEMOVE |
                                IDCMP_NEWSIZE | IDCMP_MENUPICK |
                                IDCMP_INTUITICKS | IDCMP_VANILLAKEY |
                                IDCMP_RAWKEY | IDCMP_INACTIVEWINDOW },
                { WA_Flags,     WFLG_DRAGBAR | WFLG_DEPTHGADGET |
                                WFLG_CLOSEGADGET | WFLG_ACTIVATE |
                                PV_REFRESH_FLAG | WFLG_REPORTMOUSE |
                                WFLG_SIZEGADGET | WFLG_SIZEBBOTTOM },
                { TAG_DONE, 0 }
            };
            win = OpenWindowTagList(NULL, wt);
        }
    }

    UnlockPubScreen(NULL, scr); scr = NULL;
    if (!win) { nomem = TRUE; goto cleanup; }
    RDB_SetWriteProgressHook(write_progress_title, win);

    /* ---- Build gadgets from the window's actual border sizes ---- */
    {
        struct PartLayout lay;
        UWORD fh = pv_text_h(win);

        if (!build_gadgets(vi,
                           (UWORD)win->Width,       (UWORD)win->Height,
                           (UWORD)win->BorderLeft,  (UWORD)win->BorderTop,
                           (UWORD)win->BorderRight, (UWORD)win->BorderBottom,
                           fh, win->WScreen->Font, rdb->flags,
                           &glist, &lv_gad, &lastdisk_gad, &lastlun_gad,
                           &zoom_gad, &lay, pv_quick_wanted(bd, rdb)))
            { nomem = TRUE; goto cleanup; }

        ix = lay.ix; iy = lay.iy; iw = lay.iw;
        bx = lay.bx; by = lay.by; bw = lay.bw; bh = lay.bh;
        hx = lay.hx; hy = lay.hy; hw = lay.hw;

        AddGList(win, glist, (UWORD)-1, -1, NULL);
        RefreshGList(glist, win, NULL, -1);
        s_zoom_row = zoom_gad;
        sync_zoom_scroller(win, zoom_gad, rdb, bx, bw, TRUE);

        /* Now that we know the real border sizes, set precise size limits.
           The estimate used for WA_MinHeight at open time may have been off
           because WFLG_SIZEBBOTTOM enlarges BorderBottom unpredictably. */
        {
            UWORD pad2     = 4;
            UWORD info_h2  = fh * 3 + 8;
            UWORD map_h2   = 40;
            UWORD lbl_h2   = fh + 4;
            UWORD hdr_h2   = fh + 3;
            UWORD btn_h2   = fh + 6;
            UWORD row_h2   = fh + 2;
            UWORD fixed2   = (UWORD)win->BorderTop
                           + pad2 + info_h2 + pad2 + map_h2 + lbl_h2
                           + 2 + btn_h2                 /* zoom row */
                           + pad2 + hdr_h2  + pad2 + btn_h2
                           + pad2 + (UWORD)win->BorderBottom;
            WORD  min_h2   = (WORD)(fixed2 + row_h2 * 2);
            WORD  min_w2   = (WORD)((UWORD)win->BorderLeft + (UWORD)win->BorderRight
                                    + pad2 * 2 + 7 * (40 + pad2) - pad2);
            WindowLimits(win, min_w2, (WORD)win->WScreen->Width,
                              min_h2, (WORD)win->WScreen->Height);
        }
    }

    {
        struct TagItem lt[] = { { TAG_DONE, 0 } };
        localize_partview_menu();
        menu = CreateMenusA(partview_menu_def, NULL);
        if (menu) {
            LayoutMenusA(menu, vi, lt);
            SetMenuStrip(win, menu);
        }
    }

    /* Allocate chip RAM copy of the resize pointer sprite */
    ptr_chip = (UWORD *)AllocVec(sizeof(ptr_resize_src), MEMF_CHIP);
    if (ptr_chip)
        CopyMem((APTR)ptr_resize_src, (APTR)ptr_chip, sizeof(ptr_resize_src));

    GT_RefreshWindow(win, NULL);
    draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                ix, iy, iw, bx, by, bw, bh, hx, hy, hw, sel, lastdisk_gad, lastlun_gad);

    /* ---- Event loop ---- */
    {
        BOOL running = TRUE;
        BOOL last_dirty = FALSE;   /* tracks titlebar "unsaved changes" marker */
        while (running) {
            struct IntuiMessage *imsg;
            WaitPort(win->UserPort);
            while ((imsg = GT_GetIMsg(win->UserPort)) != NULL) {
                ULONG          iclass  = imsg->Class;
                UWORD          code    = imsg->Code;
                WORD           mouse_x = imsg->MouseX;
                WORD           mouse_y = imsg->MouseY;
                ULONG          ev_sec  = imsg->Seconds;
                ULONG          ev_mic  = imsg->Micros;
                struct Gadget *gad     = (struct Gadget *)imsg->IAddress;
                GT_ReplyIMsg(imsg);
                pv_other_edits_pending = dirty;   /* state before this action */
                pv_rdb_result = PV_RDB_NONE;

            redispatch:
                switch (iclass) {

                case IDCMP_MENUPICK: {
                    UWORD mcode = code;
                    while (mcode != MENUNULL) {
                        struct MenuItem *it = ItemAddress(menu, mcode);
                        if (!it) break;
                        if (MENUNUM(mcode) == 0 && ITEMNUM(mcode) == 0)
                            show_about(win);
                        else if (MENUNUM(mcode) == 0 && ITEMNUM(mcode) == 2) {
                            /* Undo All Changes: drop the in-memory RDB/MBR and
                               re-read them from disk.  Nothing was written
                               since the last Write, so this is a pure reload. */
                            struct EasyStruct ues;
                            ues.es_StructSize = sizeof(ues);
                            ues.es_Flags      = 0;
                            ues.es_Title      = (UBYTE *)AMIPART_VERTITLE;
                            if (!dirty) {
                                ues.es_TextFormat   = (UBYTE *)GS(MSG_PV_UNDO_NOTHING);
                                ues.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                                EasyRequest(win, &ues, NULL);
                            } else {
                                ues.es_TextFormat   = (UBYTE *)GS(s_fs_ahead
                                    ? MSG_PV_UNDO_FS_AHEAD_BODY : MSG_PV_UNDO_BODY);
                                ues.es_GadgetFormat = (UBYTE *)GS(MSG_PV_UNDO_GADGETS);
                                if (EasyRequest(win, &ues, NULL) == 1) {
                                    pv_reload(bd, rdb, &mbr_store, win, lastdisk_gad, lastlun_gad,
                                              &sel, &dirty);
                                    { struct TagItem st[]={{GTCB_Checked,0},{TAG_DONE,0}};
                                      if (lastdisk_gad) { st[0].ti_Data=(rdb->flags&RDBFF_LAST)?1:0;    GT_SetGadgetAttrsA(lastdisk_gad,win,NULL,st); }
                                      if (lastlun_gad)  { st[0].ti_Data=(rdb->flags&RDBFF_LASTLUN)?1:0; GT_SetGadgetAttrsA(lastlun_gad, win,NULL,st); } }
                                    sel   = -1;
                                    dirty = FALSE;
                                    s_unmount_count = 0;
                                    refresh_listview(win, lv_gad, rdb, sel);
                                    draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                                ix, iy, iw, bx, by, bw, bh,
                                                hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                    refresh_all_gadgets(win, glist);
                                }
                            }
                        }
                        /* Advanced menu */
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 0)
                            rdb_backup_block(win, bd, rdb);
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 1) {
                            if (rdb_restore_block(win, bd)) {
                                bd = reopen_after_raw_write(bd, devname, unit);
                                pv_reload(bd, rdb, &mbr_store, win, lastdisk_gad, lastlun_gad,
                                          &sel, &dirty);
                                if (sel >= (WORD)rdb->num_parts)
                                    sel = (WORD)rdb->num_parts - 1;
                                needs_reboot = TRUE;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                refresh_all_gadgets(win, glist);
                            }
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 3)
                            rdb_backup_extended(win, bd, rdb);
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 4) {
                            if (rdb_restore_extended(win, bd)) {
                                bd = reopen_after_raw_write(bd, devname, unit);
                                pv_reload(bd, rdb, &mbr_store, win, lastdisk_gad, lastlun_gad,
                                          &sel, &dirty);
                                if (sel >= (WORD)rdb->num_parts)
                                    sel = (WORD)rdb->num_parts - 1;
                                needs_reboot = TRUE;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                refresh_all_gadgets(win, glist);
                            }
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 6)
                            rdb_verify_block(win, bd, rdb);
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 7)
                            rdb_verify_extended(win, bd);
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 9)
                            rdb_integrity_check(win, bd, rdb);
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 11)
                            image_dump_disk(win, bd);
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 12) {
                            /* The whole disk was overwritten: the table in
                               memory describes the OLD disk.  Re-read, or the
                               next Write / grow / move would put the old table
                               over the restored one. */
                            if (image_restore_disk(win, bd)) {
                                bd = reopen_after_raw_write(bd, devname, unit);
                                pv_reload(bd, rdb, &mbr_store, win, lastdisk_gad, lastlun_gad,
                                          &sel, &dirty);
                                if (sel >= (WORD)rdb->num_parts)
                                    sel = (WORD)rdb->num_parts - 1;
                                dirty = FALSE;
                                needs_reboot = TRUE;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                refresh_all_gadgets(win, glist);
                            }
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 14)
                            pv_export_mountlist(win, bd, rdb);
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 30) {
                            /* Rescue: merges what the scan found into the
                               in-memory table only - written by the normal
                               Write, dropped by Undo. */
                            if (pv_rescue(win, bd, rdb)) {
                                { struct TagItem st[]={{GTCB_Checked,0},{TAG_DONE,0}};
                                  if (lastdisk_gad) { st[0].ti_Data=(rdb->flags&RDBFF_LAST)?1:0;    GT_SetGadgetAttrsA(lastdisk_gad,win,NULL,st); }
                                  if (lastlun_gad)  { st[0].ti_Data=(rdb->flags&RDBFF_LASTLUN)?1:0; GT_SetGadgetAttrsA(lastlun_gad, win,NULL,st); } }
                                sel = -1;
                                dirty = TRUE;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                refresh_all_gadgets(win, glist);
                            }
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 28) {
                            if (offer_clear_rdb(win, bd, rdb, s_mbr)) {
                                bd = reopen_after_raw_write(bd, devname, unit);
                                pv_reload(bd, rdb, &mbr_store, win, lastdisk_gad, lastlun_gad,
                                          &sel, &dirty);
                                sel = -1;
                                dirty = FALSE;      /* nothing left to write */
                                needs_reboot = TRUE;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                refresh_all_gadgets(win, glist);
                            }
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 16) {
                            if (sel >= 0 && bd && rdb && sel < (WORD)rdb->num_parts)
                                offer_zero_partition(win, bd, rdb, &rdb->parts[sel]);
                            else if (sel >= (WORD)rdb->num_parts && bd && rdb &&
                                     s_mbr && s_mbr->valid)
                                offer_zero_mbr_part(win, bd, rdb, s_mbr,
                                                    part_mbr_slot[sel]);
                            else {
                                struct EasyStruct es;
                                es.es_StructSize   = sizeof(es);
                                es.es_Flags        = 0;
                                es.es_Title        = (UBYTE *)GS(MSG_ZERO_CONFIRM_TITLE);
                                es.es_TextFormat   = (UBYTE *)GS(MSG_ZERO_NO_PART_SEL);
                                es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                                EasyRequest(win, &es, NULL);
                            }
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 32) {
                            if (pv_toggle_mbr_share(win, bd, rdb, sel)) {
                                dirty = TRUE;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                            }
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 18) {
                            offer_add_mbr_part(win, bd, s_mbr, rdb);
                            refresh_listview(win, lv_gad, rdb, sel);
                            draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                        ix, iy, iw, bx, by, bw, bh,
                                        hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 20)
                            copy_whole_disk_to_disk(win, bd, devname, unit);
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 21) {
                            struct PartInfo *sp =
                                (sel >= 0 && rdb && sel < (WORD)rdb->num_parts)
                                ? &rdb->parts[sel] : NULL;
                            /* The clone reads the destination's table from
                               disk, changes it and writes it.  The destination
                               may be THIS disk, so the table in memory must
                               match the disk before (no pending edits) and be
                               re-read after - otherwise the next Write would
                               drop the clone's partition again. */
                            if (dirty) {
                                struct EasyStruct es;
                                es.es_StructSize   = sizeof(es);
                                es.es_Flags        = 0;
                                es.es_Title        = (UBYTE *)GS(MSG_PCP_TITLE);
                                es.es_TextFormat   = (UBYTE *)GS(MSG_PV_WRITE_FIRST_BODY);
                                es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                                EasyRequest(win, &es, NULL);
                            } else if (copy_partition_to_disk(win, bd, rdb, sp,
                                                              devname, unit)) {
                                needs_reboot = TRUE;   /* new partition mounts at boot */
                                pv_reload(bd, rdb, &mbr_store, win, lastdisk_gad, lastlun_gad,
                                          &sel, &dirty);
                                if (sel >= (WORD)rdb->num_parts)
                                    sel = (WORD)rdb->num_parts - 1;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                refresh_all_gadgets(win, glist);
                            }
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 23) {
                            if (sel >= 0 && bd && rdb && sel < (WORD)rdb->num_parts)
                                pv_shrink_report(win, bd, rdb, &rdb->parts[sel]);
                            else {
                                struct EasyStruct es;
                                es.es_StructSize   = sizeof(es);
                                es.es_Flags        = 0;
                                es.es_Title        = (UBYTE *)GS(MSG_PV_SHRINK_TITLE);
                                es.es_TextFormat   = (UBYTE *)GS(MSG_ZERO_NO_PART_SEL);
                                es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                                EasyRequest(win, &es, NULL);
                            }
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 25) {
                            struct PartInfo *sp =
                                (sel >= 0 && rdb && sel < (WORD)rdb->num_parts)
                                ? &rdb->parts[sel] : NULL;
                            pv_dump_partition(win, bd, rdb, sp);
                        }
                        else if (MENUNUM(mcode) == 1 && ITEMNUM(mcode) == 26) {
                            struct PartInfo *sp =
                                (sel >= 0 && rdb && sel < (WORD)rdb->num_parts)
                                ? &rdb->parts[sel] : NULL;
                            if (pv_refuse_pending(win)) {
                                /* nothing done */
                            } else if (pv_restore_partition(win, bd, rdb, sp)) {
                                needs_reboot = TRUE;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb,
                                            (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                refresh_all_gadgets(win, glist);
                            }
                        }
                        /* Health menu */
                        else if (MENUNUM(mcode) == 2 && ITEMNUM(mcode) == 0)
                            smart_status(win, bd);
                        else if (MENUNUM(mcode) == 2 && ITEMNUM(mcode) == 1)
                            bad_block_scan(win, bd, rdb);
                        /* Debug menu */
                        else if (MENUNUM(mcode) == 3 && ITEMNUM(mcode) == 0)
                            rdb_view_block(win, bd, rdb);
                        else if (MENUNUM(mcode) == 3 && ITEMNUM(mcode) == 1)
                            rdb_raw_scan(win, bd);
                        else if (MENUNUM(mcode) == 3 && ITEMNUM(mcode) == 2)
                            raw_hex_dump(win, bd);
                        else if (MENUNUM(mcode) == 3 && ITEMNUM(mcode) == 4)
                            raw_disk_read(win, bd);
                        else if (MENUNUM(mcode) == 3 && ITEMNUM(mcode) == 6)
                            check_ffs_root(win, bd, rdb, sel);
                        mcode = it->NextSelect;
                    }
                    break;
                }

                case IDCMP_CLOSEWINDOW:
                    if (!pv_exit_ok(win, bd, rdb, TRUE, &dirty, &needs_reboot))
                        break;
                    exit_req = TRUE;
                    running  = FALSE;
                    break;

                case IDCMP_MOUSEBUTTONS:
                    if (code == SELECTDOWN) {
                        /* Hit-test partition edges/blocks in the map area */
                        if (rdb && rdb->valid &&
                            mouse_y >= by && mouse_y <= by + (WORD)bh)
                        {
                            struct MapView v2;

                            /* Decide intent. Priority:
                             *   click inside partition near right edge -> resize
                             *   click inside partition near left edge  -> "can't resize from start" dialog
                             *   click inside partition middle           -> move (or double-click -> edit)
                             *   click outside any partition near a right edge -> resize that partition
                             *   click in free space                     -> new-partition drag
                             * The inside-partition edge zones come from map_click_zone(). */
                            WORD blk_in;
                            WORD resize_part = -1;
                            WORD left_dlg_part = -1;
                            WORD move_blk   = -1;
                            WORD mbr_blk    = -1;

                            pv_view(rdb, bx, bw, &v2);
                            blk_in = hit_test_partition(rdb, &v2, mouse_x);
                            if (blk_in >= 0) {
                                int zone = map_click_zone(rdb, &v2, blk_in, mouse_x);
                                if (zone == MAPZONE_RESIZE)    resize_part   = blk_in;
                                else if (zone == MAPZONE_LEFT) left_dlg_part = blk_in;
                                else                           move_blk      = blk_in;
                            } else {
                                /* Outside any RDB partition.  A PC (MBR) partition's
                                   bar is that partition's, right up to its edges: a
                                   click just inside it must never grab the edge of
                                   the Amiga partition next to it (that started a
                                   shrink of the neighbour).  Only free space next to
                                   an Amiga partition's right edge is a resize handle. */
                                mbr_blk = hit_test_mbr_partition(rdb, &v2, mouse_x);
                                if (mbr_blk < 0) {
                                    WORD ee = 0;
                                    WORD ep = hit_test_edge(rdb, &v2, mouse_x, &ee);
                                    if (ep >= 0 && ee == 1) resize_part = ep;
                                }
                            }

                            if (resize_part >= 0) {
                                /* On the right edge - start resize drag, save originals */
                                WORD  part        = resize_part;
                                ULONG left_end    = rdb->lo_cyl;   /* first usable cyl */
                                ULONG right_start = rdb->hi_cyl + 1;
                                UWORD kk;

                                /* Find nearest neighbours by cylinder, not array index */
                                for (kk = 0; kk < rdb->num_parts; kk++) {
                                    if (kk == (UWORD)part) continue;
                                    if (rdb->parts[kk].high_cyl < rdb->parts[part].low_cyl) {
                                        if (rdb->parts[kk].high_cyl + 1 > left_end)
                                            left_end = rdb->parts[kk].high_cyl + 1;
                                    }
                                    if (rdb->parts[kk].low_cyl > rdb->parts[part].high_cyl) {
                                        if (rdb->parts[kk].low_cyl < right_start)
                                            right_start = rdb->parts[kk].low_cyl;
                                    }
                                }
                                /* ...and PC (MBR) partitions, by device block */
                                MBR_PartBounds(s_mbr, rdb, &rdb->parts[part],
                                               &left_end, &right_start);

                                drag_part      = part;
                                drag_edge      = 1;
                                drag_orig_lo   = rdb->parts[part].low_cyl;
                                drag_orig_hi   = rdb->parts[part].high_cyl;
                                drag_move_part = -1;
                                dbl_part       = -1;
                                drag_min = rdb->parts[part].low_cyl;
                                drag_max = right_start > 0 ? right_start - 1 : 0;
                                drag_anchor_x   = mouse_x;
                                drag_anchor_cyl = (drag_edge == 0) ? drag_orig_lo
                                                                    : drag_orig_hi;
                            } else if (left_dlg_part >= 0) {
                                /* Left-edge drag: not supported - inform user */
                                struct EasyStruct es;
                                es.es_StructSize   = sizeof(es);
                                es.es_Flags        = 0;
                                es.es_Title        = (UBYTE *)GS(MSG_PV_NORESIZE_START_TITLE);
                                es.es_TextFormat   = (UBYTE *)GS(MSG_PV_NORESIZE_START_BODY);
                                es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                                EasyRequest(win, &es, NULL);
                            } else if (move_blk >= 0) {
                                /* Inside a partition block (middle) - check double-click */
                                WORD blk = move_blk;
                                if (blk == dbl_part &&
                                    DoubleClick(dbl_sec, dbl_mic,
                                                ev_sec,  ev_mic)) {
                                    /* Double-click: open Edit dialog */
                                    sel = blk;
                                    refresh_listview(win, lv_gad, rdb, sel);
                                    dbl_part = -1;
                                    {
                                        struct PartInfo old = rdb->parts[sel];
                                        if (partition_dialog(&rdb->parts[sel],
                                                             GS(MSG_PV_DLG_EDIT_PART), rdb, FALSE, bd)) {
                                            pv_part_edited(win, bd, rdb, &rdb->parts[sel], &old,
                                                           glist, &dirty, &needs_reboot);
                                            refresh_listview(win, lv_gad, rdb, sel);
                                            draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                                        ix, iy, iw, bx, by, bw, bh,
                                                        hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                        }
                                    }
                                } else {
                                    /* Single click: select + start drag-move */
                                    ULONG left_end2   = rdb->lo_cyl;
                                    ULONG right_start2 = rdb->hi_cyl + 1;
                                    ULONG width2;
                                    UWORD kk2;
                                    sel      = blk;
                                    dbl_part = blk;
                                    dbl_sec  = ev_sec;
                                    dbl_mic  = ev_mic;
                                    refresh_listview(win, lv_gad, rdb, sel);
                                    draw_map(win, rdb, sel, bx, by, bw, bh);

                                    /* Compute free space bounds for drag */
                                    for (kk2 = 0; kk2 < rdb->num_parts; kk2++) {
                                        if (kk2 == (UWORD)blk) continue;
                                        if (rdb->parts[kk2].high_cyl < rdb->parts[blk].low_cyl) {
                                            if (rdb->parts[kk2].high_cyl + 1 > left_end2)
                                                left_end2 = rdb->parts[kk2].high_cyl + 1;
                                        }
                                        if (rdb->parts[kk2].low_cyl > rdb->parts[blk].high_cyl) {
                                            if (rdb->parts[kk2].low_cyl < right_start2)
                                                right_start2 = rdb->parts[kk2].low_cyl;
                                        }
                                    }
                                    /* ...and PC (MBR) partitions, by device block */
                                    MBR_PartBounds(s_mbr, rdb, &rdb->parts[blk],
                                                   &left_end2, &right_start2);
                                    width2 = rdb->parts[blk].high_cyl - rdb->parts[blk].low_cyl;
                                    drag_move_part      = blk;
                                    drag_move_orig_lo   = rdb->parts[blk].low_cyl;
                                    drag_move_orig_hi   = rdb->parts[blk].high_cyl;
                                    drag_move_width     = width2;
                                    drag_move_min_lo    = left_end2;
                                    drag_move_max_lo    = (right_start2 > width2)
                                                          ? right_start2 - 1 - width2
                                                          : left_end2;
                                    drag_move_anchor_x   = mouse_x;
                                    drag_move_anchor_cyl = rdb->parts[blk].low_cyl;
                                }
                            } else if (mbr_blk >= 0 && s_mbr && s_mbr->valid) {
                                /* Click inside an MBR partition bar: select; near its
                                   right edge start a resize drag, else double-click
                                   to edit */
                                ULONG mlo = 0, mhi = 0, mmax = 0;
                                UBYTE mslot = part_mbr_slot[mbr_blk];
                                sel = mbr_blk;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_map(win, rdb, sel, bx, by, bw, bh);
                                if (pv_mbr_resize_bounds(bd, s_mbr, rdb, mslot,
                                                         &mlo, &mhi, &mmax) &&
                                    mbr_resize_zone(&v2, mlo, mhi, mouse_x)) {
                                    drag_mbr_slot      = (WORD)mslot;
                                    drag_mbr_lo        = mlo;
                                    drag_mbr_orig_hi   = mhi;
                                    drag_mbr_cur_hi    = mhi;
                                    drag_mbr_max_hi    = mmax;
                                    drag_mbr_orig_size = s_mbr->parts[mslot].lba_size;
                                    drag_mbr_anchor_x  = mouse_x;
                                    dbl_mbr_idx = -1;
                                    dbl_part    = -1;
                                } else
                                if (mbr_blk == dbl_mbr_idx &&
                                    DoubleClick(dbl_mbr_sec, dbl_mbr_mic, ev_sec, ev_mic)) {
                                    dbl_mbr_idx = -1;
                                    offer_edit_mbr_part(win, bd, s_mbr, rdb,
                                                        part_mbr_slot[mbr_blk]);
                                    refresh_listview(win, lv_gad, rdb, sel);
                                    draw_static(win, devname, unit, rdb,
                                                (bd ? bd->disk_brand : ""),
                                                ix, iy, iw, bx, by, bw, bh,
                                                hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                } else {
                                    dbl_mbr_idx = mbr_blk;
                                    dbl_mbr_sec = ev_sec;
                                    dbl_mbr_mic = ev_mic;
                                    dbl_part    = -1;
                                }
                            } else if (rdb->num_parts < MAX_PARTITIONS &&
                                       rdb->heads > 0 && rdb->sectors > 0 &&
                                       /* on the map itself: a click on the frame beside
                                          it is clamped to the first/last cylinder, which
                                          may be inside a partition */
                                       mouse_x >= bx && mouse_x < bx + (WORD)bw) {
                                /* Empty space (not inside any RDB or MBR bar) -
                                   start new-partition drag */
                                ULONG start_cyl = MapView_Cyl(&v2, mouse_x);
                                BOOL  start_in_use = FALSE;
                                UWORD kk;
                                if (start_cyl < rdb->lo_cyl) start_cyl = rdb->lo_cyl;
                                if (start_cyl > rdb->hi_cyl) start_cyl = rdb->hi_cyl;
                                /* Find free gap containing start_cyl */
                                drag_new_min = rdb->lo_cyl;
                                drag_new_max = rdb->hi_cyl;
                                for (kk = 0; kk < rdb->num_parts; kk++) {
                                    if (rdb->parts[kk].high_cyl < start_cyl &&
                                        rdb->parts[kk].high_cyl + 1 > drag_new_min)
                                        drag_new_min = rdb->parts[kk].high_cyl + 1;
                                    if (rdb->parts[kk].low_cyl > start_cyl &&
                                        rdb->parts[kk].low_cyl - 1 < drag_new_max)
                                        drag_new_max = rdb->parts[kk].low_cyl - 1;
                                    if (rdb->parts[kk].low_cyl <= start_cyl &&
                                        start_cyl <= rdb->parts[kk].high_cyl)
                                        start_in_use = TRUE;
                                }
                                /* Exclude MBR cylinder ranges from drag bounds */
                                if (s_mbr && s_mbr->valid) {
                                    UWORD kmb;
                                    for (kmb = 0; kmb < MBR_MAX_PARTS; kmb++) {
                                        if (!s_mbr->parts[kmb].present ||
                s_mbr->parts[kmb].mirror) continue;   /* mirror: shown as its Amiga partition */
                                        {
                                            ULONG mlo = MBR_LBAToCyl(s_mbr->parts[kmb].lba_start,
                                                                       rdb->heads, rdb->sectors);
                                            ULONG mhi = MBR_LBAToCyl(s_mbr->parts[kmb].lba_start +
                                                                       s_mbr->parts[kmb].lba_size - 1,
                                                                       rdb->heads, rdb->sectors);
                                            if (mhi < start_cyl && mhi + 1 > drag_new_min)
                                                drag_new_min = mhi + 1;
                                            if (mlo > start_cyl && mlo - 1 < drag_new_max)
                                                drag_new_max = mlo - 1;
                                            /* the click is on a cylinder this PC
                                               partition uses: no free gap here */
                                            if (mlo <= start_cyl && start_cyl <= mhi)
                                                start_in_use = TRUE;
                                        }
                                    }
                                }
                                if (!start_in_use && drag_new_min <= drag_new_max) {
                                    ULONG ini_hi = start_cyl;
                                    if (ini_hi < drag_new_min) ini_hi = drag_new_min;
                                    if (ini_hi > drag_new_max) ini_hi = drag_new_max;
                                    drag_new       = TRUE;
                                    drag_new_lo    = drag_new_min;
                                    drag_new_hi    = ini_hi;
                                    dbl_part       = -1;
                                    /* Show initial preview immediately */
                                    draw_map(win, rdb, sel, bx, by, bw, bh);
                                    draw_new_part_overlay(win, drag_new_lo, drag_new_hi,
                                                          rdb, bx, by, bw, bh);
                                }
                            }
                        }
                    } else if (code == SELECTUP) {
                        if (drag_mbr_slot >= 0) {
                            UBYTE mslot  = (UBYTE)drag_mbr_slot;
                            ULONG new_hi = drag_mbr_cur_hi;
                            struct MapView v2;
                            drag_mbr_slot = -1;
                            /* the old size back first: the change is made by
                               offer_resize_mbr_part, after its warning */
                            s_mbr->parts[mslot].lba_size = drag_mbr_orig_size;
                            /* same pixel = no change (see the Amiga drag below) */
                            pv_view(rdb, bx, bw, &v2);
                            if (new_hi != drag_mbr_orig_hi &&
                                MapView_X(&v2, new_hi + 1) !=
                                MapView_X(&v2, drag_mbr_orig_hi + 1))
                                offer_resize_mbr_part(win, bd, s_mbr, rdb,
                                                      mslot, new_hi);
                            refresh_listview(win, lv_gad, rdb, sel);
                            draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                        ix, iy, iw, bx, by, bw, bh,
                                        hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                            refresh_all_gadgets(win, glist);
                        } else if (drag_part >= 0) {
                            WORD  confirmed_part = drag_part;
                            BOOL  visually_changed;
                            drag_part = -1;

                            /* Compare rendered pixel columns, not raw cylinder
                               numbers: many cylinders share one screen pixel
                               (MAP_X() in draw_map truncates the same way), so
                               a drag that visually returns to its starting edge
                               can still leave a slightly different cylinder
                               value behind. Snap back to the exact original
                               whenever the edges round-trip to the same pixel,
                               so a no-op drag never triggers the destructive
                               shrink/move confirmation. */
                            {
                                struct MapView v2;
                                LONG  lo_px_orig, hi_px_orig, lo_px_new, hi_px_new;
                                pv_view(rdb, bx, bw, &v2);
                                lo_px_orig = MapView_X(&v2, drag_orig_lo);
                                hi_px_orig = MapView_X(&v2, drag_orig_hi + 1);
                                lo_px_new  = MapView_X(&v2, rdb->parts[confirmed_part].low_cyl);
                                hi_px_new  = MapView_X(&v2, rdb->parts[confirmed_part].high_cyl + 1);

                                visually_changed = (lo_px_orig != lo_px_new) ||
                                                   (hi_px_orig != hi_px_new);
                                if (!visually_changed) {
                                    rdb->parts[confirmed_part].low_cyl  = drag_orig_lo;
                                    rdb->parts[confirmed_part].high_cyl = drag_orig_hi;
                                }
                            }

                            /* Dragged past what old Kickstarts boot from? */
                            if (visually_changed) {
                                struct PartInfo *dp = &rdb->parts[confirmed_part];
                                ULONG d_lo = dp->low_cyl, d_hi = dp->high_cyl;
                                BOOL  was;
                                dp->low_cyl = drag_orig_lo; dp->high_cyl = drag_orig_hi;
                                was = (BOOL)(RDB_BootLimit(rdb, dp) != NULL);
                                dp->low_cyl = d_lo; dp->high_cyl = d_hi;
                                if (!pv_boot_limit_ok(win, rdb, dp, dp->drive_name, was)) {
                                    dp->low_cyl  = drag_orig_lo;
                                    dp->high_cyl = drag_orig_hi;
                                    visually_changed = FALSE;
                                }
                            }

                            /* Only ask if something actually changed */
                            if (visually_changed &&
                                rdb->parts[confirmed_part].is_new) {
                                /* not written yet: no filesystem to resize
                                   and no data to lose - take the new range */
                                dirty = TRUE;
                            } else if (visually_changed)
                            {
                                struct EasyStruct es;
                                char msg[256];
                                ULONG cur_lo = rdb->parts[confirmed_part].low_cyl;
                                ULONG cur_hi = rdb->parts[confirmed_part].high_cyl;
                                /* low_cyl change = partition start moves on disk -> FS
                                   blocks are at wrong offsets -> data destroyed.
                                   high_cyl shrink = end of FS data truncated -> data lost.
                                   high_cyl grow only = safe; offer filesystem resize. */
                                BOOL is_grow = (cur_lo == drag_orig_lo) &&
                                               (cur_hi  > drag_orig_hi);
                                BOOL is_shrink = (cur_lo == drag_orig_lo) &&
                                                 (cur_hi  < drag_orig_hi);
                                int  sh = GROW_NONE;

                                /* A plain end-shrink of an FFS/PFS3/SFS
                                   partition goes through the real shrink
                                   flow (scan + minimum requester + FS
                                   surgery); anything it can't handle falls
                                   back to the legacy destructive prompt. */
                                if (is_shrink)
                                    sh = offer_shrink(win, bd, rdb,
                                            &rdb->parts[confirmed_part],
                                            drag_orig_lo, drag_orig_hi);
                                if (sh != GROW_NONE) {
                                    if (sh != GROW_ABORTED) {
                                        dirty = TRUE;
                                        if (sh != GROW_REMOUNTED &&
                                            !rdb->parts[confirmed_part].is_new)
                                            needs_reboot = TRUE;
                                        refresh_all_gadgets(win, glist);
                                    }
                                } else {

                                LONG r;
                                if (is_grow) {
                                    DP_SNPRINTF(msg, GS(MSG_PV_RESIZE_GROWN_BODY),
                                        rdb->parts[confirmed_part].drive_name);
                                    /* Button slots: 1=Resize, 2=Cancel, 0=Grow w/o resize.
                                       Extra spaces around the destructive option push it
                                       to the right edge and make accidental clicks harder. */
                                    es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_RESIZE_GROW_GADGETS);
                                } else {
                                    DP_SNPRINTF(msg, GS(MSG_PV_RESIZE_SHRUNK_BODY),
                                        rdb->parts[confirmed_part].drive_name);
                                    es.es_GadgetFormat = (UBYTE *)GS(MSG_PV_RESIZE_SHRUNK_GADGETS);
                                }
                                es.es_StructSize   = sizeof(es);
                                es.es_Flags        = 0;
                                es.es_Title        = (UBYTE *)GS(MSG_PV_RESIZE_TITLE);
                                es.es_TextFormat = (UBYTE *)"%s";
                                r = EasyRequest(win, &es, NULL, (IPTR)msg);
                                /* is_grow:  1=Resize, 2=Cancel, 0=Grow without resize
                                   shrink:   1=Yes destroy, 0=Cancel */
                                if (is_grow ? (r == 2) : (r == 0)) {
                                    /* Cancel: revert */
                                    rdb->parts[confirmed_part].low_cyl  = drag_orig_lo;
                                    rdb->parts[confirmed_part].high_cyl = drag_orig_hi;
                                } else {
                                    dirty = TRUE;
                                    if (is_grow && r == 1) {
                                        /* Resize: extend partition + grow FS */
                                        int g = offer_ffs_grow(win, bd, rdb,
                                                       &rdb->parts[confirmed_part],
                                                       drag_orig_hi);
                                        if (g == GROW_NONE) g = offer_pfs_grow(win, bd, rdb,
                                                       &rdb->parts[confirmed_part],
                                                       drag_orig_hi);
                                        if (g == GROW_NONE) g = offer_sfs_grow(win, bd, rdb,
                                                       &rdb->parts[confirmed_part],
                                                       drag_orig_hi);
                                        /* FFS remount avoids the reboot; else need it.
                                           A partition that was never written is not
                                           mounted: its new size needs no reboot. */
                                        if (g != GROW_REMOUNTED && g != GROW_ABORTED &&
                                            !rdb->parts[confirmed_part].is_new) needs_reboot = TRUE;
                                            if (g != GROW_NONE) refresh_all_gadgets(win, glist);
                                    } else {
                                        /* cyl change committed without an FS grow
                                           (is_grow&&r==0, or shrink&&r==1) */
                                        if (!rdb->parts[confirmed_part].is_new)
                                            needs_reboot = TRUE;
                                    }
                                }
                                }   /* end legacy (non-offer_shrink) path */
                            }
                            refresh_listview(win, lv_gad, rdb, sel);
                            draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                        ix, iy, iw, bx, by, bw, bh,
                                        hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                            /* A drag ends in requesters/dialogs over this window; repaint
                               every gadget (list frame, button row, scroller arrows) too. */
                            refresh_all_gadgets(win, glist);
                        } else if (drag_new) {
                            drag_new = FALSE;
                            /* Open Add Partition dialog with dragged range */
                            {
                                struct PartInfo new_pi;
                                memset(&new_pi, 0, sizeof(new_pi));
                                new_pi.is_new = 1;
                                next_drive_name(rdb, new_pi.drive_name);
                                new_pi.dos_type     = 0x444F5301UL;   /* FFS */
                                new_pi.low_cyl      = drag_new_lo;
                                new_pi.high_cyl     = drag_new_hi;
                                new_pi.heads        = rdb->heads;
                                new_pi.sectors      = rdb->sectors;
                                new_pi.boot_pri      = (rdb->num_parts == 0) ? 0 : -128;
                                /* First partition on the disk: bootable by default. */
                                if (rdb->num_parts == 0) new_pi.flags |= 1UL; /* PBFF_BOOTABLE */
                                new_pi.reserved_blks = 2;
                                new_pi.interleave    = 0;
                                recommend_new_part_defaults(rdb,
                                    new_pi.low_cyl, new_pi.high_cyl, &new_pi);
                                new_pi.num_buffer    = 30;
                                new_pi.buf_mem_type  = 0;
                                new_pi.boot_blocks   = 0;
                                new_pi.baud          = 0;
                                new_pi.control       = 0;
                                new_pi.dev_flags     = 0;
                                if (partition_dialog(&new_pi, GS(MSG_PV_DLG_ADD_PART), rdb, TRUE, bd) &&
                                    (rdb->parts[rdb->num_parts++] = new_pi,
                                     pv_new_pc_part_ok(win, bd, rdb))) {
                                    dirty = TRUE;
                                    /* A new partition needs a reboot to mount -
                                       unless it will be quick-formatted (mounted
                                       live).  format_pending_partitions() flags a
                                       reboot if that live mount doesn't happen. */
                                    if (!new_pi.want_format) needs_reboot = TRUE;
                                    refresh_listview(win, lv_gad, rdb, sel);
                                }
                            }
                            draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                        ix, iy, iw, bx, by, bw, bh,
                                        hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                            /* A drag ends in requesters/dialogs over this window; repaint
                               every gadget (list frame, button row, scroller arrows) too. */
                            refresh_all_gadgets(win, glist);
                        } else if (drag_move_part >= 0) {
                            WORD confirmed_move = drag_move_part;
                            ULONG dragged_lo    = rdb->parts[confirmed_move].low_cyl;
                            drag_move_part = -1;

                            /* Restore partition to original position first */
                            rdb->parts[confirmed_move].low_cyl  = drag_move_orig_lo;
                            rdb->parts[confirmed_move].high_cyl = drag_move_orig_hi;

                            if (dragged_lo != drag_move_orig_lo && bd) {
                                /* Partition was dragged - open move dialog pre-filled */
                                if (offer_move_partition(win, bd, rdb,
                                                         &rdb->parts[confirmed_move],
                                                         dragged_lo)) {
                                    needs_reboot = TRUE;
                                    sel = confirmed_move;
                                }
                            }
                            refresh_listview(win, lv_gad, rdb, sel);
                            draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                        ix, iy, iw, bx, by, bw, bh,
                                        hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                            /* A drag ends in requesters/dialogs over this window; repaint
                               every gadget (list frame, button row, scroller arrows) too. */
                            refresh_all_gadgets(win, glist);
                        }
                    }
                    break;

                case IDCMP_MOUSEMOVE:
                    if (zoom_gad && gad == zoom_gad) {
                        /* Pan scroller knob being dragged (Code = new top) */
                        zoom_scrolled(rdb, bx, bw, code);
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                    } else if (drag_mbr_slot >= 0 && rdb && rdb->valid &&
                               s_mbr && s_mbr->valid) {
                        struct MapView v2;
                        struct MBRPart *mp = &s_mbr->parts[drag_mbr_slot];
                        LONG  dpx = (LONG)(mouse_x - drag_mbr_anchor_x);
                        LONG  dcyl;
                        ULONG new_hi;

                        /* delta from the anchor, like the Amiga resize drag */
                        pv_view(rdb, bx, bw, &v2);
                        dcyl = (LONG)MapView_DeltaCyl(&v2,
                                                      (ULONG)(dpx < 0 ? -dpx : dpx));
                        if (dpx < 0) dcyl = -dcyl;
                        if (dcyl < 0 && (ULONG)(-dcyl) > drag_mbr_orig_hi)
                            new_hi = 0;
                        else
                            new_hi = (ULONG)((LONG)drag_mbr_orig_hi + dcyl);
                        if (new_hi < drag_mbr_lo)     new_hi = drag_mbr_lo;
                        if (new_hi > drag_mbr_max_hi) new_hi = drag_mbr_max_hi;

                        drag_mbr_cur_hi = new_hi;
                        mp->lba_size = (new_hi == drag_mbr_orig_hi)
                                       ? drag_mbr_orig_size
                                       : pv_mbr_size_for_hi(mp, rdb, new_hi);
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                        draw_mbr_drag_info(win, rdb, (UBYTE)drag_mbr_slot,
                                           drag_mbr_lo, new_hi, bx, by, bw, bh);
                    } else if (drag_part >= 0 && rdb && rdb->valid) {
                        struct MapView v2;
                        LONG  dpx   = (LONG)(mouse_x - drag_anchor_x);
                        LONG  dcyl;
                        ULONG new_cyl;

                        /* Anchor-relative delta, not an absolute pixel->cylinder
                           mapping: many cylinders share one screen pixel, so an
                           absolute mapping doesn't round-trip - releasing back at
                           the exact starting pixel could land on a different
                           cylinder than drag_orig_hi and falsely report a change.
                           A delta from the anchor guarantees dpx==0 -> dcyl==0. */
                        pv_view(rdb, bx, bw, &v2);
                        dcyl = (LONG)MapView_DeltaCyl(&v2,
                                                      (ULONG)(dpx < 0 ? -dpx : dpx));
                        if (dpx < 0) dcyl = -dcyl;

                        if (dcyl < 0 && (ULONG)(-dcyl) > drag_anchor_cyl)
                            new_cyl = 0;
                        else
                            new_cyl = (ULONG)((LONG)drag_anchor_cyl + dcyl);
                        if (new_cyl < drag_min) new_cyl = drag_min;
                        if (new_cyl > drag_max) new_cyl = drag_max;

                        if (drag_edge == 0)
                            rdb->parts[drag_part].low_cyl  = new_cyl;
                        else
                            rdb->parts[drag_part].high_cyl = new_cyl;

                        draw_map(win, rdb, sel, bx, by, bw, bh);
                        draw_drag_info(win, rdb, drag_part, bx, by, bw, bh);
                    } else if (drag_move_part >= 0 && rdb && rdb->valid) {
                        struct MapView v2;
                        LONG  dpx   = (LONG)(mouse_x - drag_move_anchor_x);
                        LONG  dcyl;
                        ULONG new_lo;

                        /* Convert pixel delta to cylinder delta */
                        pv_view(rdb, bx, bw, &v2);
                        dcyl = (LONG)MapView_DeltaCyl(&v2,
                                                      (ULONG)(dpx < 0 ? -dpx : dpx));
                        if (dpx < 0) dcyl = -dcyl;

                        /* Compute and clamp new lo */
                        if (dcyl < 0 &&
                            (ULONG)(-dcyl) > drag_move_anchor_cyl)
                            new_lo = 0;
                        else
                            new_lo = (ULONG)((LONG)drag_move_anchor_cyl + dcyl);
                        if (new_lo < drag_move_min_lo) new_lo = drag_move_min_lo;
                        if (new_lo > drag_move_max_lo) new_lo = drag_move_max_lo;

                        rdb->parts[drag_move_part].low_cyl  = new_lo;
                        rdb->parts[drag_move_part].high_cyl = new_lo + drag_move_width;

                        draw_map(win, rdb, sel, bx, by, bw, bh);
                        draw_drag_info(win, rdb, drag_move_part, bx, by, bw, bh);
                    } else if (drag_new && rdb && rdb->valid) {
                        struct MapView v2;
                        ULONG cyl;

                        pv_view(rdb, bx, bw, &v2);
                        cyl = MapView_Cyl(&v2, mouse_x);
                        if (cyl < drag_new_min) cyl = drag_new_min;
                        if (cyl > drag_new_max) cyl = drag_new_max;

                        /* lo is always anchored at the left of the free gap */
                        drag_new_lo = drag_new_min;
                        drag_new_hi = cyl;

                        draw_map(win, rdb, sel, bx, by, bw, bh);
                        draw_new_part_overlay(win, drag_new_lo, drag_new_hi,
                                              rdb, bx, by, bw, bh);
                    } else {
                        /* Idle hover - show resize pointer only over a right-edge resize zone,
                         * matching the SELECTDOWN hit-test so the cursor advertises actual intent. */
                        if (ptr_chip) {
                            BOOL want_resize = FALSE;
                            if (rdb && rdb->valid &&
                                mouse_x >= bx && mouse_x < bx + (WORD)bw &&
                                mouse_y >= by && mouse_y < by + (WORD)bh)
                            {
                                struct MapView v2;
                                WORD  blk_in;
                                pv_view(rdb, bx, bw, &v2);
                                blk_in = hit_test_partition(rdb, &v2, mouse_x);
                                if (blk_in >= 0) {
                                    if (map_click_zone(rdb, &v2, blk_in, mouse_x)
                                            == MAPZONE_RESIZE)
                                        want_resize = TRUE;
                                } else {
                                    WORD mb = hit_test_mbr_partition(rdb, &v2, mouse_x);
                                    if (mb >= 0) {
                                        /* a PC partition's bar: its own handle only */
                                        ULONG mlo = 0, mhi = 0;
                                        if (pv_mbr_resize_bounds(bd, s_mbr, rdb,
                                                part_mbr_slot[mb], &mlo, &mhi, NULL) &&
                                            mbr_resize_zone(&v2, mlo, mhi, mouse_x))
                                            want_resize = TRUE;
                                    } else {
                                        WORD ee = 0;
                                        WORD ep = hit_test_edge(rdb, &v2, mouse_x, &ee);
                                        if (ep >= 0 && ee == 1) want_resize = TRUE;
                                    }
                                }
                            }
                            if (want_resize && !ptr_custom) {
                                /* Negative offsets place the sprite up-and-left of
                                 * the mouse so the hot spot (col 7, row 3) lands on
                                 * the actual cursor position. */
                                SetPointer(win, ptr_chip, 7, 16, -7, -3);
                                ptr_custom = TRUE;
                            } else if (!want_resize && ptr_custom) {
                                ClearPointer(win);
                                ptr_custom = FALSE;
                            }
                        }
                    }
                    break;

                case IDCMP_GADGETDOWN:
                    if (gad->GadgetID == GID_PARTLIST) {
                        sel = (WORD)code;
                        pan_to_sel(rdb, sel, bx, bw);
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                    } else if (gad->GadgetID == GID_ZOOMSCROLL) {
                        zoom_scrolled(rdb, bx, bw, code);
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                    }
                    break;

                /* Zoom keys: + (or =) in, - out, 0 whole disk */
                case IDCMP_VANILLAKEY:
                    if (drag_part >= 0 || drag_move_part >= 0 || drag_new ||
                        drag_mbr_slot >= 0)
                        break;
                    if (code == '+' || code == '=' || code == '-') {
                        zoom_step(rdb, sel, bx, bw, (BOOL)(code != '-'));
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                    } else if (code == '0') {
                        zoom_fit(rdb, bx, bw);
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                    }
                    break;

                /* Mouse wheel over the map: zoom around the pointer */
                case IDCMP_RAWKEY:
                    if ((code == NM_WHEEL_UP || code == NM_WHEEL_DOWN) &&
                        !(drag_part >= 0 || drag_move_part >= 0 || drag_new ||
                          drag_mbr_slot >= 0) &&
                        mouse_x >= bx && mouse_x <= bx + (WORD)bw &&
                        mouse_y >= by && mouse_y <= by + (WORD)bh) {
                        zoom_at(rdb, bx, bw, mouse_x,
                                (BOOL)(code == NM_WHEEL_UP));
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                    }
                    break;

                case IDCMP_GADGETUP:
                    switch (gad->GadgetID) {
                    case GID_PARTLIST:
                        sel = (WORD)code;
                        /* Persist the highlight past GADGETUP - see the
                           comment on lvdm_State in lv_render(). A plain
                           GT_SetGadgetAttrsA(GTLV_Selected,...) + RefreshGList
                           does NOT bring the row back once the mouse button
                           is released (confirmed on real KS3.1/3.2
                           hardware). Nothing about the partition data
                           changed here (just which row is highlighted), so
                           use the lightweight redraw instead of re-deriving
                           every row's display string via refresh_listview(). */
                        mark_listview_selection(win, lv_gad, sel);
                        pan_to_sel(rdb, sel, bx, bw);
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                        /* double-click -> open Edit dialog. See
                           quick_double_click() above for why this doesn't
                           use IEQUALIFIER_DOUBLECLICK. */
                        if (sel >= 0 && sel == dbl_list_sel &&
                            quick_double_click(dbl_list_sec, dbl_list_mic,
                                               ev_sec, ev_mic)) {
                            dbl_list_sel = -1;
                            if (sel < (WORD)rdb->num_parts && !part_is_mbr[sel]) {
                                struct PartInfo old = rdb->parts[sel];
                                if (partition_dialog(&rdb->parts[sel],
                                                     GS(MSG_PV_DLG_EDIT_PART), rdb, FALSE, bd)) {
                                    pv_part_edited(win, bd, rdb, &rdb->parts[sel], &old,
                                                   glist, &dirty, &needs_reboot);
                                    refresh_listview(win, lv_gad, rdb, sel);
                                    draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                                ix, iy, iw, bx, by, bw, bh,
                                                hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                }
                            } else if (sel < MAX_LIST_ENTRIES && part_is_mbr[sel] &&
                                       s_mbr && s_mbr->valid) {
                                UBYTE mslot = part_mbr_slot[sel];
                                offer_edit_mbr_part(win, bd, s_mbr, rdb, mslot);
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                            }
                        } else {
                            dbl_list_sel = sel;
                            dbl_list_sec = ev_sec;
                            dbl_list_mic = ev_mic;
                        }
                        break;

                    case GID_ZOOMSCROLL:
                        zoom_scrolled(rdb, bx, bw, code);
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                        break;

                    case GID_ZOOMOUT:
                    case GID_ZOOMIN:
                        zoom_step(rdb, sel, bx, bw,
                                  (BOOL)(gad->GadgetID == GID_ZOOMIN));
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                        break;

                    case GID_ZOOMFIT:
                        zoom_fit(rdb, bx, bw);
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                        break;

                    case GID_ZOOMSEL:
                        zoom_to_sel(rdb, sel, bx, bw);
                        draw_map(win, rdb, sel, bx, by, bw, bh);
                        break;

                    case GID_LASTDISK:
                    case GID_LASTLUN: {
                        /* the gadget's own state, not a toggle of what the
                           table happened to say */
                        ULONG bit = (gad->GadgetID == GID_LASTDISK)
                                    ? RDBFF_LAST : RDBFF_LASTLUN;
                        if (gad->Flags & GFLG_SELECTED) rdb->flags |= bit;
                        else                            rdb->flags &= ~bit;
                        dirty = TRUE;
                        break;
                    }

                    case GID_INITRDB: {
                        ULONG real_cyls = 0, real_heads = 0, real_secs = 0;
                        char  driver_warn[200];

                        driver_warn[0] = '\0';

                        if (bd) {
                            BlockDev_GetGeometry(bd, &real_cyls, &real_heads, &real_secs);

                            /* Warn when READ CAPACITY reports significantly more
                               capacity than TD_GETGEOMETRY - old driver limiting. */
                            if (bd->rc_total_blocks > 0 && bd->td_total_bytes > 0) {
                                UQUAD rc_bytes = (UQUAD)bd->rc_total_blocks *
                                                 bd->rc_block_size;
                                if (rc_bytes > bd->td_total_bytes +
                                               bd->td_total_bytes / 20) {
                                    char td_sz[16], rc_sz[16];
                                    FormatSize(bd->td_total_bytes, td_sz);
                                    FormatSize(rc_bytes, rc_sz);
                                    DP_SNPRINTF(driver_warn, GS(MSG_PV_INIT_DRIVER_WARN),
                                        rc_sz, td_sz);
                                }
                            }
                        }
                        /* Fall back to whatever we already know */
                        if (real_cyls == 0) real_cyls  = rdb->cylinders;
                        if (real_cyls == 0) {
                            /* Auto-detection failed - offer manual entry */
                            if (!geometry_dialog(0, 0, 0,
                                                 &real_cyls, &real_heads, &real_secs))
                                break;
                            /* geometry_dialog validated cyls/heads/secs > 0 */
                        }
                        if (real_heads == 0) real_heads = rdb->heads;
                        if (real_secs  == 0) real_secs  = rdb->sectors;

                        if (rdb->valid) {
                            /* Disk already has an RDB.
                               Loop so "Manual..." can update geometry and re-show dialog. */
                            BOOL geom_retry = TRUE;
                            while (geom_retry) {
                                LONG choice;
                                char msg[512];
                                geom_retry = FALSE;

                                DP_SNPRINTF(msg, GS(MSG_PV_INIT_HAS_RDB_BODY),
                                    (unsigned)rdb->num_parts,
                                    rdb->num_parts == 1 ? "" : "s",
                                    (unsigned long)real_cyls,
                                    (unsigned long)real_heads,
                                    (unsigned long)real_secs,
                                    (unsigned long)rdb->cylinders,
                                    (unsigned long)rdb->heads,
                                    (unsigned long)rdb->sectors,
                                    driver_warn);

                                { BOOL add_mbr = FALSE;
                                  choice = init_rdb_dialog(win, msg, TRUE, &add_mbr);
                                  if (choice == 1 && !init_mounted_ok(win, bd)) choice = 0;
                                if (choice == 1) {
                                    /* Re-init */
                                    BOOL  had_parts = FALSE;
                                    UWORD pk;
                                    /* partitions that are on the disk (not just
                                       added this session) may be mounted */
                                    for (pk = 0; pk < rdb->num_parts && pk < MAX_PARTITIONS; pk++)
                                        if (!rdb->parts[pk].is_new) had_parts = TRUE;
                                    RDB_InitFresh(rdb, real_cyls, real_heads, real_secs);
                                    { struct TagItem st[]={{GTCB_Checked,0},{TAG_DONE,0}};
                                      if (lastdisk_gad) { st[0].ti_Data=(rdb->flags&RDBFF_LAST)?1:0;    GT_SetGadgetAttrsA(lastdisk_gad,win,NULL,st); }
                                      if (lastlun_gad)  { st[0].ti_Data=(rdb->flags&RDBFF_LASTLUN)?1:0; GT_SetGadgetAttrsA(lastlun_gad, win,NULL,st); } }
                                    if (add_mbr && bd) {
                                        rdb->rdb_block_lo = 1;
                                        rdb->block_num    = 1;
                                        /* Nothing is written here: RDB_Write puts the
                                           empty MBR on block 0 when the user presses
                                           Write (rdb.h mbr_init_pending). */
                                        rdb->mbr_init_pending = TRUE;
                                        memset(&mbr_store, 0, sizeof(mbr_store));
                                        mbr_store.valid = TRUE;
                                        s_mbr = &mbr_store;
                                    } else {
                                        /* Fresh RDB goes to block 0, which destroys
                                           any MBR/FAT table on Write - drop the
                                           stale entries so they don't linger as
                                           phantom partitions in the list. */
                                        memset(&mbr_store, 0, sizeof(mbr_store));
                                        s_mbr = NULL;
                                    }
                                    sel   = -1;
                                    /* The partitions just dropped may be mounted;
                                       their handlers keep the old layout.  An
                                       empty table drops nothing: no reboot. */
                                    if (had_parts) needs_reboot = TRUE;
                                    dirty = TRUE;
                                    refresh_listview(win, lv_gad, rdb, sel);
                                    draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                                ix, iy, iw, bx, by, bw, bh,
                                                hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                } else if (choice == 2) {
                                    /* Update Geometry: the CLI NEWGEO rule.  Keep the
                                       RDB's own heads/sectors (partition cylinder
                                       numbers stay valid) and only extend the cylinder
                                       count to cover the whole device.  Reshaping to the
                                       driver's C/H/S broke partitions whose boundaries
                                       were not multiples of the new cylinder (issue #14/3). */
                                    ULONG oc, nc;
                                    char  gmsg[400], sz_rdb[20], sz_dev[20];
                                    struct EasyStruct ges;
                                    ges.es_StructSize = sizeof(ges);
                                    ges.es_Flags      = 0;
                                    ges.es_Title      = (UBYTE *)GS(MSG_PV_INIT_TITLE);
                                    ges.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                                    if (bd && RDB_GrowToDevice(rdb, bd, &oc, &nc)) {
                                        rdb->cylinders = nc;
                                        rdb->hi_cyl    = nc - 1;
                                        dirty = TRUE;
                                        DP_SNPRINTF(gmsg, GS(MSG_PV_INIT_GEOM_GROWN_FMT),
                                            (unsigned long)oc, (unsigned long)nc,
                                            (unsigned long)rdb->heads, (unsigned long)rdb->sectors);
                                        refresh_listview(win, lv_gad, rdb, sel);
                                        draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                                    ix, iy, iw, bx, by, bw, bh,
                                                    hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                    } else {
                                        ULONG bsz = (rdb->blk_size > 0) ? rdb->blk_size : 512;
                                        FormatSize((UQUAD)rdb->cylinders * rdb->heads * rdb->sectors * bsz, sz_rdb);
                                        FormatSize(bd ? bd->total_bytes : 0, sz_dev);
                                        DP_SNPRINTF(gmsg, GS(MSG_PV_INIT_GEOM_SAME_FMT),
                                            (unsigned long)rdb->cylinders, (unsigned long)rdb->heads,
                                            (unsigned long)rdb->sectors, sz_rdb, sz_dev);
                                    }
                                    ges.es_TextFormat = (UBYTE *)"%s";
                                    EasyRequest(win, &ges, NULL, (IPTR)gmsg);
                                } else if (choice == 3) {
                                    /* Manual - re-enter geometry, then re-show dialog */
                                    if (geometry_dialog(real_cyls, real_heads, real_secs,
                                                        &real_cyls, &real_heads, &real_secs))
                                        geom_retry = TRUE;
                                }
                                } /* add_mbr scope */
                                /* choice == 0: Cancel - exit loop */
                            }
                        } else {
                            /* No RDB - confirm and create fresh */
                            BOOL geom_retry = TRUE;
                            while (geom_retry) {
                                LONG choice;
                                char msg_nordb[512];
                                geom_retry = FALSE;

                                DP_SNPRINTF(msg_nordb, GS(MSG_PV_INIT_NO_RDB_BODY),
                                    driver_warn);

                                { BOOL add_mbr2 = FALSE;
                                  choice = init_rdb_dialog(win, msg_nordb, FALSE, &add_mbr2);
                                  if (choice == 1 && !init_mounted_ok(win, bd)) choice = 0;
                                if (choice == 1) {
                                    /* Yes */
                                    RDB_InitFresh(rdb, real_cyls, real_heads, real_secs);
                                    { struct TagItem st[]={{GTCB_Checked,0},{TAG_DONE,0}};
                                      if (lastdisk_gad) { st[0].ti_Data=(rdb->flags&RDBFF_LAST)?1:0;    GT_SetGadgetAttrsA(lastdisk_gad,win,NULL,st); }
                                      if (lastlun_gad)  { st[0].ti_Data=(rdb->flags&RDBFF_LASTLUN)?1:0; GT_SetGadgetAttrsA(lastlun_gad, win,NULL,st); } }
                                    if (add_mbr2 && bd) {
                                        rdb->rdb_block_lo = 1;
                                        rdb->block_num    = 1;
                                        /* Nothing is written here: RDB_Write puts the
                                           empty MBR on block 0 when the user presses
                                           Write (rdb.h mbr_init_pending). */
                                        rdb->mbr_init_pending = TRUE;
                                        memset(&mbr_store, 0, sizeof(mbr_store));
                                        mbr_store.valid = TRUE;
                                        s_mbr = &mbr_store;
                                    } else {
                                        /* Fresh RDB goes to block 0, which destroys
                                           any MBR/FAT table on Write - drop the
                                           stale entries so they don't linger as
                                           phantom partitions in the list. */
                                        memset(&mbr_store, 0, sizeof(mbr_store));
                                        s_mbr = NULL;
                                    }
                                    sel   = -1;
                                    dirty = TRUE;
                                    refresh_listview(win, lv_gad, rdb, sel);
                                    draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                                ix, iy, iw, bx, by, bw, bh,
                                                hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                } else if (choice == 2) {
                                    /* Manual - re-enter geometry, then re-show dialog */
                                    if (geometry_dialog(real_cyls, real_heads, real_secs,
                                                        &real_cyls, &real_heads, &real_secs))
                                        geom_retry = TRUE;
                                }
                                } /* add_mbr2 scope */
                                /* choice == 0 (No): exit loop */
                            }
                        }
                        break;
                    }

                    case GID_QUICK: {
                        /* No questions on a blank disk: table, one bootable
                           partition, write, format.  Asked about are only a
                           disk that is not blank and DOS devices still mounted
                           from this disk (they keep the old layout). */
                        struct PartInfo new_pi;
                        ULONG qc = 0, qh = 0, qs = 0, lo, hi;

                        if (!pv_quick_wanted(bd, rdb)) break;
                        if (!pv_quick_ok(win, bd)) break;
                        BlockDev_GetGeometry(bd, &qc, &qh, &qs);
                        if (qc == 0) qc = rdb->cylinders;
                        if (qh == 0) qh = rdb->heads;
                        if (qs == 0) qs = rdb->sectors;
                        if (!init_mounted_ok(win, bd)) break;

                        RDB_InitFresh(rdb, qc, qh, qs);
                        /* the RDB goes to block 0: an empty PC table there
                           is replaced, not kept beside it */
                        memset(&mbr_store, 0, sizeof(mbr_store));
                        s_mbr = NULL;
                        pv_show_flag_boxes(win, rdb, lastdisk_gad, lastlun_gad);

                        find_free_range(rdb, &lo, &hi);
                        if (lo <= hi) {
                            if (RDB_OldKickstart()) {
                                /* just under 2 GB: safe for the ROM
                                   filesystem and scsi.device */
                                ULONG bsz  = (rdb->blk_size > 0) ? rdb->blk_size : 512;
                                ULONG bpc  = rdb->heads * rdb->sectors;
                                ULONG maxc = (bpc > 0)
                                    ? (ULONG)((0x80000000UL / bsz - 1) / bpc) : 0;
                                if (maxc == 0) maxc = 1;
                                if (hi - lo + 1 > maxc) hi = lo + maxc - 1;
                            }
                            memset(&new_pi, 0, sizeof(new_pi));
                            new_pi.is_new = 1;
                            next_drive_name(rdb, new_pi.drive_name);
                            new_pi.dos_type      = 0x444F5301UL;   /* FFS */
                            new_pi.low_cyl       = lo;
                            new_pi.high_cyl      = hi;
                            new_pi.heads         = rdb->heads;
                            new_pi.sectors       = rdb->sectors;
                            new_pi.boot_pri      = 0;
                            new_pi.flags         = 1UL;            /* PBFF_BOOTABLE */
                            new_pi.reserved_blks = 2;
                            recommend_new_part_defaults(rdb, lo, hi, &new_pi);
                            new_pi.num_buffer    = 30;
                            /* same default label as the Add dialog */
                            {
                                char vn[80];
                                DP_SNPRINTF(vn, "%s - %s", new_pi.drive_name,
                                            GS(MSG_DLG_VOLNAME_DEFAULT));
                                strncpy(new_pi.volume_name, vn,
                                        sizeof(new_pi.volume_name) - 1);
                            }
                            new_pi.want_format   = 1;
                            rdb->parts[rdb->num_parts++] = new_pi;
                            sel = 0;
                        }
                        dirty = TRUE;
                        refresh_listview(win, lv_gad, rdb, sel);
                        draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                    ix, iy, iw, bx, by, bw, bh,
                                    hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                        s_write_noconfirm = TRUE;
                        pv_do_write(win, bd, rdb, FALSE, &dirty, &needs_reboot);
                        s_write_noconfirm = FALSE;
                        refresh_listview(win, lv_gad, rdb, sel);
                        draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                    ix, iy, iw, bx, by, bw, bh,
                                    hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                        break;
                    }

                    case GID_ADD: {
                        struct PartInfo new_pi;
                        ULONG lo, hi;
                        /* table made here only so the dialog has one: taken
                           back when the dialog is cancelled */
                        BOOL  made_rdb = FALSE;
                        ULONG keep_c = rdb->cylinders, keep_h = rdb->heads,
                              keep_s = rdb->sectors, keep_f = rdb->flags;
                        /* a new RDB at block 1 would land on the GPT header */
                        if (pv_gpt_notice(win, rdb, s_mbr)) break;
                        if (!rdb->valid) {
                            made_rdb = TRUE;
                            if (rdb->cylinders == 0) break;
                            RDB_InitFresh(rdb, rdb->cylinders,
                                          rdb->heads, rdb->sectors);
                            /* A PC partition table is on block 0 and its
                               partitions are in the list: the RDB must go to
                               block 1 beside it, not on top of it. */
                            if (s_mbr && s_mbr->valid) {
                                rdb->rdb_block_lo = 1;
                                rdb->block_num    = 1;
                            }
                            { struct TagItem st[]={{GTCB_Checked,0},{TAG_DONE,0}};
                              if (lastdisk_gad) { st[0].ti_Data=(rdb->flags&RDBFF_LAST)?1:0;    GT_SetGadgetAttrsA(lastdisk_gad,win,NULL,st); }
                              if (lastlun_gad)  { st[0].ti_Data=(rdb->flags&RDBFF_LASTLUN)?1:0; GT_SetGadgetAttrsA(lastlun_gad, win,NULL,st); } }
                        }
                        if (rdb->num_parts >= MAX_PARTITIONS) break;
                        find_free_range(rdb, &lo, &hi);
                        if (lo > hi) {
                            if (made_rdb) {
                                memset(rdb, 0, sizeof(*rdb));
                                rdb->cylinders = keep_c;
                                rdb->heads     = keep_h;
                                rdb->sectors   = keep_s;
                                rdb->flags     = keep_f;
                                pv_show_flag_boxes(win, rdb, lastdisk_gad, lastlun_gad);
                            }
                            break;
                        }

                        memset(&new_pi, 0, sizeof(new_pi));
                        new_pi.is_new = 1;
                        next_drive_name(rdb, new_pi.drive_name);
                        new_pi.dos_type     = 0x444F5301UL;   /* FFS */
                        new_pi.low_cyl      = lo;
                        new_pi.high_cyl     = hi;
                        new_pi.heads        = rdb->heads;
                        new_pi.sectors      = rdb->sectors;
                        new_pi.boot_pri      = (rdb->num_parts == 0) ? 0 : -128;
                        /* First partition on the disk: bootable by default. */
                        if (rdb->num_parts == 0) new_pi.flags |= 1UL; /* PBFF_BOOTABLE */
                        new_pi.reserved_blks = 2;
                        new_pi.interleave    = 0;
                        recommend_new_part_defaults(rdb,
                            new_pi.low_cyl, new_pi.high_cyl, &new_pi);
                        new_pi.num_buffer    = 30;
                        new_pi.buf_mem_type  = 0;
                        new_pi.boot_blocks   = 0;
                        new_pi.baud          = 0;
                        new_pi.control       = 0;
                        new_pi.dev_flags     = 0;
                        /* flags: 0 = bootable */

                        if (partition_dialog(&new_pi, GS(MSG_PV_DLG_ADD_PART), rdb, TRUE, bd) &&
                            (rdb->parts[rdb->num_parts++] = new_pi,
                             pv_new_pc_part_ok(win, bd, rdb))) {
                            dirty = TRUE;
                            /* New partition needs a reboot to mount unless it
                               will be quick-formatted (mounted live). */
                            if (!new_pi.want_format) needs_reboot = TRUE;
                            refresh_listview(win, lv_gad, rdb, sel);
                            draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                        ix, iy, iw, bx, by, bw, bh,
                                        hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                        } else if (made_rdb) {
                            /* Cancelled: the disk has no RDB and none was
                               asked for - back to the state before Add. */
                            memset(rdb, 0, sizeof(*rdb));
                            rdb->cylinders = keep_c;
                            rdb->heads     = keep_h;
                            rdb->sectors   = keep_s;
                            /* a Last Disk / Last LUN tick from before Add is
                               still pending (dirty): it stays ticked */
                            rdb->flags     = keep_f;
                            pv_show_flag_boxes(win, rdb, lastdisk_gad, lastlun_gad);
                            refresh_listview(win, lv_gad, rdb, sel);
                            draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                        ix, iy, iw, bx, by, bw, bh,
                                        hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                        }
                        break;
                    }

                    case GID_EDIT:
                        if (sel >= 0 && sel < (WORD)rdb->num_parts) {
                            struct PartInfo old = rdb->parts[sel];
                            if (partition_dialog(&rdb->parts[sel],
                                                 GS(MSG_PV_DLG_EDIT_PART), rdb, FALSE, bd)) {
                                pv_part_edited(win, bd, rdb, &rdb->parts[sel], &old,
                                               glist, &dirty, &needs_reboot);
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                            }
                        } else if (sel >= (WORD)rdb->num_parts && s_mbr && s_mbr->valid) {
                            /* Edit MBR partition */
                            UBYTE mslot = part_mbr_slot[sel];
                            offer_edit_mbr_part(win, bd, s_mbr, rdb, mslot);
                            refresh_listview(win, lv_gad, rdb, sel);
                            draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                        ix, iy, iw, bx, by, bw, bh,
                                        hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                        }
                        break;

                    case GID_DELETE:
                        if (sel >= 0 && sel < (WORD)rdb->num_parts) {
                            struct EasyStruct es;
                            char msg[128];
                            DP_SNPRINTF(msg, GS(MSG_PV_DELETE_BODY),
                                rdb->parts[sel].drive_name);
                            es.es_StructSize   = sizeof(es);
                            es.es_Flags        = 0;
                            es.es_Title        = (UBYTE *)GS(MSG_PV_DELETE_TITLE);
                            es.es_TextFormat = (UBYTE *)"%s";
                            es.es_GadgetFormat = (UBYTE *)GS(MSG_YES_NO);
                            if (EasyRequest(win, &es, NULL, (IPTR)msg) == 1) {
                                UWORD j;
                                /* Remember the name so we can unmount it after
                                   the RDB is written - no reboot needed unless
                                   the unmount fails (volume in use). */
                                if (s_unmount_count < MAX_PARTITIONS) {
                                    strncpy(s_unmount_names[s_unmount_count],
                                            rdb->parts[sel].drive_name, 31);
                                    s_unmount_names[s_unmount_count][31] = '\0';
                                    {
                                        UQUAD b0 = RDB_PartStartBlock(rdb, &rdb->parts[sel]);
                                        UQUAD b1 = RDB_PartEndBlock(rdb, &rdb->parts[sel]);
                                        if (b1 <= b0) { b0 = 1; b1 = 1; }   /* unknown */
                                        s_unmount_first[s_unmount_count] = b0;
                                        s_unmount_last[s_unmount_count]  = b1 - 1;
                                    }
                                    s_unmount_count++;
                                }
                                for (j=(UWORD)sel; j+1 < rdb->num_parts; j++)
                                    rdb->parts[j] = rdb->parts[j+1];
                                rdb->num_parts--;
                                dirty = TRUE;
                                if (sel >= (WORD)rdb->num_parts)
                                    sel = (WORD)rdb->num_parts - 1;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                            }
                        } else if (sel >= (WORD)rdb->num_parts && s_mbr && s_mbr->valid && bd) {
                            /* Delete MBR partition */
                            UBYTE mslot = part_mbr_slot[sel];
                            if (s_mbr->parts[mslot].present) {
                                struct EasyStruct es;
                                static char msg[200];   /* room for a translation */
                                DP_SNPRINTF(msg, GS(MSG_MBR_DEL_BODY_FMT),
                                            s_mbr->parts[mslot].name);
                                es.es_StructSize   = sizeof(es);
                                es.es_Flags        = 0;
                                es.es_Title        = (UBYTE *)GS(MSG_MBR_DEL_TITLE);
                                es.es_TextFormat = (UBYTE *)"%s";
                                es.es_GadgetFormat = (UBYTE *)GS(MSG_YES_NO);
                                if (EasyRequest(win, &es, NULL, (IPTR)msg) == 1) {
                                    s_mbr->parts[mslot].present = FALSE;
                                    if (MBR_Write(bd, s_mbr)) {
                                        sel = (WORD)rdb->num_parts - 1;
                                    } else {
                                        /* Roll back on write failure */
                                        s_mbr->parts[mslot].present = TRUE;
                                    }
                                    refresh_listview(win, lv_gad, rdb, sel);
                                    draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                                ix, iy, iw, bx, by, bw, bh,
                                                hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                }
                            }
                        }
                        break;

                    case GID_MOVE:
                        if (sel >= 0 && sel < (WORD)rdb->num_parts && bd) {
                            if (offer_move_partition(win, bd, rdb, &rdb->parts[sel], 0)) {
                                needs_reboot = TRUE;
                                refresh_listview(win, lv_gad, rdb, sel);
                                draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                            ix, iy, iw, bx, by, bw, bh,
                                            hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                                refresh_all_gadgets(win, glist);
                            }
                        }
                        break;

                    case GID_FILESYS:
                        if (!rdb->valid) {
                            struct EasyStruct es;
                            es.es_StructSize   = sizeof(es);
                            es.es_Flags        = 0;
                            es.es_Title        = (UBYTE *)AMIPART_VERTITLE;
                            es.es_TextFormat   = (UBYTE *)GS(MSG_PV_NO_RDB_INIT_FIRST);
                            es.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
                            EasyRequest(win, &es, NULL);
                        } else {
                            if (filesystem_manager_dialog(rdb))
                                dirty = TRUE;
                        }
                        break;

                    case GID_WRITE:
                        pv_do_write(win, bd, rdb, TRUE, &dirty, &needs_reboot);
                        break;

                    case GID_BACK:
                        if (!pv_exit_ok(win, bd, rdb, FALSE, &dirty, &needs_reboot))
                            break;
                        running = FALSE; break;
                    }
                    break;

                case IDCMP_INACTIVEWINDOW:
                    /* The window lost the input focus in the middle of a
                       map drag: the mouse-up goes elsewhere and the drag
                       would stay live, following the pointer on the next
                       visit.  Cancel it and put the old values back. */
                    if (drag_part >= 0 || drag_move_part >= 0 || drag_new ||
                        drag_mbr_slot >= 0) {
                        if (drag_mbr_slot >= 0) {
                            s_mbr->parts[drag_mbr_slot].lba_size = drag_mbr_orig_size;
                            drag_mbr_slot = -1;
                        }
                        if (drag_part >= 0) {
                            rdb->parts[drag_part].low_cyl  = drag_orig_lo;
                            rdb->parts[drag_part].high_cyl = drag_orig_hi;
                            drag_part = -1;
                        }
                        if (drag_move_part >= 0) {
                            rdb->parts[drag_move_part].low_cyl  = drag_move_orig_lo;
                            rdb->parts[drag_move_part].high_cyl = drag_move_orig_hi;
                            drag_move_part = -1;
                        }
                        drag_new = FALSE;
                        if (ptr_custom) { ClearPointer(win); ptr_custom = FALSE; }
                        refresh_listview(win, lv_gad, rdb, sel);
                        draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                    ix, iy, iw, bx, by, bw, bh,
                                    hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                    }
                    break;

                case IDCMP_NEWSIZE: {
                    struct Gadget    *new_glist = NULL, *new_lv = NULL;
                    struct Gadget    *new_ldisk = NULL, *new_llun = NULL;
                    struct Gadget    *new_zoom = NULL;
                    struct PartLayout new_lay;
                    UWORD fh = pv_text_h(win);

                    /* Cancel any in-progress drag - restore partition to pre-drag state */
                    if (drag_mbr_slot >= 0) {
                        s_mbr->parts[drag_mbr_slot].lba_size = drag_mbr_orig_size;
                        drag_mbr_slot = -1;
                    }
                    if (drag_part >= 0) {
                        rdb->parts[drag_part].low_cyl  = drag_orig_lo;
                        rdb->parts[drag_part].high_cyl = drag_orig_hi;
                        drag_part = -1;
                    }

                    /* Reset pointer - map position changes after resize */
                    if (ptr_custom) { ClearPointer(win); ptr_custom = FALSE; }

                    RemoveGList(win, glist, -1);
                    FreeGadgets(glist);
                    glist = NULL; lv_gad = NULL;
                    lastdisk_gad = NULL; lastlun_gad = NULL; zoom_gad = NULL;
                    s_zoom_row = NULL;
                    s_zl_w = 0;

                    /* Erase the window interior so stale gadget imagery
                       (buttons that moved, old Cyl labels, etc.) is gone
                       before the new layout is drawn. */
                    EraseRect(win->RPort,
                              win->BorderLeft,  win->BorderTop,
                              (WORD)win->Width  - (WORD)win->BorderRight  - 1,
                              (WORD)win->Height - (WORD)win->BorderBottom - 1);

                    if (build_gadgets(vi,
                                      (UWORD)win->Width,  (UWORD)win->Height,
                                      (UWORD)win->BorderLeft,  (UWORD)win->BorderTop,
                                      (UWORD)win->BorderRight, (UWORD)win->BorderBottom,
                                      fh, win->WScreen->Font, rdb->flags,
                                      &new_glist, &new_lv, &new_ldisk, &new_llun,
                                      &new_zoom, &new_lay,
                                      pv_quick_wanted(bd, rdb))) {
                        glist  = new_glist;
                        lv_gad = new_lv;
                        lastdisk_gad = new_ldisk;
                        lastlun_gad  = new_llun;
                        zoom_gad     = new_zoom;
                        ix = new_lay.ix; iy = new_lay.iy; iw = new_lay.iw;
                        bx = new_lay.bx; by = new_lay.by;
                        bw = new_lay.bw; bh = new_lay.bh;
                        hx = new_lay.hx; hy = new_lay.hy; hw = new_lay.hw;

                        AddGList(win, glist, (UWORD)-1, -1, NULL);
                        RefreshGList(glist, win, NULL, -1);
                        GT_RefreshWindow(win, NULL);
                        s_zoom_row = zoom_gad;
                        sync_zoom_scroller(win, zoom_gad, rdb, bx, bw, TRUE);

                        /* Scroll the selected row back into view. Note:
                           GTLV_Selected is NOT set here - lv_render()'s
                           highlight is driven entirely by g_part_sel (see
                           its comment), which already equals sel and
                           doesn't need restoring; the gadget's own native
                           GTLV_Selected attribute is never read by the
                           render hook, so setting it here would be dead. */
                        if (sel >= 0) {
                            /* V37 has no GTLV_MakeVisible: select the row
                               in the gadget's own display instead */
                            struct TagItem mv[] = {
                                { GTLV_MakeVisible, (ULONG)sel },
                                { TAG_DONE, 0 }
                            };
                            if (!gui_gt_v39()) mv[0].ti_Tag = GTLV_Selected;
                            GT_SetGadgetAttrsA(lv_gad, win, NULL, mv);
                        }

                        draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                    ix, iy, iw, bx, by, bw, bh,
                                    hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                    }
                    break;
                }

                case IDCMP_REFRESHWINDOW:
                    GT_BeginRefresh(win);
                    GT_EndRefresh(win, TRUE);
                    draw_static(win, devname, unit, rdb, (bd ? bd->disk_brand : ""),
                                ix, iy, iw, bx, by, bw, bh,
                                hx, hy, hw, sel, lastdisk_gad, lastlun_gad);
                    /* Redraw every gadget (incl. the bottom button row) - GadTools
                       only auto-refreshes the damaged region, which can leave
                       buttons blank after sub-windows (grow progress / requesters)
                       overlapped them. */
                    if (glist) RefreshGList(glist, win, NULL, -1);
                    break;
                }
                /* A grow, shrink or move writes the table itself.  Written:
                   disk and memory agree again, nothing is left to save.
                   Failed after the filesystem / data was changed: the table
                   MUST still be written - see pv_exit_ok(). */
                if (pv_rdb_result == PV_RDB_WRITTEN) {
                    dirty = FALSE; s_fs_ahead = FALSE;
                    pv_badb_lost_note(win, bd);
                } else if (pv_rdb_result == PV_RDB_FAILED) {
                    dirty = TRUE;  s_fs_ahead = TRUE;
                }
                /* The disk got its first table, or lost its last one (Init,
                   Add, Quick Setup, Undo, Clear, a restore ...): the Quick
                   Setup button goes or comes.  The button row is laid out
                   again the same way as after a window resize. */
                if (running && iclass != IDCMP_NEWSIZE &&
                    pv_quick_wanted(bd, rdb) != s_quick_shown) {
                    iclass = IDCMP_NEWSIZE;
                    goto redispatch;
                }
            }
            /* Keep the pan scroller in step with zoom/pan and disk changes. */
            sync_zoom_scroller(win, zoom_gad, rdb, bx, bw, FALSE);
            /* Flag/clear pending writes in the titlebar when the state changes. */
            if (dirty != last_dirty || s_title_progress) {
                set_title_dirty(win, devname, unit, dirty);
                last_dirty = dirty;
                s_title_progress = FALSE;
            }
        }
    }

cleanup:
    s_zoom_row = NULL;
    s_zl_w = 0;
    RDB_SetWriteProgressHook(NULL, NULL);
    if (win) {
        if (ptr_custom) ClearPointer(win);
        ClearMenuStrip(win);
        if (glist) RemoveGList(win, glist, -1);
        CloseWindow(win);
    }
    if (ptr_chip)  FreeVec(ptr_chip);
    if (menu)      FreeMenus(menu);
    if (glist)     FreeGadgets(glist);
    if (vi)        FreeVisualInfo(vi);
    if (scr)       UnlockPubScreen(NULL, scr);
    {
        struct Screen *ws = LockPubScreen(NULL);
        if (ws) { free_pens(ws); UnlockPubScreen(NULL, ws); }
    }
    if (rdb)  { RDB_FreeCode(rdb); FreeVec(rdb); }
    if (bd)   BlockDev_Close(bd);
    vrdb_end();   /* list-dialog buffer, normally already released */
    /* The editor could not be opened for lack of memory.  Said only now,
       with everything above freed, so the requester itself has room. */
    if (nomem) {
        struct EasyStruct nes;
        static char nmsg[300];
        char ndn[PV_TITLE_DEV_MAX + 1];
        DP_SNPRINTF(nmsg, GS(MSG_PV_NOMEM_OPEN_FMT),
                    pv_title_devname(devname, ndn, sizeof(ndn)),
                    (unsigned long)unit);
        nes.es_StructSize   = sizeof(nes);
        nes.es_Flags        = 0;
        nes.es_Title        = (UBYTE *)AMIPART_VERTITLE;
        nes.es_TextFormat   = (UBYTE *)"%s";
        nes.es_GadgetFormat = (UBYTE *)GS(MSG_OK);
        EasyRequest(NULL, &nes, NULL, (IPTR)nmsg);
    }
    return exit_req;
}
