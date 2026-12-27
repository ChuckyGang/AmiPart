/*
 * mbr.c - PC Master Boot Record read / write for AmiPart.
 */

#include <exec/memory.h>
#include <proto/exec.h>

#include "clib.h"
#include "rdb.h"
#include "mbr.h"
#include "locale_support.h"

extern struct ExecBase *SysBase;

/* ------------------------------------------------------------------ */
/* Type table                                                           */
/* ------------------------------------------------------------------ */

static const struct { UBYTE type; const char *name; } s_types[] = {
    { MBRT_FAT32,    "FAT32"      },
    { MBRT_FAT32LBA, "FAT32 LBA"  },
    { MBRT_FAT16,    "FAT16"      },
    { MBRT_LINUX,    "Linux"      },
    { MBRT_LINSWAP,  "Linux Swap" },
    { MBRT_EMU68,    "Emu68"      },
};
#define S_NTYPES ((UWORD)(sizeof(s_types) / sizeof(s_types[0])))

/* Parse a type name to its byte code (case-insensitive).
   Accepted: FAT32, FAT32LBA, FAT16, LINUX, LINUXSWAP, EMU68 (or 0x76).
   Returns MBRT_EMPTY (0) if name is not recognised. */
UBYTE MBR_ParseType(const char *name)
{
    static const struct { const char *key; UBYTE code; } tbl[] = {
        { "FAT32",     MBRT_FAT32    },
        { "FAT32LBA",  MBRT_FAT32LBA },
        { "FAT16",     MBRT_FAT16    },
        { "LINUX",     MBRT_LINUX    },
        { "LINUXSWAP", MBRT_LINSWAP  },
        { "EMU68",     MBRT_EMU68    },
        { "0X76",      MBRT_EMU68    },
    };
    UWORD t;
    for (t = 0; t < sizeof(tbl)/sizeof(tbl[0]); t++) {
        const char *a = name, *b = tbl[t].key;
        for (;;) {
            char ca = *a++, cb = *b++;
            if (ca >= 'a' && ca <= 'z') ca -= 32;
            if (ca != cb) break;
            if (ca == '\0') return tbl[t].code;
        }
    }
    return MBRT_EMPTY;
}

void MBR_TypeName(UBYTE type, char *buf)
{
    UWORD i;
    for (i = 0; i < S_NTYPES; i++) {
        if (s_types[i].type == type) {
            snprintf(buf, 12, "%s", s_types[i].name);
            return;
        }
    }
    sprintf(buf, "0x%02X", (unsigned)type);
}

/* ------------------------------------------------------------------ */
/* MBR_Count                                                            */
/* ------------------------------------------------------------------ */

UBYTE MBR_Count(const struct MBRInfo *mbr)
{
    UBYTE n = 0, i;
    if (!mbr || !mbr->valid) return 0;
    for (i = 0; i < MBR_MAX_PARTS; i++)
        if (mbr->parts[i].present) n++;
    return n;
}

BOOL MBR_HasGPT(const struct MBRInfo *mbr)
{
    UBYTE i;
    if (!mbr || !mbr->valid) return FALSE;
    for (i = 0; i < MBR_MAX_PARTS; i++)
        if (mbr->parts[i].present && mbr->parts[i].type == MBRT_GPT) return TRUE;
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* MBR_CylToLBA / MBR_LBAToCyl                                         */
/* ------------------------------------------------------------------ */

ULONG MBR_CylToLBA(ULONG cyl, ULONG heads, ULONG sectors)
{
    return cyl * heads * sectors;
}

ULONG MBR_LBAToCyl(ULONG lba, ULONG heads, ULONG sectors)
{
    if (heads == 0 || sectors == 0) return 0;
    return lba / (heads * sectors);
}

/* ------------------------------------------------------------------ */
/* MBR_Read                                                             */
/* ------------------------------------------------------------------ */

BOOL MBR_Read(struct BlockDev *bd, struct MBRInfo *mbr)
{
    UBYTE *buf;
    UWORD  i;

    memset(mbr, 0, sizeof(*mbr));
    if (!bd) return FALSE;

    buf = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) return FALSE;

    if (!BlockDev_ReadBlock(bd, 0, buf)) {
        FreeVec(buf);
        return FALSE;
    }

    /* No 0x55AA signature - not an MBR, but not an error */
    if (buf[510] != 0x55 || buf[511] != 0xAA) {
        FreeVec(buf);
        return TRUE;   /* mbr->valid stays FALSE */
    }

    /* Parse the four entries with SANITY VALIDATION (2026-07-20): a FAT
       boot sector also ends in 0x55AA, and bytes 446-509 are then boot
       CODE - the old unvalidated parse showed them as phantom garbage
       partitions.  An entry is sane when the boot flag is 0x00/0x80 and
       its LBA range is non-empty and inside the disk; present entries
       must also not overlap each other.
       An entry that only runs PAST THE END of the disk no longer hides the
       whole table (unless block 0 also looks like a FAT boot sector): it is
       kept and marked past_end, so the user sees it and can fix it - e.g.
       an Emu68 0x76 unit sized for a larger card. */
    {
        UQUAD total_blocks = bd->total_bytes / 512;
        BOOL  sane = TRUE;
        BOOL  any_past_end = FALSE;
        UWORD npresent = 0;

        for (i = 0; i < MBR_MAX_PARTS && sane; i++) {
            UBYTE *e = buf + 446 + i * 16;
            struct MBRPart *p = &mbr->parts[i];

            p->type      = e[4];
            p->present   = (p->type != MBRT_EMPTY);
            p->active    = (e[0] == MBR_ACTIVE);
            p->lba_start = (ULONG)e[8]  | ((ULONG)e[9]  << 8)
                         | ((ULONG)e[10] << 16) | ((ULONG)e[11] << 24);
            p->lba_size  = (ULONG)e[12] | ((ULONG)e[13] << 8)
                         | ((ULONG)e[14] << 16) | ((ULONG)e[15] << 24);
            p->past_end  = FALSE;
            snprintf(p->name, sizeof(p->name), "MBR%u", i + 1);

            if (!p->present) continue;
            npresent++;
            if (e[0] != 0x00 && e[0] != MBR_ACTIVE) { sane = FALSE; break; }
            if (p->lba_start == 0 || p->lba_size == 0) { sane = FALSE; break; }
            if (total_blocks > 0 && (UQUAD)p->lba_start >= total_blocks) {
                sane = FALSE; break;
            }
            /* A GPT protective entry often says 0xFFFFFFFF blocks whatever
               the disk size: normal, not a layout for a larger disk. */
            if (total_blocks > 0 && p->type != MBRT_GPT &&
                (UQUAD)p->lba_start + p->lba_size > total_blocks) {
                p->past_end  = TRUE;
                any_past_end = TRUE;
            }
            {
                UWORD j;
                for (j = 0; j < i; j++) {
                    struct MBRPart *q = &mbr->parts[j];
                    if (!q->present) continue;
                    /* 64-bit sums: start + size of a past-the-end entry
                       can pass 2^32 and must not wrap to a small number */
                    if ((UQUAD)p->lba_start < (UQUAD)q->lba_start + q->lba_size &&
                        (UQUAD)q->lba_start < (UQUAD)p->lba_start + p->lba_size) {
                        sane = FALSE; break;
                    }
                }
            }
        }

        /* FAT BPB heuristics: x86 jump opcode + a sane bytes-per-sector
           and sectors-per-cluster.  Only consulted when the entry table
           did NOT validate (or is empty) - a real MBR with sane entries
           always wins. */
        {
            BOOL bpb = (buf[0] == 0xEB || buf[0] == 0xE9);
            if (bpb) {
                UWORD bps = (UWORD)buf[11] | ((UWORD)buf[12] << 8);
                UBYTE spc = buf[13];
                if (!(bps == 512 || bps == 1024 || bps == 2048 || bps == 4096))
                    bpb = FALSE;
                if (spc == 0 || (spc & (spc - 1)) != 0)
                    bpb = FALSE;
            }
            if (sane && npresent > 0 && !(any_past_end && bpb)) {
                mbr->valid = TRUE;
            } else if (bpb) {
                mbr->superfloppy = TRUE;      /* FAT disk, no partition table */
                memset(mbr->parts, 0, sizeof(mbr->parts));
            } else if (sane) {
                mbr->valid = TRUE;            /* empty-but-sane MBR (NEWMBR) */
            } else {
                memset(mbr->parts, 0, sizeof(mbr->parts));  /* garbage 55AA */
            }
        }
    }

    FreeVec(buf);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* MBR_Write                                                            */
/* ------------------------------------------------------------------ */

BOOL MBR_Write(struct BlockDev *bd, struct MBRInfo *mbr)
{
    UBYTE *buf;
    UWORD  i;
    BOOL   ok;

    if (!bd || !mbr) return FALSE;

    buf = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) return FALSE;

    /* Preserve the existing boot-code area (bytes 0-445).  A block 0 that
       cannot be READ is not rewritten from zeros: nothing is known about
       what it holds (boot code, or an RDSK - see below). */
    if (!BlockDev_ReadBlock(bd, 0, buf)) {
        FreeVec(buf);
        return FALSE;
    }

    /* Refuse if block 0 holds a RigidDiskBlock: stamping partition entries
       and the 0x55AA signature into its tail breaks the RDSK checksum and
       kills the RDB.  An MBR may only coexist with an RDB at block 1+. */
    if (buf[0] == 'R' && buf[1] == 'D' && buf[2] == 'S' && buf[3] == 'K') {
        FreeVec(buf);
        return FALSE;
    }

    for (i = 0; i < MBR_MAX_PARTS; i++) {
        UBYTE *e = buf + 446 + i * 16;
        struct MBRPart *p = &mbr->parts[i];

        memset(e, 0, 16);
        if (!p->present) continue;

        e[0] = p->active ? MBR_ACTIVE : 0x00;
        /* CHS fields: use LBA-mode placeholder (0xFEFFFF). */
        e[1] = 0xFE; e[2] = 0xFF; e[3] = 0xFF;
        e[4] = p->type;
        e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;
        /* LBA start (little-endian) */
        e[8]  = (UBYTE)( p->lba_start        & 0xFF);
        e[9]  = (UBYTE)((p->lba_start >>  8) & 0xFF);
        e[10] = (UBYTE)((p->lba_start >> 16) & 0xFF);
        e[11] = (UBYTE)((p->lba_start >> 24) & 0xFF);
        /* LBA size (little-endian) */
        e[12] = (UBYTE)( p->lba_size        & 0xFF);
        e[13] = (UBYTE)((p->lba_size >>  8) & 0xFF);
        e[14] = (UBYTE)((p->lba_size >> 16) & 0xFF);
        e[15] = (UBYTE)((p->lba_size >> 24) & 0xFF);
    }

    buf[510] = 0x55;
    buf[511] = 0xAA;

    ok = BlockDev_WriteBlock(bd, 0, buf);
    FreeVec(buf);
    return ok;
}

/* ------------------------------------------------------------------ */
/* MBR_WriteEmpty                                                       */
/* ------------------------------------------------------------------ */

BOOL MBR_WriteEmpty(struct BlockDev *bd)
{
    UBYTE *buf;
    BOOL   ok;

    if (!bd) return FALSE;

    buf = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) return FALSE;

    buf[510] = 0x55;
    buf[511] = 0xAA;

    ok = BlockDev_WriteBlock(bd, 0, buf);
    FreeVec(buf);
    return ok;
}

/* [first, end) of a present entry; FALSE for an empty one. */
static BOOL mbr_part_range(const struct MBRPart *mp, UQUAD *first, UQUAD *end)
{
    if (!mp->present || mp->lba_size == 0) return FALSE;
    *first = mp->lba_start;
    *end   = (UQUAD)mp->lba_start + mp->lba_size;
    return TRUE;
}

/* The same for a PC partition that is in the way of Amiga partitions: a
   mirror entry follows its own partition and never is. */
static BOOL mbr_obstacle_range(const struct MBRPart *mp, UQUAD *first, UQUAD *end)
{
    if (mp->mirror) return FALSE;
    return mbr_part_range(mp, first, end);
}

WORD MBR_FindOverlap(const struct MBRInfo *mbr, UQUAD start, UQUAD end,
                     UQUAD old_start, UQUAD old_end)
{
    WORD  best = -1;
    UQUAD best_s = 0;
    UWORD i;

    if (!mbr || !mbr->valid || end <= start) return -1;
    for (i = 0; i < MBR_MAX_PARTS; i++) {
        UQUAD s, e;
        if (!mbr_obstacle_range(&mbr->parts[i], &s, &e)) continue;
        if (!(start < e && s < end)) continue;
        if (old_end > old_start && old_start < e && s < old_end) continue;
        if (best < 0 || s < best_s) { best = (WORD)i; best_s = s; }
    }
    return best;
}

void MBR_PartCyls(const struct MBRPart *mp, UQUAD cyl_blocks,
                  ULONG *lo, ULONG *hi, ULONG *after)
{
    UQUAD s = 0, e = 0, v;
    if (cyl_blocks == 0) cyl_blocks = 1;
    if (!mbr_part_range(mp, &s, &e)) { s = 0; e = 1; }
    v = s / cyl_blocks;                       if (lo)    *lo    = (ULONG)v;
    v = (e - 1) / cyl_blocks;                 if (hi)    *hi    = (ULONG)v;
    v = (e + cyl_blocks - 1) / cyl_blocks;    if (after) *after = (ULONG)v;
}

void MBR_PartBounds(const struct MBRInfo *mbr, const struct RDBInfo *rdb,
                    const struct PartInfo *pi, ULONG *left_end,
                    ULONG *right_start)
{
    UQUAD cb, ps, pe;
    UWORD i;

    if (!mbr || !mbr->valid || !rdb || !pi) return;
    cb = RDB_PartCylBlocks(rdb, pi);
    if (cb == 0) return;
    ps = RDB_PartStartBlock(rdb, pi);
    pe = RDB_PartEndBlock(rdb, pi);
    for (i = 0; i < MBR_MAX_PARTS; i++) {
        UQUAD s, e;
        ULONG lo, after;
        if (!mbr_obstacle_range(&mbr->parts[i], &s, &e)) continue;
        MBR_PartCyls(&mbr->parts[i], cb, &lo, NULL, &after);
        if (e <= ps) {                       /* PC partition below */
            if (left_end && after > *left_end) *left_end = after;
        } else if (s >= pe) {                /* PC partition above */
            if (right_start && lo < *right_start) *right_start = lo;
        }
        /* else: already on the partition's own blocks (stale entry) */
    }
}

ULONG MBR_PartMaxHighCyl(const struct MBRInfo *mbr, const struct RDBInfo *rdb,
                         const struct PartInfo *pi, ULONG lo)
{
    ULONG hi = RDB_PartMaxHighCyl(rdb, pi, lo);
    UQUAD cb = RDB_PartCylBlocks(rdb, pi);
    WORD  slot;
    ULONG mlo;

    if (cb == 0 || hi < lo) return hi;
    slot = MBR_FindOverlap(mbr, cb * lo, cb * ((UQUAD)hi + 1),
                           RDB_PartStartBlock(rdb, pi), RDB_PartEndBlock(rdb, pi));
    if (slot < 0) return hi;
    MBR_PartCyls(&mbr->parts[slot], cb, &mlo, NULL, NULL);
    if (mlo <= lo) return lo > 0 ? lo - 1 : 0;      /* no room at all */
    return mlo - 1;
}

ULONG MBR_FreeCylFrom(const struct MBRInfo *mbr, const struct RDBInfo *rdb,
                      ULONG cyl)
{
    UQUAD cb;
    UWORD guard;
    if (!mbr || !mbr->valid || !rdb) return cyl;
    cb = (UQUAD)rdb->heads * rdb->sectors;
    if (cb == 0) return cyl;
    for (guard = 0; guard <= MBR_MAX_PARTS; guard++) {
        ULONG after;
        WORD  slot = MBR_FindOverlap(mbr, cb * cyl, cb * ((UQUAD)cyl + 1), 0, 0);
        if (slot < 0) break;
        MBR_PartCyls(&mbr->parts[slot], cb, NULL, NULL, &after);
        if (after <= cyl) break;
        cyl = after;
    }
    return cyl;
}

ULONG MBR_CylAfterAll(const struct MBRInfo *mbr, const struct RDBInfo *rdb,
                      ULONG cyl)
{
    UQUAD cb;
    UWORD i;
    if (!mbr || !mbr->valid || !rdb) return cyl;
    cb = (UQUAD)rdb->heads * rdb->sectors;
    if (cb == 0) return cyl;
    for (i = 0; i < MBR_MAX_PARTS; i++) {
        ULONG after;
        if (!mbr->parts[i].present || mbr->parts[i].lba_size == 0) continue;
        if (mbr->parts[i].mirror) continue;
        MBR_PartCyls(&mbr->parts[i], cb, NULL, NULL, &after);
        if (after > cyl) cyl = after;
    }
    return cyl;
}

WORD MBR_CylRangeHit(const struct MBRInfo *mbr, const struct RDBInfo *rdb,
                     ULONG lo, ULONG hi, ULONG *mlo, ULONG *mhi)
{
    UQUAD cb;
    WORD  slot;
    if (!mbr || !mbr->valid || !rdb || lo > hi) return -1;
    cb = (UQUAD)rdb->heads * rdb->sectors;
    if (cb == 0) return -1;
    slot = MBR_FindOverlap(mbr, cb * lo, cb * ((UQUAD)hi + 1), 0, 0);
    if (slot >= 0) MBR_PartCyls(&mbr->parts[slot], cb, mlo, mhi, NULL);
    return slot;
}

BOOL MBR_PartOnRDBBlocks(const struct MBRPart *mp, const struct RDBInfo *rdb)
{
    UQUAD s, e;
    if (!mp || !rdb || !rdb->valid) return FALSE;
    if (!mbr_part_range(mp, &s, &e)) return FALSE;
    return (BOOL)(s <= (UQUAD)RDB_LastMetaBlock(rdb) &&
                  (UQUAD)rdb->block_num < e);
}

int MBR_ZeroRefusal(const struct MBRPart *mp, const struct RDBInfo *rdb,
                    UQUAD disk_blocks, WORD *part)
{
    UQUAD s, e;
    if (part) *part = -1;
    if (!mp || !mbr_part_range(mp, &s, &e)) return MBR_ZR_BLOCK0;
    if (s == 0) return MBR_ZR_BLOCK0;
    if (mp->past_end || e > 0x100000000ULL ||
        (disk_blocks > 0 && e > disk_blocks)) return MBR_ZR_PAST_END;
    if (rdb && rdb->valid) {
        WORD  h;
        ULONG last = RDB_LastMetaBlock(rdb);
        ULONG lay  = RDB_LayoutLastBlock(rdb);
        if (lay > last) last = lay;
        if (s <= (UQUAD)last && (UQUAD)rdb->block_num < e) return MBR_ZR_RDB;
        h = RDB_FindOverlap(rdb, s, e, NULL);
        if (h >= 0) { if (part) *part = h; return MBR_ZR_PART; }
    }
    return MBR_ZR_OK;
}

WORD MBR_PartOverlapsRDB(const struct MBRPart *mp, const struct RDBInfo *rdb)
{
    UQUAD mlo, mhi;
    UWORD i;

    if (!mp || !mp->present || mp->lba_size == 0) return -1;
    if (!rdb || !rdb->valid) return -1;
    mlo = mp->lba_start;
    mhi = mlo + mp->lba_size - 1;
    for (i = 0; i < rdb->num_parts; i++) {
        const struct PartInfo *pi = &rdb->parts[i];
        UQUAD plo = RDB_PartStartBlock(rdb, pi);
        UQUAD pend = RDB_PartEndBlock(rdb, pi);      /* first block after */
        if (pend <= plo) continue;
        if (mlo < pend && plo <= mhi) return (WORD)i;
    }
    return -1;
}

/* A PC type whose filesystem a PC mounts and writes without asking. */
static BOOL mbr_type_is_pc_fs(UBYTE type)
{
    switch (type) {
    case 0x01: case 0x04: case 0x06: case 0x0E:     /* FAT12 / FAT16 */
    case 0x0B: case 0x0C:                           /* FAT32 */
    case 0x07:                                      /* NTFS / exFAT */
        return TRUE;
    }
    return FALSE;
}

/* A DosType of a filesystem only the Amiga side reads. */
static BOOL dostype_is_amiga_fs(ULONG dt)
{
    switch (dt & 0xFFFFFF00UL) {
    case 0x444F5300UL:      /* DOS  OFS / FFS */
    case 0x50465300UL:      /* PFS */
    case 0x70667300UL:      /* pfs */
    case 0x50445300UL:      /* PDS */
    case 0x53465300UL:      /* SFS */
    case 0x41465300UL:      /* AFS */
    case 0x6D754600UL:      /* muF */
        return TRUE;
    }
    return FALSE;
}

WORD MBR_PartMirrorsRDB(const struct MBRPart *mp, const struct RDBInfo *rdb)
{
    UQUAD s, e;
    UWORD i;

    if (!mp || !rdb || !rdb->valid) return -1;
    if (!mbr_part_range(mp, &s, &e)) return -1;
    for (i = 0; i < rdb->num_parts; i++) {
        const struct PartInfo *pi = &rdb->parts[i];
        UQUAD plo  = RDB_PartStartBlock(rdb, pi);
        UQUAD pend = RDB_PartEndBlock(rdb, pi);      /* first block after */
        if (pend <= plo || plo != s || pend != e) continue;
        /* FAT/NTFS on the PC side, an Amiga filesystem on the other: not
           one partition in two tables but an old entry that happens to
           fit - the PC would still take it for its own. */
        if (mbr_type_is_pc_fs(mp->type) && dostype_is_amiga_fs(pi->dos_type))
            return -1;
        return (WORD)i;
    }
    return -1;
}

BOOL MBR_PartIsStale(const struct MBRPart *mp, const struct RDBInfo *rdb)
{
    if (mp && mp->mirror) return FALSE;      /* follows its partition */
    if (MBR_PartOnRDBBlocks(mp, rdb)) return TRUE;
    return (BOOL)(MBR_PartOverlapsRDB(mp, rdb) >= 0 &&
                  MBR_PartMirrorsRDB(mp, rdb) < 0);
}

/* ------------------------------------------------------------------ */
/* One partition in both tables                                        */
/* ------------------------------------------------------------------ */

BOOL MBR_MirrorTypeOK(UBYTE type, ULONG dos_type)
{
    return (BOOL)!(mbr_type_is_pc_fs(type) && dostype_is_amiga_fs(dos_type));
}

UBYTE MBR_DefaultType(const struct RDBInfo *rdb, const struct PartInfo *pi)
{
    ULONG id = pi->dos_type & 0xFFFFFF00UL;
    if (id == 0x46415400UL ||           /* FAT */
        id == 0x4D534400UL ||           /* MSD (CrossDOS) */
        id == 0x4D534800UL) {           /* MSH */
        UQUAD blocks = RDB_PartEndBlock(rdb, pi) - RDB_PartStartBlock(rdb, pi);
        return (UBYTE)(blocks > 0x400000ULL ? MBRT_FAT32LBA : MBRT_FAT16);
    }
    return MBRT_LINUX;
}

void MBR_LinkMirrors(struct MBRInfo *mbr, struct RDBInfo *rdb)
{
    UWORD i;
    if (!rdb) return;
    rdb->mbr_mirror_slots = 0;
    for (i = 0; i < rdb->num_parts && i < MAX_PARTITIONS; i++) {
        rdb->parts[i].mbr_mirror = 0;
        rdb->parts[i].mbr_type   = 0;
    }
    if (!mbr) return;
    for (i = 0; i < MBR_MAX_PARTS; i++) mbr->parts[i].mirror = FALSE;
    if (!mbr->valid || !rdb->valid) return;
    for (i = 0; i < MBR_MAX_PARTS; i++) {
        WORD p = MBR_PartMirrorsRDB(&mbr->parts[i], rdb);
        if (p < 0 || mbr->parts[i].past_end) continue;
        if (rdb->parts[p].mbr_mirror) continue;      /* listed twice: first wins */
        rdb->parts[p].mbr_mirror = (UBYTE)(i + 1);
        rdb->parts[p].mbr_type   = mbr->parts[i].type;
        rdb->mbr_mirror_slots   |= (UBYTE)(1 << i);
        mbr->parts[i].mirror     = TRUE;
    }
}

void MBR_MarkMirrors(struct MBRInfo *mbr, const struct RDBInfo *rdb)
{
    UWORD i;
    if (!mbr) return;
    for (i = 0; i < MBR_MAX_PARTS; i++) mbr->parts[i].mirror = FALSE;
    if (!mbr->valid || !rdb || !rdb->valid) return;
    for (i = 0; i < rdb->num_parts && i < MAX_PARTITIONS; i++) {
        UBYTE m = rdb->parts[i].mbr_mirror;
        if (m >= 1 && m <= MBR_MAX_PARTS && mbr->parts[m - 1].present)
            mbr->parts[m - 1].mirror = TRUE;
    }
}

void MBR_UnlinkSlot(struct MBRInfo *mbr, struct RDBInfo *rdb, UBYTE slot)
{
    UWORD i;
    if (slot >= MBR_MAX_PARTS) return;
    if (mbr) mbr->parts[slot].mirror = FALSE;
    if (!rdb) return;
    rdb->mbr_mirror_slots &= (UBYTE)~(1 << slot);
    for (i = 0; i < rdb->num_parts && i < MAX_PARTITIONS; i++)
        if (rdb->parts[i].mbr_mirror == slot + 1) {
            rdb->parts[i].mbr_mirror = 0;
            rdb->parts[i].mbr_type   = 0;
        }
}

BOOL MBR_HasMirrorWork(const struct RDBInfo *rdb)
{
    UWORD i;
    if (!rdb || !rdb->valid) return FALSE;
    if (rdb->mbr_mirror_slots) return TRUE;
    for (i = 0; i < rdb->num_parts && i < MAX_PARTITIONS; i++)
        if (rdb->parts[i].mbr_mirror) return TRUE;
    return FALSE;
}

int MBR_PlanMirrors(const struct MBRInfo *base, const struct RDBInfo *rdb,
                    struct MBRInfo *out, UBYTE *assign,
                    UWORD *bad_part, UBYTE *bad_slot)
{
    UBYTE claimed = 0, released;
    UWORD i, n;
    UBYTE k;

    if (bad_part) *bad_part = 0;
    if (bad_slot) *bad_slot = 0;
    if (!base || !rdb || !out || !assign) return MBRM_NO_MBR;
    n = rdb->num_parts < MAX_PARTITIONS ? rdb->num_parts : MAX_PARTITIONS;
    memset(assign, 0, MAX_PARTITIONS);
    *out = *base;
    for (k = 0; k < MBR_MAX_PARTS; k++) out->parts[k].mirror = FALSE;

    /* partitions that already have their entry keep its slot */
    for (i = 0; i < n; i++) {
        UBYTE m = rdb->parts[i].mbr_mirror;
        if (m == 0) continue;
        if (m <= MBR_MAX_PARTS && !(claimed & (1 << (m - 1)))) {
            claimed  |= (UBYTE)(1 << (m - 1));
            assign[i] = m;
        } else {
            assign[i] = PART_MBR_NEW;     /* new, or a copy of a shared one */
        }
    }
    if (claimed == 0 && rdb->mbr_mirror_slots == 0) {
        for (i = 0; i < n; i++) if (assign[i]) break;
        if (i == n) return MBRM_OK;                  /* nothing shared */
    }
    if (!base->valid) {
        for (i = 0; i < n; i++)
            if (assign[i]) { if (bad_part) *bad_part = i; return MBRM_NO_MBR; }
        return MBRM_OK;       /* only entries to take out, and no table left */
    }

    /* entries whose partition is gone, or no longer shared */
    released = (UBYTE)(rdb->mbr_mirror_slots & ~claimed);
    for (k = 0; k < MBR_MAX_PARTS; k++) {
        if (!(released & (1 << k))) continue;
        memset(&out->parts[k], 0, sizeof(out->parts[k]));
        snprintf(out->parts[k].name, sizeof(out->parts[k].name), "MBR%u", k + 1);
    }
    /* a kept slot is taken even if block 0 no longer has the entry */
    for (k = 0; k < MBR_MAX_PARTS; k++)
        if (claimed & (1 << k)) out->parts[k].mirror = TRUE;

    for (i = 0; i < n; i++) {
        const struct PartInfo *pi = &rdb->parts[i];
        struct MBRPart *mp;
        UQUAD s, e;
        UBYTE type;

        if (!assign[i]) continue;
        if (assign[i] == PART_MBR_NEW) {
            for (k = 0; k < MBR_MAX_PARTS; k++)
                if (!out->parts[k].present && !out->parts[k].mirror) break;
            if (k == MBR_MAX_PARTS) {
                if (bad_part) *bad_part = i;
                return MBRM_NO_SLOT;
            }
            assign[i] = (UBYTE)(k + 1);
            out->parts[k].active = FALSE;
        }
        k  = (UBYTE)(assign[i] - 1);
        mp = &out->parts[k];
        s  = RDB_PartStartBlock(rdb, pi);
        e  = RDB_PartEndBlock(rdb, pi);              /* first block after */
        if (e <= s || s == 0 || e > 0x100000000ULL) {
            if (bad_part) *bad_part = i;
            return MBRM_TOO_BIG;
        }
        type = pi->mbr_type ? pi->mbr_type : MBR_DefaultType(rdb, pi);
        if (!MBR_MirrorTypeOK(type, pi->dos_type)) {
            if (bad_part) *bad_part = i;
            return MBRM_TYPE;
        }
        if (!mp->present) mp->active = FALSE;
        mp->present   = TRUE;
        mp->type      = type;
        mp->lba_start = (ULONG)s;
        mp->lba_size  = (ULONG)(e - s);
        mp->past_end  = FALSE;
        mp->mirror    = TRUE;
        snprintf(mp->name, sizeof(mp->name), "MBR%u", k + 1);
    }

    /* no shared partition may lie on a real PC partition */
    for (i = 0; i < n; i++) {
        UQUAD s, e;
        if (!assign[i]) continue;
        s = RDB_PartStartBlock(rdb, &rdb->parts[i]);
        e = RDB_PartEndBlock(rdb, &rdb->parts[i]);
        for (k = 0; k < MBR_MAX_PARTS; k++) {
            UQUAD ms, me;
            if (!mbr_obstacle_range(&out->parts[k], &ms, &me)) continue;
            if (s < me && ms < e) {
                if (bad_part) *bad_part = i;
                if (bad_slot) *bad_slot = k;
                return MBRM_CONFLICT;
            }
        }
    }
    return MBRM_OK;
}

UBYTE MBR_OverlapMask(const struct MBRInfo *mbr, const struct RDBInfo *rdb)
{
    UBYTE mask = 0;
    UWORD i;
    if (!mbr || !mbr->valid) return 0;
    for (i = 0; i < MBR_MAX_PARTS; i++)
        if (MBR_PartIsStale(&mbr->parts[i], rdb))
            mask |= (UBYTE)(1 << i);
    return mask;
}

BOOL MBR_RemoveEntries(struct BlockDev *bd, struct MBRInfo *mbr, UBYTE mask)
{
    UWORD i;
    if (!bd || !mbr || !mbr->valid) return FALSE;
    for (i = 0; i < MBR_MAX_PARTS; i++) {
        if (!(mask & (1 << i))) continue;
        memset(&mbr->parts[i], 0, sizeof(mbr->parts[i]));
        snprintf(mbr->parts[i].name, sizeof(mbr->parts[i].name), "MBR%u", i + 1);
    }
    if (MBR_Count(mbr) > 0)
        return MBR_Write(bd, mbr);
    /* nothing left: drop the table and its signature as well */
    if (!BlockDev_EraseMBR(bd)) return FALSE;
    mbr->valid = FALSE;
    return TRUE;
}

static BOOL mbr_cyls_overlap(ULONG a_lo, ULONG a_hi, ULONG b_lo, ULONG b_hi)
{
    return (BOOL)(a_lo <= b_hi && b_lo <= a_hi);
}

const char *MBR_NoRDBRefusal(struct BlockDev *bd, const struct MBRInfo *mbr)
{
    const char *why = NULL;
    UBYTE *buf;
    ULONG  blk;

    if (MBR_HasGPT(mbr)) return GS(MSG_MBR_NORDB_GPT);
    buf = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) return GS(MSG_MBR_NORDB_BAD_RDB);
    /* RDB_Read skips a block it cannot read and an RDSK with a wrong
       checksum.  Either way there may be Amiga partitions on this disk. */
    for (blk = 0; blk < RDB_SCAN_LIMIT && !why; blk++)
        if (!BlockDev_ReadBlock(bd, blk, buf) ||
            (buf[0] == 'R' && buf[1] == 'D' && buf[2] == 'S' && buf[3] == 'K'))
            why = GS(MSG_MBR_NORDB_BAD_RDB);
    FreeVec(buf);
    return why;
}

BOOL MBR_LossWarning(struct BlockDev *bd, char *buf, ULONG buflen)
{
    struct MBRInfo mbr;

    memset(&mbr, 0, sizeof(mbr));
    if (!MBR_Read(bd, &mbr)) return FALSE;
    if (MBR_HasGPT(&mbr))
        snprintf(buf, buflen, "%s", GS(MSG_INIT_LOSS_GPT));
    else if (mbr.superfloppy)
        snprintf(buf, buflen, "%s", GS(MSG_INIT_LOSS_FAT));
    else if (MBR_Count(&mbr) > 0)
        snprintf(buf, buflen, GS(MSG_INIT_LOSS_MBR_FMT), (unsigned)MBR_Count(&mbr));
    else
        return FALSE;
    return TRUE;
}

BOOL MBR_RangePastEnd(ULONG hi, ULONG heads, ULONG sectors, UQUAD disk_blocks)
{
    UQUAD end;   /* first block after the partition */
    if (heads == 0 || sectors == 0) return FALSE;
    end = ((UQUAD)hi + 1) * heads * sectors;   /* hi + 1 in 64 bits: no wrap */
    if (end > 0x100000000ULL) return TRUE;
    return (BOOL)(disk_blocks > 0 && end > disk_blocks);
}

ULONG MBR_LastCyl(ULONG heads, ULONG sectors, UQUAD disk_blocks)
{
    UQUAD cyls;
    if (heads == 0 || sectors == 0) return 0;
    cyls = disk_blocks / ((UQUAD)heads * sectors);
    return cyls > 0 ? (ULONG)(cyls - 1) : 0;
}

BOOL MBR_RangeConflicts(ULONG lo, ULONG hi, const struct RDBInfo *rdb,
                        const struct MBRInfo *mbr, UBYTE own_slot)
{
    UWORD i;

    if (lo > hi) return TRUE;

    /* past the end of the disk (the RDB's cylinder count is the disk size) */
    if (rdb && rdb->valid && rdb->cylinders > 0 && hi >= rdb->cylinders)
        return TRUE;

    /* RDB reserved area (cyl 0 .. lo_cyl-1) - or at least block 0's cylinder */
    if (rdb && rdb->valid && rdb->lo_cyl > 0) {
        if (mbr_cyls_overlap(lo, hi, 0, rdb->lo_cyl - 1)) return TRUE;
    } else if (lo == 0) {
        return TRUE;
    }

    /* RDB partitions, in device blocks: lo/hi are RDB cylinders, a partition
       may count in its own heads / sectors / DE_SIZEBLOCK. */
    if (rdb && rdb->valid) {
        if (rdb->heads > 0 && rdb->sectors > 0) {
            UQUAD cb = (UQUAD)rdb->heads * rdb->sectors;
            /* the RDB's own blocks, as RDB_Write would lay them out now (on a
               table with rdb_LoCylinder 0 nothing else keeps them apart) */
            if (cb * lo <= (UQUAD)RDB_LayoutLastBlock(rdb)) return TRUE;
            if (RDB_FindOverlap(rdb, cb * lo, cb * ((UQUAD)hi + 1), NULL) >= 0)
                return TRUE;
        } else {
            /* no geometry to convert with: cylinder numbers are all we have */
            for (i = 0; i < rdb->num_parts; i++) {
                const struct PartInfo *pi = &rdb->parts[i];
                if (mbr_cyls_overlap(lo, hi, pi->low_cyl, pi->high_cyl))
                    return TRUE;
            }
        }
    }

    /* other MBR slots */
    if (mbr && mbr->valid) {
        /* without an RDB these are the device's own, when the caller set them */
        ULONG heads   = (rdb && rdb->heads   > 0) ? rdb->heads   : 1;
        ULONG sectors = (rdb && rdb->sectors > 0) ? rdb->sectors : 1;
        for (i = 0; i < MBR_MAX_PARTS; i++) {
            ULONG olo, ohi;
            if (i == (UWORD)own_slot) continue;
            if (!mbr->parts[i].present) continue;
            /* a mirror entry: its partition was checked above, where it
               is NOW in the table */
            if (mbr->parts[i].mirror) continue;
            olo = MBR_LBAToCyl(mbr->parts[i].lba_start, heads, sectors);
            /* last cylinder in 64 bits: a past-the-end entry must not wrap */
            MBR_PartCyls(&mbr->parts[i], (UQUAD)heads * sectors, NULL, &ohi, NULL);
            if (mbr_cyls_overlap(lo, hi, olo, ohi)) return TRUE;
        }
    }
    return FALSE;
}
