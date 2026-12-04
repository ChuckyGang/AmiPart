#!/usr/bin/env python3
"""reviewtest.py - regression tests for the 2026-12-04 pre-1.0 review.

One function per group of defects, all called from main().  Everything
runs on scratch image files in a temporary directory with the Linux
builds (host/amipart, host/amipart-gui headless); nothing here needs an
Amiga, an emulator or a display.

Groups:
  blockranges   partitions with DE_SIZEBLOCK 1024 and their own
                BlocksPerTrack (what the OS 3.2 tools write): overlap and
                range checks, ADDMBR, GROW/SHRINK sizes, the Edit dialog,
                the Move dialog, RESCUE; RDB blocks reaching into the
                first partition when rdb_LoCylinder is 0.
  livehandler   nothing writes into a partition under a live filesystem
                handler.  The handlers themselves exist only on the Amiga
                (the host build has nothing mounted), so what is tested
                here is what shows without one: after WRITE the deleted
                partitions are taken offline before any new one is
                formatted, also when the name is used again; script
                PARTCLONE with TODEV= naming the open disk is a same-disk
                clone; GUI Zero is refused while edits are unwritten; and
                the gated commands (DELPART, GROW, SHRINK, PARTCLONE, INIT)
                still work and return OK when nothing is mounted.

Build first:  make linux linux-gui
Run:          python3 test/reviewtest.py        (from the repo root)

AMIPART_BIN / AMIPART_GUI_BIN name other binaries to test (used to show
that a test fails on the code before a fix).
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CLI = os.environ.get("AMIPART_BIN") or os.path.join(ROOT, "host", "amipart")
GUI = os.environ.get("AMIPART_GUI_BIN") or os.path.join(ROOT, "host", "amipart-gui")

fails = 0


def check(name, ok, detail=""):
    global fails
    print(("PASS  " if ok else "FAIL  ") + name + (("  " + detail) if detail and not ok else ""))
    if not ok:
        fails += 1


def attempt(title, fn):
    """Run one test case; an exception in it is a failure of that case only."""
    try:
        fn()
    except Exception as e:                       # noqa: BLE001
        check(title + " (did not run to the end)", False, repr(e)[:300])


# ---------------------------------------------------------------------
# Running the programs.  Image names are relative to the work directory
# (IMAGE paths must stay short).
# ---------------------------------------------------------------------

def cli(d, img, args):
    """host/amipart IMAGE=<img> <args>; returns (returncode, output)."""
    p = subprocess.run([CLI, "IMAGE=" + img] + args.split(), cwd=d,
                       stdin=subprocess.DEVNULL, capture_output=True,
                       text=True, errors="replace", timeout=300)
    return p.returncode, p.stdout + p.stderr


def script(d, lines, extra="FORCE", env=None):
    """host/amipart SCRIPT=<file> FORCE; returns (returncode, output)."""
    with open(os.path.join(d, "s.txt"), "w", encoding="latin-1") as f:
        f.write("\n".join(lines) + "\n")
    p = subprocess.run([CLI, "SCRIPT=s.txt"] + extra.split(), cwd=d,
                       env=dict(os.environ, **env) if env else None,
                       stdin=subprocess.DEVNULL, capture_output=True,
                       text=True, errors="replace", timeout=300)
    return p.returncode, p.stdout + p.stderr


def gui(d, lines, timeout=120):
    """Headless GUI with a script (see hg_script_step in host/host_gui.c)."""
    sc = os.path.join(d, "script.txt")
    with open(sc, "w", encoding="latin-1") as f:
        f.write("\n".join(lines) + "\n")
    env = dict(os.environ, AMIPART_GUI_HEADLESS="1", AMIPART_GUI_SCRIPT=sc, HOME=d)
    env.pop("SUDO_USER", None)
    p = subprocess.run([GUI], cwd="/", env=env, stdin=subprocess.DEVNULL,
                       capture_output=True, text=True, errors="replace",
                       timeout=timeout)
    return p.returncode, p.stdout + p.stderr


def gui_open(name):
    """Script lines from program start to the main window on image <name>."""
    return ["expect WARNING", "gadid 1", "expect Select Device", "gadid 6",
            "set 3 " + name, "expect " + name]


def data(path):
    with open(path, "rb") as f:
        return f.read()


# ---------------------------------------------------------------------
# Raw RDB block access (all fields big-endian longs).
# ---------------------------------------------------------------------

RDSK_OFF = dict(cyls=64, secs=68, heads=72, blkhi=132, lo=136, hi=140, cylblocks=144)
# pb_Environment starts at byte 128 of a PART block
ENV_IDX = dict(tablesize=0, sizeblock=1, heads=3, spb=4, bpt=5, reserved=6,
               low=9, high=10, dostype=16)


def _fix_sum(b):
    n = struct.unpack_from(">I", b, 4)[0]
    struct.pack_into(">I", b, 8, 0)
    s = sum(struct.unpack_from(">%dI" % n, b, 0)) & 0xFFFFFFFF
    struct.pack_into(">I", b, 8, (-s) & 0xFFFFFFFF)


def find_block(path, tag, name=None):
    """(block number, bytearray) of the first RDSK / PART(name) block."""
    with open(path, "rb") as f:
        for blk in range(4096):
            f.seek(blk * 512)
            b = bytearray(f.read(512))
            if b[:4] != tag:
                continue
            if name is None or b[37:37 + b[36]].decode("latin-1") == name:
                return blk, b
    raise RuntimeError("no %s block %s in %s" % (tag.decode(), name or "", path))


def _put(path, blk, b):
    _fix_sum(b)
    with open(path, "r+b") as f:
        f.seek(blk * 512)
        f.write(b)


def patch_rdsk(path, **kw):
    blk, b = find_block(path, b"RDSK")
    for k, v in kw.items():
        struct.pack_into(">I", b, RDSK_OFF[k], v)
    _put(path, blk, b)


def patch_part(path, name, flags=None, **kw):
    blk, b = find_block(path, b"PART", name)
    if flags is not None:
        struct.pack_into(">I", b, 20, flags)
    for k, v in kw.items():
        struct.pack_into(">I", b, 128 + 4 * ENV_IDX[k], v)
    _put(path, blk, b)


def part_env(path, name):
    """dict of the DosEnvec fields in ENV_IDX, plus 'flags'."""
    _, b = find_block(path, b"PART", name)
    e = {k: struct.unpack_from(">I", b, 128 + 4 * i)[0] for k, i in ENV_IDX.items()}
    e["flags"] = struct.unpack_from(">I", b, 20)[0]
    return e


# =====================================================================
# Group: device block ranges instead of cylinder numbers
# =====================================================================

def make_1024_image(d, name, init="INIT NEW", dh1_type="SFS0"):
    """128 MB image, RDB geometry 250 x 16 x 64 (512 KB cylinders):
         DH0  cyls   2- 41  FFS
         DH1  cyls  42- 81  DE_SIZEBLOCK 1024, BlocksPerTrack 32 (halved)
              (free 82-101)
         DH2  cyls 102-141  FFS
       DH1 is formatted with 1024-byte filesystem blocks while it still says
       512 + SectorsPerBlock 2; on the disk that is the same volume."""
    rc, out = cli(d, name, "CREATE SIZE=128M %s FORCE" % init)
    if rc != 0:
        raise RuntimeError("cannot create image: " + out)
    p = os.path.join(d, name)
    patch_rdsk(p, cyls=250, secs=64, heads=16, hi=249, cylblocks=1024)
    rc, out = script(d, ["OPEN FILE:%s 0" % name,
                         "ADDPART NAME=DH0 LOW=2 HIGH=41 TYPE=DOS3 VOLNAME=V0",
                         "ADDPART NAME=DH1 LOW=42 HIGH=81 TYPE=%s BLOCKSIZE=1024 VOLNAME=V1" % dh1_type,
                         "ADDPART NAME=DH2 LOW=102 HIGH=141 TYPE=DOS3 VOLNAME=V2",
                         "WRITE"])
    if rc != 0:
        raise RuntimeError("cannot partition image: " + out)
    patch_part(p, "DH1", sizeblock=256, spb=1, bpt=32)
    return p


def group_blockranges(d):
    base = make_1024_image(d, "b.hdf")
    t = os.path.join(d, "t.hdf")

    def fresh():
        shutil.copy(base, t)

    # ---- CHECK and a plain write on DH0 / DH1(1024) / DH2 ---------------
    def case_1():
        rc, out = cli(d, "b.hdf", "CHECK")
        check("1024: CHECK passes on DH0 / DH1(1024, halved BlocksPerTrack) / DH2",
              rc == 0 and "Overlap check: PASS" in out and "Result: PASS" in out, out[-400:])

        fresh()
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DH3 LOW=150 HIGH=160 FORCE")
        e = part_env(t, "DH1")
        check("1024: the table can be written (ADDPART in free space)",
              rc == 0 and "OK" in out and "refused" not in out, out[-400:])
        check("1024: a rewrite keeps DH1's DE_SIZEBLOCK / BlocksPerTrack",
              e["sizeblock"] == 256 and e["bpt"] == 32 and e["spb"] == 1
              and e["low"] == 42 and e["high"] == 81, str(e))

        rc, out = script(d, ["OPEN FILE:b.hdf 0", "INFO"])
        row = [l for l in out.splitlines() if " DH1 " in l]
        check("1024: script INFO shows DH1's real size (20 MB)",
              rc == 0 and row and "20 MB" in row[0], out[-500:])

    # ---- a real overlap is refused -------------------------------------
    def case_2():
        # DH3 in the RDB's own geometry on cylinders 60-70: inside DH1's blocks.
        fresh()
        cli(d, "t.hdf", "ADDPART NAME=DH3 LOW=150 HIGH=160 FORCE")
        patch_part(t, "DH3", low=60, high=70)
        before = data(t)
        rc, out = cli(d, "t.hdf", "CHECK")
        check("1024: CHECK reports a partition inside DH1's blocks",
              rc != 0 and any("OVERLAP" in l and "DH3" in l and "DH1" in l for l in out.splitlines()),
              out[-400:])
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DH4 LOW=170 HIGH=180 FORCE")
        check("1024: write refused for a partition inside DH1's blocks",
              rc != 0 and "overlap" in out and data(t) == before, out[-400:])

        # Same cylinder NUMBERS as DH0 (25-30), but 32 heads: blocks 51200-63487,
        # which is DH1.  Only block ranges get this right.
        fresh()
        cli(d, "t.hdf", "ADDPART NAME=DH3 LOW=150 HIGH=160 FORCE")
        patch_part(t, "DH3", low=25, high=30, heads=32)
        rc, out = cli(d, "t.hdf", "CHECK")
        check("geometry: overlap found by blocks, not by cylinder numbers",
              rc != 0 and any("OVERLAP" in l and "DH3" in l and "DH1" in l for l in out.splitlines())
              and not any("OVERLAP" in l and "DH0" in l for l in out.splitlines()), out[-400:])

        # plain 512-byte layout: DH3 over DH0
        fresh()
        cli(d, "t.hdf", "ADDPART NAME=DH3 LOW=150 HIGH=160 FORCE")
        patch_part(t, "DH3", low=10, high=20)
        before = data(t)
        rc, out = cli(d, "t.hdf", "CHECK")
        rc2, out2 = cli(d, "t.hdf", "ADDPART NAME=DH4 LOW=170 HIGH=180 FORCE")
        check("512: overlap still reported and refused",
              rc != 0 and "OVERLAP: DH0" in out and rc2 != 0 and "overlap" in out2
              and data(t) == before, out[-300:] + out2[-300:])

        # past the last usable cylinder, in blocks: 100 cylinders of 32 heads
        fresh()
        cli(d, "t.hdf", "ADDPART NAME=DH3 LOW=150 HIGH=160 FORCE")
        patch_part(t, "DH3", low=100, high=130, heads=32)       # blocks 204800-268287
        before = data(t)
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DH4 LOW=170 HIGH=180 FORCE")
        check("geometry: a partition past the disk end (by blocks) is refused",
              rc != 0 and "outside" in out and data(t) == before, out[-400:])

    # ---- ADDMBR -------------------------------------------------------
    def case_3():
        mb = make_1024_image(d, "m.hdf", init="INIT=NEWMBR")
        shutil.copy(mb, t)
        rc, out = cli(d, "t.hdf", "ADDMBR MBRTYPE=FAT32 STARTCYL=50 ENDCYL=60 FORCE")
        check("1024: ADDMBR on DH1's blocks is refused", rc != 0 and "overlaps" in out, out[-300:])
        rc, out = cli(d, "t.hdf", "ADDMBR MBRTYPE=FAT32 STARTCYL=150 ENDCYL=160 FORCE")
        check("1024: ADDMBR in free space is accepted", rc == 0 and "Added" in out, out[-300:])
        shutil.copy(mb, t)
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "ADDMBR TYPE=FAT32 START=70 END=75", "WRITE"])
        rc2, out2 = script(d, ["OPEN FILE:t.hdf 0", "ADDMBR TYPE=FAT32 START=85 END=95", "WRITE"])
        check("1024: script ADDMBR refused on DH1, accepted in the gap after it",
              rc != 0 and "overlaps" in out and rc2 == 0 and "Added" in out2,
              out[-300:] + out2[-300:])

    # ---- GROW / SHRINK sizes ------------------------------------------
    def case_4():
        fresh()
        rc, out = cli(d, "t.hdf", "GROW DH1 5M FORCE")
        e = part_env(t, "DH1")
        rc2, out2 = cli(d, "t.hdf", "CHECK")
        check("1024: GROW DH1 5M grows 5 MB (10 cylinders of 1024-byte blocks)",
              rc == 0 and e["high"] == 91 and "(+5 MB)" in out, out[-500:] + str(e))
        check("1024: table and CHECK fine after the grow",
              rc2 == 0 and "Result: PASS" in out2 and e["sizeblock"] == 256 and e["bpt"] == 32,
              out2[-300:])

        fresh()
        rc, out = cli(d, "t.hdf", "GROW DH1 15M FORCE")
        e = part_env(t, "DH1")
        rc2, out2 = cli(d, "t.hdf", "CHECK")
        check("1024: GROW past the free gap stops at DH2 (10 MB), table still valid",
              rc == 0 and e["high"] == 101 and "(+10 MB)" in out and rc2 == 0, out[-500:] + str(e))

        fresh()
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "GROW DH1 5M"])
        e = part_env(t, "DH1")
        check("1024: script GROW DH1 5M grows 5 MB",
              rc == 0 and e["high"] == 91 and "(+5 MB)" in out, out[-500:] + str(e))

        rc, out = cli(d, "t.hdf", "SHRINK DH1 SIZE=-5M FORCE")       # 25 MB -> 20 MB
        e = part_env(t, "DH1")
        check("1024: SHRINK DH1 -5M takes 5 MB off",
              rc == 0 and e["high"] == 81, out[-500:] + str(e))
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "SHRINK DH1 15M"])  # target size
        e = part_env(t, "DH1")
        check("1024: script SHRINK DH1 15M leaves 15 MB",
              rc == 0 and e["high"] == 71, out[-500:] + str(e))

    # ---- no filesystem change when the table would be refused ----------
    def case_5():
        # DH3 overlaps DH0, so no table can be written.  The grow must stop
        # before the engine touches DH1.
        fresh()
        cli(d, "t.hdf", "ADDPART NAME=DH3 LOW=150 HIGH=160 FORCE")
        patch_part(t, "DH3", low=10, high=20)
        before = data(t)
        rc, out = cli(d, "t.hdf", "GROW DH1 5M FORCE")
        check("GROW: refused up front when the table could not be written",
              rc != 0 and "nothing was changed" in out and data(t) == before, out[-500:])
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "GROW DH1 5M"])
        check("script GROW: refused up front when the table could not be written",
              rc != 0 and "nothing was changed" in out and data(t) == before, out[-500:])
        rc, out = cli(d, "t.hdf", "SHRINK DH1 SIZE=-5M FORCE")
        check("SHRINK: refused up front when the table could not be written",
              rc != 0 and "nothing was changed" in out and data(t) == before, out[-500:])

    # ---- RESCUE: a lost filesystem inside DH1's blocks -----------------
    def case_6():
        # An FFS volume on cylinders 62-81 is deleted from the table and DH1
        # (1024) is laid over cylinders 42-81.  RESCUE finds the old volume; it
        # lies inside DH1 and must not be added back.
        rc, out = cli(d, "r.hdf", "CREATE SIZE=128M INIT NEW FORCE")
        r = os.path.join(d, "r.hdf")
        patch_rdsk(r, cyls=250, secs=64, heads=16, hi=249, cylblocks=1024)
        script(d, ["OPEN FILE:r.hdf 0",
                   "ADDPART NAME=DH0 LOW=2 HIGH=41 TYPE=DOS3 VOLNAME=V0",
                   "ADDPART NAME=OLD LOW=62 HIGH=81 TYPE=DOS3 VOLNAME=Lost",
                   "WRITE"])
        script(d, ["OPEN FILE:r.hdf 0", "DELPART NAME=OLD",
                   "ADDPART NAME=DH1 LOW=42 HIGH=81 TYPE=DOS3", "WRITE"])
        patch_part(r, "DH1", sizeblock=256, spb=1, bpt=32)
        rc, out = cli(d, "r.hdf", "RESCUE WRITE FORCE")
        rc2, out2 = cli(d, "r.hdf", "INFO")
        rc3, out3 = cli(d, "r.hdf", "CHECK")
        check("1024: RESCUE does not add a partition on top of DH1",
              "Partitions : 2" in out2 and rc3 == 0 and "Result: PASS" in out3,
              out[-600:] + out2[-300:])

    # ---- RDB blocks and the first partition, rdb_LoCylinder = 0 ---------
    def case_7():
        # 1 head x 32 sectors, LoCylinder 0, DH0 from cylinder 1 (block 32): a
        # 100 KB filesystem driver needs ~200 LSEG blocks and would run into it.
        rc, out = cli(d, "z.hdf", "CREATE SIZE=16M INIT NEW FORCE")
        z = os.path.join(d, "z.hdf")
        patch_rdsk(z, cyls=1024, secs=32, heads=1, lo=0, hi=1023, cylblocks=32, blkhi=31)
        rc, out = cli(d, "z.hdf", "ADDPART NAME=DH0 LOW=1 HIGH=500 TYPE=DOS3 VOLNAME=Z0 FORCE")
        with open(os.path.join(d, "fs.bin"), "wb") as f:
            f.write(bytes(range(256)) * 400)
        before = data(z)
        rc2, out2 = cli(d, "z.hdf", "ADDFS TYPE=0x50465303 FILE=fs.bin FORCE")
        check("LoCylinder 0: partition DH0 can be created at cylinder 1",
              rc == 0 and part_env(z, "DH0")["low"] == 1, out[-300:])
        check("LoCylinder 0: a driver that would run into DH0 is refused",
              rc2 != 0 and "overflow" in out2 and data(z) == before, out2[-400:])
        rc, out = cli(d, "z.hdf", "CHECK")
        check("LoCylinder 0: CHECK passes while the RDB blocks stay clear", rc == 0, out[-300:])
        patch_part(z, "DH0", low=0)                     # now DH0 starts on block 0
        rc, out = cli(d, "z.hdf", "CHECK")
        check("LoCylinder 0: CHECK reports RDB blocks inside the first partition",
              rc != 0 and "RDB blocks reach" in out, out[-400:])
        before = data(z)
        rc, out = cli(d, "z.hdf", "ADDPART NAME=DH1 LOW=600 HIGH=700 FORCE")
        check("LoCylinder 0: write refused when the first partition covers the RDB",
              rc != 0 and data(z) == before, out[-400:])

    # ---- GUI: Edit + OK on the 1024 partition --------------------------
    def case_8():
        if not os.path.exists(GUI):
            check("GUI tests (host/amipart-gui missing - run make linux-gui)", False)
            return
        fresh()
        patch_part(t, "DH1", flags=0x30)        # two flag bits without a checkbox
        e0 = part_env(t, "DH1")
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 1", "gadid 4",                         # select DH1, Edit
            "gadid 8",                                      # OK, nothing changed
            "gadid 7", "expect Write partition table", "gadid 1"])
        e1 = part_env(t, "DH1")
        rc2, out2 = cli(d, "t.hdf", "CHECK")
        check("GUI Edit + OK leaves DE_SIZEBLOCK / SectorsPerBlock / BlocksPerTrack alone",
              rc == 0 and all(e1[k] == e0[k] for k in ("sizeblock", "spb", "bpt", "low", "high"))
              and rc2 == 0, "%s -> %s %s" % (e0, e1, out[-300:]))
        check("GUI Edit + OK keeps partition flag bits it has no checkbox for",
              e1["flags"] & 0x30 == 0x30, "flags %#x" % e1["flags"])

        # A really changed block size (cycle gadget 13: 1024 -> 2048) is
        # stored as 512 + SectorsPerBlock, with BlocksPerTrack scaled so the
        # partition stays on the same blocks.
        fresh()
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 1", "gadid 4", "gadid 13", "gadid 8",
            "expect DESTROY", "gadid 1", "expect reboot is required", "gadid 1",
            "gadid 7", "expect Write partition table", "gadid 1"])
        e1 = part_env(t, "DH1")
        rc2, out2 = cli(d, "t.hdf", "CHECK")
        check("GUI Edit with a new block size keeps the partition on its blocks",
              rc == 0 and rc2 == 0 and e1["sizeblock"] == 128 and e1["spb"] == 4
              and e1["bpt"] == 64 and e1["heads"] == 16
              and (e1["low"], e1["high"]) == (42, 81), "%s %s" % (e1, out[-300:]))

        # Grow by Edit while another overlap makes the table unwritable:
        # stopped before the filesystem is touched.
        fresh()
        cli(d, "t.hdf", "ADDPART NAME=DH3 LOW=150 HIGH=160 FORCE")
        patch_part(t, "DH3", low=10, high=20)           # rows: DH0 DH3 DH1 DH2
        before = data(t)
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 2", "gadid 4", "set 19 91", "gadid 8",
            "expect nothing was changed", "dump", "gadid 1"])
        check("GUI Edit grow: refused up front when the table could not be written",
              rc == 0 and "DH0 and DH3 overlap" in out and data(t) == before, out[-500:])

    # ---- GUI: Move dialog input ----------------------------------------
    def case_9():
        # gadget 201 = new start cylinder, 202 = "I have a backup", 203 = Move
        for bad, why in (("abc", "plain number"), ("-1", "plain number"),
                         ("12x", "plain number"), ("99999999999", "plain number"),
                         ("4294967295", "exceeds the disk limit")):
            fresh()
            before = data(t)
            rc, out = gui(d, gui_open("t.hdf") + [
                "lvrow 1 2", "gadid 11",                    # select DH2, Move
                "set 201 " + bad, "gadid 202", "gadid 203",
                "expect " + why, "dump"])
            check("GUI Move: target cylinder '%s' is refused" % bad,
                  rc == 0 and why in out and data(t) == before, out[-500:])
        fresh()
        before = data(t)
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 2", "gadid 11", "set 201 60", "gadid 202", "gadid 203",
            "expect overlaps", "dump"])
        check("GUI Move: a target inside DH1's blocks is refused",
              rc == 0 and "DH1" in out and data(t) == before, out[-500:])
        # a valid move of the 1024 partition: 40 of ITS cylinders to 150
        fresh()
        vol = data(t)[43008 * 512 + 512:43008 * 512 + 4096]
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 1", "gadid 11", "set 201 150", "gadid 202", "gadid 203",
            "expect moved successfully", "gadid 1"])
        e = part_env(t, "DH1")
        rc2, out2 = cli(d, "t.hdf", "CHECK")
        now = data(t)
        check("GUI Move: the 1024 partition moves to the right blocks",
              rc == 0 and e["low"] == 150 and e["high"] == 189 and e["sizeblock"] == 256
              and rc2 == 0 and now[153600 * 512:153600 * 512 + 4] == b"SFS\0"
              and now[153600 * 512 + 512:153600 * 512 + 4096] == vol,
              out[-400:] + out2[-300:] + str(e))

    for fn, title in (
            (case_1, 'CHECK and a plain write on DH0 / DH1(1024) / DH2'),
            (case_2, 'a real overlap is refused'),
            (case_3, 'ADDMBR'),
            (case_4, 'GROW / SHRINK sizes'),
            (case_5, 'no filesystem change when the table would be refused'),
            (case_6, "RESCUE: a lost filesystem inside DH1's blocks"),
            (case_7, 'RDB blocks and the first partition, rdb_LoCylinder = 0'),
            (case_8, 'GUI: Edit + OK on the 1024 partition'),
            (case_9, 'GUI: Move dialog input'),
    ):
        attempt(title, fn)


# =====================================================================
# livehandler
# =====================================================================

def group_livehandler(d):
    t = os.path.join(d, "t.hdf")
    base = os.path.join(d, "lh-base.hdf")
    CYL = 1008                      # blocks per cylinder of a 200M image

    if os.path.exists(base):
        os.remove(base)
    for a in ("CREATE SIZE=200M", "INIT NEW FORCE",
              "ADDPART NAME=DH0 LOW=2 HIGH=100 TYPE=DOS3 VOLNAME=Sys FORCE",
              "ADDPART NAME=DH1 LOW=101 HIGH=250 TYPE=DOS3 VOLNAME=Work FORCE"):
        rc, out = cli(d, "lh-base.hdf", a)
        if rc != 0:
            check("livehandler: test image", False, a + ": " + out[-300:])
            return

    def fresh():
        shutil.copy(base, t)

    def case_1():
        # WRITE: deleted partitions go offline BEFORE a new one is formatted,
        # and a deleted partition whose name is used again is not skipped.
        fresh()
        rc, out = script(d, ["OPEN FILE:t.hdf 0",
                             "DELPART NAME=DH1",
                             "ADDPART NAME=DH1 LOW=101 HIGH=200 TYPE=DOS3 VOLNAME=New",
                             "ADDPART NAME=DH2 LOW=201 HIGH=300 TYPE=DOS3 VOLNAME=Two",
                             "DELPART NAME=DH0",
                             "WRITE", "CLOSE"])
        u1, u0 = out.find("DH1 unmounted"), out.find("DH0 unmounted")
        f = out.find("Formatted ")
        check("script WRITE: a deleted partition whose name is re-used is taken offline too",
              rc == 0 and u1 >= 0, out[-600:])
        check("script WRITE: deleted partitions go offline before a new one is formatted",
              rc == 0 and 0 <= u1 < f and 0 <= u0 < f and out.count("Formatted ") == 2,
              out[-600:])
        rc2, out2 = cli(d, "t.hdf", "CHECK")
        check("script WRITE: the table and the new volumes are as before the reordering",
              rc2 == 0 and data(t)[101 * CYL * 512:101 * CYL * 512 + 4] == b"DOS\x03"
              and data(t)[201 * CYL * 512:201 * CYL * 512 + 4] == b"DOS\x03", out2[-300:])

    def case_2():
        # script PARTCLONE TODEV=<the open disk>: a same-disk clone, with the
        # same-disk guards.  A regular file stands in for the device.
        fresh()
        shim = {"AMIPART_SHIM_DRIVER": "warpata"}
        before = data(t)
        rc, out = script(d, ["OPEN %s 0" % t,
                             "PARTCLONE DH0 TO=DH0 TODEV=%s:0" % t, "CLOSE"], env=shim)
        check("script PARTCLONE TODEV=<open disk>: source onto itself is refused",
              rc != 0 and "same partition" in out and data(t) == before, out[-500:])
        rc, out = script(d, ["OPEN %s 0" % t,
                             "PARTCLONE DH0 TO=DH1 TODEV=%s:0" % t,
                             "INFO", "CLOSE"], env=shim)
        now = data(t)
        check("script PARTCLONE TODEV=<open disk>: DH0 -> DH1 clones, the script's own table follows",
              rc == 0 and "cloned" in out
              and now[101 * CYL * 512:101 * CYL * 512 + 4] == b"DOS\x03"
              and now[:2 * CYL * 512] != b"" and cli(d, "t.hdf", "CHECK")[0] == 0,
              out[-600:])

    def case_3():
        # the gated commands still do their work with nothing mounted
        fresh()
        rc, out = cli(d, "t.hdf", "PARTCLONE=DH0 TO=DH1 FORCE")
        check("CLI PARTCLONE: clones and returns OK", rc == 0 and "Cloned DH0 -> DH1" in out, out[-400:])
        fresh()
        rc, out = cli(d, "t.hdf", "GROW DH1 20M FORCE")
        rc3 = cli(d, "t.hdf", "CHECK")[0]
        fresh()                     # (a grown FFS wants its validator first)
        rc2, out2 = cli(d, "t.hdf", "SHRINK DH1 SIZE=-10M FORCE")
        check("CLI GROW / SHRINK: run and return OK", rc == 0 and rc2 == 0
              and rc3 == 0 and cli(d, "t.hdf", "CHECK")[0] == 0,
              out[-300:] + out2[-300:])
        fresh()
        rc, out = cli(d, "t.hdf", "DELPART NAME=DH1 FORCE")
        check("CLI DELPART: returns OK when the partition could be taken offline",
              rc == 0 and "DH1 unmounted" in out and "Reboot before" not in out, out[-300:])
        rc, out = cli(d, "t.hdf", "INIT NEW FORCE")
        rc2, out2 = cli(d, "t.hdf", "INIT NEWMBR FORCE")
        check("CLI INIT NEW / NEWMBR: no refusal when nothing is mounted",
              rc == 0 and rc2 == 0 and "MOUNTED" not in out + out2, out[-300:] + out2[-300:])

    def case_4():
        # GUI Zero Partition: refused while other edits are unwritten
        fresh()
        mark = b"MARK" * 128
        with open(t, "r+b") as f:
            f.seek(2 * CYL * 512 + 8 * 512)
            f.write(mark)
        before = data(t)
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 1", "gadid 5", "expect Delete", "gadid 1",   # delete DH1: pending
            "lvrow 1 0", "menu 1 16",                             # DH0, Zero Partition
            "expect not written yet", "gadid 1",
            "expect UNSAVED", "dump"])
        check("GUI Zero: refused while edits are not written, nothing zeroed",
              rc == 0 and "zeroed" not in out and data(t) == before, out[-500:])
        # without pending edits it still asks and zeroes
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 0", "menu 1 16", "expect ALL DATA WILL BE", "gadid 1",
            "expect zeroed", "gadid 1"])
        now = data(t)
        check("GUI Zero: with no pending edits it asks, then zeroes the partition",
              rc == 0 and now[2 * CYL * 512:101 * CYL * 512] == bytes(99 * CYL * 512)
              and now[101 * CYL * 512:] == before[101 * CYL * 512:], out[-500:])

    def case_5():
        # GUI Write: delete + add with the same name + format still gives a
        # valid table and a formatted volume (unmount now runs first)
        fresh()
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 1", "gadid 5", "expect Delete", "gadid 1",
            "gadid 7", "expect Write partition table", "gadid 1"])
        rc2, out2 = cli(d, "t.hdf", "INFO")
        check("GUI delete + Write: table written, no failure from the new order",
              rc == 0 and rc2 == 0 and "DH0" in out2 and "DH1" not in out2,
              out[-400:] + out2[-300:])

    for fn, title in (
            (case_1, 'script WRITE: unmount before format'),
            (case_2, 'script PARTCLONE TODEV= the open disk'),
            (case_3, 'gated commands with nothing mounted'),
            (case_4, 'GUI Zero with pending edits'),
            (case_5, 'GUI Write order'),
    ):
        attempt(title, fn)


# =====================================================================

def main():
    if not os.path.exists(CLI):
        sys.exit("missing %s - run: make linux" % CLI)
    d = tempfile.mkdtemp(prefix="amipart-reviewtest-")
    try:
        group_blockranges(d)
        group_livehandler(d)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("ALL PASS" if fails == 0 else "%d FAILED" % fails)
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
