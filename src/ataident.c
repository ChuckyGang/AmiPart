/*
 * ataident.c - ATA IDENTIFY DEVICE (sent by atacmd.c).  See ataident.h.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/errors.h>
#include <devices/scsidisk.h>
#include <devices/trackdisk.h>
#include <proto/exec.h>

#include "clib.h"
#include "locale_support.h"
#include "rdb.h"
#include "ataident.h"
#include "atacmd.h"

/* The 512-byte block is handed to us exactly as the SMART code sees its
   data: ATA word N = buf[2N] (low byte) | buf[2N+1] << 8 (high byte).
   ATA strings put the FIRST character of each pair in the HIGH byte. */
#define W(n) ((UWORD)buf[2*(n)] | ((UWORD)buf[2*(n)+1] << 8))

static void ata_string(char *dst, const UBYTE *buf, int first_word, int nwords)
{
    int i, n = 0;
    for (i = 0; i < nwords; i++) {
        dst[n++] = (char)buf[2*(first_word+i) + 1];
        dst[n++] = (char)buf[2*(first_word+i)];
    }
    dst[n] = '\0';
    /* trim trailing blanks, then leading blanks (some drives right-align) */
    while (n > 0 && dst[n-1] == ' ') dst[--n] = '\0';
    i = 0;
    while (dst[i] == ' ') i++;
    if (i) memmove(dst, dst + i, (size_t)(n - i + 1));
    /* scrub anything non-printable */
    for (i = 0; dst[i]; i++)
        if ((UBYTE)dst[i] < 32 || (UBYTE)dst[i] > 126) dst[i] = '?';
}

static WORD highest_bit(UWORD v, int nbits)
{
    int b;
    for (b = nbits - 1; b >= 0; b--)
        if (v & (1 << b)) return (WORD)b;
    return -1;
}

int ATA_Identify(struct BlockDev *bd, struct AtaIdent *id)
{
    UBYTE *buf;
    UWORD  w;
    int    rc = -1;

    memset(id, 0, sizeof(*id));
    id->pio_max = id->mwdma_max = id->udma_max = -1;
    if (!bd) return -1;

    /* MEMF_PUBLIC + full sector: lide.device PIOs a whole 512-byte block. */
    buf = (UBYTE *)AllocVec(512, MEMF_PUBLIC | MEMF_CLEAR);
    if (!buf) return -1;

    rc = ATA_Command(bd, 0xEC, 0, buf, NULL);
    if (rc != 0) goto out;
    rc = -1;

    /* Sanity: word 0 bit 15 set = ATAPI (IDENTIFY DEVICE aborts there
       anyway); an all-blank model string means we got no real block. */
    if (W(0) & 0x8000) goto out;
    ata_string(id->model,    buf, 27, 20);
    ata_string(id->serial,   buf, 10, 10);
    ata_string(id->firmware, buf, 23,  4);
    if (id->model[0] == '\0' && W(1) == 0 && W(60) == 0 && W(61) == 0)
        goto out;

    id->cylinders = W(1);
    id->heads     = W(3);
    id->sectors   = W(6);
    id->chs_placeholder = (BOOL)(id->cylinders == 0 ||
                                 (id->cylinders == 16383 && id->heads == 16 &&
                                  id->sectors == 63));

    w = W(49);
    id->lba = (BOOL)((w & 0x0200) != 0);
    id->dma = (BOOL)((w & 0x0100) != 0);

    w = W(83);
    id->lba48 = (BOOL)(w != 0 && w != 0xFFFF && (w & 0x0400));

    id->lba_sectors = (UQUAD)W(60) | ((UQUAD)W(61) << 16);
    if (id->lba48) {
        UQUAD s48 = (UQUAD)W(100) | ((UQUAD)W(101) << 16)
                  | ((UQUAD)W(102) << 32) | ((UQUAD)W(103) << 48);
        if (s48) id->lba_sectors = s48;
    }

    w = W(82);
    id->smart_sup = (BOOL)(w != 0 && w != 0xFFFF && (w & 0x0001));
    w = W(85);
    id->smart_en  = (BOOL)(id->smart_sup && w != 0 && w != 0xFFFF && (w & 0x0001));

    /* PIO: word 64 (modes 3/4) is valid when word 53 bit 1 is set;
       otherwise fall back to the pre-ATA-2 word 51 high byte (0..2). */
    if (W(53) & 0x0002) {
        WORD hb = highest_bit((UWORD)(W(64) & 0x0003), 2);
        id->pio_max = (hb >= 0) ? (WORD)(hb + 3) : (WORD)(W(51) >> 8);
    } else {
        id->pio_max = (WORD)(W(51) >> 8);
    }
    if (id->pio_max > 6) id->pio_max = -1;

    id->mwdma_max = highest_bit((UWORD)(W(63) & 0x0007), 3);
    if (W(53) & 0x0004)
        id->udma_max = highest_bit((UWORD)(W(88) & 0x007F), 7);

    id->multi_sectors = (UWORD)(W(47) & 0x00FF);
    id->buffer_kb     = (ULONG)W(21) / 2;      /* 512-byte units -> KB */
    id->ecc_bytes     = W(22);

    w = W(80);
    if (w != 0 && w != 0xFFFF) {
        WORD hb = highest_bit((UWORD)(w & 0x7FFE), 15);
        if (hb > 0) id->ata_version = (UWORD)hb;
    }

    w = W(217);
    if (w == 1 || (w >= 0x0401 && w <= 0xFFFE)) id->rotation = w;

    rc = 0;
out:
    FreeVec(buf);
    return rc;
}

static const char *mode_str(WORD m, char *tmp)
{
    if (m < 0) return "-";
    tmp[0] = (char)('0' + m); tmp[1] = '\0';
    return tmp;
}

void ATA_IdentPrint(const struct AtaIdent *id, AtaEmitFn emit, void *ctx)
{
    char line[80], sz[20], t1[4], t2[4], t3[4];

    emit(ctx, GS(MSG_ATA_HDR));

    DP_SNPRINTF(line, GS(MSG_ATA_MODEL_FMT), id->model);     emit(ctx, line);
    DP_SNPRINTF(line, GS(MSG_ATA_SERIAL_FMT), id->serial);   emit(ctx, line);
    DP_SNPRINTF(line, GS(MSG_ATA_FIRMWARE_FMT), id->firmware); emit(ctx, line);

    DP_SNPRINTF(line, GS(MSG_ATA_CHS_FMT),
            (unsigned long)id->cylinders, (unsigned long)id->heads,
            (unsigned long)id->sectors,
            id->chs_placeholder ? GS(MSG_ATA_CHS_PLACEHOLDER)
                                : GS(MSG_ATA_CHS_REAL));
    emit(ctx, line);

    if (id->lba_sectors) {
        /* a 48-bit count does not fit %lu: printed as decimal text */
        char  dec[24];
        UWORD n = sizeof(dec) - 1;
        UQUAD v = id->lba_sectors;
        FormatSize(id->lba_sectors * 512ULL, sz);
        dec[n] = '\0';
        do { dec[--n] = (char)('0' + (UWORD)(v % 10)); v /= 10; } while (v && n);
        DP_SNPRINTF(line, GS(MSG_ATA_CAPACITY_S_FMT), dec + n, sz,
                id->lba48 ? GS(MSG_ATA_LBA48) : GS(MSG_ATA_LBA28));
        emit(ctx, line);
    }

    DP_SNPRINTF(line, GS(MSG_ATA_FLAGS_FMT),
            id->lba ? GS(MSG_YES) : GS(MSG_NO),
            id->dma ? GS(MSG_YES) : GS(MSG_NO),
            !id->smart_sup ? GS(MSG_NO)
                           : (id->smart_en ? GS(MSG_ATA_YES_ENABLED)
                                           : GS(MSG_ATA_YES_DISABLED)));
    emit(ctx, line);

    DP_SNPRINTF(line, GS(MSG_ATA_MODES_FMT),
            mode_str(id->pio_max, t1), mode_str(id->mwdma_max, t2),
            mode_str(id->udma_max, t3));
    emit(ctx, line);

    if (id->multi_sectors) {
        DP_SNPRINTF(line, GS(MSG_ATA_MULTI_FMT), (unsigned)id->multi_sectors);
        emit(ctx, line);
    }
    if (id->buffer_kb || id->ecc_bytes) {
        DP_SNPRINTF(line, GS(MSG_ATA_LEGACY_FMT),
                (unsigned long)id->buffer_kb, (unsigned)id->ecc_bytes);
        emit(ctx, line);
    }
    if (id->ata_version) {
        DP_SNPRINTF(line, GS(MSG_ATA_VERSION_FMT), (unsigned)id->ata_version);
        emit(ctx, line);
    }
    if (id->rotation == 1)
        emit(ctx, GS(MSG_ATA_SSD));
    else if (id->rotation) {
        DP_SNPRINTF(line, GS(MSG_ATA_RPM_FMT), (unsigned)id->rotation);
        emit(ctx, line);
    }
}

/* ------------------------------------------------------------------ */
/* SMART attribute names, shared by the GUI table and CLI SMART.       */
/* Up to 22 characters (the GUI column).  1-13 and 183-254 are the     */
/* usual disk meanings; 160-182 are what flash controllers (CF cards,  */
/* DOMs, SSDs) commonly report there.  Vendors do reuse numbers, so a  */
/* name is the common meaning, not a guarantee.                        */
/* ------------------------------------------------------------------ */
static const struct { UBYTE id; const char *name; } ata_smart_names[] = {
    {   1, "Raw Read Error Rate" },
    {   2, "Throughput Performance" },
    {   3, "Spin Up Time" },
    {   4, "Start/Stop Count" },
    {   5, "Reallocated Sector Ct" },
    {   6, "Read Channel Margin" },
    {   7, "Seek Error Rate" },
    {   8, "Seek Time Performance" },
    {   9, "Power On Hours" },
    {  10, "Spin Retry Count" },
    {  11, "Calibration Retry Ct" },
    {  12, "Power Cycle Count" },
    {  13, "Read Soft Error Rate" },
    {  22, "Helium Level" },
    { 160, "Uncorrectable Sectors" },
    { 161, "Valid Spare Blocks" },
    { 163, "Initial Bad Blocks" },
    { 164, "Total Erase Count" },
    { 165, "Max Erase Count" },
    { 166, "Min Erase Count" },
    { 167, "Average Erase Count" },
    { 168, "Max Erase Ct of Spec" },
    { 169, "Remaining Life %" },
    { 170, "Available Reserved Spc" },
    { 171, "Program Fail Count" },
    { 172, "Erase Fail Count" },
    { 173, "Wear Leveling Count" },
    { 174, "Unexpected Power Loss" },
    { 175, "Program Fail Ct Chip" },
    { 176, "Erase Fail Ct Chip" },
    { 177, "Wear Leveling Count" },
    { 178, "Used Rsvd Blk Ct Chip" },
    { 179, "Used Reserved Blk Ct" },
    { 180, "Unused Reserved Blk Ct" },
    { 181, "Program Fail Ct Total" },
    { 182, "Erase Fail Ct Total" },
    { 183, "Runtime Bad Block" },
    { 184, "End-to-End Error" },
    { 187, "Reported Uncorrect" },
    { 188, "Command Timeout" },
    { 189, "High Fly Writes" },
    { 190, "Airflow Temperature" },
    { 191, "G-Sense Error Rate" },
    { 192, "Power-Off Retract Ct" },
    { 193, "Load/Unload Cycle Ct" },
    { 194, "Temperature Celsius" },
    { 195, "Hardware ECC Recovered" },
    { 196, "Reallocation Event Ct" },
    { 197, "Current Pending Sector" },
    { 198, "Offline Uncorrectable" },
    { 199, "UDMA CRC Error Count" },
    { 200, "Multi Zone Error Rate" },
    { 201, "Soft Read Error Rate" },
    { 202, "Data Address Mark Errs" },
    { 203, "Run Out Cancel" },
    { 204, "Soft ECC Correction" },
    { 205, "Thermal Asperity Rate" },
    { 206, "Flying Height" },
    { 207, "Spin High Current" },
    { 208, "Spin Buzz" },
    { 209, "Offline Seek Perf" },
    { 220, "Disk Shift" },
    { 221, "G-Sense Error Rate" },
    { 222, "Loaded Hours" },
    { 223, "Load Retry Count" },
    { 224, "Load Friction" },
    { 225, "Load Cycle Count" },
    { 226, "Load-in Time" },
    { 227, "Torque Amplify Count" },
    { 228, "Power-Off Retract Ct" },
    { 230, "Head Amplitude" },
    { 231, "SSD Life Left" },
    { 232, "Available Reserved Spc" },
    { 233, "Media Wearout" },
    { 240, "Head Flying Hours" },
    { 241, "Total LBAs Written" },
    { 242, "Total LBAs Read" },
    { 249, "NAND Writes (1GiB)" },
    { 250, "Read Error Retry Rate" },
    { 251, "Min Spares Remaining" },
    { 252, "Newly Added Bad Flash" },
    { 254, "Free Fall Sensor" },
    {   0, NULL }
};

const char *ATA_SmartAttrName(UBYTE id)
{
    int i;
    for (i = 0; ata_smart_names[i].name; i++)
        if (ata_smart_names[i].id == id) return ata_smart_names[i].name;
    return "Unknown Attribute";
}
