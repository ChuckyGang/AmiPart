/*
 * mbr.c - PC Master Boot Record read / write for AmiPart.
 */

#include <exec/memory.h>
#include <proto/exec.h>

#include "clib.h"
#include "rdb.h"
#include "mbr.h"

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
};
#define S_NTYPES ((UWORD)(sizeof(s_types) / sizeof(s_types[0])))

/* Parse a type name to its byte code (case-insensitive).
   Accepted: FAT32, FAT32LBA, FAT16, LINUX, LINUXSWAP.
   Returns MBRT_EMPTY (0) if name is not recognised. */
UBYTE MBR_ParseType(const char *name)
{
    static const struct { const char *key; UBYTE code; } tbl[] = {
        { "FAT32",     MBRT_FAT32    },
        { "FAT32LBA",  MBRT_FAT32LBA },
        { "FAT16",     MBRT_FAT16    },
        { "LINUX",     MBRT_LINUX    },
        { "LINUXSWAP", MBRT_LINSWAP  },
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
            if (total_blocks > 0 &&
                (UQUAD)p->lba_start + p->lba_size > total_blocks) {
                p->past_end  = TRUE;
                any_past_end = TRUE;
            }
            {
                UWORD j;
                for (j = 0; j < i; j++) {
                    struct MBRPart *q = &mbr->parts[j];
                    if (!q->present) continue;
                    if (p->lba_start < q->lba_start + q->lba_size &&
                        q->lba_start < p->lba_start + p->lba_size) {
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

    /* Preserve the existing boot-code area (bytes 0-445).
       If the read fails (blank device), start from zeros. */
    if (!BlockDev_ReadBlock(bd, 0, buf))
        memset(buf, 0, 512);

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

UBYTE MBR_OverlapMask(const struct MBRInfo *mbr, const struct RDBInfo *rdb)
{
    UBYTE mask = 0;
    UWORD i;
    if (!mbr || !mbr->valid) return 0;
    for (i = 0; i < MBR_MAX_PARTS; i++)
        if (MBR_PartOverlapsRDB(&mbr->parts[i], rdb) >= 0)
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

BOOL MBR_RangePastEnd(ULONG hi, ULONG heads, ULONG sectors, UQUAD disk_blocks)
{
    UQUAD end;   /* first block after the partition */
    if (heads == 0 || sectors == 0) return FALSE;
    end = (UQUAD)(hi + 1) * heads * sectors;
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
        ULONG heads   = (rdb && rdb->valid && rdb->heads   > 0) ? rdb->heads   : 1;
        ULONG sectors = (rdb && rdb->valid && rdb->sectors > 0) ? rdb->sectors : 1;
        for (i = 0; i < MBR_MAX_PARTS; i++) {
            ULONG olo, ohi;
            if (i == (UWORD)own_slot) continue;
            if (!mbr->parts[i].present) continue;
            olo = MBR_LBAToCyl(mbr->parts[i].lba_start, heads, sectors);
            ohi = MBR_LBAToCyl(mbr->parts[i].lba_start + mbr->parts[i].lba_size - 1,
                               heads, sectors);
            if (mbr_cyls_overlap(lo, hi, olo, ohi)) return TRUE;
        }
    }
    return FALSE;
}
