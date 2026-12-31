#!/usr/bin/env python3
"""guitest.py - headless tests of the Linux GUI (host/amipart-gui).

The GUI is driven with AMIPART_GUI_HEADLESS=1 and a script file
(AMIPART_GUI_SCRIPT, see hg_script_step in host/host_gui.c): no display
and no SDL video are needed, so this runs in CI.

What is checked:
  - the GUI starts, lists devices and opens an image file
  - Delete + Write in the GUI gives the same image, byte for byte, as
    DELPART on the command line
  - Add in a free gap + Write gives a table the CLI reads back correctly
  - Rescue (scan, "Load into AmiPart", Write) gives the same image as
    RESCUE WRITE on the command line
  - the map zoom controls change the view and leave the table alone
  - Filesystems > Add defaults to the built-in pfs3aio; a file named by
    the user is used instead, whatever its version
  - Edit asks for a reboot only when the running system needs one
  - a new PFS3 partition gets a block size the formatter can write
  - every menu entry can be opened without the program failing

Build first:  make -C host amipart gui
Run:          python3 test/guitest.py        (from the repo root)
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GUI = os.path.join(ROOT, "host", "amipart-gui")
CLI = os.path.join(ROOT, "host", "amipart")

# Menu layout of the main window: number of entries per menu.  Entries
# that are separator bars are skipped by the GUI itself.
MENUS = {0: 3, 1: 33, 2: 7, 3: 11}

fails = 0


def check(name, ok, detail=""):
    global fails
    print(("PASS  " if ok else "FAIL  ") + name + (("  " + detail) if detail and not ok else ""))
    if not ok:
        fails += 1


def cli(img, args):
    return subprocess.run([CLI, "IMAGE=" + img] + args.split(), stdin=subprocess.DEVNULL,
                          capture_output=True, text=True, errors="replace", timeout=120)


def gui(workdir, lines, timeout=120, extra_env=None, args=()):
    """Run the GUI with a script; returns (returncode, stdout)."""
    script = os.path.join(workdir, "script.txt")
    with open(script, "w", encoding="latin-1") as f:
        f.write("\n".join(lines) + "\n")
    # File requesters start in the user's home directory (not the current
    # one), so the work directory poses as home; cwd is deliberately not it.
    env = dict(os.environ, AMIPART_GUI_HEADLESS="1", AMIPART_GUI_SCRIPT=script,
               HOME=workdir)
    env.pop("SUDO_USER", None)
    if extra_env:
        env.update(extra_env)
    p = subprocess.run([GUI] + list(args), cwd="/", env=env, stdin=subprocess.DEVNULL,
                       capture_output=True, text=True, errors="replace", timeout=timeout)
    return p.returncode, p.stdout + p.stderr


def open_image(name):
    """Script lines from program start to the main window on image <name>."""
    return ["expect Select Device", "gadid 6",    # Use Image
            "set 3 " + name,                      # file requester: name + Return
            "expect " + name]


def make_image(path):
    for a in ("CREATE SIZE=200M", "INIT NEW FORCE",
              "ADDPART NAME=DH0 LOW=2 HIGH=100 TYPE=DOS3 BOOTABLE FORCE",
              "ADDPART NAME=DH1 LOW=101 HIGH=300 TYPE=PFS3 FORCE"):
        r = cli(path, a)
        if r.returncode != 0:
            print(r.stdout, r.stderr)
            sys.exit("cannot build the test image: " + a)


def same(a, b):
    with open(a, "rb") as fa, open(b, "rb") as fb:
        return fa.read() == fb.read()


def main():
    for b in (GUI, CLI):
        if not os.path.exists(b):
            sys.exit("missing %s - run: make -C host amipart gui" % b)

    d = tempfile.mkdtemp(prefix="amipart-guitest-")
    try:
        base = os.path.join(d, "base.hdf")
        make_image(base)

        # ---- start + open ---------------------------------------------
        shutil.copy(base, os.path.join(d, "t.hdf"))
        rc, out = gui(d, open_image("t.hdf") + ["dump"])
        check("start, device list, open image", rc == 0 and "DH0" in out and "DH1" in out
              and "FFS+Intl" in out, out[-600:])

        # ---- file requester: click a file in the list, then Open ----------
        shutil.copy(base, os.path.join(d, "t.hdf"))
        rc, out = gui(d, ["gadid 1", "gadid 6", "expect image file",
                          "lvrow 2 2", "expect image file", "dump",     # rows: base.hdf, script.txt, t.hdf
                          "gadid 4", "expect t.hdf", "dump"])
        check("file requester: pick a file by clicking it",
              rc == 0 and 'value="t.hdf"' in out and "DH1" in out, out[-700:])

        # ---- delete + write == CLI DELPART ------------------------------
        shutil.copy(base, os.path.join(d, "t.hdf"))
        shutil.copy(base, os.path.join(d, "c.hdf"))
        rc, out = gui(d, open_image("t.hdf") + [
            "lvrow 1 1", "gadid 5",            # select DH1, Delete
            "expect Delete", "gadid 1",        # confirm
            "gadid 7", "expect Write partition table", "gadid 1"])  # Write, confirm
        r = cli(os.path.join(d, "c.hdf"), "DELPART NAME=DH1 FORCE")
        check("delete + write: same image as CLI DELPART",
              rc == 0 and r.returncode == 0 and same(os.path.join(d, "t.hdf"), os.path.join(d, "c.hdf")),
              out[-600:])

        # ---- Write confirmation: data-loss warning only when it is true ----
        # Toggling Last Disk / Last LUN (gadgets 9 / 10) touches no partition.
        shutil.copy(base, os.path.join(d, "t.hdf"))
        rc, out = gui(d, open_image("t.hdf") + [
            "gadid 9", "gadid 10",
            "gadid 7", "expect no data will be lost", "gadid 1",
            "gadid 9", "gadid 10",                      # and back off again
            "gadid 7", "expect no data will be lost", "gadid 1"])
        check("write after Last Disk / Last LUN toggle: no data-loss warning",
              rc == 0 and same(os.path.join(d, "t.hdf"), base), out[-600:])
        shutil.copy(base, os.path.join(d, "t.hdf"))
        rc, out = gui(d, open_image("t.hdf") + [
            "lvrow 1 1", "gadid 5", "expect Delete", "gadid 1",
            "gadid 7", "expect data may be lost", "gadid 1"])
        check("write after a delete: data-loss warning stays", rc == 0, out[-600:])

        # ---- same through the raw-device backend ---------------------------
        # The shim driver lets a plain file under /dev/shm stand in for a
        # block device (as the CLI job in CI does), so no root is needed.
        if os.path.isdir("/dev/shm"):
            dev = "/dev/shm/amipart-guitest-%d.hdf" % os.getpid()
            shutil.copy(base, dev)
            try:
                rc, out = gui(d, ["expect Select Device",
                                  "set 5 " + dev, "gadid 2",          # manual device name, Select
                                  "expect " + dev, "dump", "lvrow 1 0", "gadid 2",   # unit 0
                                  "expect unit 0", "lvrow 1 1", "gadid 5",
                                  "expect Delete", "gadid 1",
                                  "gadid 7", "expect Write partition table", "gadid 1"],
                              extra_env={"AMIPART_SHIM_DRIVER": "warpata"})
                check("device backend: unit list shows the RDB", "RDB @ block 0: DH0 DH1" in out, out[-600:])
                check("device backend: delete + write same image as CLI",
                      rc == 0 and same(dev, os.path.join(d, "c.hdf")), out[-600:])
                # Device named on the command line: no device selector, straight
                # into the editor for that unit; closing it gives the unit list.
                shutil.copy(base, dev)
                rc, out = gui(d, ["expect unit 0", "dump"],
                              extra_env={"AMIPART_SHIM_DRIVER": "warpata"}, args=[dev])
                check("device on the command line: editor opens on it",
                      rc == 0 and "DH1" in out and same(dev, base), out[-600:])
            finally:
                os.remove(dev)

        # ---- old PC partition table on top of an Amiga partition ---------
        # A disk that was FAT and then got an RDB beside the old table:
        # the MBR still lists a partition on the blocks of DH0.
        st = os.path.join(d, "stale.hdf")
        for a in ("CREATE SIZE=200M", "INIT=NEWMBR FORCE",
                  "ADDPART NAME=DH0 LOW=2 HIGH=300 TYPE=DOS3 FORCE"):
            cli(st, a)
        with open(st, "r+b") as f:
            b0 = bytearray(f.read(512))
            b0[446:462] = bytes([0, 0, 0, 0, 0x0B, 0, 0, 0]) + \
                (2048).to_bytes(4, "little") + (300000).to_bytes(4, "little")
            f.seek(0)
            f.write(b0)
        r = cli(st, "INFO")
        check("stale MBR entry: INFO names the Amiga partition it lies on",
              "SAME BLOCKS AS DH0" in r.stdout and "DELMBR" in r.stdout, r.stdout[-500:])
        shutil.copy(st, os.path.join(d, "t.hdf"))
        rc, out = gui(d, ["expect Select Device", "gadid 6",
                          "set 3 t.hdf", "expect Old PC partition table", "dump",
                          "gad Keep", "expect t.hdf", "dump"])
        check("stale MBR entry: asked when the disk is opened, Keep changes nothing",
              rc == 0 and "same blocks as DH0" in out and "OVERLAP" in out
              and same(st, os.path.join(d, "t.hdf")), out[-900:])
        rc, out = gui(d, ["expect Select Device", "gadid 6",
                          "set 3 t.hdf", "expect Old PC partition table",
                          "gad Remove", "expect t.hdf", "dump"])
        with open(st, "rb") as f:
            want = bytearray(f.read())
        want[446:462] = bytes(16)
        want[510:512] = bytes(2)            # last entry gone: no PC disk any more
        with open(os.path.join(d, "t.hdf"), "rb") as f:
            got = f.read()
        r = cli(os.path.join(d, "t.hdf"), "INFO")
        check("stale MBR entry: Remove clears only that entry and the signature",
              rc == 0 and got == bytes(want) and "OVERLAP" not in out
              and "DH0" in r.stdout and "MBR partitions" not in r.stdout, out[-900:])

        # ---- add in the free gap + write --------------------------------
        shutil.copy(base, os.path.join(d, "t.hdf"))
        rc, out = gui(d, open_image("t.hdf") + [
            "click 600 232",                   # free area at the right of the map
            "gadid 3", "expect Add Partition", "dump",
            "set 1 WORK", "set 3 20", "gadid 15",      # name, 20 MB, do not format
            "gadid 8",                          # OK
            "gadid 7", "expect Write partition table", "gadid 1",
            "expect Partition table written", "gadid 1"])
        info = cli(os.path.join(d, "t.hdf"), "INFO").stdout
        line = [l for l in info.splitlines() if "WORK" in l]
        check("add in free gap + write: CLI reads the new partition",
              rc == 0 and 'id=18 string "Start cylinder"' in out and
              any('id=18 ' in l and 'value="301"' in l for l in out.splitlines()) and
              len(line) == 1 and "301-" in line[0].replace(" ", ""),
              out[-400:] + info[-400:])

        # ---- map zoom: buttons, keys, wheel, pan scroller -----------------
        # The zoom row sits under the map; the scroller's values in the dump
        # show the visible cylinder window.  Zooming must not change the table.
        shutil.copy(base, os.path.join(d, "t.hdf"))
        rc, out = gui(d, open_image("t.hdf") + [
            "dump",                                     # whole disk
            "lvrow 1 0", "gadid 16", "dump",            # Selected: zoom to DH0
            "key 45", "dump",                           # '-' : out one step
            "wheel 400 222 1", "dump",                  # wheel up over the map: in
            "gadid 15", "dump",                         # Fit
            "gadid 7", "expect Write partition table", "gadid 1"])
        vis = [int(l.split("visible=")[1].split()[0]) for l in out.splitlines() if "scroller" in l]
        tot = [int(l.split("total=")[1].split()[0]) for l in out.splitlines() if "scroller" in l]
        check("map zoom: Selected, '-', wheel and Fit change the view",
              rc == 0 and len(vis) == 5 and vis[0] == tot[0] and vis[1] < vis[0]
              and vis[2] > vis[1] and vis[3] < vis[2] and vis[4] == tot[4], str(vis) + out[-300:])
        check("map zoom: table unchanged", same(os.path.join(d, "t.hdf"), base))

        # ---- rescue: GUI load + write == CLI RESCUE WRITE ----------------
        for n in ("t.hdf", "c.hdf"):
            shutil.copy(base, os.path.join(d, n))
            with open(os.path.join(d, n), "r+b") as f:
                f.write(b"\0" * 512)            # destroy the RDSK block
        rc, out = gui(d, open_image("t.hdf") + [
            "menu 1 30", "expect Scan this disk", "gadid 1",       # Rescue..., Scan
            "expect Rescue Lost Partitions", "dump",
            "gad Load into AmiPart",
            "expect UNSAVED", "dump",
            "gadid 7", "expect Write partition table", "gadid 1"])
        r = cli(os.path.join(d, "c.hdf"), "RESCUE WRITE FORCE")
        check("rescue: report says what Load does",
              "2 entries can be loaded into AmiPart" in out and "nothing is" in out, out[-900:])
        check("rescue + load + write: same image as CLI RESCUE WRITE",
              rc == 0 and r.returncode == 0 and same(os.path.join(d, "t.hdf"), os.path.join(d, "c.hdf")),
              out[-600:] + r.stdout[-300:])

        # ---- Filesystems > Add: built-in pfs3aio, or a file from disk ------
        # The Add dialog starts on the pfs3aio embedded in the binary.  A file
        # the user names is used instead, even when it is an older version.
        fsadd = ["gadid 6", "expect FileSystem Drivers", "gadid 3",
                 "expect Add FileSystem Driver", "dump"]
        fsdone = ["gadid 4", "gadid 6",          # OK, Done
                  "gadid 7", "expect Write partition table", "gadid 1"]
        builtin = open(os.path.join(ROOT, "support", "pfs3aio", "pfs3aio"), "rb").read()
        shutil.copy(base, os.path.join(d, "t.hdf"))
        rc, out = gui(d, open_image("t.hdf") + fsadd + fsdone)
        info = cli(os.path.join(d, "t.hdf"), "INFO").stdout
        img = open(os.path.join(d, "t.hdf"), "rb").read(4 << 20)
        check("add filesystem: built-in pfs3aio is the default",
              rc == 0 and 'value="PFS\\3"' in out and "built-in pfs3aio" in out
              and "PFS\\3     v19.2" in info and builtin[:400] in img, out[-600:] + info[-300:])

        old = bytearray(2000)                    # stand-in handler, version 18.5
        old[0:4] = bytes.fromhex("000003f3")
        old[0x22:0x24] = b"\x4a\xfc"
        old[0x22 + 11] = 18
        old[100:129] = b"$VER: pfs3old 18.5 (1.1.2010)"
        with open(os.path.join(d, "pfs3old"), "wb") as f:
            f.write(old)
        shutil.copy(base, os.path.join(d, "t.hdf"))
        rc, out = gui(d, open_image("t.hdf") + fsadd
                      + ["set 2 " + os.path.join(d, "pfs3old")] + fsdone)
        info = cli(os.path.join(d, "t.hdf"), "INFO").stdout
        img = open(os.path.join(d, "t.hdf"), "rb").read(4 << 20)
        check("add filesystem: a file from disk replaces the built-in (older version)",
              rc == 0 and "PFS\\3     v18.5" in info and bytes(old[:400]) in img
              and builtin[:400] not in img, out[-600:] + info[-300:])

        # ---- one partition in both tables (MBR + RDB) ----------------------
        # Advanced > List in PC Table (MBR): same image as CLI MBRSHARE; the
        # entry then follows the partition (delete in the GUI removes it).
        mb = os.path.join(d, "mb.hdf")
        for a in ("CREATE SIZE=200M", "INIT=NEWMBR FORCE",
                  "ADDPART NAME=DH0 LOW=2 HIGH=100 TYPE=DOS3 FORCE",
                  "ADDPART NAME=DH1 LOW=101 HIGH=300 TYPE=FAT1 FORCE"):
            r = cli(mb, a)
            if r.returncode != 0:
                sys.exit("cannot build the MBR test image: " + a + r.stdout)
        shutil.copy(mb, os.path.join(d, "t.hdf"))
        shutil.copy(mb, os.path.join(d, "c.hdf"))
        rc, out = gui(d, open_image("t.hdf") + [
            "lvrow 1 1", "menu 1 32",                  # select DH1, List in PC Table
            "expect List DH1", "gadid 1", "dump",
            "gadid 7", "expect Write partition table", "gadid 1", "dump"])
        r = cli(os.path.join(d, "c.hdf"), "MBRSHARE NAME=DH1 FORCE")
        info = cli(os.path.join(d, "t.hdf"), "INFO").stdout
        check("list in PC table + write: same image as CLI MBRSHARE",
              rc == 0 and r.returncode == 0 and "SHARED WITH DH1" in info
              and same(os.path.join(d, "t.hdf"), os.path.join(d, "c.hdf")),
              out[-900:] + info[-300:])
        check("shared partition: one row, tagged, no MBR row of its own",
              # a FAT partition in both tables: PC type name and "MBR" in
              # the boot column instead of "FAT\1 ... -128 +MBR"
              "FAT16" in out.split("Write partition table")[-1]
              and out.split("Write partition table")[-1].count("MBR\n") >= 1
              and "MBR1" not in out.split("Write partition table")[-1],
              out[-900:])
        shutil.copy(os.path.join(d, "t.hdf"), os.path.join(d, "s.hdf"))
        rc, out = gui(d, open_image("t.hdf") + [
            "dump", "lvrow 1 1", "gadid 5", "expect Delete", "gadid 1",
            "gadid 7", "expect Write partition table", "gadid 1"])
        info = cli(os.path.join(d, "t.hdf"), "INFO").stdout
        check("delete a shared partition: its MBR entry goes with it, no requester on open",
              rc == 0 and "MBR partitions: 0" in info and "DH1" not in info
              and "Old PC partition table" not in out, out[-600:] + info[-300:])
        shutil.copy(os.path.join(d, "s.hdf"), os.path.join(d, "t.hdf"))
        rc, out = gui(d, open_image("t.hdf") + [
            "lvrow 1 1", "menu 1 32", "expect Take it out", "gadid 1",
            "gadid 7", "expect Write partition table", "gadid 1"])
        info = cli(os.path.join(d, "t.hdf"), "INFO").stdout
        check("take a shared partition out of the PC table: partition stays",
              rc == 0 and "MBR partitions: 0" in info and "DH1" in info,
              out[-600:] + info[-300:])
        shutil.copy(base, os.path.join(d, "t.hdf"))
        rc, out = gui(d, open_image("t.hdf") + [
            "lvrow 1 1", "menu 1 32", "expect no PC partition table", "gadid 1"])
        check("list in PC table on a disk without MBR: refused, image untouched",
              rc == 0 and same(os.path.join(d, "t.hdf"), base), out[-600:])

        # ---- every menu entry opens --------------------------------------
        bad = []
        for m, count in MENUS.items():
            for i in range(count):
                shutil.copy(base, os.path.join(d, "t.hdf"))
                rc, out = gui(d, open_image("t.hdf") + ["lvrow 1 0", "menu %d %d" % (m, i), "dump"])
                if rc != 0:
                    bad.append("%d/%d rc=%d %s" % (m, i, rc, out[-200:]))
        check("all %d menu entries open" % sum(MENUS.values()), not bad, "; ".join(bad))
        # ---- Edit: a reboot is asked for only when the running system needs it
        # Bootable, Automount and Boot Priority are only read at boot.
        def edit_dh0(steps, reboot, opener=("lvrow 1 0", "gadid 4")):
            """Edit DH0 of a fresh image, OK, Write.  True when the reboot
            question came (or stayed away) as expected; INFO -> DH0; its flags.
            (On the host the question is a note: "Partition table written".)"""
            t = os.path.join(d, "t.hdf")
            shutil.copy(base, t)
            rc, out = gui(d, open_image("t.hdf") + list(opener)
                          + ["expect Edit Partition"] + steps + ["gadid 8", "expect t.hdf",
                          "gadid 7", "expect Write partition table", "gadid 1"]
                          + (["expect Partition table written", "gadid 1"] if reboot else [])
                          + ["expect t.hdf", "gadid 8", "expect Select Device"])
            line = [l for l in cli(t, "INFO").stdout.splitlines() if " 0: " in l]
            return rc == 0, (line or [""])[0], flags(t), out

        def flags(img):
            """pb_Flags of the first partition (1 = bootable, 2 = no mount)"""
            data = open(img, "rb").read(1 << 20)
            at = data.index(b"PART\0\0")
            return int.from_bytes(data[at + 20:at + 24], "big")

        plain = [l for l in cli(base, "INFO").stdout.splitlines() if " 0: " in l][0]
        ok, line, fl, out = edit_dh0(["gadid 6"], False)
        check("edit: Bootable off, no reboot asked for", ok and fl == 0, out[-900:])
        ok, line, fl, out = edit_dh0(["gadid 6"], False, ("lvrow 1 0", "lvrow 1 0"))
        check("edit by double-click: the same", ok and fl == 0, out[-900:])
        ok, line, fl, out = edit_dh0(["set 5 3", "gadid 12"], False)
        check("edit: Boot Priority and Automount, no reboot asked for",
              ok and line != plain and fl == 3, out[-900:])
        ok, line, fl, out = edit_dh0([], False)
        check("edit: OK without a change, no reboot asked for",
              ok and line == plain and fl == 1, out[-900:])
        ok, line, fl, out = edit_dh0(["set 1 BOOT", "gadid 6"], True)
        check("edit: new name, reboot asked for", ok and "BOOT" in line, out[-900:])
        ok, line, fl, out = edit_dh0(["gadid 11"], True)
        check("edit: Sync SCSI, reboot asked for", ok and fl == 9, out[-900:])

        # ---- new PFS3 partition over 512 MB: block size 512 ------------------
        # The block size recommended by partition size is meant for FFS; the
        # internal PFS3 formatter writes 512-byte blocks only.  5 clicks on
        # the filesystem cycle: FFS -> PFS\3 (the added driver, last entry).
        p = os.path.join(d, "p.hdf")

        def pfs_add(steps):
            if os.path.exists(p):
                os.remove(p)
            cli(p, "CREATE SIZE=3G")
            cli(p, "INIT NEW FORCE")
            return gui(d, open_image("p.hdf") + [
                "gadid 6", "expect FileSystem Drivers", "gadid 3",
                "expect Add FileSystem Driver", "gadid 4", "gadid 6",
                "gadid 3", "expect Add Partition"] + steps)

        def bsz(out):
            """Block Size shown in each dump of the partition dialog"""
            return [l.split('active="')[1].split('"')[0]
                    for l in out.splitlines() if "id=13 cycle" in l]

        def pfs_root():
            """First block of the partition holds a PFS3 boot block"""
            r = cli(p, "INFO").stdout
            line = [l for l in r.splitlines() if "DH0" in l]
            return r, len(line) == 1 and "PFS" in line[0]

        to_pfs = ["gadid 4"] * 5
        write = ["gadid 7", "expect Write partition table", "gadid 1"]
        rc, out = pfs_add(["dump"] + to_pfs + ["dump", "gadid 8", "expect p.hdf"] + write
                          + ["expect formatted as", "gadid 1"])
        info, listed = pfs_root()
        check("new PFS3 partition of 3 GB: Block Size goes to 512 and it is formatted",
              rc == 0 and bsz(out) == ["2048", "512"] and listed, out[-900:] + info[-300:])
        rc, out = pfs_add(to_pfs + ["dump", "gadid 4", "gadid 4", "dump"])  # on to OFS, FFS
        check("back from PFS3 to FFS: the recommended Block Size returns",
              rc == 0 and bsz(out) == ["512", "2048"], out[-900:])
        # Edit before Write: still follows the filesystem
        rc, out = pfs_add(to_pfs + ["gadid 8", "expect p.hdf", "lvrow 1 0", "gadid 4",
                                    "expect Edit Partition", "dump",
                                    "gadid 4", "gadid 4", "dump"])
        check("PFS3 partition edited before Write: Block Size follows a change to FFS",
              rc == 0 and bsz(out) == ["512", "2048"], out[-900:])
        # A size picked by hand is kept; OK refuses it while it would fail
        rc, out = pfs_add(["gadid 13"] + to_pfs + ["dump", "gadid 8",
                          "expect needs Block Size 512", "gadid 1",
                          "expect Add Partition", "gadid 15", "dump",    # do not format
                          "gadid 8", "expect p.hdf"])
        check("PFS3 with a Block Size picked by hand: refused at OK, not after Write",
              rc == 0 and bsz(out) == ["4096", "4096"], out[-900:])

        # The size changes: so does the recommended Block Size, also when the
        # new number is only typed (no Return) before the next click.
        def field(out, gid):
            return [l.split("id=%d " % gid)[1] for l in out.splitlines() if "id=%d " % gid in l]
        rc, out = pfs_add(["set 3 1024", "dump", "set 3 300", "dump", "set 3 2900", "dump"])
        check("Block Size follows the size of a new partition",
              rc == 0 and bsz(out) == ["1024", "512", "2048"], out[-900:])
        rc, out = pfs_add(["fill 3 1024", "gadid 4", "dump"] + to_pfs[1:] + ["dump"])
        check("size typed without Return, then another filesystem: both count",
              rc == 0 and bsz(out)[-1:] == ["512"] and "1024" in field(out, 3)[0], out[-900:])
        rc, out = pfs_add(["gadid 13", "set 3 1024", "dump"])
        check("a Block Size picked by hand stays when the size changes",
              rc == 0 and bsz(out) == ["4096"], out[-900:])
        for name, steps in (("size", ["fill 3 1024"]), ("end", ["fill 19 1000"])):
            rc, out = pfs_add(steps + ["gadid 8", "expect p.hdf", "lvrow 1 0", "gadid 4",
                                       "expect Edit Partition", "dump"])
            check("%s typed without Return, then OK: taken, with its Block Size" % name,
                  rc == 0 and bsz(out) == ["1024" if name == "size" else "512"] and
                  ("1024" if name == "size" else "1000") in field(out, 3 if name == "size" else 19)[0], out[-1200:])
        os.remove(p)

        # ---- Quick Setup: unpartitioned disk, one click, no questions --------
        # The button is only there for a disk without a table.  Kickstart
        # 3.1 and older (the Linux default): first partition under 2 GB;
        # newer (AMIPART_KICKSTART): the whole disk.
        rc, out = gui(d, open_image("t.hdf") + ["dump"])
        check("quick setup: no button on a partitioned disk",
              rc == 0 and "Quick Setup" not in out, out[-600:])
        for ks, want in (("40", "1-4161"), ("47", "1-6240")):
            q = os.path.join(d, "q.hdf")
            if os.path.exists(q):
                os.remove(q)
            cli(q, "CREATE SIZE=3G")
            rc, out = gui(d, open_image("q.hdf") + [
                "gadid 17", "expect formatted as", "gadid 1",   # straight to the report
                "expect Partition table written", "gadid 1", "dump"],
                extra_env={"AMIPART_KICKSTART": ks})
            r = cli(q, "INFO")
            line = [l for l in r.stdout.splitlines() if "DH0" in l]
            check("quick setup, Kickstart V%s: one bootable DH0, cyls %s" % (ks, want),
                  rc == 0 and len(line) == 1 and want in line[0].replace(" ", "")
                  and "Partitions : 1" in r.stdout
                  and "Quick Setup" not in out.split("Partition table written")[-1],
                  out[-600:] + r.stdout)
            os.remove(q)

        # ---- Quick Setup on a disk that is not blank: asked first ------------
        # Cancel changes nothing at all, Erase goes on as on a blank disk.
        # Asked about: a Macintosh map, ext (block 2), btrfs (64 KB), a lone
        # GPT header, a single odd byte in the last block looked at.  Not
        # asked: only zeros, only 0xFF, a PC table without entries, zeros at
        # the front with something behind the first 68 KB (after CLEARRDB).
        def mbr(fill=b""):
            return fill.ljust(510, b"\0") + b"\x55\xAA"
        for what, writes, asks in (
                ("Macintosh map", ((0, b"ER\x02\0"), (512, b"PM\0\0")), True),
                ("ext filesystem", ((1024 + 56, b"\x53\xEF"),), True),
                ("btrfs", ((65536 + 64, b"_BHRfS_M"),), True),
                ("GPT header without its MBR", ((512, b"EFI PART"),), True),
                ("one byte in block 135", ((136 * 512 - 1, b"\x01"),), True),
                ("PC table without entries, data behind it",
                 ((0, mbr(b"\xFA")), (512, b"boot")), True),
                ("zeros", (), False),
                ("0xFF", ((0, b"\xFF" * 200 * 512),), False),
                ("PC table without entries", ((0, mbr(b"\xFA")),), False),
                ("data behind 68 KB", ((136 * 512, b"DOS\1"),), False)):
            q = os.path.join(d, "q.hdf")
            if os.path.exists(q):
                os.remove(q)
            cli(q, "CREATE SIZE=100M")
            with open(q, "r+b") as f:
                for off, data in writes:
                    f.seek(off)
                    f.write(data)
            with open(q, "rb") as f:
                before = f.read()
            done = ["expect formatted as", "gadid 1",
                    "expect Partition table written", "gadid 1", "dump"]
            if asks:
                rc, out = gui(d, open_image("q.hdf") + ["gadid 17", "expect is not blank",
                                                        "gadid 2", "expect q.hdf", "dump"])
                with open(q, "rb") as f:
                    kept = f.read() == before
                check("quick setup, %s: asked, Cancel changes nothing" % what,
                      rc == 0 and kept, out[-600:])
                rc, out = gui(d, open_image("q.hdf") + ["gadid 17", "expect is not blank",
                                                        "gadid 1"] + done)
            else:
                rc, out = gui(d, open_image("q.hdf") + ["gadid 17"] + done)
            r = cli(q, "INFO")
            check("quick setup, %s: %s" % (what, "Erase sets it up" if asks else "not asked"),
                  rc == 0 and "Partitions : 1" in r.stdout and "DH0" in r.stdout,
                  out[-600:] + r.stdout)
            os.remove(q)

        # ---- boot partition past what Kickstart 3.1 and older boot from ------
        # 1008 blocks/cylinder: 4 GiB ends inside cylinder 8322, 7.87 GiB is
        # exactly 16383 cylinders.
        b = os.path.join(d, "b.hdf")
        for typ, hi, boot, ks, warn in (
                ("DOS3", 8322, "BOOTABLE", "40", True),
                ("DOS3", 8321, "BOOTABLE", "40", False),
                ("SFS0", 8322, "BOOTABLE", "40", True),
                ("DOS3", 9000, "", "40", False),
                ("DOS3", 9000, "BOOTABLE", "47", False),
                ("PFS3", 16382, "BOOTABLE", "40", False),
                ("PFS3", 16383, "BOOTABLE", "40", True)):
            if os.path.exists(b):
                os.remove(b)
            os.environ["AMIPART_KICKSTART"] = ks
            cli(b, "CREATE SIZE=10G")
            cli(b, "INIT NEW FORCE")
            r = cli(b, "ADDPART NAME=DH0 LOW=2 HIGH=%d TYPE=%s %s FORCE" % (hi, typ, boot))
            c = cli(b, "CHECK")
            check("boot limit: %s to cyl %d %s V%s: %s" % (typ, hi, boot, ks,
                  "warning" if warn else "no warning"),
                  r.returncode == 0 and c.returncode == 0
                  and ("WARNING: DH0 is bootable" in r.stdout) == warn
                  and ("WARN: bootable past" in c.stdout) == warn, r.stdout + c.stdout)
        os.environ.pop("AMIPART_KICKSTART", None)
        # GUI Add on an empty table: the whole 10 GB, FFS, bootable.  Go Back
        # returns to the dialog, Use Anyway accepts; a new Kickstart: no word.
        for ks, steps in (
                ("40", ["gadid 8", "expect Kickstart 3.1 and older", "gadid 2",
                        "expect Add Partition",                      # Go Back: still there
                        "gadid 8", "expect Kickstart 3.1 and older", "gadid 1"]),
                ("47", ["gadid 8"])):
            os.remove(b)
            cli(b, "CREATE SIZE=10G")
            cli(b, "INIT NEW FORCE")
            rc, out = gui(d, open_image("b.hdf") + ["gadid 3", "expect Add Partition"]
                          + steps + ["expect b.hdf",
                          # Edit without a change that matters: not asked again
                          "lvrow 1 0", "gadid 4", "expect Edit Partition", "gadid 8",
                          "expect b.hdf", "dump"],
                          extra_env={"AMIPART_KICKSTART": ks})
            check("boot limit: GUI Add of 10 GB FFS, Kickstart V%s" % ks,
                  rc == 0 and "DH0" in out, out[-900:])
        os.remove(b)

        # ---- GPT disk: a protective MBR entry is not an oversized partition --
        g = os.path.join(d, "g.hdf")

        def pc_disk(*entries):
            if os.path.exists(g):
                os.remove(g)
            cli(g, "CREATE SIZE=200M")
            with open(g, "r+b") as f:
                b = bytearray(512)
                for i, (ptype, lba, size) in enumerate(entries):
                    o = 446 + 16 * i
                    b[o + 4] = ptype
                    b[o + 8:o + 16] = lba.to_bytes(4, "little") + size.to_bytes(4, "little")
                b[510:512] = b"\x55\xAA"
                f.write(b)
                if entries[0][0] == 0xEE:
                    f.write(b"EFI PART")

        def raw(n=1024):
            with open(g, "rb") as f:
                return f.read(n)

        pc_disk((0xEE, 1, 0xFFFFFFFF))
        before = raw()
        r = cli(g, "INFO")
        check("GPT disk: INFO lists the 0xEE entry, not as past the end",
              "0xEE" in r.stdout and "PAST END" not in r.stdout, r.stdout)
        rc, out = gui(d, open_image("g.hdf")[:-1] + [
            "expect GPT partition table", "gadid 1", "expect g.hdf",
            "gadid 3", "expect GPT partition table", "gadid 1",
            "expect g.hdf", "dump"])
        check("GPT disk: notice when opened, Add refused, no size warning",
              rc == 0 and "Disk size mismatch" not in out and raw() == before, out[-800:])
        for ptype, hint in ((0x76, True), (0x0C, False)):
            pc_disk((ptype, 2048, 0x00FFFFFF))
            rc, out = gui(d, open_image("g.hdf")[:-1] + [
                "expect reach past its end", "dump", "gadid 1", "expect g.hdf"])
            check("oversized type $%02x entry: warned, Emu68 hint %s"
                  % (ptype, "shown" if hint else "not shown"),
                  rc == 0 and ("Emu68" in out) == hint, out[-800:])

    finally:
        shutil.rmtree(d, ignore_errors=True)

    print("ALL PASS" if not fails else "%d FAILED" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
