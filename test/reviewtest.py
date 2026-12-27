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
  pcparts       PC (MBR) partitions beside the RDB are respected: ADDPART
                (START / NEXT / END, CLI and script), GROW, the GUI Edit
                and Move dialogs and the map drags keep Amiga partitions
                off their blocks; GUI Zero on a PC partition zeroes exactly
                its blocks; the RDB's own blocks are not written into a PC
                partition; INFO and the GUI flag an entry that lies on the
                RDB; ADDMBR / DELMBR ask before writing block 0; script
                state (queued MBR entries, pending unmounts, the MBR in
                memory) does not survive INIT NEW / OPEN / CLOSE / IMAGEIN.
  badinput      bad input is refused before anything is written: RESTORE /
                RESTOREEXT files (CLI, script, GUI), IMAGEIN larger than the
                destination, truncated partition dumps, unknown words and
                over-long lines in scripts, declined questions (return code
                5), DRYRUN without SCRIPT, TYPE / number / size parsing,
                ADDFS (replace, load-file check), names with % in
                requesters, crafted blocks in RESCUE, the internal PFS3
                formatter on tiny partitions, a format string ending in %.
  lastbatch     Kickstart 2.x (gadtools V37) paths of the GUI use no V39
                call or tag; GUI session state (format request of a new
                partition, resize of a new partition, reload after a
                restore, one Write path, bad-block write, Add + Cancel,
                MBR partition while Init with MBR is pending); warnings
                the resize engines return with success; an foreign-tool-made RDB
                survives a no-op WRITE byte for byte; small leftovers.
  endpass_core  end-of-pass review, table core: INIT NEWMBR over a former
                GPT disk; an RDSK whose rdb_BlockBytes is not 512; the block
                RESTORE / RESTOREEXT write to; fhb_GlobalVec 0 and ADDFS;
                IMAGEIN above 4 GB; a failed sync at close; RESCUE WRITE
                and drive-init code.
  endpass_cli   end-of-pass review, CLI and script: PARTCLONE TODEV=<open
                disk> with pending edits; ADDPART / the GUI's Add beside a
                partition that counts in its own cylinder size; DRYRUN
                ADDMBR / DELMBR; TYPE names; double quotes and long
                comments in scripts.
  endpass_gui   end-of-pass review, GUI: Write after a failed table write;
                the damaged-chain / drive-init acknowledgement across a
                reload; a refused image restore; requester line widths;
                Add + Cancel after a Last Disk tick.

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


def gui(d, lines, timeout=120, env_extra=None):
    """Headless GUI with a script (see hg_script_step in host/host_gui.c)."""
    sc = os.path.join(d, "script.txt")
    with open(sc, "w", encoding="latin-1") as f:
        f.write("\n".join(lines) + "\n")
    env = dict(os.environ, AMIPART_GUI_HEADLESS="1", AMIPART_GUI_SCRIPT=sc, HOME=d)
    env.pop("SUDO_USER", None)
    if env_extra:
        env.update(env_extra)
    p = subprocess.run([GUI], cwd="/", env=env, stdin=subprocess.DEVNULL,
                       capture_output=True, text=True, errors="replace",
                       timeout=timeout)
    return p.returncode, p.stdout + p.stderr


def gui_open(name):
    """Script lines from program start to the main window on image <name>."""
    return ["expect Select Device", "gadid 6",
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
            # (hunk header first: ADDFS takes only an AmigaDOS load file)
            f.write(struct.pack(">I", 0x3F3) + bytes(range(256)) * 400)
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
# Group: PC (MBR) partitions are respected everywhere
# =====================================================================

PCYL = 1008          # blocks per cylinder of a 200 MB image (16 x 63)


def set_mbr_entry(path, slot, lba, size, ptype=0x0B):
    """Write one raw MBR entry (as a PC tool would: any LBA, not on a
    cylinder boundary) and the 0x55AA signature into block 0."""
    with open(path, "r+b") as f:
        b = bytearray(f.read(512))
        o = 446 + 16 * slot
        b[o:o + 16] = (bytes([0, 0xFE, 0xFF, 0xFF, ptype, 0xFE, 0xFF, 0xFF])
                       + lba.to_bytes(4, "little") + size.to_bytes(4, "little"))
        b[510:512] = b"\x55\xAA"
        f.seek(0)
        f.write(b)


def mbr_entries(path):
    """[(type, lba, size)] of the four slots, and the signature."""
    b = data(path)[:512]
    out = []
    for i in range(4):
        o = 446 + 16 * i
        out.append((b[o + 4], int.from_bytes(b[o + 8:o + 12], "little"),
                    int.from_bytes(b[o + 12:o + 16], "little")))
    return out, b[510:512]


def part_cyls(path, name):
    e = part_env(path, name)
    return e["low"], e["high"]


def group_pcparts(d):
    base = os.path.join(d, "pcbase.hdf")
    t = os.path.join(d, "t.hdf")

    def new_disk(name="t.hdf", init="INIT=NEWMBR"):
        p = os.path.join(d, name)
        if os.path.exists(p):
            os.remove(p)
        cli(d, name, "CREATE SIZE=200M")
        cli(d, name, init + " FORCE")
        return p

    # ---- ADDPART never lands on a PC partition -------------------------
    def case_1():
        # MBR1 = blocks 100000-149999: cylinders 99-148, on no boundary
        new_disk()
        set_mbr_entry(t, 0, 100000, 50000)
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=START HIGH=END FORCE")
        check("ADDPART LOW=START HIGH=END stops before the PC partition",
              rc == 0 and part_cyls(t, "DH0") == (1, 98) and "MBR1" in out, out[-300:])
        before = data(t)
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DH1 LOW=120 HIGH=END FORCE")
        check("ADDPART with LOW on a PC partition is refused",
              rc != 0 and "MBR1" in out and data(t) == before, out[-300:])
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DH1 LOW=148 HIGH=200 FORCE")
        check("ADDPART on the cylinder a PC partition ends in is refused",
              rc != 0 and "MBR1" in out and data(t) == before, out[-300:])
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DH1 LOW=START HIGH=+10M FORCE")
        check("ADDPART LOW=START skips the PC partition when nothing is free below",
              rc == 0 and part_cyls(t, "DH1")[0] == 149, out[-300:])
        rc, out = cli(d, "t.hdf", "DELPART NAME=DH1 FORCE")
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DH1 LOW=NEXT HIGH=END FORCE")
        check("ADDPART LOW=NEXT starts after the PC partition",
              rc == 0 and part_cyls(t, "DH1") == (149, 405), out[-300:])
        # ENFORCESIZE: the size must fit, no clamping
        new_disk()
        set_mbr_entry(t, 0, 100000, 50000)
        before = data(t)
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=1 HIGH=+100M ENFORCESIZE FORCE")
        check("ADDPART ENFORCESIZE over a PC partition is refused",
              rc != 0 and "MBR1" in out and data(t) == before, out[-300:])
        r = cli(d, "t.hdf", "INFO")[1]
        check("ADDPART: nothing left for INFO to flag", "SAME BLOCKS" not in r, r[-300:])

    def case_2():
        # the same through the script engine, also for an entry that is only
        # queued (INIT NEW MBR + ADDMBR, nothing on the disk yet)
        new_disk()
        set_mbr_entry(t, 0, 100000, 50000)
        rc, out = script(d, ["OPEN FILE:t.hdf 0",
                             "ADDPART NAME=DH0 LOW=START HIGH=END",
                             "ADDPART NAME=DH1 LOW=NEXT HIGH=END", "WRITE"])
        check("script ADDPART START/END and NEXT keep clear of the PC partition",
              rc == 0 and part_cyls(t, "DH0") == (1, 98)
              and part_cyls(t, "DH1") == (149, 405), out[-400:])
        new_disk()
        set_mbr_entry(t, 0, 100000, 50000)
        before = data(t)
        rc, out = script(d, ["OPEN FILE:t.hdf 0",
                             "ADDPART NAME=DH0 LOW=100 HIGH=120", "WRITE"])
        check("script ADDPART on a PC partition is refused",
              rc != 0 and "MBR1" in out and data(t) == before, out[-400:])
        p = new_disk(init="INIT=NEW")
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "INIT NEW MBR",
                             "ADDMBR TYPE=FAT32 START=100 END=150",
                             "ADDPART NAME=DH0 LOW=START HIGH=END",
                             "ADDPART NAME=DH1 LOW=NEXT HIGH=END", "WRITE"])
        ents, sig = mbr_entries(p)
        check("script: ADDPART keeps clear of an MBR entry queued for WRITE",
              rc == 0 and part_cyls(t, "DH0") == (1, 99)
              and part_cyls(t, "DH1") == (151, 405)
              and ents[0][1:] == (100 * PCYL, 51 * PCYL) and sig == b"\x55\xAA", out[-400:])

    # ---- GROW stops before a PC partition ------------------------------
    def case_3():
        def disk():
            new_disk()
            cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=10 HIGH=50 VOLNAME=Sys FORCE")
            set_mbr_entry(t, 0, 60000, 20000)      # cylinders 59-79
        disk()
        rc, out = cli(d, "t.hdf", "GROW DH0 END FORCE")
        check("CLI GROW END stops before the PC partition",
              rc == 0 and part_cyls(t, "DH0") == (10, 58), out[-400:])
        disk()
        rc, out = cli(d, "t.hdf", "GROW DH0 100M FORCE")
        check("CLI GROW by a size is clamped at the PC partition",
              rc == 0 and part_cyls(t, "DH0") == (10, 58), out[-400:])
        disk()
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "GROW DH0 END"])
        check("script GROW END stops before the PC partition",
              rc == 0 and part_cyls(t, "DH0") == (10, 58), out[-400:])
        # nothing free between the two: refused, nothing changed
        new_disk()
        cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=10 HIGH=58 VOLNAME=Sys FORCE")
        set_mbr_entry(t, 0, 60000, 20000)
        before = data(t)
        rc, out = cli(d, "t.hdf", "GROW DH0 END FORCE")
        check("CLI GROW with only a PC partition behind it is refused",
              rc != 0 and "no free space" in out and data(t) == before, out[-400:])

    # ---- GUI: Edit, Move, map drags ------------------------------------
    def case_4():
        if not os.path.exists(GUI):
            check("GUI tests (host/amipart-gui missing - run make linux-gui)", False)
            return
        new_disk()
        cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=10 HIGH=50 VOLNAME=Sys FORCE")
        set_mbr_entry(t, 0, 60000, 20000)          # cylinders 59-79
        shutil.copy(t, base)
        before = data(t)
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 0", "gadid 4", "set 19 70", "gadid 8",      # Edit, End = 70, OK
            "expect overlap partition MBR1", "dump"])
        check("GUI Edit: an end cylinder inside a PC partition is refused",
              rc == 0 and "MBR1 (59-79)" in out and data(t) == before, out[-500:])
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 0", "gadid 4", "set 3 150", "gadid 8",      # Size 150 MB, OK
            "expect Grow Filesystem", "gadid 2",                 # Skip the FS grow
            "expect UNSAVED", "dump"])
        row = [l for l in out.splitlines() if "DH0" in l and "FFS" in l]
        check("GUI Edit: a size is clamped to the room before the PC partition",
              rc == 0 and row and " ".join(row[-1].split()).find("DH0 10 58 ") >= 0,
              out[-900:])
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 0", "gadid 11", "set 201 40", "gadid 202", "gadid 203",
            "expect overlaps", "dump"])
        check("GUI Move: a target on a PC partition is refused",
              rc == 0 and "MBR1" in out and data(t) == before, out[-500:])
        # map: drag the middle of DH0 far to the right -> Move dialog opens
        # with the start clamped so the partition ends before MBR1
        rc, out = gui(d, gui_open("t.hdf") + [
            "down 160 232", "move 300 232", "move 450 232", "up 450 232",
            "expect Move Partition", "dump"])
        check("GUI map move drag stops before the PC partition",
              rc == 0 and 'value="18"' in out, out[-500:])
        # map: drag the right edge of DH0 far to the right, grow without
        # resize, write: the partition ends before MBR1
        rc, out = gui(d, gui_open("t.hdf") + [
            "down 194 232", "move 300 232", "move 450 232", "up 450 232",
            "expect Grow without resize", "gadid 3", "dump",
            "gadid 7", "expect Write partition table", "gadid 1"])
        check("GUI map resize drag stops before the PC partition",
              rc == 0 and part_cyls(t, "DH0") == (10, 58), out[-700:])

    # ---- GUI Zero on a PC partition: exactly its blocks -----------------
    def case_5():
        if not os.path.exists(GUI):
            return
        # MBR1 = blocks 63-2062: starts inside cylinder 0, where block 0 and
        # the RDB (blocks 1-2) live
        new_disk()
        cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=3 HIGH=50 FORCE")
        set_mbr_entry(t, 0, 63, 2000)
        with open(t, "r+b") as f:                  # marker in every block 3..5999
            f.seek(3 * 512)
            f.write(b"\xA5" * (5997 * 512))
        before = data(t)
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 1", "menu 1 16", "expect ALL DATA WILL BE", "dump", "gadid 1",
            "expect zeroed", "gadid 1"])
        now = data(t)
        check("GUI Zero on a PC partition shows its block range",
              "63-2062" in out and "2000 blocks" in out, out[-600:])
        check("GUI Zero on a PC partition zeroes exactly its blocks",
              rc == 0 and now[:63 * 512] == before[:63 * 512]
              and now[63 * 512:2063 * 512] == bytes(2000 * 512)
              and now[2063 * 512:] == before[2063 * 512:], out[-400:])
        r = cli(d, "t.hdf", "INFO")[1]
        check("GUI Zero on a PC partition: RDB and MBR still there",
              "DH0" in r and "MBR1" in r, r[-300:])
        # an entry on the blocks of an Amiga partition: refused
        new_disk()
        cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=3 HIGH=50 FORCE")
        set_mbr_entry(t, 0, 2048, 30000)
        before = data(t)
        rc, out = gui(d, ["expect Select Device", "gadid 6",
                          "set 3 t.hdf", "expect Old PC partition table", "gad Keep",
                          "expect t.hdf", "lvrow 1 1", "menu 1 16",
                          "expect Nothing was zeroed", "dump", "gadid 1"])
        check("GUI Zero on a PC partition that lies on an Amiga partition is refused",
              rc == 0 and "Amiga partition DH0" in out.replace("\n  | ", " ")
              and data(t) == before, out[-600:])
        # an entry on the RDB's own blocks: refused
        new_disk()
        cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=3 HIGH=50 FORCE")
        set_mbr_entry(t, 0, 2, 500)
        before = data(t)
        rc, out = gui(d, ["expect Select Device", "gadid 6",
                          "set 3 t.hdf", "expect Old PC partition table", "dump", "gad Keep",
                          "expect t.hdf", "lvrow 1 1", "menu 1 16",
                          "expect Nothing was zeroed", "dump", "gadid 1"])
        check("GUI: a PC partition on the RDB's blocks is reported when the disk is opened",
              rc == 0 and "the Amiga partition table (RDB)" in out, out[-900:])
        check("GUI Zero on a PC partition that lies on the RDB is refused",
              rc == 0 and "destroy the table" in out and data(t) == before, out[-600:])

    # ---- RDB blocks never reach into a PC partition ---------------------
    def case_6():
        # MBR1 starts at block 63, inside the reserved cylinder 0 (blocks
        # 0-1007).  A filesystem of 60 KB needs ~125 blocks after the RDSK.
        with open(os.path.join(d, "fs.bin"), "wb") as f:
            f.write(struct.pack(">IIIII", 0x3F3, 0, 1, 0, 0) + bytes(60000))
        new_disk()
        cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=3 HIGH=50 FORCE")
        set_mbr_entry(t, 0, 63, 900)
        before = data(t)
        rc, out = cli(d, "t.hdf", "ADDFS TYPE=0x50465303 FILE=fs.bin FORCE")
        check("ADDFS: RDB blocks that would reach into a PC partition are refused",
              rc != 0 and "MBR1" in out and "block 63" in out and data(t) == before,
              out[-400:])
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "ADDFS TYPE=0x50465303 FILE=fs.bin",
                             "WRITE"])
        check("script ADDFS + WRITE: the same refusal, nothing written",
              rc != 0 and "MBR1" in out and data(t) == before, out[-400:])
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DH1 LOW=60 HIGH=70 FORCE")
        check("a table that stays below the PC partition is still written",
              rc == 0 and part_cyls(t, "DH1") == (60, 70), out[-300:])
        # ...and without the PC partition the filesystem fits (control)
        new_disk()
        rc, out = cli(d, "t.hdf", "ADDFS TYPE=0x50465303 FILE=fs.bin FORCE")
        check("ADDFS control: accepted when no PC partition is in the way", rc == 0, out[-300:])
        # an entry that already lies on the RDB's blocks: INFO says so
        new_disk()
        cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=3 HIGH=50 FORCE")
        set_mbr_entry(t, 0, 2, 500)
        rc, out = cli(d, "t.hdf", "INFO")
        check("INFO flags a PC partition that lies on the RDB's blocks",
              "ON THE RDB BLOCKS" in out and "DELMBR" in out, out[-500:])
        rc, out = cli(d, "t.hdf", "ADDMBR MBRTYPE=FAT32 STARTCYL=0 ENDCYL=0 FORCE")
        check("ADDMBR on the reserved cylinder is still refused", rc != 0, out[-300:])

    # ---- script engine state --------------------------------------------
    def case_7():
        # the review's script: entries queued after INIT NEW MBR, then a
        # plain INIT NEW - WRITE must not try to write them
        p = new_disk(init="INIT=NEW")
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "INIT NEW MBR",
                             "ADDMBR TYPE=FAT32 START=100 END=150", "INIT NEW",
                             "ADDPART NAME=DH0 LOW=START HIGH=END", "WRITE"])
        check("script: INIT NEW drops MBR entries queued after INIT NEW MBR",
              rc == 0 and "FAILED" not in out and data(p)[:4] == b"RDSK"
              and part_cyls(p, "DH0") == (1, 405), out[-400:])
        # queued on disk A, then OPEN disk B: B's block 0 is not touched
        new_disk("a.hdf", init="INIT=NEW")
        pb = new_disk("b.hdf")
        b0 = data(pb)[:512]
        rc, out = script(d, ["OPEN FILE:a.hdf 0", "INIT NEW MBR",
                             "ADDMBR TYPE=FAT32 START=100 END=150",
                             "OPEN FILE:b.hdf 0",
                             "ADDPART NAME=DH0 LOW=START HIGH=END", "WRITE"])
        check("script: OPEN drops MBR entries queued for the previous disk",
              rc == 0 and data(pb)[:512] == b0 and part_cyls(pb, "DH0") == (1, 405),
              out[-400:])
        rc, out = script(d, ["OPEN FILE:a.hdf 0", "INIT NEW MBR",
                             "ADDMBR TYPE=FAT32 START=100 END=150", "CLOSE",
                             "OPEN FILE:b.hdf 0", "DELPART NAME=DH0", "WRITE"])
        check("script: CLOSE drops them as well",
              rc == 0 and data(pb)[:512] == b0, out[-400:])
        # a delete that was never written is not unmounted on another disk
        pa = new_disk("a.hdf")
        cli(d, "a.hdf", "ADDPART NAME=QX7 LOW=START HIGH=END FORCE")
        pb = new_disk("b.hdf")
        rc, out = script(d, ["OPEN FILE:a.hdf 0", "DELPART NAME=QX7",
                             "OPEN FILE:b.hdf 0",
                             "ADDPART NAME=DH0 LOW=START HIGH=END", "WRITE"])
        tail = out[out.rfind("b.hdf"):]
        check("script: pending unmounts do not survive OPEN",
              rc == 0 and "QX7" not in tail.split("Writing")[-1], out[-400:])
        rc, out = script(d, ["OPEN FILE:a.hdf 0", "DELPART NAME=QX7", "CLOSE",
                             "OPEN FILE:b.hdf 0", "DELPART NAME=DH0", "WRITE"])
        check("script: pending unmounts do not survive CLOSE",
              rc == 0 and "QX7" not in out.split("Writing")[-1], out[-400:])
        # IMAGEIN replaces the disk: the old disk's MBR is not kept in memory
        pa = new_disk("a.hdf")
        cli(d, "a.hdf", "ADDMBR MBRTYPE=FAT32 STARTCYL=100 ENDCYL=150 FORCE")
        pb = new_disk("b.hdf", init="INIT=NEW")
        cli(d, "b.hdf", "ADDPART NAME=DH0 LOW=START HIGH=END FORCE")
        rc, out = script(d, ["OPEN FILE:a.hdf 0", "IMAGEIN FILE=b.hdf", "INFO",
                             "ADDPART NAME=DH1 LOW=START HIGH=END"])
        info = out[out.find("IMAGEIN") if "IMAGEIN" in out else 0:]
        check("script IMAGEIN re-reads the MBR with the RDB",
              data(pa) == data(pb) and "MBR1" not in out.split("Done")[-1]
              and "DH0" in out, out[-600:])

    # ---- mbr.c small items, ADDMBR / DELMBR confirmation ----------------
    def case_8():
        # two entries whose ranges overlap only when start + size is not
        # allowed to wrap at 2^32: such a table is not a sane MBR
        new_disk()
        set_mbr_entry(t, 0, 2000, 100)
        set_mbr_entry(t, 1, 1000, 0xFFFFFFFF)
        rc, out = cli(d, "t.hdf", "INFO")
        check("MBR read: start + size is summed in 64 bits (overlap seen)",
              "MBR partitions" not in out, out[-300:])
        # ADDMBR / DELMBR ask before they write block 0
        new_disk()
        before = data(t)
        rc, out = cli(d, "t.hdf", "ADDMBR MBRTYPE=FAT32 STARTCYL=100 ENDCYL=150")
        check("CLI ADDMBR without FORCE asks, and writes nothing when not answered",
              "(Y/N)" in out and data(t) == before, out[-300:])
        rc, out = cli(d, "t.hdf", "ADDMBR MBRTYPE=FAT32 STARTCYL=100 ENDCYL=150 FORCE")
        ents, sig = mbr_entries(t)
        check("CLI ADDMBR with FORCE writes the entry",
              rc == 0 and ents[0] == (0x0B, 100 * PCYL, 51 * PCYL), out[-300:])
        before = data(t)
        rc, out = cli(d, "t.hdf", "DELMBR NAME=MBR1")
        check("CLI DELMBR without FORCE asks, and writes nothing when not answered",
              "(Y/N)" in out and data(t) == before, out[-300:])
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "DELMBR NAME=MBR1", "INFO"], extra="")
        check("script DELMBR without FORCE asks; not answered = error, entry kept",
              rc != 0 and data(t) == before, out[-300:])
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "ADDMBR TYPE=FAT32 START=200 END=250"],
                         extra="")
        check("script ADDMBR without FORCE asks; not answered = error, nothing written",
              rc != 0 and data(t) == before, out[-300:])
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "ADDMBR TYPE=FAT32 START=200 END=250",
                             "DELMBR NAME=MBR1"])
        ents, sig = mbr_entries(t)
        check("script ADDMBR / DELMBR with FORCE write block 0",
              rc == 0 and ents[0][0] == 0 and ents[1] == (0x0B, 200 * PCYL, 51 * PCYL),
              out[-300:])
        rc, out = cli(d, "t.hdf", "DELMBR NAME=MBR2 FORCE")
        ents, sig = mbr_entries(t)
        check("CLI DELMBR with FORCE removes the entry", rc == 0 and ents[1][0] == 0, out[-300:])

    # ---- issue #23: PC disks without an RDB, Emu68 type 0x76 -----------
    def case_9():
        fat = (0x0C, 2048, 100000)              # cylinders 2-101
        def pc_disk(*entries):
            if os.path.exists(t):
                os.remove(t)
            cli(d, "t.hdf", "CREATE SIZE=200M")
            for i, (ptype, lba, size) in enumerate(entries):
                set_mbr_entry(t, i, lba, size, ptype)

        for typ in ("0x76", "emu68"):
            pc_disk(fat)
            before = data(t)
            rc, out = cli(d, "t.hdf", "ADDMBR MBRTYPE=%s STARTCYL=102 ENDCYL=END FORCE" % typ)
            check("no RDB: CLI ADDMBR %s" % typ,
                  rc == 0 and mbr_entries(t)[0][:2] == [fat, (0x76, 102 * PCYL, 304 * PCYL)]
                  and data(t)[:446] == before[:446] and data(t)[512:] == before[512:],
                  out[-300:] + str(mbr_entries(t)))
        pc_disk(fat)
        before = data(t)
        rc, out = cli(d, "t.hdf", "ADDMBR MBRTYPE=EMU68 STARTCYL=101 ENDCYL=200 FORCE")
        check("no RDB: ADDMBR on the last cylinder of a PC partition is refused",
              rc != 0 and data(t) == before, out[-300:])
        rc, out = cli(d, "t.hdf", "ADDMBR MBRTYPE=EMU68 STARTCYL=102 ENDCYL=5000 FORCE")
        check("no RDB: ADDMBR past the end is refused", rc != 0 and data(t) == before, out[-300:])
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "ADDMBR TYPE=EMU68 START=110 END=+50M"])
        check("no RDB: script ADDMBR EMU68",
              rc == 0 and mbr_entries(t)[0][1][:2] == (0x76, 110 * PCYL), out[-300:])
        pc_disk((0xEE, 1, 2000))                # GPT entry that leaves room after it
        before = data(t)
        rc, out = cli(d, "t.hdf", "ADDMBR MBRTYPE=EMU68 STARTCYL=102 ENDCYL=200 FORCE")
        rc2, out2 = script(d, ["OPEN FILE:t.hdf 0", "ADDMBR TYPE=EMU68 START=102 END=200"])
        check("GPT disk: ADDMBR is refused", rc != 0 and rc2 != 0 and "GPT" in out
              and "GPT" in out2 and data(t) == before, out[-300:] + out2[-300:])
        new_disk()
        with open(t, "r+b") as f:               # RDSK at block 1, checksum broken
            f.seek(512 + 200)
            f.write(b"XXXX")
        before = data(t)
        rc, out = cli(d, "t.hdf", "ADDMBR MBRTYPE=EMU68 STARTCYL=102 ENDCYL=200 FORCE")
        check("damaged RDB: ADDMBR is refused",
              rc != 0 and "damaged RDB" in out and data(t) == before, out[-300:])
        new_disk()
        cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=2 HIGH=50 TYPE=DOS3 FORCE")
        before = data(t)
        rc, out = cli(d, "t.hdf", "MBRSHARE NAME=DH0 MBRTYPE=EMU68 FORCE")
        rc2, out2 = script(d, ["OPEN FILE:t.hdf 0", "MBRSHARE NAME=DH0 TYPE=EMU68", "WRITE"])
        check("MBRSHARE: an Amiga partition can't be listed as Emu68 disk",
              rc != 0 and rc2 != 0 and data(t) == before, out[-300:] + out2[-300:])

        # INIT says what is lost, and nothing is written when not answered
        for what, setup, word in (
                ("MBR", lambda: pc_disk(fat), "PC partition table (MBR) with\n1 partition"),
                ("GPT", lambda: pc_disk((0xEE, 1, 0xFFFFFFFF)), "GPT partition table"),
                ("empty disk", lambda: pc_disk(), None)):
            for mode, line in (("NEW", "INIT NEW"), ("NEWMBR", "INIT NEW MBR")):
                setup()
                before = data(t)
                rc, out = cli(d, "t.hdf", "INIT=" + mode)
                rc2, out2 = script(d, ["OPEN FILE:t.hdf 0", line], extra="")
                ok = ((word in out and word in out2 and rc2 != 0) if word else
                      ("WARNING" not in out and "WARNING: this disk" not in out2 and rc2 == 0))
                check("INIT %s on %s: %s" % (mode, what, "warns" if word else "no warning"),
                      ok and data(t) == before, out[-300:] + out2[-300:])
                rc, out = cli(d, "t.hdf", "INIT=" + mode + " FORCE")
                check("INIT %s on %s: FORCE goes on" % (mode, what),
                      rc == 0 and find_block(t, b"RDSK")[0] == (mode == "NEWMBR"), out[-300:])

        # GUI Edit keeps a type (tick Active, OK); MBR rows follow the RDB's
        for rdb in (True, False):
            for ptype in (0x76, 0x07, 0x83):
                if rdb:
                    new_disk()
                else:
                    pc_disk()
                set_mbr_entry(t, 0, 100000, 50000, ptype)
                rc, out = gui(d, gui_open("t.hdf") + ["lvrow 1 0", "gadid 4",
                              "expect Edit MBR", "gadid 2", "gadid 5", "expect t.hdf", "dump"])
                check("GUI Edit of a type 0x%02X entry keeps the type (%s)"
                      % (ptype, "RDB" if rdb else "no RDB"),
                      rc == 0 and mbr_entries(t)[0][0] == (ptype, 100000, 50000)
                      and data(t)[446] == 0x80, out[-600:] + str(mbr_entries(t)))
        # GUI Add on a PC disk: type Emu68 is entry 5, range is preset
        pc_disk(fat)
        rc, out = gui(d, gui_open("t.hdf") + ["menu 1 18", "expect Add MBR"] + ["gadid 1"] * 5 +
                     ["gadid 5", "expect t.hdf", "dump"])
        check("GUI Add MBR partition without an RDB: Emu68 in the free space",
              rc == 0 and mbr_entries(t)[0][1] == (0x76, 102 * PCYL, 304 * PCYL)
              and "Emu68" in out, out[-900:] + str(mbr_entries(t)))
        pc_disk((0xEE, 1, 2000))
        before = data(t)
        rc, out = gui(d, gui_open("t.hdf")[:-1] + ["expect GPT partition table", "gadid 1",
                      "expect t.hdf", "menu 1 18", "expect GPT partition table", "gadid 1",
                      "lvrow 1 0", "gadid 4", "expect GPT partition table", "gadid 1",
                      "expect t.hdf"])
        check("GUI on a GPT disk: Add MBR and Edit are refused",
              rc == 0 and data(t) == before, out[-600:])

    for fn, title in (
            (case_1, 'ADDPART and PC partitions (CLI)'),
            (case_2, 'ADDPART and PC partitions (script)'),
            (case_3, 'GROW and PC partitions'),
            (case_4, 'GUI Edit / Move / map drags and PC partitions'),
            (case_5, 'GUI Zero on a PC partition'),
            (case_6, 'RDB blocks and PC partitions'),
            (case_7, 'script engine state'),
            (case_8, 'MBR read, ADDMBR / DELMBR confirmation'),
            (case_9, 'PC disks without an RDB, Emu68 type 0x76'),
    ):
        attempt(title, fn)


# =====================================================================

# =====================================================================
# Group: bad input is refused before anything is written
# =====================================================================

def has_block(path, tag, name=None):
    """Block number of the first <tag> block (PART: with that name), or None."""
    try:
        return find_block(path, tag, name)[0]
    except RuntimeError:
        return None


def cli_in(d, img, args, stdin_text):
    """Like cli() but with text on standard input (answers to Y/N)."""
    p = subprocess.run([CLI, "IMAGE=" + img] + args.split(), cwd=d,
                       input=stdin_text, capture_output=True,
                       text=True, errors="replace", timeout=300)
    return p.returncode, p.stdout + p.stderr


def group_badinput(d):
    t = os.path.join(d, "t.hdf")

    def fresh(extra=()):
        if os.path.exists(t):
            os.remove(t)
        rc, out = script(d, ["CREATE FILE t.hdf SIZE=20M", "INIT NEW",
                             "ADDPART NAME=DH0 LOW=START HIGH=END TYPE=DOS3",
                             "WRITE"] + list(extra))
        if rc != 0:
            raise RuntimeError("setup failed: " + out[-300:])

    # ---- A: RESTORE / RESTOREEXT ------------------------------------
    def restore_files():
        fresh(["BACKUP FILE=ok.bak", "BACKUPEXT FILE=ok.erdb"])
        with open(os.path.join(d, "junk.bak"), "wb") as f:
            f.write(bytes(range(256)) * 2)
        b = bytearray(data(os.path.join(d, "ok.bak")))
        b[20] ^= 1                                   # RDSK id, bad checksum
        with open(os.path.join(d, "sum.bak"), "wb") as f:
            f.write(b)
        b = bytearray(data(os.path.join(d, "ok.bak")))
        struct.pack_into(">I", b, 128, 5000)         # rdb_RDBBlocksLo
        _fix_sum(b)
        with open(os.path.join(d, "far.bak"), "wb") as f:
            f.write(b)
        e = bytearray(data(os.path.join(d, "ok.erdb")))
        struct.pack_into(">I", e, 8, 5000)           # header block_lo
        with open(os.path.join(d, "lo.erdb"), "wb") as f:
            f.write(e)
        # 1024 blocks from block 0: far past the reserved area (1 cylinder)
        e = bytearray(data(os.path.join(d, "ok.erdb")))
        struct.pack_into(">I", e, 16, 1024)
        e = e[:32 + 512] + bytes(1023 * 512)
        with open(os.path.join(d, "long.erdb"), "wb") as f:
            f.write(e)
        # first block is not an RDSK
        e = bytearray(data(os.path.join(d, "ok.erdb")))
        e[32:36] = b"XXXX"
        with open(os.path.join(d, "nordsk.erdb"), "wb") as f:
            f.write(e)

    def a_cli():
        restore_files()
        before = data(t)
        # (far.bak, whose rdb_RDBBlocksLo is 5000: see group_endpass_core -
        # the block is the one the disk's RDSK is in, not that field)
        for f in ("junk.bak", "sum.bak"):
            rc, out = cli(d, "t.hdf", "RESTORE=%s FORCE" % f)
            check("CLI RESTORE %s: refused with FORCE, nothing written" % f,
                  rc >= 10 and "REFUSED" in out and data(t) == before, out[-300:])
        for f in ("lo.erdb", "long.erdb", "nordsk.erdb"):
            rc, out = cli(d, "t.hdf", "RESTOREEXT=%s FORCE" % f)
            check("CLI RESTOREEXT %s: refused with FORCE, nothing written" % f,
                  rc >= 10 and "REFUSED" in out and data(t) == before, out[-300:])
        rc, out = cli(d, "t.hdf", "RESTORE=ok.bak FORCE")
        check("CLI RESTORE of a real backup still works and names block 0",
              rc == 0 and "to block 0 of" in out and "Writing block 0" in out
              and data(t) == before, out[-300:])
        rc, out = cli(d, "t.hdf", "RESTOREEXT=ok.erdb FORCE")
        check("CLI RESTOREEXT of a real backup still works",
              rc == 0 and data(t) == before, out[-300:])
    attempt("badinput: CLI restore", a_cli)

    def a_mbr():
        # MBR + RDB disk: the RDSK lives at block 1 and RESTORE says so
        if os.path.exists(t):
            os.remove(t)
        rc, out = script(d, ["CREATE FILE t.hdf SIZE=20M", "INIT NEW MBR",
                             "ADDPART NAME=DH0 LOW=START HIGH=END TYPE=DOS3",
                             "WRITE", "BACKUP FILE=m.bak", "BACKUPEXT FILE=m.erdb"])
        before = data(t)
        rc, out = cli(d, "t.hdf", "RESTORE=m.bak FORCE")
        check("CLI RESTORE on an MBR+RDB disk: prompt and progress name block 1",
              rc == 0 and "to block 1 of" in out and "Writing block 1" in out
              and data(t) == before, out[-300:])
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "RESTORE FILE=m.bak"])
        check("script RESTORE on an MBR+RDB disk names block 1",
              rc == 0 and "Block 1 written" in out and data(t) == before, out[-300:])
        rc, out = cli(d, "t.hdf", "RESTOREEXT=m.erdb FORCE")
        check("CLI RESTOREEXT on an MBR+RDB disk still works",
              rc == 0 and data(t) == before, out[-300:])
    attempt("badinput: restore on MBR+RDB", a_mbr)

    def a_script():
        restore_files()
        before = data(t)
        for cmd in ("RESTORE FILE=junk.bak",
                    "RESTOREEXT FILE=lo.erdb", "RESTOREEXT FILE=long.erdb",
                    "RESTOREEXT FILE=nordsk.erdb"):
            rc, out = script(d, ["OPEN FILE:t.hdf 0", cmd])
            check("script %s: error with FORCE, nothing written" % cmd,
                  rc != 0 and "line 2" in out and data(t) == before, out[-300:])
            rc, out = script(d, ["OPEN FILE:t.hdf 0", cmd], extra="DRYRUN")
            check("script %s: DRYRUN reports the error too" % cmd,
                  rc != 0 and data(t) == before, out[-300:])
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "RESTORE FILE=ok.bak",
                             "RESTOREEXT FILE=ok.erdb"])
        check("script RESTORE + RESTOREEXT of real backups still work",
              rc == 0 and "Block 0 written" in out and data(t) == before, out[-300:])
    attempt("badinput: script restore", a_script)

    def a_gui():
        restore_files()
        before = data(t)
        for item, f in ((1, "junk.bak"),
                        (4, "lo.erdb"), (4, "long.erdb"), (4, "nordsk.erdb")):
            rc, out = gui(d, gui_open("t.hdf") + [
                "menu 1 %d" % item, "expect WARNING", "gadid 1",
                "expect Select", "set 3 " + f,
                "expect Nothing was written", "dump", "gadid 1"])
            check("GUI restore (menu item %d) of %s: refused, nothing written" % (item, f),
                  rc == 0 and data(t) == before, out[-500:])
        rc, out = gui(d, gui_open("t.hdf") + [
            "menu 1 1", "expect WARNING", "gadid 1", "expect Select",
            "set 3 ok.bak", "expect to block 0 of", "gadid 1",
            "expect restored to block 0", "gadid 1"])
        check("GUI Restore RDB Block of a real backup still works, names block 0",
              rc == 0 and data(t) == before, out[-500:])
        rc, out = gui(d, gui_open("t.hdf") + [
            "menu 1 4", "expect WARNING", "gadid 1", "expect Select",
            "set 3 ok.erdb", "expect LAST CHANCE", "gadid 1",
            "expect restored", "gadid 1"])
        check("GUI Extended Restore of a real backup still works",
              rc == 0 and data(t) == before, out[-500:])
    if os.path.exists(GUI):
        attempt("badinput: GUI restore", a_gui)

    # ---- B: IMAGEIN larger than the disk, truncated partition dump ----
    def b_imagein():
        fresh(["PARTOUT DH0 dh0.part"])
        before = data(t)
        with open(os.path.join(d, "big.img"), "wb") as f:
            f.write(b"\xA5" * (30 * 1024 * 1024))
        with open(os.path.join(d, "odd.img"), "wb") as f:
            f.write(b"\xA5" * (1024 * 1024 + 100))
        for f in ("big.img", "odd.img"):
            rc, out = cli(d, "t.hdf", "IMAGEIN=%s FORCE" % f)
            check("CLI IMAGEIN %s: refused before the first write" % f,
                  rc >= 10 and data(t) == before, out[-300:])
            rc, out = script(d, ["OPEN FILE:t.hdf 0", "IMAGEIN FILE=" + f])
            check("script IMAGEIN %s: error, nothing written" % f,
                  rc != 0 and "line 2" in out and data(t) == before, out[-300:])
            rc, out = script(d, ["OPEN FILE:t.hdf 0", "IMAGEIN FILE=" + f],
                             extra="DRYRUN")
            check("script IMAGEIN %s: DRYRUN reports it too" % f,
                  rc != 0 and data(t) == before, out[-300:])
        if os.path.exists(GUI):
            rc, out = gui(d, gui_open("t.hdf") + [
                "menu 1 12", "expect WARNING", "gadid 1", "expect Select",
                "set 3 big.img", "expect larger than the destination", "gadid 1"])
            check("GUI Restore Image: image larger than the disk refused, nothing written",
                  rc == 0 and data(t) == before, out[-500:])
        # an image of exactly the disk's size is still written
        img = bytes([7]) * len(before)
        with open(os.path.join(d, "fit.img"), "wb") as f:
            f.write(img)
        rc, out = cli(d, "t.hdf", "IMAGEIN=fit.img FORCE")
        check("CLI IMAGEIN of an image that fits still works",
              rc == 0 and data(t) == img, out[-300:])
    attempt("badinput: IMAGEIN", b_imagein)

    def b_partin():
        fresh(["PARTOUT DH0 dh0.part"])
        before = data(t)
        whole = data(os.path.join(d, "dh0.part"))
        with open(os.path.join(d, "trunc.part"), "wb") as f:
            f.write(whole[:len(whole) // 2])
        rc, out = cli(d, "t.hdf", "PARTIN=trunc.part NAME=DH0 FORCE")
        check("CLI PARTIN of a truncated dump: refused before the first write",
              rc >= 10 and "truncated" in out and data(t) == before, out[-300:])
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "PARTIN trunc.part DH0"])
        check("script PARTIN of a truncated dump: error, nothing written",
              rc != 0 and data(t) == before, out[-300:])
        rc, out = cli(d, "t.hdf", "PARTIN=dh0.part NAME=DH0 FORCE")
        check("CLI PARTIN of a complete dump still works", rc == 0, out[-300:])
    attempt("badinput: PARTIN", b_partin)

    # ---- C: the script parser takes no word it does not know ---------
    def c_parser():
        def run(lines, extra="FORCE"):
            if os.path.exists(t):
                os.remove(t)
            return script(d, ["CREATE FILE t.hdf SIZE=20M"] + lines, extra)

        rc, out = run(["INIT NEW MRB", "ADDPART NAME=DH0 LOW=START HIGH=END", "WRITE"])
        check("script: INIT NEW MRB is an error at line 2, nothing written",
              rc != 0 and "line 2" in out and "MRB" in out
              and data(t) == bytes(len(data(t))), out[-300:])
        bad = [
            "INIT NEW MBR EXTRA",
            "INIT NEWGEO MBR",
            "ADDPART NAME=DH0 LOW=START HIGH=END BOOTABEL",
            "ADDPART NAME=DH0 LOW=START HIGH=END TYP=DOS3",
            "ADDPART NAME=DH0 LOW=START HIGH=END NAME=DH1",
            "ADDPART NAME=DH0 LOW=START HIGH=END BOOTABLE BOOTABLE",
            "DELPART NAME=DH0 NOW",
            "WRITE NOW",
            "INFO ALL",
            "CLOSE X",
            "CHECKRDB FAST",
            "RESCUE DEEEP",
            "GROW DH0 END NOUNMONT",
            "SHRINK DH0 MIN FAST",
            "ZEROPART NAME=DH0 QUICK",
            "CLEARRDB ALL",
            "BACKUP FILE=x.bak EXT",
            "PARTCLONE DH0 TO=DH1 TODEV=a:0 VERIFY",
            "IMAGEIN FILE=x.img FORCE",
            "ADDFS TYPE=DOS3 FILE=x REPLACE",
        ]
        for line in bad:
            rc, out = run(["INIT NEW", line])
            check("script: '%s' is an error naming line 3" % line,
                  rc != 0 and "ERROR line 3" in out
                  and ("Unknown word" in out or "twice" in out), out[-300:])
        # a long line is not cut and run
        long_line = "ADDPART NAME=DH0 LOW=START HIGH=END" + " " * 230 + "BOOTABLE"
        rc, out = run(["INIT NEW", long_line, "WRITE"])
        check("script: a line over 255 characters is an error, not run truncated",
              rc != 0 and "ERROR line 3" in out and "longer than" in out
              and data(t) == bytes(len(data(t))), out[-300:])
        rc, out = run(["INIT NEW", "# " + "x" * 400,
                       "ADDPART NAME=DH0 LOW=START HIGH=END", "WRITE"])
        check("script: a long comment line is still only a comment", rc == 0, out[-300:])
        many = "ADDPART NAME=DH0 LOW=START HIGH=END TYPE=DOS3 BOOTPRI=0 " \
               "BLOCKSIZE=512 VOLNAME=A DELDIR=0 FNSIZE=107 BOOTABLE ENFORCESIZE " \
               "SAFE X1 X2 X3 X4 X5"
        rc, out = run(["INIT NEW", many])
        check("script: more than 16 words is an error",
              rc != 0 and "ERROR line 3" in out and "More than 16" in out, out[-300:])
        # words in any case, comments after the command, tabs
        rc, out = run(["init new mbr   ; with a PC table",
                       "addpart name=DH0 low=start high=+5M type=DOS3 bootable # c",
                       "AddPart Name=DH1\tLow=START\tHigh=END",
                       "write", "info", "close"])
        check("script: lower case words, comments and tabs still work",
              rc == 0 and "DH1" in out, out[-300:])
        # the script the CI smoke test runs (build.yml), on a scratch image
        with open(os.path.join(d, "ci.hdf"), "wb") as f:
            f.write(bytes(8 * 1024 * 1024))
        rc, out = script(d, ["OPEN FILE ci.hdf", "INIT NEW",
                             "ADDPART NAME=DH0 LOW=2 HIGH=8 TYPE=DOS3 BOOTABLE",
                             "ADDPART NAME=DH1 LOW=9 HIGH=15 TYPE=PDS3", "WRITE",
                             "BACKUPEXT FILE=ci.erdb", "VERIFYEXT FILE=ci.erdb",
                             "CLOSE"])
        check("script: the CI smoke-test script still runs", rc == 0, out[-300:])
        # the examples of cmdline.txt (PFS3 disk), DRYRUN on a scratch image
        with open(os.path.join(d, "pfs3aio"), "wb") as f:
            f.write(struct.pack(">IIIII", 0x3F3, 0, 1, 0, 0) + struct.pack(">I", 1)
                    + struct.pack(">III", 0x3E9, 1, 0x4E754E75) + struct.pack(">I", 0x3F2))
        for dry in ("DRYRUN", "FORCE"):
            rc, out = run(["INIT NEW", "ADDFS TYPE=PFS3 FILE=pfs3aio",
                           "ADDPART NAME=DH0 LOW=START HIGH=+5M TYPE=PFS3 BOOTPRI=0 BOOTABLE",
                           "ADDPART NAME=DH1 LOW=START HIGH=+5M TYPE=PFS3",
                           "ADDPART NAME=DH2 LOW=START HIGH=END   TYPE=PFS3",
                           "WRITE"], extra=dry)
            check("script: the cmdline.txt PFS3 example runs (%s)" % dry,
                  rc == 0, out[-300:])
    attempt("badinput: script parser", c_parser)

    # ---- D: a declined question is not RETURN_OK ----------------------
    def d_declined():
        fresh(["BACKUP FILE=ok.bak", "BACKUPEXT FILE=ok.erdb"])
        before = data(t)
        with open(os.path.join(d, "fit.img"), "wb") as f:
            f.write(bytes([7]) * len(before))
        with open(os.path.join(d, "fs.bin"), "wb") as f:
            f.write(struct.pack(">IIIII", 0x3F3, 0, 1, 0, 0) + struct.pack(">I", 1)
                    + struct.pack(">III", 0x3E9, 1, 0x4E754E75) + struct.pack(">I", 0x3F2))
        cmds = ["INIT NEW", "INIT NEWMBR", "CLEARRDB", "ZEROPART NAME=DH0",
                "DELPART NAME=DH0", "RESTORE=ok.bak", "RESTOREEXT=ok.erdb",
                "IMAGEIN=fit.img", "GROW DH0 END",
                "ADDFS TYPE=DOS3 FILE=fs.bin", "PARTIN=nofile NAME=DH0"]
        for c in cmds:
            for how, text in (("N", "n\n"), ("end of input", "")):
                rc, out = cli_in(d, "t.hdf", c, text)
                if c.startswith(("GROW", "PARTIN")):
                    # refused earlier for another reason: an error, not OK
                    check("CLI %s, %s: not RETURN_OK, disk untouched" % (c, how),
                          rc != 0 and data(t) == before, "rc=%d " % rc + out[-200:])
                else:
                    check("CLI %s, answer %s: returns 5, disk untouched" % (c, how),
                          rc == 5 and data(t) == before, "rc=%d " % rc + out[-200:])
        # a declined command stops the rest of the command line
        rc, out = cli_in(d, "t.hdf", "INIT NEW ADDPART NAME=DH5 LOW=START HIGH=END", "n\n")
        check("CLI INIT NEW declined: ADDPART on the same line is not run",
              rc == 5 and "DH5" not in out and data(t) == before, out[-300:])
        # two questions answered from a pipe, one line each
        rc, out = cli_in(d, "t.hdf", "RESTORE=ok.bak", "y\ny\n")
        check("CLI RESTORE: 'y\\ny\\n' on a pipe answers both questions",
              rc == 0 and "Writing block 0" in out, out[-300:])
        rc, out = cli_in(d, "t.hdf", "RESTORE=ok.bak", "y\nn\n")
        check("CLI RESTORE: second question answered N returns 5",
              rc == 5 and "Writing block" not in out and data(t) == before, out[-300:])
        rc, out = cli_in(d, "t.hdf", "RESTORE=ok.bak", "yes please\n  Y\n")
        check("CLI RESTORE: a whole line is read per question",
              rc == 0 and "Writing block 0" in out, out[-300:])
        # script: answers from a pipe, N stops the script with an error
        with open(os.path.join(d, "s.txt"), "w") as f:
            f.write("OPEN FILE:t.hdf 0\nRESTORE FILE=ok.bak\nRESTOREEXT FILE=ok.erdb\n")
        p = subprocess.run([CLI, "SCRIPT=s.txt"], cwd=d, input="y\ny\n",
                           capture_output=True, text=True, timeout=300)
        check("script: two questions answered from a pipe",
              p.returncode == 0 and "RESTOREEXT" in p.stdout, p.stdout[-300:])
        p = subprocess.run([CLI, "SCRIPT=s.txt"], cwd=d, input="y\n",
                           capture_output=True, text=True, timeout=300)
        check("script: end of input at the second question stops the script",
              p.returncode >= 10 and data(t) == before, p.stdout[-300:])
    attempt("badinput: declined questions", d_declined)

    # ---- E: DRYRUN ----------------------------------------------------
    def e_dryrun():
        fresh()
        before = data(t)
        for c in ("INIT NEW FORCE DRYRUN", "CLEARRDB DRYRUN FORCE",
                  "ZEROPART NAME=DH0 FORCE DRYRUN", "DELPART NAME=DH0 DRYRUN FORCE",
                  "INFO DRYRUN"):
            rc, out = cli(d, "t.hdf", c)
            check("CLI '%s': DRYRUN without SCRIPT is refused, nothing done" % c,
                  rc >= 10 and "DRYRUN" in out and data(t) == before, out[-300:])
        p = subprocess.run([CLI, "DRYRUN"], cwd=d, stdin=subprocess.DEVNULL,
                           capture_output=True, text=True, timeout=60)
        check("CLI DRYRUN alone is refused", p.returncode >= 10, p.stdout[-200:])
        # script DRYRUN: INIT NEW over an existing RDB asks nothing
        with open(os.path.join(d, "s.txt"), "w") as f:
            f.write("OPEN FILE:t.hdf 0\nINIT NEW\nADDPART NAME=DH3 LOW=START HIGH=END\nWRITE\n")
        p = subprocess.run([CLI, "SCRIPT=s.txt", "DRYRUN"], cwd=d,
                           stdin=subprocess.DEVNULL, capture_output=True,
                           text=True, timeout=300)
        check("script DRYRUN: INIT NEW on a partitioned disk asks no question",
              p.returncode == 0 and "(Y/N)" not in p.stdout and data(t) == before,
              p.stdout[-400:])
        p = subprocess.run([CLI, "SCRIPT=s.txt"], cwd=d,
                           stdin=subprocess.DEVNULL, capture_output=True,
                           text=True, timeout=300)
        check("script without DRYRUN: INIT NEW still asks (end of input = no)",
              p.returncode != 0 and "(Y/N)" in p.stdout and data(t) == before,
              p.stdout[-400:])
    attempt("badinput: DRYRUN", e_dryrun)

    # ---- F: TYPE, numbers and sizes are parsed strictly ----------------
    def f_args():
        def blank():
            if os.path.exists(t):
                os.remove(t)
            rc, out = script(d, ["CREATE FILE t.hdf SIZE=20M", "INIT NEW", "WRITE"])
            if rc != 0:
                raise RuntimeError(out[-300:])

        def both(words):
            """ADDPART with <words> by CLI and by script: (ok, dostype) each."""
            res = []
            for how in ("cli", "script"):
                blank()
                if how == "cli":
                    rc, out = cli(d, "t.hdf", "ADDPART NAME=DH0 LOW=START HIGH=END "
                                  + words + " FORCE")
                else:
                    rc, out = script(d, ["OPEN FILE:t.hdf 0",
                                         "ADDPART NAME=DH0 LOW=START HIGH=END " + words,
                                         "WRITE"])
                blk = has_block(t, b"PART", "DH0")
                dt = None
                if blk is not None:
                    dt = part_env(t, "DH0")["dostype"]
                res.append((rc == 0 and blk is not None, dt, out))
            return res

        good = [("TYPE=pfs3", 0x50465303), ("TYPE=PFS3", 0x50465303),
                ("TYPE=dos1", 0x444F5301), ("TYPE=Sfs0", 0x53465300),
                ("TYPE=pds3", 0x50445303), ("TYPE=0x444F5307", 0x444F5307),
                ("TYPE=$50465303", 0x50465303), ("TYPE=0x4c4e5800", 0x4C4E5800),
                ("BOOTPRI=-128", 0x444F5303), ("BOOTPRI=127", 0x444F5303),
                ("BLOCKSIZE=1024", 0x444F5303)]
        for words, want in good:
            r = both(words)
            check("ADDPART %s: accepted by CLI and script, DosType 0x%08X" % (words, want),
                  all(ok and dt == want for ok, dt, _ in r),
                  " | ".join("%s %s" % (ok, dt) for ok, dt, _ in r))
        bad = ["TYPE=0xZZ", "TYPE=0x", "TYPE=0x4446", "TYPE=0x444F53030", "TYPE=$12G45678",
               "TYPE=DOSX", "TYPE=DOS", "TYPE=DOS33",
               "BOOTPRI=abc", "BOOTPRI=5x", "BOOTPRI=128", "BOOTPRI=-129",
               "BOOTPRI=99999999999999999999", "BLOCKSIZE=1024x", "BLOCKSIZE=1000",
               "BLOCKSIZE=4294967808", "VOLNAME=A DELDIR=33", "VOLNAME=A DELDIR=2x",
               "VOLNAME=A DELDIR=-1", "VOLNAME=A FNSIZE=29", "VOLNAME=A FNSIZE=108",
               "VOLNAME=A FNSIZE=64abc", "VOLNAME=A FNSIZE=4294967360"]
        for words in bad:
            r = both(words)
            check("ADDPART %s: refused by CLI and script, no partition" % words,
                  all(not ok and dt is None for ok, dt, _ in r),
                  " | ".join("%s %s %s" % (ok, dt, o[-120:]) for ok, dt, o in r))
        # LOW / HIGH sizes do not wrap or truncate
        for words in ("LOW=START HIGH=+99999999999999999999G",
                      "LOW=START HIGH=+18446744073709551616",
                      "LOW=START HIGH=+17179869184G",
                      "LOW=18446744073709551617 HIGH=END",
                      "LOW=4294967297 HIGH=END",
                      "LOW=9007199254740992K HIGH=END",
                      "LOW=START HIGH=4294967296"):
            blank()
            rc1, out1 = cli(d, "t.hdf", "ADDPART NAME=DH0 " + words + " FORCE")
            n1 = has_block(t, b"PART", "DH0")
            blank()
            rc2, out2 = script(d, ["OPEN FILE:t.hdf 0", "ADDPART NAME=DH0 " + words, "WRITE"])
            n2 = has_block(t, b"PART", "DH0")
            check("ADDPART %s: refused by CLI and script" % words,
                  rc1 != 0 and rc2 != 0 and n1 is None and n2 is None,
                  out1[-150:] + " | " + out2[-150:])
        # ADDFS numbers
        with open(os.path.join(d, "fs.bin"), "wb") as f:
            f.write(struct.pack(">IIIII", 0x3F3, 0, 1, 0, 0) + struct.pack(">I", 1)
                    + struct.pack(">III", 0x3E9, 1, 0x4E754E75) + struct.pack(">I", 0x3F2))
        for words in ("TYPE=0xZZ", "TYPE=pfs", "TYPE=PFS3 VERSION=0xZZ",
                      "TYPE=PFS3 VERSION=0x123456789", "TYPE=PFS3 VERSION=19.4",
                      "TYPE=PFS3 STACKSIZE=0", "TYPE=PFS3 STACKSIZE=4k",
                      "TYPE=PFS3 STACKSIZE=99999999999"):
            blank()
            before = data(t)
            rc1, out1 = cli(d, "t.hdf", "ADDFS FILE=fs.bin " + words + " FORCE")
            a1 = data(t) == before
            rc2, out2 = script(d, ["OPEN FILE:t.hdf 0", "ADDFS FILE=fs.bin " + words, "WRITE"])
            check("ADDFS %s: refused by CLI and script, nothing written" % words,
                  rc1 != 0 and rc2 != 0 and a1 and data(t) == before,
                  out1[-150:] + " | " + out2[-150:])
        blank()
        rc1, out1 = cli(d, "t.hdf", "ADDFS FILE=fs.bin TYPE=pfs3 VERSION=0x00130004 STACKSIZE=8192 FORCE")
        b1 = has_block(t, b"FSHD")
        blank()
        rc2, out2 = script(d, ["OPEN FILE:t.hdf 0",
                               "ADDFS FILE=fs.bin TYPE=pfs3 VERSION=0x00130004 STACKSIZE=8192",
                               "WRITE"])
        b2 = has_block(t, b"FSHD")
        ok = rc1 == 0 and rc2 == 0 and b1 is not None and b2 is not None
        if ok:
            raw = data(t)[b2 * 512:(b2 + 1) * 512]
            ok = (struct.unpack_from(">I", raw, 32)[0] == 0x50465303
                  and struct.unpack_from(">I", raw, 36)[0] == 0x00130004)
        check("ADDFS TYPE=pfs3 VERSION=0x00130004: PFS\\3 and the version in the FSHD",
              ok, out1[-150:] + " | " + out2[-150:])
        # unit number that does not fit 32 bits
        p = subprocess.run([CLI, "DEV=nosuch.device:4294967296", "INFO"], cwd=d,
                           stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60)
        check("CLI DEV=nosuch.device:4294967296: unit refused, not wrapped to 0",
              p.returncode != 0 and "unit 0" not in p.stdout, p.stdout[-200:])
    attempt("badinput: TYPE and numbers", f_args)

    def f_resize():
        # GROW / SHRINK sizes that would be cut to 32 bits
        def two():
            if os.path.exists(t):
                os.remove(t)
            rc, out = script(d, ["CREATE FILE t.hdf SIZE=40M", "INIT NEW",
                                 "ADDPART NAME=DH0 LOW=START HIGH=+10M TYPE=DOS3 VOLNAME=A",
                                 "WRITE"])
            if rc != 0:
                raise RuntimeError(out[-300:])
        cyl = 16 * 63 * 512
        two()
        lo0, hi0 = part_cyls(t, "DH0")
        for size in (str(cyl * (2 ** 32 - 1)), str(cyl * (2 ** 32 - 5)),
                     "99999999999999999999G", "18446744073709551616"):
            for how in ("cli", "script"):
                two()
                if how == "cli":
                    rc, out = cli(d, "t.hdf", "GROW DH0 %s FORCE" % size)
                else:
                    rc, out = script(d, ["OPEN FILE:t.hdf 0", "GROW DH0 " + size])
                lo, hi = part_cyls(t, "DH0")
                check("%s GROW DH0 %s: never ends below the old end" % (how, size[:24]),
                      lo == lo0 and hi >= hi0 and (rc == 0) == (hi > hi0),
                      "rc=%d %d-%d (was %d-%d) %s" % (rc, lo, hi, lo0, hi0, out[-200:]))
        for size in ("-" + str(cyl * (2 ** 32 + 2)), str(cyl * (2 ** 32 + 3)),
                     "-99999999999999999999G"):
            for how in ("cli", "script"):
                two()
                before = data(t)
                if how == "cli":
                    rc, out = cli(d, "t.hdf", "SHRINK=DH0 SIZE=%s FORCE" % size)
                else:
                    rc, out = script(d, ["OPEN FILE:t.hdf 0", "SHRINK DH0 " + size])
                lo, hi = part_cyls(t, "DH0")
                # a relative amount larger than the partition means "to the
                # minimum" (documented); a target above the size is no shrink;
                # neither may act on the number cut to 32 bits (2 or 3 cyls)
                check("%s SHRINK DH0 %s: not acted on as a 32-bit remainder" % (how, size[:24]),
                      lo == lo0 and hi not in (hi0 - 2, lo0 + 2),
                      "rc=%d %d-%d (was %d-%d) %s" % (rc, lo, hi, lo0, hi0, out[-200:]))
    attempt("badinput: GROW / SHRINK sizes", f_resize)

    # ---- G: ADDFS replaces, and takes only a load file ----------------
    def g_addfs():
        def hunk(tag):
            return (struct.pack(">IIIII", 0x3F3, 0, 1, 0, 0) + struct.pack(">I", 2)
                    + struct.pack(">II", 0x3E9, 2) + tag + struct.pack(">I", 0x3F2))
        with open(os.path.join(d, "fs1.bin"), "wb") as f:
            f.write(hunk(b"FSONEone"))
        with open(os.path.join(d, "fs2.bin"), "wb") as f:
            f.write(hunk(b"FSTWOtwo"))
        with open(os.path.join(d, "text.txt"), "wb") as f:
            f.write(b"this is not a filesystem handler\n" * 20)
        with open(os.path.join(d, "tiny.bin"), "wb") as f:
            f.write(b"\x00\x00\x03")

        def fshds():
            raw, out = data(t), []
            for blk in range(0, 1008):
                b = raw[blk * 512:(blk + 1) * 512]
                if b[:4] == b"FSHD":
                    out.append((struct.unpack_from(">I", b, 32)[0],
                                struct.unpack_from(">I", b, 36)[0]))
            return out

        for how in ("cli", "script"):
            def addfs(words):
                if how == "cli":
                    return cli(d, "t.hdf", "ADDFS " + words + " FORCE")
                return script(d, ["OPEN FILE:t.hdf 0", "ADDFS " + words, "WRITE"])
            fresh()
            before = data(t)
            for bad in ("text.txt", "tiny.bin"):
                rc, out = addfs("TYPE=PFS3 FILE=" + bad)
                check("%s ADDFS FILE=%s: not a load file, refused, nothing written" % (how, bad),
                      rc != 0 and "load file" in out and data(t) == before, out[-300:])
            rc, out = addfs("TYPE=PFS3 FILE=fs1.bin VERSION=0x00130001")
            rc2, out2 = addfs("TYPE=SFS0 FILE=fs1.bin")
            check("%s ADDFS: two types give two entries" % how,
                  rc == 0 and rc2 == 0 and
                  fshds() == [(0x50465303, 0x00130001), (0x53465300, 0)],
                  repr(fshds()) + out[-200:])
            rc, out = addfs("TYPE=PFS3 FILE=fs2.bin VERSION=0x00130002")
            raw = data(t)
            check("%s ADDFS of a type already there replaces it in place" % how,
                  rc == 0 and "Replacing" in out
                  and fshds() == [(0x50465303, 0x00130002), (0x53465300, 0)]
                  and b"FSTWOtwo" in raw[:1008 * 512],
                  repr(fshds()) + out[-200:])
            rc, out = cli(d, "t.hdf", "CHECK")
            check("%s ADDFS replace: CHECK passes afterwards" % how, rc == 0, out[-300:])
            rc, out = addfs("TYPE=PFS3 VERSION=0x00130005")
            raw = data(t)
            check("%s ADDFS without FILE on an existing type keeps its code" % how,
                  rc == 0 and fshds() == [(0x50465303, 0x00130005), (0x53465300, 0)]
                  and b"FSTWOtwo" in raw[:1008 * 512], repr(fshds()) + out[-200:])
    attempt("badinput: ADDFS", g_addfs)

    # ---- H: names with % in requesters ---------------------------------
    def h_percent():
        name = "A%sB%s%s"
        if os.path.exists(t):
            os.remove(t)
        rc, out = script(d, ["CREATE FILE t.hdf SIZE=20M", "INIT NEW",
                             "ADDPART NAME=" + name + " LOW=START HIGH=+5M TYPE=DOS3",
                             "ADDPART NAME=DH1 LOW=START HIGH=END TYPE=DOS3", "WRITE"])
        if rc != 0:
            raise RuntimeError(out[-300:])
        before = data(t)
        # Delete: the confirmation shows the name as it is
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 0", "gadid 5", "expect " + name, "dump"])
        check("GUI Delete: a drive name with %s is shown as text",
              rc == 0 and name in out, out[-400:])
        # Zero: confirmation, then the "zeroed" report
        rc, out = gui(d, gui_open("t.hdf") + [
            "lvrow 1 0", "menu 1 16", "expect " + name, "gadid 1",
            "expect " + name, "dump", "gadid 1"])
        check("GUI Zero: confirmation and result show the name with %s as text",
              rc == 0 and ("Partition " + name + " zeroed") in out, out[-400:])
        # an image file whose name contains %s, too large for the disk
        with open(os.path.join(d, "big%s%s.img"), "wb") as f:
            f.write(b"\xA5" * (30 * 1024 * 1024))
        before = data(t)
        rc, out = gui(d, gui_open("t.hdf") + [
            "menu 1 12", "expect WARNING", "gadid 1", "expect Select",
            "set 3 big%s%s.img", "expect larger than the destination", "gadid 1"])
        check("GUI Restore Image: a file name with %s does not upset the requesters",
              rc == 0 and data(t) == before, out[-400:])
        os.remove(os.path.join(d, "big%s%s.img"))
    if os.path.exists(GUI):
        attempt("badinput: % in requester texts", h_percent)

    # ---- I: RESCUE and crafted blocks ----------------------------------
    def rdsk_block(cyls, heads, secs, lo=0):
        b = bytearray(512)
        b[0:4] = b"RDSK"
        struct.pack_into(">I", b, 4, 64)
        struct.pack_into(">I", b, 12, 7)
        struct.pack_into(">I", b, 16, 512)
        for off in (24, 28, 32, 36, 40):
            struct.pack_into(">I", b, off, 0xFFFFFFFF)
        struct.pack_into(">III", b, 64, cyls, secs, heads)
        struct.pack_into(">I", b, 128, lo)
        struct.pack_into(">I", b, 132, heads * secs - 1 & 0xFFFFFFFF)
        struct.pack_into(">II", b, 136, 1, cyls - 1)
        struct.pack_into(">I", b, 144, heads * secs & 0xFFFFFFFF)
        _fix_sum(b)
        return b

    def crashed(rc):
        return rc < 0 or rc >= 128            # killed by a signal

    def i_hash():
        with open(t, "wb") as f:
            f.write(bytes(20 * 1024 * 1024))
        b = bytearray(512)
        struct.pack_into(">I", b, 0, 2)              # T_SHORT
        struct.pack_into(">I", b, 12, 0x40000048)    # hash-table size
        struct.pack_into(">I", b, 508, 1)            # ST_ROOT
        _put(t, 5000, b)
        before = data(t)
        for words in ("RESCUE", "RESCUE DEEP", "RESCUE WRITE FORCE"):
            rc, out = cli(d, "t.hdf", words)
            check("%s: a block with hash-table size 0x40000048 does not crash it" % words,
                  not crashed(rc) and data(t) == before, "rc=%d %s" % (rc, out[-200:]))
    attempt("badinput: RESCUE hash-table size", i_hash)

    def i_div0():
        for label, heads, secs in (("65536 x 65536", 0x10000, 0x10000),
                                   ("2^31 x 2", 0x80000000, 2)):
            with open(t, "wb") as f:
                f.write(bytes(20 * 1024 * 1024))
            _put(t, 0, rdsk_block(100, heads, secs))
            before = data(t)
            for words in ("RESCUE", "RESCUE WRITE FORCE"):
                rc, out = cli(d, "t.hdf", words)
                check("%s: RDSK with heads x sectors = %s does not crash it" % (words, label),
                      not crashed(rc) and data(t) == before, "rc=%d %s" % (rc, out[-200:]))
            rc, out = script(d, ["OPEN FILE:t.hdf 0", "RESCUE"])
            check("script RESCUE: the same RDSK (%s) does not crash it" % label,
                  not crashed(rc), "rc=%d %s" % (rc, out[-200:]))
        # the same geometry in a PART block, no RDSK
        fresh()
        blk, pb = find_block(t, b"PART", "DH0")
        struct.pack_into(">I", pb, 128 + 4 * 3, 0x10000)     # heads
        struct.pack_into(">I", pb, 128 + 4 * 5, 0x10000)     # blocks per track
        struct.pack_into(">I", pb, 128 + 4 * 9, 0)           # low cylinder
        _fix_sum(pb)
        _put(t, blk, pb)
        _put(t, 0, bytearray(512))                           # lose the RDSK
        for words in ("RESCUE", "RESCUE WRITE FORCE"):
            rc, out = cli(d, "t.hdf", words)
            check("%s: PART block with heads x sectors = 2^32 does not crash it" % words,
                  not crashed(rc), "rc=%d %s" % (rc, out[-200:]))
    attempt("badinput: RESCUE cylinder size 0", i_div0)

    def i_nested():
        if os.path.exists(t):
            os.remove(t)
        rc, out = script(d, ["CREATE FILE t.hdf SIZE=40M", "INIT NEW",
                             "ADDPART NAME=DH0 LOW=START HIGH=END TYPE=DOS3 VOLNAME=Sys",
                             "WRITE"])
        if rc != 0:
            raise RuntimeError(out[-300:])
        want = part_cyls(t, "DH0")
        # an RDSK of another disk (1 head x 32 sectors) inside DH0's data,
        # as in a disk image file stored there
        _put(t, 20000, rdsk_block(2000, 1, 32))
        rc, out = cli(d, "t.hdf", "CLEARRDB FORCE")
        rc, out = cli(d, "t.hdf", "RESCUE WRITE FORCE")
        got = None
        if has_block(t, b"PART") is not None:
            _, pb = find_block(t, b"PART")
            got = (struct.unpack_from(">I", pb, 128 + 36)[0],
                   struct.unpack_from(">I", pb, 128 + 40)[0],
                   struct.unpack_from(">I", pb, 128 + 12)[0],
                   struct.unpack_from(">I", pb, 128 + 20)[0])
        check("RESCUE WRITE: an RDSK inside a partition's data does not set the "
              "geometry; the partition comes back where it was",
              rc == 0 and got == (want[0], want[1], 16, 63),
              "want %s 16x63, got %s; %s" % (want, got, out[-400:]))
    attempt("badinput: RESCUE nested RDSK", i_nested)

    # ---- J: PFS3 formatter on a partition too small for its deldir ------
    def j_pfs():
        z = os.path.join(d, "j.hdf")
        if os.path.exists(z):
            os.remove(z)
        rc, out = cli(d, "j.hdf", "CREATE SIZE=4M INIT NEW FORCE")
        patch_rdsk(z, cyls=256, secs=32, heads=1, lo=1, hi=255, cylblocks=32, blkhi=31)
        rc, out = cli(d, "j.hdf",
                      "ADDPART NAME=DH0 LOW=2 HIGH=26 TYPE=PFS3 VOLNAME=T DELDIR=25 FORCE")
        check("ADDPART PFS3 DELDIR=25 on 800 sectors: refused with a message, no crash",
              0 < rc < 128 and "too small" in out, "rc=%d %s" % (rc, out[-300:]))
        with open(z, "rb") as f:
            f.seek(64 * 512)
            boot = f.read(4)
        check("the refused PFS3 format wrote nothing to the partition",
              boot == bytes(4), repr(boot))
        rc, out = cli(d, "j.hdf",
                      "ADDPART NAME=DH1 LOW=30 HIGH=250 TYPE=PFS3 VOLNAME=U DELDIR=2 FORCE")
        check("ADDPART PFS3 DELDIR=2 on 7072 sectors still formats", rc == 0, out[-300:])
    attempt("badinput: PFS3 format reserved blocks", j_pfs)

    # ---- K: more than 2^32-1 blocks (sparse image, 2 TB + 512 MB) ------
    def k_over2tb():
        z = os.path.join(d, "big.hdf")
        nblk = (1 << 32) + 0x100000
        spot = (0x100000 - 33) * 512          # where a 32-bit total puts the tail
        mark = b"\xA5" * (33 * 512)
        try:
            with open(z, "wb") as f:
                f.truncate(nblk * 512)
                b = bytearray(512)
                b[446 + 4] = 0xEE
                b[510] = 0x55
                b[511] = 0xAA
                f.write(b)
                f.seek(spot)
                f.write(mark)
        except OSError as e:
            print("SKIP  over-2TB tests (no sparse file here: %s)" % e)
            if os.path.exists(z):
                os.remove(z)
            return
        try:
            rc, out = cli(d, "big.hdf", "CLEARRDB FORCE")
            with open(z, "rb") as f:
                f.seek(spot)
                kept = f.read(len(mark)) == mark
                f.seek(0)
                head = f.read(512)
            check("CLEARRDB on a GPT disk over 2 TB: head cleared, no blocks zeroed "
                  "at the 32-bit-truncated end, and it says the backup GPT stays",
                  rc == 0 and kept and head == bytes(512) and "NOT erased" in out,
                  "rc=%d kept=%s %s" % (rc, kept, out[-300:]))
            for words in ("BADBLOCKS", "RESCUE"):
                rc, out = cli(d, "big.hdf", words)
                check("%s on a disk over 2 TB: refused, not a partial scan called complete" % words,
                      rc == 10 and "2 TB" in out, "rc=%d %s" % (rc, out[-300:]))
        finally:
            os.remove(z)
    attempt("badinput: disks over 2 TB", k_over2tb)


# =====================================================================
# lastbatch
# =====================================================================

def make_plain_image(d, name, size="200M"):
    p = os.path.join(d, name)
    if os.path.exists(p):
        os.remove(p)
    for a in ("CREATE SIZE=" + size, "INIT NEW FORCE",
              "ADDPART NAME=DH0 LOW=2 HIGH=100 TYPE=DOS3 BOOTABLE FORCE",
              "ADDPART NAME=DH1 LOW=101 HIGH=300 TYPE=PFS3 FORCE"):
        rc, out = cli(d, name, a)
        if rc != 0:
            raise RuntimeError("%s: %s" % (a, out[-200:]))
    return p


def group_lastbatch(d):
    have_gui = os.path.exists(GUI)
    if not have_gui:
        check("GUI tests (host/amipart-gui missing - run make linux-gui)", False)

    # ---- 1. gadtools V37 ------------------------------------------------
    def k_v37():
        if not have_gui:
            return
        steps = ["lvrow 1 1", "lvrow 1 0",                   # clicks in the list
                 "lvrow 1 1", "gadid 5", "expect Delete", "gadid 1",   # Delete DH1
                 "gadid 7", "expect Write partition table", "gadid 1"]
        res = {}
        for mode, env in (("v39", None), ("v37", {"AMIPART_GT_V37": "1"})):
            p = make_plain_image(d, "v.hdf")
            rc, out = gui(d, gui_open("v.hdf") + steps, env_extra=env)
            res[mode] = (rc, out, data(p))
        rc, out, img = res["v37"]
        check("gadtools V37 paths: no V39 call or tag (list clicks, Delete, Write)",
              rc == 0 and "V37 VIOLATION" not in out, "rc=%d %s" % (rc, out[-400:]))
        check("gadtools V37 paths: same table written as on V39",
              img == res["v39"][2] and res["v39"][0] == 0, res["v39"][1][-300:])
        # every menu entry and a window resize survive too
        make_plain_image(d, "v.hdf")
        rc, out = gui(d, gui_open("v.hdf") + ["gadid 6", "dump"],
                      env_extra={"AMIPART_GT_V37": "1"})
        check("gadtools V37 paths: Filesystems window opens",
              rc == 0 and "V37 VIOLATION" not in out, "rc=%d %s" % (rc, out[-400:]))
    attempt("lastbatch: gadtools V37", k_v37)

    # ---- 2. GUI session state -------------------------------------------
    def main_title(out):
        """Title of the main window in the last dump of it."""
        t = [l for l in out.splitlines() if l.startswith("DUMP window \"AmiPart") and "unit 0" in l]
        return t[-1] if t else ""

    def s_newpart():
        # a: Add, then Edit the still-new partition: the format request stays
        add = ["gadid 3", "expect Add Partition", "set 18 301", "set 19 350", "gadid 8"]
        wr = ["gadid 7", "expect Write partition table", "gadid 1", "dump"]
        make_plain_image(d, "n.hdf")
        rc, out = gui(d, gui_open("n.hdf") + add + [
            "lvrow 1 2", "gadid 4", "expect Edit Partition", "dump", "gadid 8"] + wr)
        check("GUI Edit of a just-added partition keeps its pending format",
              rc == 0 and 'formatted as "DH2 - Empty"' in out
              and 'id=14 string "Volume name"' in out, out[-600:])
        make_plain_image(d, "n.hdf")
        rc, out = gui(d, gui_open("n.hdf") + add + [
            "lvrow 1 2", "gadid 4", "expect Edit Partition", "set 14 Work", "gadid 8"] + wr)
        check("GUI Edit of a just-added partition: the volume name can be changed",
              rc == 0 and 'formatted as "Work"' in out, out[-600:])
        make_plain_image(d, "n.hdf")
        rc, out = gui(d, gui_open("n.hdf") + add + [
            "lvrow 1 2", "gadid 4", "expect Edit Partition", "gadid 15", "gadid 8",
            "lvrow 1 2", "gadid 4", "expect Edit Partition", "dump", "gadid 8"] + wr)
        check("GUI Edit of a just-added partition: 'Do not format' is kept and honoured",
              rc == 0 and "formatted as" not in out
              and 'id=15 checkbox "Do not format"' in out and "checked=1" in
              [l for l in out.splitlines() if 'id=15 checkbox' in l][-1], out[-600:])
        # b: resize of the still-new partition by Edit is simply taken
        p = make_plain_image(d, "n.hdf")
        rc, out = gui(d, gui_open("n.hdf") + add + [
            "lvrow 1 2", "gadid 4", "expect Edit Partition", "set 19 400", "gadid 8",
            "dump"] + wr)
        rc2, out2 = cli(d, "n.hdf", "INFO")
        check("GUI Edit resizes a not-yet-written partition (no 'write first')",
              rc == 0 and "Press Write (or Undo All) first" not in out
              and "301- 400" in out2.replace("cyls  ", "cyls ") and
              'formatted as "DH2 - Empty"' in out, out[-500:] + out2[-300:])
    if have_gui:
        attempt("lastbatch: new partition edit", s_newpart)

    def s_move_rdbfail():
        # c: data moved, table write fails: unsaved, and no Discard on exit
        p = make_plain_image(d, "m.hdf")
        rc, out = gui(d, gui_open("m.hdf") + [
            "lvrow 1 1", "gadid 11", "set 201 105", "gadid 202", "gadid 203",
            "expect Partition Moved", "dump", "gadid 1", "dump",
            "gadid 8", "expect could not be written", "dump", "gadid 2",
            "expect UNSAVED", "menu 0 2", "expect Undo reloads the OLD table", "dump"],
            env_extra={"AMIPART_SHIM_FAILWRITE": "0-1007"})
        i = out.find("If you leave now")
        req = out[i:out.find("DUMP window", i)]
        check("GUI Move with a failed table write: unsaved, exit offers Write / Cancel only",
              rc == 0 and "RDB write FAILED" in out and "UNSAVED CHANGES" in out
              and '"Write"' in req and '"Cancel"' in req and "Discard" not in req,
              "rc=%d %s" % (rc, out[-700:]))
        # ... and a move whose table write worked leaves nothing unsaved
        make_plain_image(d, "m.hdf")
        rc, out = gui(d, gui_open("m.hdf") + [
            "lvrow 1 1", "gadid 11", "set 201 105", "gadid 202", "gadid 203",
            "expect Partition Moved", "gadid 1", "dump"])
        check("GUI Move with the table written: no unsaved changes, normal title",
              rc == 0 and "UNSAVED" not in main_title(out)
              and "m.hdf unit 0" in main_title(out), main_title(out))
        # grow by Edit: the engine writes the table, nothing stays unsaved
        g = os.path.join(d, "g.hdf")
        if os.path.exists(g):
            os.remove(g)
        for a in ("CREATE SIZE=200M", "INIT NEW FORCE",
                  "ADDPART NAME=DH0 LOW=2 HIGH=100 TYPE=DOS3 VOLNAME=Sys FORCE"):
            cli(d, "g.hdf", a)
        rc, out = gui(d, gui_open("g.hdf") + [
            "lvrow 1 0", "gadid 4", "set 19 150", "gadid 8",
            "expect Grow Filesystem", "gadid 1", "expect Filesystem Grown", "gadid 1",
            "dump", "gadid 8", "dump"])
        rc2, out2 = cli(d, "g.hdf", "INFO")
        check("GUI grow by Edit: table already written, no 'unsaved changes' on exit",
              rc == 0 and "UNSAVED" not in main_title(out)
              and "You have unsaved changes" not in out and "2- 150" in out2,
              main_title(out) + out[-300:])
    if have_gui:
        attempt("lastbatch: move / grow and the unsaved state", s_move_rdbfail)

    def s_reload():
        # d: restore of the RDB block reloads everything
        p = make_plain_image(d, "r.hdf")
        script(d, ["OPEN FILE:r.hdf 0", "BACKUP FILE=r.bak"])
        before = data(p)
        rc, out = gui(d, gui_open("r.hdf") + [
            "gadid 9",                                    # Last Disk: pending edit
            "lvrow 1 1", "gadid 5", "expect Delete", "gadid 1",   # delete DH1: pending
            "menu 1 1", "expect WARNING", "gadid 1", "expect Select",
            "set 3 r.bak", "expect to block 0 of", "gadid 1",
            "expect restored to block 0", "gadid 1", "dump",
            "gadid 8", "dump"])                           # Back: nothing to save
        box = [l for l in out.splitlines() if 'id=9 checkbox' in l]
        check("GUI Restore RDB Block: unsaved flag, list and Last Disk box reloaded",
              rc == 0 and "UNSAVED" not in main_title(out) and " DH1 " in out[out.rfind("r.hdf unit 0"):]
              and box and "checked=0" in box[-1]
              and "You have unsaved changes" not in out and data(p) == before,
              main_title(out) + out[-500:])
        # the checkboxes follow the gadget, not a toggle of the flag
        p = make_plain_image(d, "r.hdf")
        rc, out = gui(d, gui_open("r.hdf") + [
            "gadid 9", "gadid 10", "gadid 10",
            "gadid 7", "expect Write partition table", "gadid 1"])
        flags = struct.unpack(">I", data(p)[20:24])[0]
        check("GUI Last Disk / Last LUN checkboxes: the table gets what the boxes show",
              rc == 0 and flags & 1 == 1 and flags & 2 == 0, "flags %#x" % flags)
    if have_gui:
        attempt("lastbatch: reload after restore", s_reload)

    def s_dowrite():
        # e: Back > Write runs the same checks and says why it is refused
        p = make_plain_image(d, "w.hdf")
        cli(d, "w.hdf", "ADDPART NAME=DH3 LOW=350 HIGH=360 FORCE")
        patch_part(p, "DH3", low=10, high=20)             # overlaps DH0
        before = data(p)
        for how, steps in (("Back", ["gadid 8"]),):
            rc, out = gui(d, gui_open("w.hdf") + ["gadid 9"] + steps + [
                "expect unsaved changes", "gadid 1", "dump", "gadid 1", "dump", "gadid 1", "dump"])
            check("GUI %s > Write of an unwritable table: refused with the reason" % how,
                  "overlap" in out and "Error: 0" not in out and "error 0" not in out
                  and data(p) == before and "UNSAVED" in main_title(out),
                  "rc=%d %s" % (rc, out[-900:]))
    if have_gui:
        attempt("lastbatch: one write path", s_dowrite)

    def s_badb():
        # f: bad-block list is not written while edits are pending
        env = {"AMIPART_SHIM_FAILREAD": "150000-150001"}
        scan = ["menu 2 1", "expect Bad Block Scan Results", "gadid 2",
                "expect bad block", "gadid 1", "dump", "gadid 1"]
        p = make_plain_image(d, "b.hdf")
        before = data(p)
        rc, out = gui(d, gui_open("b.hdf") + ["gadid 9"] + scan, env_extra=env)
        check("GUI bad-block Write with pending edits: refused, nothing written",
              rc == 0 and "You have unsaved changes" in out and data(p) == before,
              "rc=%d %s" % (rc, out[-600:]))
        rc, out = gui(d, gui_open("b.hdf") + scan, env_extra=env)
        rc2, out2 = cli(d, "b.hdf", "CHECK")
        bbl = struct.unpack(">I", data(p)[24:28])[0]
        check("GUI bad-block Write without pending edits still works",
              rc == 0 and data(p) != before and bbl != 0xFFFFFFFF and rc2 == 0,
              "rc=%d bbl=%#x %s %s" % (rc, bbl, out[-400:], out2[-300:]))
    if have_gui:
        attempt("lastbatch: bad-block write", s_badb)

    def s_addcancel():
        # g: Add + Cancel on a disk without RDB leaves it without one
        e = os.path.join(d, "e.hdf")
        if os.path.exists(e):
            os.remove(e)
        cli(d, "e.hdf", "CREATE SIZE=50M")
        before = data(e)
        rc, out = gui(d, gui_open("e.hdf") + [
            "gadid 3", "expect Add Partition", "gadid 10",
            "gadid 6", "dump", "gadid 1", "gadid 7", "dump"])
        check("GUI Add + Cancel on a disk without RDB: still no table in memory",
              rc == 0 and "FileSystem Drivers" not in out and data(e) == before,
              "rc=%d %s" % (rc, out[-600:]))
        # lost mouse-up: the window is deactivated in the middle of a drag
        p = make_plain_image(d, "i.hdf")
        rc, out = gui(d, gui_open("i.hdf") + [
            "down 194 232", "move 230 232", "move 260 232", "inactive",
            "move 300 232", "up 300 232", "dump"])
        rows = [l for l in out.splitlines() if " DH0 " in l]
        check("GUI map drag cancelled when the window is deactivated",
              rc == 0 and rows and " 100 " in rows[-1].replace("100", " 100 ")
              and "UNSAVED" not in main_title(out) and "Resize" not in out[out.rfind("DUMP"):],
              "rc=%d %s" % (rc, out[-500:]))
    if have_gui:
        attempt("lastbatch: Add + Cancel, lost mouse-up", s_addcancel)

    # ---- 3. warnings the resize engines return together with success ----
    def ffs_image(name):
        p = os.path.join(d, name)
        if os.path.exists(p):
            os.remove(p)
        for a in ("CREATE SIZE=200M", "INIT NEW FORCE",
                  "ADDPART NAME=DH0 LOW=2 HIGH=100 TYPE=DOS3 VOLNAME=Sys FORCE"):
            rc, out = cli(d, name, a)
            if rc != 0:
                raise RuntimeError(a + ": " + out[-200:])
        return p

    def cli_env(img, args, env):
        p = subprocess.run([CLI, "IMAGE=" + img] + args.split(), cwd=d,
                           env=dict(os.environ, **env), stdin=subprocess.DEVNULL,
                           capture_output=True, text=True, errors="replace", timeout=300)
        return p.returncode, p.stdout + p.stderr

    def e_warnings():
        # The boot block (first block of the partition, device block 2016)
        # is rewritten after the engines' commit point: failing that write
        # is a WARNING with success, and the table is still written.
        bad = {"AMIPART_SHIM_FAILWRITE": "2016-2017"}
        warn = "Failed to update boot block"

        def final_lines(out):       # lines that are not progress steps
            return [l for l in out.splitlines() if not l.startswith("    ")]
        ffs_image("e.hdf")
        rc, out = cli_env("e.hdf", "GROW DH0 10M FORCE", bad)
        rc2, out2 = cli(d, "e.hdf", "INFO")
        check("CLI GROW prints the engine's warning on success",
              rc == 0 and any(warn in l for l in final_lines(out)) and "2- 120" in out2,
              "rc=%d %s" % (rc, out[-500:]))
        ffs_image("e.hdf")
        rc, out = cli_env("e.hdf", "SHRINK=DH0 SIZE=30M FORCE", bad)
        rc2, out2 = cli(d, "e.hdf", "INFO")
        check("CLI SHRINK prints the engine's warning on success",
              rc == 0 and any(warn in l for l in final_lines(out)) and "2-  " in out2
              and "2- 100" not in out2, "rc=%d %s %s" % (rc, out[-500:], out2[-200:]))
        for cmd, tag in (("GROW DH0 10M", "GROW"), ("SHRINK DH0 30M", "SHRINK")):
            ffs_image("e.hdf")
            rc, out = script(d, ["OPEN FILE:e.hdf 0", cmd], env=bad)
            check("script %s prints the engine's warning on success" % tag,
                  rc == 0 and any(warn in l for l in final_lines(out)),
                  "rc=%d %s" % (rc, out[-500:]))
        # a progress / warning line longer than the old 96-byte step buffer
        ffs_image("e.hdf")
        rc, out = cli(d, "e.hdf", "GROW DH0 10M FORCE")
        check("CLI GROW without a fault: success, summary printed, no WARNING",
              rc == 0 and "new_root=" in out and "WARNING" not in out and warn not in out,
              out[-400:])
        if have_gui:
            ffs_image("e.hdf")
            rc, out = gui(d, gui_open("e.hdf") + [
                "lvrow 1 0", "gadid 4", "set 19 150", "gadid 8",
                "expect Grow Filesystem", "gadid 1", "expect Filesystem Grown", "dump"],
                env_extra=bad)
            check("GUI grow shows the engine's warning in the result requester",
                  rc == 0 and warn in out[out.rfind("Filesystem Grown"):], out[-600:])
    attempt("lastbatch: engine warnings with success", e_warnings)

    # ---- 4. RDB round trip ------------------------------------------------
    def longs(b):
        return list(struct.unpack(">128I", b))

    def put_block(path, blk, L, summed=64):
        L = list(L)
        L[2] = 0
        L[2] = (-sum(L[:summed])) & 0xFFFFFFFF
        with open(path, "r+b") as f:
            f.seek(blk * 512)
            f.write(struct.pack(">128I", *L))

    def blocks(path, n=2048):
        with open(path, "rb") as f:
            raw = f.read(n * 512)
        return [raw[i * 512:(i + 1) * 512] for i in range(n)]

    def find(bl, ident):
        return [i for i, b in enumerate(bl) if b[:4] == ident]

    def foreign_image(name):
        """A table as another tool leaves it: values in the fields AmiPart
        has no use for, a longer DosEnvec, FSHD task fields, GlobalVec 0."""
        p = make_plain_image(d, name)
        with open(os.path.join(d, "rt.bin"), "wb") as f:
            f.write(struct.pack(">IIIII", 0x3F3, 0, 1, 0, 0) + struct.pack(">I", 2)
                    + struct.pack(">II", 0x3E9, 2) + b"RTfsRTfs" + struct.pack(">I", 0x3F2))
        rc, out = cli(d, name, "ADDFS=0x50465303 FILE=rt.bin FORCE")
        if rc != 0:
            rc, out = script(d, ["OPEN FILE:%s 0" % name,
                                 "ADDFS TYPE=0x50465303 FILE=rt.bin", "WRITE"])
        if rc != 0:
            raise RuntimeError("ADDFS: " + out[-300:])
        bl = blocks(p)
        r = find(bl, b"RDSK")[0]
        L = longs(bl[r])
        cyl = L[16]
        L[3] = 0                       # host id
        for i in range(10, 16):
            L[i] = 0                   # Reserved1
        L[19], L[20], L[24], L[25], L[26], L[37] = 7, cyl - 1, cyl, 5, 6, 9
        L[5] &= ~4                     # no LASTTID
        put_block(p, r, L)
        for n, pb in enumerate(find(bl, b"PART")):
            L = longs(bl[pb])
            L[3] = 3
            L[32 + 2], L[32 + 7] = 0x11, 0x22          # DE_SECORG, DE_PREFAC
            if n == 0:
                L[32], L[32 + 20], L[32 + 21] = 21, 0x1234, 0x5678
            else:
                L[32] = 16             # short DosEnvec
            put_block(p, pb, L)
        fb = find(bl, b"FSHD")[0]
        L = longs(bl[fb])
        L[3] = 2
        # fhb_Type, Task, Lock, Handler, Startup
        L[11], L[12], L[13], L[14], L[17] = 0x101, 0x102, 0x103, 0x104, 0x105
        L[19] = 0                      # GlobalVec 0, not -1
        put_block(p, fb, L)
        return p

    def diff_bytes(a, b):
        return [(i, j) for i in range(len(a)) for j in range(512) if a[i][j] != b[i][j]]

    def r_roundtrip():
        p = foreign_image("rt.hdf")
        before = blocks(p)
        rc, out = script(d, ["OPEN FILE:rt.hdf 0", "WRITE"])
        after = blocks(p)
        check("no-op WRITE of a foreign table: every block byte-identical",
              rc == 0 and "OK" in out and before == after,
              "rc=%d %s %s" % (rc, out[-200:], diff_bytes(before, after)[:20]))
        # one real change: only that goes to the disk
        rc, out = script(d, ["OPEN FILE:rt.hdf 0", "DELPART NAME=DH1", "WRITE"])
        after = blocks(p)
        pb = find(before, b"PART")[0]
        fb0, fb1 = find(before, b"FSHD")[0], find(after, b"FSHD")[0]
        A, B = longs(before[pb]), longs(after[pb])
        chg = [i for i in range(128) if A[i] != B[i]]
        F0, F1 = longs(before[fb0]), longs(after[fb1])
        fchg = [i for i in range(128) if F0[i] != F1[i]]
        R0, R1 = longs(before[0]), longs(after[0])
        rchg = [i for i in range(128) if R0[i] != R1[i]]
        check("after DELPART the kept PART block differs in checksum and pb_Next only",
              rc == 0 and chg == [2, 4] and B[3] == 3 and B[32] == 21 and B[32 + 20] == 0x1234,
              "rc=%d %s %s" % (rc, chg, out[-200:]))
        check("... the FSHD block (moved up one) in checksum and LSEG pointer only",
              fb1 == fb0 - 1 and fchg == [2, 18] and F1[11:15] == [0x101, 0x102, 0x103, 0x104]
              and F1[17] == 0x105 and F1[19] == 0, "%d %d %s" % (fb0, fb1, fchg))
        check("... the RDSK block in checksum, FSHD list and HighRDSKBlock only",
              rchg == [2, 8, 38] and R1[3] == 0 and R1[19] == 7 and R1[37] == 9,
              str(rchg))
        # a table AmiPart makes itself keeps its defaults
        p2 = make_plain_image(d, "rt2.hdf")
        L = longs(blocks(p2)[0])
        check("INIT NEW still writes AmiPart's defaults",
              L[3] == 7 and L[10:16] == [0xFFFFFFFF] * 6 and L[19] == 1 and L[26] == 3
              and L[20] == L[16] and L[9] == 0xFFFFFFFF, str(L[:40]))

        # the real foreign-tool table (not in the repository: copyrighted FFS inside)
        head = os.environ.get("AMIPART_FOREIGN_HEAD", "")
        if not head or not os.path.exists(head):
            print("SKIP  foreign-tool table round trip (no image; set AMIPART_FOREIGN_HEAD)")
            return
        p3 = os.path.join(d, "o.img")
        shutil.copy(head, p3)
        subprocess.run(["truncate", "-s", "31029460992", p3], check=True)
        before = blocks(p3, 4096)
        rc, out = script(d, ["OPEN FILE:o.img 0", "WRITE"])
        after = blocks(p3, 4096)
        os.remove(p3)
        df = diff_bytes(before, after)
        ok = rc == 0 and "OK" in out
        for ident in (b"RDSK", b"PART", b"FSHD"):
            for i in find(before, ident):
                ok = ok and before[i] == after[i]
        # allowed: bytes behind the checksummed longs of an LSEG block
        for i, j in df:
            ok = ok and before[i][:4] == b"LSEG" and \
                j >= 4 * struct.unpack_from(">I", before[i], 4)[0]
        check("no-op WRITE of the foreign-tool table: RDSK / PART / FSHD byte-identical "
              "(%d slack byte(s) behind the last LSEG block's data differ)" % len(df),
              ok and len(df) <= 4, "rc=%d %s %s" % (rc, out[-200:], df[:20]))
    attempt("lastbatch: RDB round trip", r_roundtrip)

    def r_driveinit():
        p = make_plain_image(d, "di.hdf")
        L = longs(blocks(p)[0])
        L[9] = 40                      # rdb_DriveInit: a block list
        put_block(p, 0, L)
        before = blocks(p)
        with open(os.path.join(d, "s.txt"), "w") as f:
            f.write("OPEN FILE:di.hdf 0\nWRITE\n")
        q = subprocess.run([CLI, "SCRIPT=s.txt"], cwd=d, input="y\ny\n",
                           capture_output=True, text=True, errors="replace", timeout=300)
        rc, out = q.returncode, q.stdout + q.stderr
        check("drive-init list: WRITE without FORCE is refused, disk untouched",
              rc != 0 and "drive-init" in out and "refused" in out and blocks(p) == before,
              "rc=%d %s" % (rc, out[-400:]))
        rc, out = cli(d, "di.hdf", "INFO")
        check("drive-init list: the warning is shown when the disk is read",
              "drive-init code" in out and "block 40" in out, out[-300:])
        rc, out = script(d, ["OPEN FILE:di.hdf 0", "WRITE"])
        L = longs(blocks(p)[0])
        check("drive-init list: FORCE writes, the list pointer is gone",
              rc == 0 and "drive-init" in out and L[9] == 0xFFFFFFFF,
              "rc=%d %s" % (rc, out[-300:]))
        rc, out = cli(d, "di.hdf", "INFO")
        check("... and no warning afterwards", "drive-init" not in out, out[-300:])
    attempt("lastbatch: drive-init list", r_driveinit)

    def r_blockbytes():
        p = make_plain_image(d, "bb.hdf")
        L = longs(blocks(p)[0])
        L[4] = 1024
        put_block(p, 0, L)
        before = blocks(p)
        rc, out = cli(d, "bb.hdf", "INFO")
        check("RDSK saying 1024 bytes per block: read as 512, and said so",
              rc == 0 and "says 1024 bytes per block" in out and "DH0" in out
              and blocks(p) == before, out[-400:])
        rc, out = cli(d, "bb.hdf", "BACKUP=bb.bak")
        check("... BACKUP saves it as it is",
              rc == 0 and data(os.path.join(d, "bb.bak")) == before[0],
              "rc=%d %s" % (rc, out[-300:]))
        rc, out = script(d, ["OPEN FILE:bb.hdf 0", "WRITE"])
        after = blocks(p)
        check("... a WRITE puts 512 into the field and changes nothing else",
              rc == 0 and "says 1024 bytes per block" in out
              and longs(after[0])[4] == 512
              and [x for x in diff_bytes(before, after) if x[0] != 0] == []
              and [j for (i, j) in diff_bytes(before, after)
                   if not (8 <= j < 12 or 16 <= j < 20)] == [],
              "rc=%d %s" % (rc, out[-300:]))
        rc, out = cli(d, "bb.hdf", "INFO")
        check("... and no warning afterwards",
              rc == 0 and "bytes per block" not in out and "DH0" in out, out[-300:])
    attempt("lastbatch: rdb_BlockBytes not 512", r_blockbytes)

    def r_badb():
        p = make_plain_image(d, "bl.hdf")
        bl = blocks(p)
        last = max(find(bl, b"PART") + find(bl, b"FSHD") + find(bl, b"LSEG"))
        bb = last + 1
        B = [0] * 128
        B[0], B[1], B[3], B[4] = 0x42414442, 128, 7, 0xFFFFFFFF
        B[6], B[7] = 12345, 0xFFFFFFFF
        put_block(p, bb, B, 128)
        L = longs(bl[0])
        L[6] = bb
        put_block(p, 0, L)
        rc, out = script(d, ["OPEN FILE:bl.hdf 0", "WRITE"])
        L = longs(blocks(p)[0])
        check("bad-block list outside the layout: kept, nothing said",
              rc == 0 and L[6] == bb and "bad-block list" not in out, out[-300:])
        rc, out = script(d, ["OPEN FILE:bl.hdf 0",
                             "ADDPART NAME=DH2 LOW=301 HIGH=320", "WRITE"])
        L = longs(blocks(p)[0])
        check("bad-block list in the way of a larger table: the user is told",
              rc == 0 and L[6] == 0xFFFFFFFF and "bad-block list (block %d)" % bb in out,
              "rc=%d %s" % (rc, out[-400:]))
        if have_gui:
            put_plain = make_plain_image(d, "bl.hdf")
            put_block(put_plain, bb, B, 128)
            L = longs(blocks(put_plain)[0])
            L[6] = bb
            put_block(put_plain, 0, L)
            rc, out = cli(d, "bl.hdf", "ADDPART NAME=DH2 LOW=301 HIGH=320 FORCE")
            check("... on the command line too",
                  rc == 0 and "bad-block list (block %d)" % bb in out, out[-300:])
    attempt("lastbatch: bad-block list in the way", r_badb)

    # ---- 5. small leftovers -----------------------------------------------
    def l_leftovers():
        p = foreign_image("lo.hdf")            # one FSHD for PFS3 with rt.bin
        bl = blocks(p)
        fb = find(bl, b"FSHD")[0]
        raw = bytearray(bl[fb])
        raw[172:172 + 84] = b"L:rtfs".ljust(84, b"\0")   # fhb_FileSysName
        L = longs(bytes(raw))
        L[15], L[16] = 4096, 5                 # fhb_StackSize, fhb_Priority
        put_block(p, fb, L)
        rc, out = cli(d, "lo.hdf", "MOUNTLIST=ml.txt")
        ml = data(os.path.join(d, "ml.txt")).decode("latin-1")
        dh1 = ml[ml.find("DH1:"):]
        check("mount list carries StackSize / Priority of the filesystem entry",
              rc == 0 and "StackSize       = 4096" in dh1 and "Priority        = 5" in dh1
              and "StackSize" not in ml[:ml.find("DH1:")], ml[-500:])

        # an LSEG block with a wrong ID is ONE error, not two
        lb = find(bl, b"LSEG")[0]
        with open(p, "r+b") as f:
            f.seek(lb * 512)
            f.write(b"XSEG")
        rc, out = cli(d, "lo.hdf", "CHECK")
        check("CHECK counts a bad LSEG block once",
              "(1 error(s))" in out, out[-400:])

        if have_gui:
            with open(os.path.join(d, "text.txt"), "wb") as f:
                f.write(b"this is not a filesystem handler\n" * 20)
            make_plain_image(d, "lo.hdf")
            rc, out = gui(d, gui_open("lo.hdf") + [
                "gadid 6", "gadid 3", "expect Add FileSystem Driver",
                "set 1 0x41424301", "set 2 " + os.path.join(d, "text.txt"),
                "gadid 4", "expect not an AmigaDOS load file", "gadid 1",
                "gadid 5", "dump"])
            check("GUI Add FileSystem refuses a file that is not a load file",
                  rc == 0 and "0x41424301" not in out[out.rfind("DUMP window"):],
                  out[-500:])
            # a disk above 2 TB: the scan refuses instead of scanning a part
            subprocess.run(["truncate", "-s", "2300G", os.path.join(d, "lo.hdf")],
                           check=True)
            rc, out = gui(d, gui_open("lo.hdf") + ["menu 2 1", "expect Bad Block Scan", "dump"])
            os.remove(os.path.join(d, "lo.hdf"))
            check("GUI Bad Block Scan refuses a disk above 2 TB",
                  rc == 0 and "2 TB" in out[out.rfind("DUMP window"):], out[-400:])
    attempt("lastbatch: small leftovers", l_leftovers)

    # ---- 6. host layer ----------------------------------------------------
    def h_host():
        nosync = {"AMIPART_SHIM_FAILSYNC": "1"}
        # image backend: the sync before the verify read-back fails
        make_plain_image(d, "hs.hdf")
        rc, out = script(d, ["OPEN FILE:hs.hdf 0", "DELPART NAME=DH1", "WRITE"], env=nosync)
        check("image file: a failed sync is a failed RDB write, not a success",
              rc != 0 and "FAILED" in out.upper(), "rc=%d %s" % (rc, out[-300:]))
        # device backend (a plain file stands in for the device under a
        # driver dialect of the shim, as in the CI workflow)
        make_plain_image(d, "hs.hdf")
        dev = os.path.join(d, "hs.hdf")
        env = dict(nosync, AMIPART_SHIM_DRIVER="warpata")
        rc, out = script(d, ["OPEN %s 0" % dev, "DELPART NAME=DH1", "WRITE"], env=env)
        check("device: a failed sync is a failed RDB write, not a success",
              rc != 0 and "FAILED" in out.upper(), "rc=%d %s" % (rc, out[-300:]))
        make_plain_image(d, "hs.hdf")
        rc, out = script(d, ["OPEN %s 0" % dev, "DELPART NAME=DH1", "WRITE"],
                         env={"AMIPART_SHIM_DRIVER": "warpata"})
        rc2, out2 = cli(d, "hs.hdf", "INFO")
        check("device: the same write goes through when the sync works",
              rc == 0 and "DH1" not in out2, out[-300:])

        # a file above 4 GB must not be seen as a small one: a valid load
        # file header followed by 4 GB of nothing used to be taken as a
        # 28-byte filesystem handler
        big = os.path.join(d, "big.bin")
        with open(big, "wb") as f:
            f.write(struct.pack(">IIIII", 0x3F3, 0, 1, 0, 0) + struct.pack(">I", 2)
                    + struct.pack(">II", 0x3E9, 2) + b"BIGfsBIG" + struct.pack(">I", 0x3F2))
            size = f.tell()
        subprocess.run(["truncate", "-s", str((1 << 32) + size), big], check=True)
        make_plain_image(d, "hs.hdf")
        rc, out = script(d, ["OPEN FILE:hs.hdf 0",
                             "ADDFS TYPE=0x41424301 FILE=big.bin", "WRITE"])
        os.remove(big)
        rc2, out2 = cli(d, "hs.hdf", "INFO")
        check("a 4 GB+ file is not read as a small filesystem handler",
              rc != 0 and "41424301" not in out2.replace("0x", "").upper(),
              "rc=%d %s" % (rc, out[-300:]))
    attempt("lastbatch: host layer", h_host)


# =====================================================================
# Group: end-of-pass review - table core
# =====================================================================

def group_endpass_core(d):
    """INIT NEWMBR over a former GPT disk; an RDSK that does not say
    512-byte blocks is still a table (INIT asks before destroying it);
    RESTORE / RESTOREEXT write the RDSK where the disk's RDSK is, not where
    rdb_RDBBlocksLo says; ADDFS replace over a GlobalVec of 0; IMAGEIN of a
    file above 4 GB; a failed sync at close is a failed command; the
    overflow message names the last block; RESCUE WRITE does not drop
    drive-init code on its own."""
    print("--- end-of-pass review: table core ---")

    def get_block(path, blk):
        with open(path, "rb") as f:
            f.seek(blk * 512)
            return bytearray(f.read(512))

    def a1_newmbr():
        p = os.path.join(d, "g.hdf")
        if os.path.exists(p):
            os.remove(p)
        subprocess.run(["truncate", "-s", "20M", p], check=True)
        set_mbr_entry(p, 0, 1, 40959, 0xEE)      # protective MBR of a GPT disk
        rc, out = cli(d, "g.hdf", "INIT=NEWMBR FORCE")
        check("CLI INIT NEWMBR on a former GPT disk (0xEE entry from block 1)",
              rc == 0 and "overflow" not in out and get_block(p, 1)[:4] == b"RDSK"
              and all(e[0] == 0 for e in mbr_entries(p)[0]), "rc=%d %s" % (rc, out[-300:]))
    attempt("endpass core: INIT NEWMBR", a1_newmbr)

    def a2_blockbytes():
        p = make_plain_image(d, "b.hdf")
        b = get_block(p, 0)
        struct.pack_into(">I", b, 16, 1024)
        _put(p, 0, b)
        rc, out = cli_in(d, "b.hdf", "INIT=NEW", "n\n")
        check("INIT on an RDSK saying 1024 bytes per block asks before destroying it",
              "existing RDB found" in out and "Destroy existing RDB" in out
              and get_block(p, 0) == b, "rc=%d %s" % (rc, out[-300:]))
        if os.path.exists(GUI):
            rc, out = gui(d, gui_open("b.hdf")[:-1] + [
                "expect says 1024 bytes per block", "dump", "gadid 1",
                "expect b.hdf", "dump"])
            check("GUI: one warning names the value, then the table is shown",
                  rc == 0 and "will write 512" in out and "DH1" in out,
                  "rc=%d %s" % (rc, out[-500:]))
    attempt("endpass core: rdb_BlockBytes", a2_blockbytes)

    def a3_restore():
        p = os.path.join(d, "r.hdf")
        if os.path.exists(p):
            os.remove(p)
        rc, out = script(d, ["CREATE FILE r.hdf SIZE=20M", "INIT NEW MBR",
                             "ADDPART NAME=DH0 LOW=START HIGH=END TYPE=DOS3", "WRITE"])
        b = get_block(p, 1)
        struct.pack_into(">I", b, 128, 0)        # rdb_RDBBlocksLo says 0
        _put(p, 1, b)
        rc, out = script(d, ["OPEN FILE:r.hdf 0", "BACKUP FILE=r.bak",
                             "BACKUPEXT FILE=r.erdb"])
        good = data(p)
        rc, out = cli(d, "r.hdf", "RESTORE=r.bak FORCE")
        check("CLI RESTORE: RDSK at block 1, RDBBlocksLo 0: written to block 1",
              rc == 0 and "to block 1 of" in out and "Writing block 1" in out
              and data(p) == good, "rc=%d %s" % (rc, out[-300:]))
        rc, out = script(d, ["OPEN FILE:r.hdf 0", "RESTORE FILE=r.bak"])
        check("script RESTORE: the same, block 1",
              rc == 0 and "Block 1 written" in out and data(p) == good,
              "rc=%d %s" % (rc, out[-300:]))
        # damage a PART block so the extended restore has something to do
        with open(p, "r+b") as f:
            f.seek(2 * 512)
            f.write(b"\0" * 512)
        rc, out = cli(d, "r.hdf", "RESTOREEXT=r.erdb FORCE")
        check("CLI RESTOREEXT: header block 1 is accepted though RDBBlocksLo says 0",
              rc == 0 and "(1-2)" in out and data(p) == good, "rc=%d %s" % (rc, out[-300:]))
        with open(p, "r+b") as f:
            f.seek(2 * 512)
            f.write(b"\0" * 512)
        rc, out = script(d, ["OPEN FILE:r.hdf 0", "RESTOREEXT FILE=r.erdb"])
        check("script RESTOREEXT: the same",
              rc == 0 and data(p) == good, "rc=%d %s" % (rc, out[-300:]))
        if os.path.exists(GUI):
            rc, out = gui(d, gui_open("r.hdf") + [
                "menu 1 1", "expect WARNING", "gadid 1", "expect Select",
                "set 3 r.bak", "expect to block 1 of", "gadid 1",
                "expect restored to block 1", "gadid 1"])
            check("GUI Restore RDB Block: asks for and writes block 1",
                  rc == 0 and data(p) == good, "rc=%d %s" % (rc, out[-400:]))
        # the disk's RDSK is gone, block 0 is an MBR, the header names block 0
        with open(p, "r+b") as f:
            f.seek(512)
            f.write(b"\0" * 512)
        nordsk = data(p)
        for how in ("cli", "script"):
            if how == "cli":
                rc, out = cli(d, "r.hdf", "RESTORE=r.bak FORCE")
            else:
                rc, out = script(d, ["OPEN FILE:r.hdf 0", "RESTORE FILE=r.bak"])
            check("%s RESTORE never puts an RDSK on the MBR at block 0" % how,
                  rc != 0 and "MBR" in out and data(p) == nordsk,
                  "rc=%d %s" % (rc, out[-300:]))
        # an extended backup whose header names a block the ROM does not scan
        e = bytearray(data(os.path.join(d, "r.erdb")))
        struct.pack_into(">I", e, 8, 16)
        with open(os.path.join(d, "r16.erdb"), "wb") as f:
            f.write(e)
        rc, out = cli(d, "r.hdf", "RESTOREEXT=r16.erdb FORCE")
        check("RESTOREEXT refuses a header block outside 0-15",
              rc != 0 and "outside blocks 0-15" in out and data(p) == nordsk,
              "rc=%d %s" % (rc, out[-300:]))
        # a disk without RDSK and without MBR: the saved RDBBlocksLo is used
        p2 = make_plain_image(d, "r2.hdf")
        rc, out = cli(d, "r2.hdf", "BACKUP=r2.bak")
        good = data(p2)
        # (a saved header whose RDBBlocksLo is nonsense goes to the block the
        # disk's RDSK is in; without an RDSK on the disk it is refused)
        b = bytearray(data(os.path.join(d, "r2.bak")))
        struct.pack_into(">I", b, 128, 5000)
        _fix_sum(b)
        with open(os.path.join(d, "far.bak"), "wb") as f:
            f.write(b)
        rc, out = cli(d, "r2.hdf", "RESTORE=far.bak FORCE")
        check("RESTORE of a header with RDBBlocksLo 5000: to the disk's RDSK block (0)",
              rc == 0 and "Writing block 0" in out and data(p2)[512:] == good[512:]
              and data(p2)[:512] == bytes(b), "rc=%d %s" % (rc, out[-300:]))
        with open(p2, "r+b") as f:
            f.write(b"\0" * 512)
        gone = data(p2)
        rc, out = cli(d, "r2.hdf", "RESTORE=far.bak FORCE")
        check("... refused on a disk that has no RDSK to say where it goes",
              rc != 0 and "REFUSED" in out and data(p2) == gone, "rc=%d %s" % (rc, out[-300:]))
        with open(p2, "r+b") as f:
            f.write(b"\0" * 512)
        rc, out = cli(d, "r2.hdf", "RESTORE=r2.bak FORCE")
        check("RESTORE onto a disk without RDSK uses the saved RDBBlocksLo",
              rc == 0 and "to block 0 of" in out and data(p2) == good,
              "rc=%d %s" % (rc, out[-300:]))

        head = os.environ.get("AMIPART_FOREIGN_HEAD", "")
        if not head or not os.path.exists(head):
            print("SKIP  RESTORE on the foreign-tool table (no image; set AMIPART_FOREIGN_HEAD)")
            return
        p3 = os.path.join(d, "o.img")
        shutil.copy(head, p3)
        subprocess.run(["truncate", "-s", "31029460992", p3], check=True)

        def head_blocks():
            with open(p3, "rb") as f:
                return f.read(4096 * 512)
        try:
            good = head_blocks()
            rc, out = cli(d, "o.img", "BACKUP=o.bak")
            rc2, out2 = cli(d, "o.img", "BACKUPEXT=o.erdb")
            check("foreign-tool table (MBR at 0, RDSK at 2): BACKUP / BACKUPEXT from block 2",
                  rc == 0 and rc2 == 0 and "block 2" in out and "(2-" in out2,
                  out[-200:] + out2[-200:])
            with open(p3, "r+b") as f:           # spoil a text field of the RDSK
                b = get_block(p3, 2)
                b[160:168] = b"XXXXXXXX"
                _fix_sum(b)
                f.seek(2 * 512)
                f.write(b)
            rc, out = cli(d, "o.img", "RESTORE=o.bak FORCE")
            check("foreign-tool table: RESTORE writes block 2, the MBR stays",
                  rc == 0 and "Writing block 2" in out and head_blocks() == good,
                  "rc=%d %s" % (rc, out[-300:]))
            with open(p3, "r+b") as f:
                f.seek(3 * 512)
                f.write(b"\0" * 1024)
            rc, out = cli(d, "o.img", "RESTOREEXT=o.erdb FORCE")
            check("foreign-tool table: RESTOREEXT puts every block back",
                  rc == 0 and head_blocks() == good, "rc=%d %s" % (rc, out[-300:]))
        finally:
            os.remove(p3)
    attempt("endpass core: restore home block", a3_restore)

    def a4_globalvec():
        hunk = (struct.pack(">IIIII", 0x3F3, 0, 1, 0, 0) + struct.pack(">I", 2)
                + struct.pack(">II", 0x3E9, 2) + b"GVfsGVfs" + struct.pack(">I", 0x3F2))
        with open(os.path.join(d, "gv.bin"), "wb") as f:
            f.write(hunk)
        for how in ("cli", "script"):
            p = make_plain_image(d, "gv.hdf")
            rc, out = cli(d, "gv.hdf", "ADDFS TYPE=0x47560001 FILE=gv.bin FORCE")
            blk, b = find_block(p, b"FSHD")
            struct.pack_into(">I", b, 40, 0x10)      # PatchFlags: stack size only
            struct.pack_into(">I", b, 76, 0)         # GlobalVec 0
            _put(p, blk, b)
            if how == "cli":
                rc, out = cli(d, "gv.hdf", "ADDFS TYPE=0x47560001 FILE=gv.bin FORCE")
            else:
                rc, out = script(d, ["OPEN FILE:gv.hdf 0",
                                     "ADDFS TYPE=0x47560001 FILE=gv.bin", "WRITE"])
            blk, b = find_block(p, b"FSHD")
            pf, gv = struct.unpack_from(">I", b, 40)[0], struct.unpack_from(">I", b, 76)[0]
            check("%s ADDFS replace over PatchFlags $10 / GlobalVec 0: GlobalVec -1 written" % how,
                  rc == 0 and pf == 0x190 and gv == 0xFFFFFFFF,
                  "rc=%d pf=%x gv=%x %s" % (rc, pf, gv, out[-200:]))
        # ... and a GlobalVec of 0 nobody touched still goes back as 0
        p = make_plain_image(d, "gv.hdf")
        rc, out = cli(d, "gv.hdf", "ADDFS TYPE=0x47560001 FILE=gv.bin FORCE")
        blk, b = find_block(p, b"FSHD")
        struct.pack_into(">I", b, 76, 0)
        _put(p, blk, b)
        rc, out = script(d, ["OPEN FILE:gv.hdf 0", "DELPART NAME=DH1", "WRITE"])
        blk, b = find_block(p, b"FSHD")
        check("a GlobalVec of 0 that was not changed is written back as 0",
              rc == 0 and struct.unpack_from(">I", b, 76)[0] == 0, out[-200:])
    attempt("endpass core: fhb_GlobalVec", a4_globalvec)

    def a5_imagein():
        p = os.path.join(d, "s.hdf")
        for gib in (5, 8):
            subprocess.run(["truncate", "-s", "64M", p], check=True)
            with open(p, "r+b") as f:
                f.write(b"keep me")
            before = data(p)
            big = os.path.join(d, "big.img")
            subprocess.run(["truncate", "-s", "%dG" % gib, big], check=True)
            rc, out = cli(d, "s.hdf", "IMAGEIN=big.img FORCE")
            os.remove(big)
            check("IMAGEIN of a %d GiB file onto 64 MB: refused before the first block" % gib,
                  rc != 0 and "Nothing was written" in out and "%d MB" % (gib * 1024) in out
                  and data(p) == before, "rc=%d %s" % (rc, out[-300:]))
    attempt("endpass core: IMAGEIN above 4 GB", a5_imagein)

    def a6_sync():
        p = make_plain_image(d, "y.hdf")
        q = subprocess.run([CLI, "IMAGE=y.hdf", "ZEROPART", "NAME=DH0", "FORCE"], cwd=d,
                           env=dict(os.environ, AMIPART_SHIM_FAILSYNC="1"),
                           stdin=subprocess.DEVNULL, capture_output=True, text=True,
                           errors="replace", timeout=300)
        out = q.stdout + q.stderr
        check("ZEROPART with a failed sync at close: return code says failed",
              q.returncode >= 10 and "FAILED at the final sync" in out,
              "rc=%d %s" % (q.returncode, out[-300:]))
        rc, out = cli(d, "y.hdf", "ZEROPART NAME=DH0 FORCE")
        check("... and 0 when the sync works", rc == 0 and "sync" not in out, out[-200:])
    attempt("endpass core: sync at close", a6_sync)

    def a7_small():
        p = os.path.join(d, "v.hdf")
        if os.path.exists(p):
            os.remove(p)
        rc, out = script(d, ["CREATE FILE v.hdf SIZE=20M", "INIT NEW MBR", "WRITE"])
        set_mbr_entry(p, 0, 2, 100, 0x0B)        # a PC partition from block 2
        rc, out = script(d, ["OPEN FILE:v.hdf 0",
                             "ADDPART NAME=DH0 LOW=10 HIGH=20 TYPE=DOS3", "WRITE"])
        check("RDB overflow into a PC partition names the last block it needs",
              rc != 0 and "blocks up to 2" in out.replace("\n", " ")
              and "starts at block 2" in out.replace("\n", " "), out[-400:])

        # RESCUE WRITE on a table with drive-init code: not dropped unasked
        p = os.path.join(d, "w.hdf")
        if os.path.exists(p):
            os.remove(p)
        rc, out = script(d, ["CREATE FILE w.hdf SIZE=100M", "INIT NEW",
                             "ADDPART NAME=DH0 LOW=2 HIGH=50 TYPE=DOS3 VOLNAME=Sys",
                             "ADDPART NAME=DH1 LOW=51 HIGH=150 TYPE=DOS3 VOLNAME=Lost",
                             "WRITE", "DELPART NAME=DH1", "WRITE"])
        if rc != 0:
            raise RuntimeError("setup: " + out[-200:])
        b = get_block(p, 0)
        struct.pack_into(">I", b, 36, 40)        # rdb_DriveInit
        _put(p, 0, b)
        before = data(p)
        rc, out = cli_in(d, "w.hdf", "RESCUE WRITE", "y\ny\n")
        if "DH1" not in out and "Lost" not in out:
            raise RuntimeError("RESCUE found nothing to add: " + out[-300:])
        check("RESCUE WRITE without FORCE keeps a table with drive-init code as it is",
              rc != 0 and data(p) == before and get_block(p, 0)[36:40] == b"\0\0\0\x28",
              "rc=%d %s" % (rc, out[-400:]))
        rc, out = cli(d, "w.hdf", "RESCUE WRITE FORCE")
        check("... and FORCE (the acknowledgement) writes it",
              rc == 0 and has_block(p, b"PART", "DH1") is not None
              and get_block(p, 0)[36:40] == b"\xff\xff\xff\xff",
              "rc=%d %s" % (rc, out[-400:]))
    attempt("endpass core: small ones", a7_small)


# =====================================================================
# Group: end-of-pass review - CLI and script
# =====================================================================

def group_endpass_cli(d):
    """Script PARTCLONE TODEV=<the open disk> with pending edits; ADDPART
    beside a partition that counts in its own cylinder size; DRYRUN ADDMBR /
    DELMBR keep the in-memory MBR as the real run does; TYPE names; long
    engine messages; double quotes and long comments in scripts."""
    print("--- end-of-pass review: CLI and script ---")
    t = os.path.join(d, "t.hdf")

    def b1_partclone():
        make_plain_image(d, "t.hdf")
        shim = {"AMIPART_SHIM_DRIVER": "warpata"}
        before = data(t)
        lines = ["OPEN %s 0" % t, "ADDPART NAME=DH2 LOW=301 HIGH=350 TYPE=DOS3",
                 "PARTCLONE DH0 TO=DH1 TODEV=%s:0" % t]
        rc, out = script(d, lines, env=shim)
        check("script PARTCLONE TODEV=<open disk> with pending edits: WRITE first",
              rc != 0 and "ERROR line 3" in out and "WRITE before it" in out
              and data(t) == before, "rc=%d %s" % (rc, out[-400:]))
        rc, out = script(d, lines, extra="DRYRUN", env=shim)
        check("... DRYRUN reports the same error",
              rc != 0 and "ERROR line 3" in out and data(t) == before,
              "rc=%d %s" % (rc, out[-400:]))
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "ADDPART NAME=DH2 LOW=301 HIGH=350 TYPE=DOS3",
                             "PARTCLONE DH0 TO=DH1"])
        check("... as without TODEV",
              rc != 0 and "ERROR line 3" in out and data(t) == before, out[-300:])
    attempt("endpass cli: PARTCLONE TODEV with pending edits", b1_partclone)

    def odd_image():
        """make_1024_image, but DH1 counts in cylinders half the size of the
        RDB's: its own cylinders 84-163 are the RDB's cylinders 42-81."""
        p = make_1024_image(d, "t.hdf")
        rc, out = cli(d, "t.hdf", "ADDPART NAME=DHA LOW=1 HIGH=1 FORCE")   # no gap below
        patch_part(p, "DH1", sizeblock=128, spb=1, bpt=32, low=84, high=163)
        rc, out = cli(d, "t.hdf", "CHECK")
        if rc != 0:
            raise RuntimeError("odd image does not pass CHECK: " + out[-300:])
        return p

    def b2_addpart():
        for how in ("cli", "script"):
            def add(words):
                if how == "cli":
                    return cli(d, "t.hdf", "ADDPART NAME=DH3 %s FORCE" % words)
                return script(d, ["OPEN FILE:t.hdf 0", "ADDPART NAME=DH3 " + words, "WRITE"])
            odd_image()
            rc, out = add("LOW=START HIGH=+5M")
            check("%s ADDPART LOW=START beside a partition with its own cylinder size: "
                  "the real gap (82)" % how,
                  rc == 0 and has_block(t, b"PART", "DH3") is not None
                  and part_cyls(t, "DH3") == (82, 91), "rc=%d %s" % (rc, out[-300:]))
            odd_image()
            rc, out = add("LOW=90 HIGH=95")
            check("%s ADDPART into free cylinders 90-95 is not refused" % how,
                  rc == 0 and has_block(t, b"PART", "DH3") is not None
                  and part_cyls(t, "DH3") == (90, 95), "rc=%d %s" % (rc, out[-300:]))
            odd_image()
            before = data(t)
            rc, out = add("LOW=50 HIGH=60")
            check("%s ADDPART on its blocks is refused by ADDPART, naming cylinders 42-81" % how,
                  rc != 0 and "overlap partition DH1 (42-81)" in out and data(t) == before,
                  "rc=%d %s" % (rc, out[-300:]))
            rc, out = add("LOW=NEXT HIGH=+5M")
            check("%s ADDPART LOW=NEXT: after the last block in use (142)" % how,
                  rc == 0 and has_block(t, b"PART", "DH3") is not None
                  and part_cyls(t, "DH3")[0] == 142, "rc=%d %s" % (rc, out[-300:]))
            odd_image()
            cli(d, "t.hdf", "DELPART NAME=DH0 FORCE")
            rc, out = add("LOW=2 HIGH=END")
            check("%s ADDPART HIGH=END below it is clamped to cylinder 41" % how,
                  rc == 0 and has_block(t, b"PART", "DH3") is not None
                  and part_cyls(t, "DH3") == (2, 41), "rc=%d %s" % (rc, out[-300:]))
        if os.path.exists(GUI):
            odd_image()
            rc, out = gui(d, gui_open("t.hdf") + ["gadid 3", "expect Add Partition", "dump",
                                                  "gadid 10"])
            lo = [l for l in out.splitlines() if "id=18 " in l]
            hi = [l for l in out.splitlines() if "id=19 " in l]
            check("GUI Add proposes the real gap, cylinders 82-101",
                  rc == 0 and lo and hi and '"82"' in lo[-1] and '"101"' in hi[-1],
                  "rc=%d %s %s" % (rc, lo[-1:], hi[-1:]))
    attempt("endpass cli: ADDPART by device blocks", b2_addpart)

    def b3_dryrun_mbr():
        if os.path.exists(t):
            os.remove(t)
        rc, out = script(d, ["CREATE FILE t.hdf SIZE=200M", "INIT NEW MBR", "WRITE"])
        before = data(t)
        lines = ["OPEN FILE:t.hdf 0", "ADDMBR TYPE=FAT32 START=100 END=150",
                 "ADDPART NAME=DH0 LOW=120 HIGH=130 TYPE=DOS3", "WRITE"]
        rc, out = script(d, lines, extra="DRYRUN")
        check("DRYRUN: ADDPART after ADDMBR is checked against the new PC partition",
              rc != 0 and "ERROR line 3" in out and "MBR1" in out and data(t) == before,
              "rc=%d %s" % (rc, out[-400:]))
        rc2, out2 = script(d, lines)
        check("... the real run stops at the same line",
              rc2 != 0 and "ERROR line 3" in out2 and "MBR1" in out2,
              "rc=%d %s" % (rc2, out2[-400:]))
        # now MBR1 is on the disk
        before = data(t)
        lines = ["OPEN FILE:t.hdf 0", "DELMBR NAME=MBR1",
                 "ADDPART NAME=DH0 LOW=120 HIGH=130 TYPE=DOS3",
                 "ADDMBR TYPE=FAT32 START=140 END=150", "DELMBR NAME=MBR1", "WRITE"]
        rc, out = script(d, lines, extra="DRYRUN")
        check("DRYRUN: DELMBR frees the cylinders for the lines that follow",
              rc == 0 and "ERROR" not in out and data(t) == before,
              "rc=%d %s" % (rc, out[-400:]))
        rc2, out2 = script(d, lines)
        check("... and the real run agrees", rc2 == 0 and part_cyls(t, "DH0") == (120, 130),
              "rc=%d %s" % (rc2, out2[-400:]))
    attempt("endpass cli: DRYRUN ADDMBR / DELMBR", b3_dryrun_mbr)

    def b4_type():
        cases = [("FAT1", 0x46415401), ("MSD0", 0x4D534400), ("muF1", 0x6D754601),
                 ("CD01", 0x43443001), ("XYZ9", 0x58595A09), ("dos3", 0x444F5303),
                 ("sFs0", 0x53465300), ("afs1", 0x41465301), ("0x4c4e5800", 0x4C4E5800),
                 ("$444F5307", 0x444F5307)]
        for name, want in cases:
            got = []
            for how in ("cli", "script"):
                make_plain_image(d, "t.hdf")
                if how == "cli":
                    rc, out = cli(d, "t.hdf", "ADDPART NAME=DH2 LOW=301 HIGH=350 TYPE=%s FORCE" % name)
                else:
                    rc, out = script(d, ["OPEN FILE:t.hdf 0",
                                         "ADDPART NAME=DH2 LOW=301 HIGH=350 TYPE=" + name,
                                         "WRITE"])
                got.append(part_env(t, "DH2")["dostype"]
                           if rc == 0 and has_block(t, b"PART", "DH2") is not None else None)
            check("TYPE=%s is DosType 0x%08X (CLI and script)" % (name, want),
                  got == [want, want], str([g and hex(g) for g in got]))
        make_plain_image(d, "t.hdf")
        before = data(t)
        for name in ("DOSX", "DOS", "DOS33", "FAT", "FATXX", "0x4446", "AB\x7f1", "\xe4bc1"):
            rc, out = script(d, ["OPEN FILE:t.hdf 0",
                                 "ADDPART NAME=DH2 LOW=301 HIGH=350 TYPE=" + name, "WRITE"])
            check("TYPE=%r is refused" % name,
                  rc != 0 and "is not valid" in out and data(t) == before,
                  "rc=%d %s" % (rc, out[-200:]))
    attempt("endpass cli: TYPE names", b4_type)

    def b5_messages():
        make_plain_image(d, "t.hdf")
        rc, out = script(d, ["OPEN FILE:t.hdf 0", "MOUNTLIST FILE=ml.txt", "INFO"],
                         extra="DRYRUN")
        check("DRYRUN MOUNTLIST line ends in a newline",
              rc == 0 and "would write MountList to ml.txt\n" in out, out[-300:])
    attempt("endpass cli: messages", b5_messages)

    def b6_quotes():
        make_plain_image(d, "t.hdf")
        rc, out = script(d, ['OPEN FILE:t.hdf 0',
                             'ADDPART NAME="DH3" LOW=301 HIGH=330 TYPE=DOS3 VOLNAME="My Disk"',
                             'ADDPART "NAME=DH4" LOW=331 HIGH=360 TYPE="DOS3" '
                             'VOLNAME="a;b #c" ; a comment', 'WRITE'])
        raw = data(t)
        cyl = 16 * 63 * 512
        check('script NAME="DH3": the quotes are not part of the name',
              rc == 0 and has_block(t, b"PART", "DH3") is not None
              and has_block(t, b"PART", '"DH3"') is None
              and has_block(t, b"PART", "DH4") is not None, "rc=%d %s" % (rc, out[-400:]))
        check('script VOLNAME="My Disk": one value with a space; "a;b #c" is no comment',
              rc == 0 and b"\x07My Disk" in raw[301 * cyl:331 * cyl]
              and b"\x06a;b #c" in raw[331 * cyl:361 * cyl], out[-400:])
        before = data(t)
        rc, out = script(d, ['OPEN FILE:t.hdf 0', 'DELPART NAME="DH3', 'WRITE'])
        check("script: a quote that is not closed is an error, nothing runs",
              rc != 0 and "ERROR line 2" in out and "not closed" in out
              and data(t) == before, "rc=%d %s" % (rc, out[-300:]))
        rc, out = script(d, ['OPEN FILE:t.hdf 0', 'DELPART NAME="DH*"3" ; x', 'WRITE'])
        check('script: *" inside quotes is a quote character (no such partition DH"3)',
              rc != 0 and 'DH"3' in out and data(t) == before, "rc=%d %s" % (rc, out[-300:]))
        # a comment may push the line past 255 characters
        rc, out = script(d, ["OPEN FILE:t.hdf 0",
                             "DELPART NAME=DH3   ; " + "x" * 300,
                             "INFO  # " + "y" * 300, "; " + "z" * 400, "WRITE"])
        check("script: a long trailing comment does not stop the script",
              rc == 0 and " DH3 " not in cli(d, "t.hdf", "INFO")[1],
              "rc=%d %s" % (rc, out[-300:]))
        before = data(t)
        rc, out = script(d, ["OPEN FILE:t.hdf 0",
                             "DELPART NAME=DH4 " + " " * 250 + "FORCE", "WRITE"])
        check("script: a command line longer than 255 characters is still an error",
              rc != 0 and "ERROR line 2" in out and "longer than 255" in out
              and data(t) == before, "rc=%d %s" % (rc, out[-300:]))
        rc, out = script(d, ["OPEN FILE:t.hdf 0",
                             'DELPART NAME="DH4" ; ' + '"' * 3 + "x" * 300, "WRITE"])
        check("script: quotes inside a comment mean nothing",
              rc == 0 and " DH4 " not in cli(d, "t.hdf", "INFO")[1],
              "rc=%d %s" % (rc, out[-300:]))
    attempt("endpass cli: quotes and comments", b6_quotes)


# =====================================================================
# Group: end-of-pass review - GUI
# =====================================================================

def group_endpass_gui(d):
    """Write after a failed table write does not threaten data loss; the
    damaged-chain / drive-init acknowledgement survives a reload; an image
    restore that was refused leaves the session alone; requester lines fit
    a 640-pixel screen; RDB backup is in the Advanced menu; Add + Cancel on
    a disk without RDB keeps a pending Last Disk tick."""
    print("--- end-of-pass review: GUI ---")
    if not os.path.exists(GUI):
        check("GUI tests (host/amipart-gui missing - run make linux-gui)", False)
        return
    wide = []

    def g(lines, **kw):
        """gui(), and every requester line of every dump is measured."""
        rc, out = gui(d, lines, **kw)
        for l in out.splitlines():
            if l.startswith("  | ") and len(l) - 4 > 72:
                wide.append(l[4:])
        return rc, out

    def last_title(out, name):
        t = [l for l in out.splitlines() if l.startswith('DUMP window "AmiPart') and name in l]
        return t[-1] if t else ""

    def c1_fs_ahead():
        fail = {"AMIPART_SHIM_FAILWRITE": "0-1007"}
        move = ["lvrow 1 1", "gadid 11", "set 201 105", "gadid 202", "gadid 203",
                "expect Partition Moved", "gadid 1"]
        make_plain_image(d, "m.hdf")
        rc, out = g(gui_open("m.hdf") + move + [
            "gadid 8", "expect If you leave now", "gadid 1", "dump"], env_extra=fail)
        check("GUI exit after a failed table write: Write is not followed by "
              "'All existing data may be lost'",
              rc == 0 and "Write failed" in out and "may be lost" not in out,
              "rc=%d %s" % (rc, out[-600:]))
        make_plain_image(d, "m.hdf")
        rc, out = g(gui_open("m.hdf") + move + [
            "gadid 7", "expect has to be written to match", "dump", "gadid 2", "dump"],
            env_extra=fail)
        check("GUI Write button in that state: its own question, no data-loss warning",
              rc == 0 and "may be lost" not in out and "UNSAVED" in last_title(out, "m.hdf"),
              "rc=%d %s" % (rc, out[-600:]))
        # the table really is written when the device takes it
        p = make_plain_image(d, "m.hdf")
        rc, out = g(gui_open("m.hdf") + [
            "lvrow 1 1", "gadid 5", "expect Delete", "gadid 1",
            "gadid 7", "expect may be lost", "gadid 1", "dump"])
        check("GUI Write of an ordinary destructive edit still warns",
              rc == 0 and " DH1 " not in cli(d, "m.hdf", "INFO")[1], out[-300:])
    attempt("endpass gui: write after failed table write", c1_fs_ahead)

    def set_driveinit(p):
        blk, b = find_block(p, b"RDSK")
        struct.pack_into(">I", b, 36, 40)
        _put(p, blk, b)

    def c2_ack():
        p = make_plain_image(d, "di.hdf")
        set_driveinit(p)
        opened = gui_open("di.hdf")[:-1] + ["expect drive-init code", "dump", "gadid 1",
                                           "expect di.hdf unit 0"]
        rc, out = g(opened + [
            "gadid 9", "menu 0 2", "expect Discard ALL", "gadid 1",      # Undo: reload
            "gadid 9", "gadid 7", "expect Write partition table", "gadid 1", "dump"])
        b = data(p)[:512]
        check("GUI: 'Continue' for drive-init code still holds after Undo (reload)",
              rc == 0 and b[36:40] == b"\xff\xff\xff\xff" and "refused" not in out.lower(),
              "rc=%d %s" % (rc, out[-500:]))
        check("GUI drive-init / damaged-chain warning names the Advanced menu",
              "Back up the RDB first (Advanced menu)" in out and "Health menu" not in out,
              out[:600])
        # not acknowledged: still refused after a reload
        p = make_plain_image(d, "di.hdf")
        set_driveinit(p)
        before = data(p)
        rc, out = g(gui_open("di.hdf")[:-1] + [
            "expect drive-init code", "gadid 2", "expect di.hdf unit 0",
            "gadid 9", "menu 0 2", "expect Discard ALL", "gadid 1",
            "gadid 9", "gadid 7", "expect Write partition table", "gadid 1", "dump"])
        check("GUI: without 'Continue' the write stays refused after a reload",
              rc == 0 and data(p) == before, "rc=%d %s" % (rc, out[-500:]))
        # a damaged chain: same requester family, long device name
        p = make_plain_image(d, "di.hdf")
        blk, b = find_block(p, b"PART", "DH0")
        struct.pack_into(">I", b, 16, 5000)          # pb_Next: far outside
        _put(p, blk, b)
        rc, out = g(gui_open("di.hdf")[:-1] + ["expect cut short", "dump", "gadid 2"])
        check("GUI damaged-chain warning: shown, names the Advanced menu",
              rc == 0 and "(Advanced menu)" in out, "rc=%d %s" % (rc, out[-500:]))
    attempt("endpass gui: acknowledgement across a reload", c2_ack)

    def c3_image():
        p = os.path.join(d, "im.hdf")
        if os.path.exists(p):
            os.remove(p)
        for a in ("CREATE SIZE=64M", "INIT NEW FORCE",
                  "ADDPART NAME=DH0 LOW=2 HIGH=60 TYPE=DOS3 FORCE"):
            cli(d, "im.hdf", a)
        before = data(p)
        big = os.path.join(d, "big.img")
        subprocess.run(["truncate", "-s", "80M", big], check=True)
        rc, out = g(gui_open("im.hdf") + [
            "gadid 9",                                    # pending edit
            "menu 1 12", "expect OVERWRITE", "gadid 1", "expect Select",
            "set 3 big.img", "expect Nothing was written", "dump", "gadid 1", "dump"])
        os.remove(big)
        box = [l for l in out.splitlines() if 'id=9 checkbox' in l]
        check("GUI Restore Image refused (too large): edits, title and disk untouched",
              rc == 0 and data(p) == before and "UNSAVED" in last_title(out, "im.hdf")
              and box and "checked=1" in box[-1], "rc=%d %s" % (rc, out[-500:]))
        # a restore that did write reloads as before
        cli(d, "src.hdf", "CREATE SIZE=64M")
        for a in ("INIT NEW FORCE", "ADDPART NAME=QQ0 LOW=2 HIGH=30 TYPE=DOS3 FORCE"):
            cli(d, "src.hdf", a)
        rc, out = g(gui_open("im.hdf") + [
            "gadid 9", "menu 1 12", "expect OVERWRITE", "gadid 1", "expect Select",
            "set 3 src.hdf", "expect", "gadid 1", "dump"])
        check("GUI Restore Image that ran: table reloaded, nothing unsaved",
              rc == 0 and "QQ0" in out[out.rfind("DUMP window"):]
              and "UNSAVED" not in last_title(out, "im.hdf"), "rc=%d %s" % (rc, out[-500:]))
    attempt("endpass gui: image restore refused", c3_image)

    def c4_wide():
        # PC partition on the RDB's own blocks and on an Amiga partition
        p = os.path.join(d, "ov.hdf")
        if os.path.exists(p):
            os.remove(p)
        rc, out = script(d, ["CREATE FILE ov.hdf SIZE=200M", "INIT NEW MBR",
                             "ADDPART NAME=DH0 LOW=2 HIGH=100 TYPE=DOS3", "WRITE"])
        set_mbr_entry(p, 0, 1, 2, 0x82)              # on the RDB's own blocks
        set_mbr_entry(p, 1, 3000, 5000, 0x0B)        # on DH0
        rc, out = g(gui_open("ov.hdf")[:-1] + ["expect Old PC partition table", "dump",
                                              "gadid 2"])
        blk = out[out.find("Old PC partition table"):]
        check("GUI stale-MBR requester: one entry per two lines, nothing cut",
              "|     same blocks as DH0\n" in blk and "blocks 3000-7999:\n" in blk
              and "|     same blocks as the Amiga partition table (RDB)\n" in blk, blk[:900])
        p = make_plain_image(d, "bbw.hdf")
        blk, b = find_block(p, b"RDSK")
        struct.pack_into(">I", b, 16, 123456789)
        _put(p, blk, b)
        rc, out = g(gui_open("bbw.hdf")[:-1] + ["expect bytes per block", "dump", "gadid 1"])
        check("requester lines of this group's dumps are at most 72 characters",
              not wide, " / ".join(wide[:6]))
    attempt("endpass gui: requester widths", c4_wide)

    def c6_addcancel():
        e = os.path.join(d, "e.hdf")
        if os.path.exists(e):
            os.remove(e)
        cli(d, "e.hdf", "CREATE SIZE=50M")
        rc, out = g(gui_open("e.hdf") + [
            "gadid 9", "gadid 3", "expect Add Partition", "gadid 10", "dump"])
        box = [l for l in out.splitlines() if 'id=9 checkbox' in l]
        title = last_title(out, "e.hdf")
        check("GUI tick Last Disk, Add, Cancel on a disk without RDB: tick and title agree",
              rc == 0 and box and ("checked=1" in box[-1]) == ("UNSAVED" in title),
              "rc=%d box=%s title=%s" % (rc, box[-1:], title))
    attempt("endpass gui: Add + Cancel after a tick", c6_addcancel)

    def c4_catalog():
        """Every line of every string from id 1619 on that a requester can
        show stays within 72 characters with typical values put in."""
        import re
        with open(os.path.join(ROOT, "catalogs", "AmiPart.cd"), encoding="latin-1") as f:
            L = f.read().split("\n")
        names = [(L[i], L[i + 1]) for i in range(len(L) - 1)
                 if re.match(r"^MSG_[A-Z0-9_]+$", L[i])]
        # one line each by nature (check / report lines), not requester bodies
        one_line = ("MSG_RDBC_",)
        bad = []
        for idx, (n, t) in enumerate(names):
            if idx < 1619 or n.startswith(one_line):
                continue
            t = re.sub(r"%-?\d*l?[ud]", "1234567", t.replace("%%", "%"))
            t = re.sub(r"%0?\d*l?[xX]", "0000FFFF", t)
            t = re.sub(r"%-?[\d.]*s", "DH0", t)
            m = max(len(x) for x in t.split("\\n"))
            if m > (72 if not n.startswith(("MSG_CLI_", "MSG_SCR_", "MSG_ARG_")) else 77):
                bad.append("%s (%d)" % (n, m))
        check("catalog: strings added since id 1619 keep their lines short", not bad,
              ", ".join(bad))
    attempt("endpass gui: catalog line lengths", c4_catalog)


# =====================================================================
# Group: one partition in both tables (MBR + RDB), kept in step
# =====================================================================

def group_mbrshare(d):
    t = os.path.join(d, "t.hdf")

    def fresh(extra=()):
        if os.path.exists(t):
            os.remove(t)
        rc, out = script(d, ["CREATE FILE t.hdf SIZE=200M", "INIT NEW MBR",
                             "ADDPART NAME=DH0 LOW=2 HIGH=60 TYPE=DOS3 VOLNAME=V0",
                             "ADDPART NAME=DH1 LOW=101 HIGH=200 TYPE=FAT1 MBRSHARE"]
                         + list(extra) + ["WRITE"])
        if rc != 0:
            raise RuntimeError("cannot build the image: " + out)

    def ent(lo, hi, ptype):
        return (ptype, lo * PCYL, (hi - lo + 1) * PCYL)

    def used():
        return [e for e in mbr_entries(t)[0] if e[0]]

    # ---- ADDPART ... MBRSHARE, together with a queued PC partition -----
    fresh(["ADDMBR TYPE=LINUX START=300 END=320"])
    check("ADDPART MBRSHARE after INIT NEW MBR: entry on the partition's blocks, "
          "queued ADDMBR kept",
          sorted(used()) == sorted([ent(300, 320, 0x83), ent(101, 200, 0x06)]),
          str(used()))
    rc, out = cli(d, "t.hdf", "INFO")
    check("INFO: the entry is named as shared, no stale-table warning",
          "SHARED WITH DH1" in out and "WARNING" not in out, out[-500:])

    # ---- the entry follows the partition --------------------------------
    rc, out = script(d, ["OPEN FILE:t.hdf 0", "MBRSHARE NAME=DH0", "WRITE"])
    check("MBRSHARE on an FFS partition: listed as Linux",
          rc == 0 and ent(2, 60, 0x83) in used(), out[-300:] + str(used()))
    rc, out = script(d, ["OPEN FILE:t.hdf 0", "GROW DH0 END"])
    check("GROW of a shared partition: the MBR entry grows with it",
          rc == 0 and ent(2, 100, 0x83) in used()
          and ent(2, 60, 0x83) not in used(), out[-300:] + str(used()))
    # (one resize per freshly formatted image: the validator has to run
    # on the Amiga before the next one)
    fresh(["ADDMBR TYPE=LINUX START=300 END=320"])
    rc, out = script(d, ["OPEN FILE:t.hdf 0", "MBRSHARE NAME=DH0", "WRITE",
                         "SHRINK DH0 20M"])
    lo, hi = part_cyls(t, "DH0")
    check("SHRINK of a shared partition: the MBR entry shrinks with it",
          rc == 0 and hi < 60 and ent(lo, hi, 0x83) in used()
          and ent(2, 60, 0x83) not in used(), out[-300:] + str(used()))
    rc, out = cli(d, "t.hdf", "DELPART NAME=DH1 FORCE")
    check("CLI DELPART of a shared partition: its MBR entry goes too",
          rc == 0 and ent(101, 200, 0x06) not in used() and len(used()) == 2,
          out[-300:] + str(used()))
    rc, out = cli(d, "t.hdf", "MBRUNSHARE NAME=DH0 FORCE")
    check("CLI MBRUNSHARE: entry removed, partition and the PC partition stay",
          rc == 0 and used() == [ent(300, 320, 0x83)]
          and part_cyls(t, "DH0") == (lo, hi), out[-300:] + str(used()))

    # ---- a mirror made by another tool is picked up ---------------------
    fresh()
    rc, out = cli(d, "t.hdf", "MBRUNSHARE NAME=DH1 FORCE")
    set_mbr_entry(t, 2, 101 * PCYL, 100 * PCYL, 0x0C)
    rc, out = script(d, ["OPEN FILE:t.hdf 0", "DELPART NAME=DH1", "WRITE"])
    check("entry with exactly a partition's blocks (foreign tool): kept in step too",
          rc == 0 and used() == [], out[-300:] + str(used()))
    # ... but an entry that only overlaps is not ours to move
    fresh()
    rc, out = cli(d, "t.hdf", "MBRUNSHARE NAME=DH1 FORCE")
    set_mbr_entry(t, 2, 101 * PCYL + 63, 100 * PCYL - 63, 0x0C)
    rc, out = script(d, ["OPEN FILE:t.hdf 0",
                         "ADDPART NAME=DH2 LOW=210 HIGH=220 TYPE=DOS3", "WRITE"])
    check("entry that only overlaps a partition: left alone by a write",
          rc == 0 and used() == [(0x0C, 101 * PCYL + 63, 100 * PCYL - 63)],
          out[-300:] + str(used()))
    # ... nor a FAT entry that fits an Amiga filesystem exactly
    fresh()
    set_mbr_entry(t, 3, 2 * PCYL, 59 * PCYL, 0x0C)
    rc, out = cli(d, "t.hdf", "INFO")
    check("FAT entry exactly on an FFS partition: still reported as a leftover",
          "SAME BLOCKS AS DH0" in out and "SHARED WITH DH1" in out, out[-500:])

    # ---- DELMBR on a shared entry: just no longer shared -----------------
    fresh()
    rc, out = script(d, ["OPEN FILE:t.hdf 0", "DELMBR NAME=MBR1",
                         "ADDPART NAME=DH2 LOW=210 HIGH=220 TYPE=DOS3", "WRITE"])
    check("DELMBR on a shared entry: WRITE does not put it back",
          rc == 0 and used() == [] and part_cyls(t, "DH1") == (101, 200),
          out[-300:] + str(used()))

    # ---- refusals: nothing written --------------------------------------
    fresh()
    before = data(t)
    rc, out = script(d, ["OPEN FILE:t.hdf 0", "MBRSHARE NAME=DH0 TYPE=FAT32"])
    check("MBRSHARE TYPE=FAT32 on an FFS partition: refused",
          rc != 0 and "Amiga filesystem" in out and data(t) == before, out[-300:])
    rc, out = script(d, ["OPEN FILE:t.hdf 0",
                         "ADDMBR TYPE=LINUX START=300 END=310",
                         "ADDMBR TYPE=LINUX START=311 END=320",
                         "ADDMBR TYPE=LINUX START=321 END=330",
                         "MBRSHARE NAME=DH0"])
    check("MBRSHARE with all four entries in use: refused with the reason",
          rc != 0 and "all four entries are in use" in out, out[-300:])
    plain = os.path.join(d, "p.hdf")
    if os.path.exists(plain):
        os.remove(plain)
    script(d, ["CREATE FILE p.hdf SIZE=64M", "INIT NEW",
               "ADDPART NAME=DH0 LOW=2 HIGH=40 TYPE=FAT1", "WRITE"])
    before = data(plain)
    rc, out = cli(d, "p.hdf", "MBRSHARE NAME=DH0 FORCE")
    rc2, out2 = cli(d, "p.hdf", "ADDPART NAME=DH1 LOW=50 HIGH=60 TYPE=FAT1 MBRSHARE FORCE")
    check("disk without MBR: MBRSHARE and ADDPART MBRSHARE refused, nothing written",
          rc != 0 and rc2 != 0 and "has none beside the RDB" in out + out2
          and data(plain) == before, out[-300:] + out2[-300:])

    # ---- a disk without anything shared: block 0 is never touched --------
    fresh()
    cli(d, "t.hdf", "MBRUNSHARE NAME=DH1 FORCE")
    set_mbr_entry(t, 1, 300 * PCYL + 5, 1000, 0x0B)
    b0 = data(t)[:512]
    rc, out = script(d, ["OPEN FILE:t.hdf 0",
                         "ADDPART NAME=DH2 LOW=210 HIGH=220 TYPE=DOS3", "WRITE",
                         "DELPART NAME=DH2", "WRITE"])
    check("nothing shared: writes leave block 0 byte for byte",
          rc == 0 and data(t)[:512] == b0, out[-300:])


def main():
    if not os.path.exists(CLI):
        sys.exit("missing %s - run: make linux" % CLI)
    d = tempfile.mkdtemp(prefix="amipart-reviewtest-")
    try:
        group_blockranges(d)
        group_livehandler(d)
        group_pcparts(d)
        group_mbrshare(d)
        group_badinput(d)
        group_lastbatch(d)
        group_endpass_core(d)
        group_endpass_cli(d)
        group_endpass_gui(d)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("ALL PASS" if fails == 0 else "%d FAILED" % fails)
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
