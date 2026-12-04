#!/usr/bin/env python3
"""Resize-engine regression test (FFS, PFS3, SFS grow and shrink).

Runs the native Linux binary (host/amipart) on small synthetic images and
checks the rule the engines are written to: nothing is committed until the
operation is known to succeed, a failure leaves the old volume exactly as
it was, and once the commit point is passed the operation reports success
so that the partition table gets written.

  sweep      every write an operation makes inside the partition is made to
             fail in turn (LD_PRELOAD shim around pwrite).  Each run must
             end in one of two states:
               failed  - partition table unchanged, and no block that the
                         old volume uses differs from before
               success - partition table at the new size and the volume
                         valid at the new size
             A second pass fails EVERY write from the k-th on (a dying
             disk): what cannot be undone must be reported with a WARNING.
  sfs-size   SFS totalblocks / lastbyte equal the partition envelope on
             geometries with a fractional number of SFS blocks per cylinder
  ffs-root   a grow never clears the old root's bit in the bitmap
  ffs-refuse damaged FFS volumes (bad entry, looping hash chain, bitmap
             pointer outside the volume, looping extension chain) are
             refused before the first write
  ffs-boot   boot block checksum (1024 bytes) stays valid; root found by
             the filesystem's formula when the boot block names none
  pfs-size   PFS3 with a zero or stale disksize: SHRINKINFO and SHRINK use
             the partition size and see every allocated block; a disksize
             that contradicts the partition while MODE_SIZEFIELD is set is
             refused; the rootblock is written exactly once
  sfs-refuse damaged SFS bitmap block / bitmap base outside the volume

Needs: host/amipart, rdbtool (amitools), gcc.
AMIPART_BIN=<path> tests another binary (to see a case fail on an old one).

Usage:  python3 enginetest.py
"""
import os, sys, struct, random, shutil, subprocess, tempfile, hashlib
import testloop as T

HOSTBIN = os.environ.get("AMIPART_BIN") or T.HOSTBIN
TMP = None
SHIM = None
fails = 0

def check(name, ok, detail=""):
    global fails
    print(f"{'ok  ' if ok else 'FAIL'} {name}" + (f"  - {detail}" if detail and not ok else ""),
          flush=True)
    if not ok: fails += 1

def sh(cmd):
    r = subprocess.run(cmd, shell=True, capture_output=True, text=True, cwd=TMP)
    if r.returncode != 0:
        raise RuntimeError(f"cmd failed: {cmd}\n{r.stdout}{r.stderr}")
    return r.stdout

SHIM_SRC = r'''
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/types.h>
/* Count the writes at or above ET_LO (the partition; the partition table
   lies below it).  ET_FAIL=k fails the k-th one, ET_FAIL=k+ that one and
   all later ones.  ET_LOG=<file> lists them. */
static long n_wr;
static ssize_t et_pwrite(int fd, const void *b, size_t len, off_t off)
{
    static ssize_t (*real)(int, const void *, size_t, off_t);
    const char *lo = getenv("ET_LO"), *fk = getenv("ET_FAIL"), *lg = getenv("ET_LOG");
    if (!real) real = dlsym(RTLD_NEXT, "pwrite64");
    if (lo && (long long)off >= atoll(lo)) {
        int fail = 0;
        n_wr++;
        if (fk) {
            char *end; long k = strtol(fk, &end, 10);
            fail = (*end == '+') ? (n_wr >= k) : (n_wr == k);
        }
        if (lg) {
            FILE *f = fopen(lg, "a");
            if (f) { fprintf(f, "%lld %zu %d\n", (long long)off, len, fail); fclose(f); }
        }
        if (fail) { errno = EIO; return -1; }
    }
    return real(fd, b, len, off);
}
ssize_t pwrite(int fd, const void *b, size_t len, off_t off)   { return et_pwrite(fd, b, len, off); }
ssize_t pwrite64(int fd, const void *b, size_t len, off_t off) { return et_pwrite(fd, b, len, off); }
int usleep(useconds_t u) { (void)u; return 0; }      /* Delay(): do not wait */
'''

def run(img, args, lo=None, fail=None, log=None):
    env = dict(os.environ)
    env["LD_PRELOAD"] = SHIM
    for k in ("ET_LO", "ET_FAIL", "ET_LOG"): env.pop(k, None)
    if lo is not None: env["ET_LO"] = str(lo)
    if fail is not None: env["ET_FAIL"] = str(fail)
    if log is not None:
        if os.path.exists(log): os.remove(log)
        env["ET_LOG"] = log
    r = subprocess.run([HOSTBIN, f"IMAGE={os.path.basename(img)}"] + args,
                       capture_output=True, text=True, timeout=300, cwd=TMP, env=env)
    return r.returncode, r.stdout + r.stderr

def copy(src, dst):
    subprocess.run(["cp", "--sparse=always", src, dst], check=True)

# ------------------------------------------------------------ RDB access
def part_envec(path, name="DH0"):
    """(block number of the PART block, DosEnvec longs) of partition name."""
    key = bytes([len(name)]) + name.encode()
    with open(path, "rb") as f: raw = f.read(64 * 512)
    for b in range(64):
        blk = raw[b * 512:(b + 1) * 512]
        if blk[:4] == b"PART" and blk[36:36 + len(key)] == key:
            return b, list(struct.unpack_from(">20I", blk, 128))
    raise RuntimeError("PART block not found")

def high_cyl(path): return part_envec(path)[1][10]

def set_secperblk(path, spb):
    b, _ = part_envec(path)
    with open(path, "r+b") as f:
        f.seek(b * 512); L = bytearray(f.read(512))
        struct.pack_into(">I", L, 128 + 4 * 4, spb)
        struct.pack_into(">I", L, 8, 0)
        n = struct.unpack_from(">I", L, 4)[0]
        s = sum(struct.unpack_from(f">{n}I", L, 0)) & 0xFFFFFFFF
        struct.pack_into(">I", L, 8, (-s) & 0xFFFFFFFF)
        f.seek(b * 512); f.write(L)

def mkdisk(name, cyls, heads, secs, lo, hi, dostype):
    path = os.path.join(TMP, name)
    if os.path.exists(path): os.remove(path)
    sh(f"rdbtool {name} create chs={cyls},{heads},{secs} + init "
       f"+ add name=DH0 start={lo} end={hi} dostype={dostype} >/dev/null")
    return path

def changed_blocks(a, b, pbase, ndev):
    """Device blocks (partition-relative) below ndev that differ."""
    out = []
    with open(a, "rb") as fa, open(b, "rb") as fb:
        fa.seek(pbase * 512); fb.seek(pbase * 512)
        pos, CH = 0, 2048
        while pos < ndev:
            n = min(CH, ndev - pos)
            da, db = fa.read(n * 512), fb.read(n * 512)
            if da != db:
                for i in range(n):
                    if da[i * 512:(i + 1) * 512] != db[i * 512:(i + 1) * 512]:
                        out.append(pos + i)
            pos += n
    return out

# ------------------------------------------------------------ FFS
def ffs_state(img, blocks, spb):
    nl = 128 * spb
    bpbm = (nl - 1) * 32
    root = (2 + blocks - 1) // 2
    L = T.rd_longs(img, root, spb)
    need = (bpbm - 2 + blocks - 2) // bpbm
    bm = [p for p in L[nl - 49:nl - 24] if p]
    ext, exts = L[nl - 24], []
    while ext and len(bm) < need and len(exts) < 64:
        exts.append(ext)
        E = T.rd_longs(img, ext, spb)
        bm += [p for p in E[:nl - 1] if p]
        ext = E[nl - 1]
    free = set()
    for k in range(min(need, len(bm))):
        B = T.rd_longs(img, bm[k], spb)
        base = 2 + k * bpbm
        for w in range(nl - 1):
            v = B[1 + w]
            if not v: continue
            for j in range(32):
                if (v >> j) & 1 and base + w * 32 + j < blocks:
                    free.add(base + w * 32 + j)
    return {"root": root, "L": L, "bm": bm[:need], "ext": exts, "free": free,
            "need": need, "nl": nl}

def ffs_entries(img, spb, root):
    """Header blocks of the root directory's entries (hash chains followed)."""
    nl = 128 * spb
    L = T.rd_longs(img, root, spb)
    out = []
    for i in range(6, 6 + nl - 56):
        b, g = L[i], 0
        while b and g < 4096:
            g += 1; out.append(b)
            b = T.rd_longs(img, b, spb)[nl - 4]
    return out

def ffs_verify(img, files, blocks, spb, bitmap):
    """Volume of 'blocks' blocks: root where the filesystem looks for it,
    every entry names it as parent, file contents intact; bitmap=True also
    wants no file block marked free."""
    nl = 128 * spb
    errs = list(T.verify_ffs_syn(img, files, spb))
    root = (2 + blocks - 1) // 2
    L = T.rd_longs(img, root, spb)
    if L[0] != 2 or L[nl - 1] != 1 or T.ffs_cksum(L) != L[5]:
        return errs + [f"no valid root block at {root}"]
    ents = ffs_entries(img, spb, root)
    if len(ents) != len(files): errs.append(f"{len(ents)} entries, want {len(files)}")
    for e in ents:
        H = T.rd_longs(img, e, spb)
        if H[nl - 3] != root: errs.append(f"entry {e} parent {H[nl-3]} != root {root}")
        if T.ffs_cksum(H) != H[5]: errs.append(f"entry {e} bad checksum")
    if bitmap:
        st = ffs_state(img, blocks, spb)
        if len(st["bm"]) < st["need"]: errs.append("bitmap chain too short")
        for name, (dblks, size, md5) in files.items():
            bad = [d for d in dblks if d in st["free"] or d >= blocks]
            if bad: errs.append(f"{name}: data block {bad[0]} free/outside"); break
        for b in [root] + st["bm"] + st["ext"] + ents:
            if b in st["free"] or b >= blocks:
                errs.append(f"metadata block {b} free/outside"); break
    return errs

def mk_ffs(name, seed, heads, secs, cyls, spb, disk_cyls=900, lo=3):
    path = mkdisk(name, disk_cyls, heads, secs, lo, lo + cyls - 1, "DOS3")
    if spb == 2: set_secperblk(path, 2)
    img = T.Img(path, lo * heads * secs)
    dev = cyls * heads * secs
    files = T.build_ffs_syn(img, random.Random(seed), dev & ~(spb - 1), spb)
    return path, img, files

# ------------------------------------------------------------ SFS
def sfs_free(img, bsz):
    spb = bsz // 512
    r0 = img.rd(0, bsz)
    tb, bmbase = struct.unpack_from(">I", r0, 48)[0], struct.unpack_from(">I", r0, 96)[0]
    bib = (bsz - 12) * 8
    free = set()
    for k in range((tb + bib - 1) // bib):
        bm = img.rd((bmbase + k) * spb, bsz)
        for i, byte in enumerate(bm[12:]):
            if not byte: continue
            for j in range(8):
                if (byte >> (7 - j)) & 1 and k * bib + i * 8 + j < tb:
                    free.add(k * bib + i * 8 + j)
    return free

def sfs_mark_used(img, bsz, blk):
    spb = bsz // 512
    r0 = img.rd(0, bsz)
    bmbase, rootobj = struct.unpack_from(">I", r0, 96)[0], struct.unpack_from(">I", r0, 104)[0]
    bib = (bsz - 12) * 8
    k, off = divmod(blk, bib)
    bm = bytearray(img.rd((bmbase + k) * spb, bsz))
    if not (bm[12 + off // 8] >> (7 - off % 8)) & 1: return
    bm[12 + off // 8] &= ~(1 << (7 - off % 8)) & 0xFF
    img.wr((bmbase + k) * spb, T.sfs_ck(bm, bsz))
    ob = bytearray(img.rd(rootobj * spb, bsz))
    o = bsz - 36 + 8
    struct.pack_into(">I", ob, o, struct.unpack_from(">I", ob, o)[0] - 1)
    img.wr(rootobj * spb, T.sfs_ck(ob, bsz))

def sfs_exact(img, bsz, env_dev):
    """totalblocks and lastbyte as SmartFilesystem computes them at mount."""
    spb = bsz // 512
    r0 = img.rd(0, bsz)
    g = lambda o: struct.unpack_from(">I", r0, o)[0]
    errs = []
    if g(48) != env_dev // spb:
        errs.append(f"totalblocks {g(48)} != envelope {env_dev // spb}")
    first, last = (g(32) << 32) | g(36), (g(40) << 32) | g(44)
    if last != first + env_dev * 512:
        errs.append(f"lastbyte {last} != {first + env_dev * 512}")
    return errs

def mk_sfs(name, seed, heads, secs, cyls, bsz, disk_cyls=900, lo=3):
    path = mkdisk(name, disk_cyls, heads, secs, lo, lo + cyls - 1, "SFS0")
    img = T.Img(path, lo * heads * secs)
    st = T.build_sfs(img, random.Random(seed), cyls * heads * secs, bsz)
    return path, img, st

# ------------------------------------------------------------ PFS
def mk_pfs(name, seed, heads, secs, cyls, rbsz=1024, disk_cyls=900, lo=3):
    path = mkdisk(name, disk_cyls, heads, secs, lo, lo + cyls - 1, "PDS3")
    img = T.Img(path, lo * heads * secs)
    st = T.build_pfs(img, random.Random(seed), cyls * heads * secs, rbsz)
    return path, img, st

def pfs_get(img, off): return struct.unpack_from(">I", img.rd(2), off)[0]
def pfs_set(img, off, val):
    rb = bytearray(img.rd(2)); struct.pack_into(">I", rb, off, val); img.wr(2, bytes(rb))

def pfs_mark_used(img, st, blk):
    """Allocate one block in the bitmap (and count it in blocksfree)."""
    rbsz = st["rbsz"]; lpb = rbsz // 4 - 3
    idx = blk - st["bstart"]
    seq, m, j = idx // (lpb * 32), (idx // 32) % lpb, idx % 32
    inr = pfs_get(img, 96 + 4 * (seq // lpb))
    bmnr = struct.unpack_from(">I", img.rd(inr, rbsz), 12 + 4 * (seq % lpb))[0]
    bm = bytearray(img.rd(bmnr, rbsz))
    v = struct.unpack_from(">I", bm, 12 + 4 * m)[0]
    assert v & (1 << (31 - j)), "block already used"
    struct.pack_into(">I", bm, 12 + 4 * m, v & ~(1 << (31 - j)))
    img.wr(bmnr, bytes(bm))
    pfs_set(img, 68, pfs_get(img, 68) - 1)

# ------------------------------------------------------------ the sweep
def sweep(name, base, args, okword, pbase, old_dev, spb, free_fs,
          old_hi, verify_old, verify_new):
    """Fail each write of 'args' in turn; see the module text."""
    work = os.path.join(TMP, "w.hdf")
    log = os.path.join(TMP, "w.log")
    copy(base, work)
    rc, out = run(work, args, lo=pbase * 512, log=log)
    if okword not in out:
        check(f"{name}: clean run", False, out.strip()[-200:]); return 0
    new_hi = high_cyl(work)
    errs = verify_new(work)
    check(f"{name}: clean run", not errs and new_hi != old_hi, "; ".join(errs[:3]))
    nwr = len(open(log).read().splitlines())
    bad, n_fail, n_ok = [], 0, 0
    for mode in ("", "+"):
        for k in range(1, nwr + 1):
            copy(base, work)
            rc, out = run(work, args, lo=pbase * 512, fail=f"{k}{mode}")
            hi = high_cyl(work)
            warned = "WARNING" in out
            if okword in out:
                n_ok += 1
                errs = verify_new(work) if hi == new_hi else [f"RDB high {hi}"]
                if errs and not warned:
                    bad.append(f"k={k}{mode} success but: {errs[0]}")
            else:
                n_fail += 1
                errs = []
                if rc == 0: errs.append("failure with rc 0")
                if hi != old_hi: errs.append(f"RDB changed to {hi}")
                ch = changed_blocks(base, work, pbase, old_dev)
                if free_fs is None:
                    hit = ch
                else:
                    hit = [c for c in ch if (c // spb) not in free_fs]
                if hit: errs.append(f"used block {hit[0] // spb} of the old volume changed")
                errs += verify_old(work)
                if errs and not (mode and warned):
                    bad.append(f"k={k}{mode} failed but: {errs[0]}")
    check(f"{name}: {nwr} writes failed in turn ({n_fail} runs refused, {n_ok} completed)",
          not bad, "; ".join(bad[:4]))
    return nwr

# ------------------------------------------------------------ cases
def case_ffs_sweep(spb):
    heads, secs, lo, cyls = 2, 32, 3, 400
    pbase = lo * heads * secs
    tag = f"ffs{512 * spb}"
    path, img, files = mk_ffs("f.hdf", 11 + spb, heads, secs, cyls, spb)
    old_blocks = cyls * heads * secs // spb
    st = ffs_state(img, old_blocks, spb)
    old_hi = lo + cyls - 1
    grow_cyls = 230
    new_blocks = (cyls + grow_cyls) * heads * secs // spb
    def v_old(p): return ffs_verify(T.Img(p, pbase), files, old_blocks, spb, True)
    def v_new(p):
        i = T.Img(p, pbase)
        e = ffs_verify(i, files, new_blocks, spb, False)
        # ffs-root: until the validator has run, the old root stays marked
        # used in the bitmap block that covered it
        s = ffs_state(i, new_blocks, spb)
        if st["root"] in s["free"]: e.append("old root block marked free")
        return e
    sweep(f"{tag} grow", path, ["GROW", "DH0", str(grow_cyls * heads * secs * 512), "FORCE"],
          "grown", pbase, old_blocks * spb, spb, st["free"], old_hi, v_old, v_new)

    # shrink base: the grown volume after the validator has run
    rc, out = run(path, ["GROW", "DH0", str(grow_cyls * heads * secs * 512), "FORCE"])
    T.ffs_revalidate(img, new_blocks, spb)
    st2 = ffs_state(img, new_blocks, spb)
    rc, out = run(path, ["SHRINKINFO=DH0"])
    mh = T.parse_min_high(out)
    if mh is None or mh >= lo + cyls + grow_cyls - 1:
        check(f"{tag} shrink: setup", False, out.strip()[-200:]); return
    fin_blocks = (mh - lo + 1) * heads * secs // spb
    def v_old2(p): return ffs_verify(T.Img(p, pbase), files, new_blocks, spb, True)
    def v_new2(p): return ffs_verify(T.Img(p, pbase), files, fin_blocks, spb, True)
    sweep(f"{tag} shrink", path, ["SHRINK=DH0", "SIZE=MIN", "FORCE"],
          "shrunk", pbase, new_blocks * spb, spb, st2["free"],
          lo + cyls + grow_cyls - 1, v_old2, v_new2)

def case_sfs_sweep(bsz, reloc):
    heads, secs, lo, cyls = 4, 32, 3, 150
    pbase = lo * heads * secs
    spb = bsz // 512
    tag = f"sfs{bsz}{' relocated bitmap' if reloc else ''}"
    path, img, st = mk_sfs("s.hdf", 31 + bsz + reloc, heads, secs, cyls, bsz)
    old_dev = cyls * heads * secs
    if reloc:
        r0 = img.rd(0, bsz)
        tb, bmbase = struct.unpack_from(">I", r0, 48)[0], struct.unpack_from(">I", r0, 96)[0]
        bib = (bsz - 12) * 8
        sfs_mark_used(img, bsz, bmbase + (tb + bib - 1) // bib)
    grow_cyls = 170
    new_dev = (cyls + grow_cyls) * heads * secs
    free = sfs_free(img, bsz)
    def v_old(p): return T.verify_sfs(T.Img(p, pbase), st, old_dev) + \
                         sfs_exact(T.Img(p, pbase), bsz, old_dev)
    def v_new(p): return T.verify_sfs(T.Img(p, pbase), st, new_dev) + \
                         sfs_exact(T.Img(p, pbase), bsz, new_dev)
    sweep(f"{tag} grow", path, ["GROW", "DH0", str(grow_cyls * heads * secs * 512), "FORCE"],
          "grown", pbase, old_dev, spb, free, lo + cyls - 1, v_old, v_new)
    if reloc: return
    rc, out = run(path, ["GROW", "DH0", str(grow_cyls * heads * secs * 512), "FORCE"])
    rc, out = run(path, ["SHRINKINFO=DH0"])
    mh = T.parse_min_high(out)
    if mh is None or mh >= lo + cyls + grow_cyls - 1:
        check(f"{tag} shrink: setup", False, out.strip()[-200:]); return
    fin_dev = (mh - lo + 1) * heads * secs
    free2 = sfs_free(img, bsz)
    def v_new2(p): return T.verify_sfs(T.Img(p, pbase), st, fin_dev) + \
                          sfs_exact(T.Img(p, pbase), bsz, fin_dev)
    sweep(f"{tag} shrink", path, ["SHRINK=DH0", "SIZE=MIN", "FORCE"],
          "shrunk", pbase, new_dev, spb, free2, lo + cyls + grow_cyls - 1, v_new, v_new2)

def case_pfs_sweep():
    heads, secs, lo, cyls = 4, 32, 3, 200
    pbase = lo * heads * secs
    path, img, st = mk_pfs("p.hdf", 5, heads, secs, cyls)
    pfs_set(img, 4, 128 | 16)                       # MODE_SIZEFIELD set
    old_n, grow_cyls = cyls * heads * secs, 90
    new_n = (cyls + grow_cyls) * heads * secs
    def v_old(p): return T.verify_pfs(T.Img(p, pbase), st, old_n)
    def v_new(p): return T.verify_pfs(T.Img(p, pbase), st, new_n)
    n = sweep("pfs grow", path, ["GROW", "DH0", str(grow_cyls * heads * secs * 512), "FORCE"],
              "grown", pbase, old_n, 1, None, lo + cyls - 1, v_old, v_new)
    check("pfs grow: the rootblock is written exactly once", n == 1, f"{n} writes")
    rc, out = run(path, ["GROW", "DH0", str(grow_cyls * heads * secs * 512), "FORCE"])
    check("pfs grow: MODE_SIZEFIELD cleared, disksize = partition",
          pfs_get(img, 4) == 128 and pfs_get(img, 84) == new_n,
          f"options {pfs_get(img, 4)} disksize {pfs_get(img, 84)}")
    fin_cyls = cyls + 20
    fin_n = fin_cyls * heads * secs
    def v_new2(p): return T.verify_pfs(T.Img(p, pbase), st, fin_n)
    n = sweep("pfs shrink", path, ["SHRINK=DH0", f"SIZE={fin_cyls * heads * secs * 512}", "FORCE"],
              "shrunk", pbase, new_n, 1, None, lo + cyls + grow_cyls - 1, v_new, v_new2)
    check("pfs shrink: the rootblock is written exactly once", n == 1, f"{n} writes")

def case_sfs_size():
    # (heads, sectors, SFS block size, cylinders, grow by): all give a
    # fractional number of SFS blocks per cylinder
    for heads, secs, bsz, cyls, grow in ((16, 63, 16384, 33, 21), (15, 63, 1024, 7, 5),
                                         (255, 63, 1024, 3, 2), (1, 63, 2048, 301, 77)):
        lo = 2
        pbase = lo * heads * secs
        tag = f"sfs-size {heads}x{secs} {bsz}-byte blocks"
        path, img, st = mk_sfs("z.hdf", 3, heads, secs, cyls, bsz, disk_cyls=cyls + grow + 40, lo=lo)
        rc, out = run(path, ["GROW", "DH0", str(grow * heads * secs * 512), "FORCE"])
        new_dev = (cyls + grow) * heads * secs
        errs = [] if "grown" in out else ["GROW failed: " + out.strip()[-160:]]
        if not errs: errs = sfs_exact(img, bsz, new_dev) + T.verify_sfs(img, st, new_dev)
        check(f"{tag}: grow", not errs, "; ".join(errs[:3]))
        if errs: continue
        back = cyls + grow - max(1, grow // 2)
        rc, out = run(path, ["SHRINK=DH0", f"SIZE={back * heads * secs * 512}", "FORCE"])
        errs = [] if "shrunk" in out else ["SHRINK failed: " + out.strip()[-160:]]
        if not errs:
            fin = (high_cyl(path) - lo + 1) * heads * secs
            errs = sfs_exact(img, bsz, fin) + T.verify_sfs(img, st, fin)
        check(f"{tag}: shrink", not errs, "; ".join(errs[:3]))

def refused(name, path, args, okword, must=None, need_rc=True):
    """The operation must be refused and leave the image byte-identical."""
    ref = os.path.join(TMP, "ref.hdf")
    copy(path, ref)
    rc, out = run(path, args)
    same = subprocess.run(["cmp", "-s", path, ref]).returncode == 0
    ok = okword not in out and (rc != 0 or not need_rc) and same and \
         (must is None or must in out)
    check(name, ok, ("image changed; " if not same else "") + out.strip()[-200:])

def case_ffs_refuse():
    heads, secs, lo, cyls, spb = 2, 32, 3, 400, 1
    pbase, nl = lo * heads * secs, 128
    blocks = cyls * heads * secs
    grow = ["GROW", "DH0", str(200 * heads * secs * 512), "FORCE"]
    shr  = ["SHRINK=DH0", f"SIZE={380 * heads * secs * 512}", "FORCE"]
    base, img0, files = mk_ffs("r0.hdf", 21, heads, secs, cyls, spb)
    root = (2 + blocks - 1) // 2
    ent = ffs_entries(img0, spb, root)[0]
    work = os.path.join(TMP, "r.hdf")
    img = T.Img(work, pbase)

    def damaged(what, fn, ops=(("grow", grow, "grown"), ("shrink", shr, "shrunk"))):
        for opname, args, okw in ops:
            copy(base, work); fn()
            refused(f"ffs-refuse {opname}: {what}", work, args, okw)

    def bad_sum():
        H = T.rd_longs(img, ent, spb); H[5] ^= 0x10; T.wr_longs(img, ent, spb, H)
    def loop():
        H = T.rd_longs(img, ent, spb); H[nl - 4] = ent
        H[5] = 0; H[5] = T.ffs_cksum(H); T.wr_longs(img, ent, spb, H)
    def parent():
        H = T.rd_longs(img, ent, spb); H[nl - 3] = root + 1
        H[5] = 0; H[5] = T.ffs_cksum(H); T.wr_longs(img, ent, spb, H)
    def nohdr():
        L = T.rd_longs(img, root, spb)
        i = next(i for i in range(6, 6 + nl - 56) if L[i])
        L[i] = blocks + 500
        L[5] = 0; L[5] = T.ffs_cksum(L); T.wr_longs(img, root, spb, L)
    def bmptr():
        L = T.rd_longs(img, root, spb); L[nl - 49] = blocks + 100
        L[5] = 0; L[5] = T.ffs_cksum(L); T.wr_longs(img, root, spb, L)
    def bmsum(idx):
        L = T.rd_longs(img, root, spb)
        B = T.rd_longs(img, L[nl - 49 + idx], spb); B[0] ^= 1
        T.wr_longs(img, L[nl - 49 + idx], spb, B)
    bpbm = (nl - 1) * 32
    new_root = (2 + (cyls + 200) * heads * secs - 1) // 2   # inside the old volume
    damaged("entry with a bad checksum", bad_sum)
    damaged("hash chain that loops", loop)
    damaged("entry that names another parent", parent)
    damaged("entry outside the volume", nohdr)
    damaged("bitmap pointer outside the volume", bmptr)
    damaged("bitmap block (of the new root) with a bad checksum",
            lambda: bmsum((new_root - 2) // bpbm), ops=(("grow", grow, "grown"),))
    damaged("kept bitmap block with a bad checksum",
            lambda: bmsum(0), ops=(("shrink", shr, "shrunk"),))

    # more than 25 bitmap blocks: extension chain that loops
    cyls2 = 1700                                    # 108800 blocks = 27 bitmap blocks
    base, img0, files = mk_ffs("r0.hdf", 22, heads, secs, cyls2, spb, disk_cyls=2600)
    blocks2 = cyls2 * heads * secs
    def extloop():
        L = T.rd_longs(img, (2 + blocks2 - 1) // 2, spb)
        E = T.rd_longs(img, L[nl - 24], spb); E[nl - 1] = L[nl - 24]
        T.wr_longs(img, L[nl - 24], spb, E)
    damaged("bitmap extension chain that loops", extloop,
            ops=(("grow", ["GROW", "DH0", str(700 * heads * secs * 512), "FORCE"], "grown"),))

def boot_sum(raw):
    s = 0
    for (v,) in struct.iter_unpack(">I", raw):
        s += v
        if s > 0xFFFFFFFF: s = (s + 1) & 0xFFFFFFFF
    return s

def case_ffs_boot():
    for spb in (1, 2):
        heads, secs, lo, cyls = 2, 32, 3, 300
        pbase = lo * heads * secs
        path, img, files = mk_ffs("b.hdf", 40 + spb, heads, secs, cyls, spb)
        # a bootable disk: checksum over the 1024-byte boot block
        bb = bytearray(img.rd(0, 1024))
        bb[12:16] = b"\x43\xfa\x00\x18"
        bb[600:608] = b"\x12\x34\x56\x78\x9a\xbc\xde\xf0"   # second sector counts too
        struct.pack_into(">I", bb, 4, 0)
        struct.pack_into(">I", bb, 4, (~boot_sum(bytes(bb))) & 0xFFFFFFFF)
        img.wr(0, bytes(bb))
        assert boot_sum(img.rd(0, 1024)) == 0xFFFFFFFF
        rc, out = run(path, ["GROW", "DH0", str(150 * heads * secs * 512), "FORCE"])
        new_blocks = (cyls + 150) * heads * secs // spb
        nb = img.rd(0, 1024)
        ok = "grown" in out and boot_sum(nb) == 0xFFFFFFFF and \
             struct.unpack_from(">I", nb, 8)[0] == (2 + new_blocks - 1) // 2
        check(f"ffs-boot {512 * spb}: boot block checksum valid after grow", ok,
              f"sum {boot_sum(nb):08x} root {struct.unpack_from('>I', nb, 8)[0]} {out.strip()[-120:]}")
    # odd block count, boot block names no root: the root is where the
    # filesystem computes it, (reserved + blocks - 1) / 2
    heads, secs, lo, cyls = 1, 63, 3, 201
    pbase = lo * heads * secs
    path, img, files = mk_ffs("b.hdf", 43, heads, secs, cyls, 1, disk_cyls=1200)
    L = T.rd_longs(img, 0, 1); L[2] = 0; T.wr_longs(img, 0, 1, L)
    rc, out = run(path, ["SHRINKINFO=DH0"])
    check("ffs-boot: SHRINKINFO finds the root without the boot block pointer",
          "Shrink report" in out, out.strip()[-160:])
    rc, out = run(path, ["GROW", "DH0", str(100 * heads * secs * 512), "FORCE"])
    errs = ["GROW failed: " + out.strip()[-160:]] if "grown" not in out else \
           ffs_verify(img, files, (cyls + 100) * heads * secs, 1, False)
    check("ffs-boot: grow finds the root without the boot block pointer", not errs,
          "; ".join(errs[:3]))

def case_pfs_size():
    heads, secs, lo, cyls = 4, 32, 3, 200
    pbase = lo * heads * secs
    nblk = cyls * heads * secs
    base, img0, st = mk_pfs("q0.hdf", 9, heads, secs, cyls)
    work = os.path.join(TMP, "q.hdf")
    img = T.Img(work, pbase)
    top = max(st["used"])
    # one allocated block close to the end of the partition
    last = nblk - 40
    if top < last:
        img0.wr(last, b"\xA5" * 512); pfs_mark_used(img0, st, last); top = last
    top_cyl = lo + top // (heads * secs)
    # a target between the stale disksize and the allocated block
    half = (cyls - 30) * heads * secs * 512

    for what, dsz in (("zero", 0), ("stale", nblk // 2)):
        copy(base, work)
        pfs_set(img, 4, 128); pfs_set(img, 84, dsz)       # MODE_SIZEFIELD clear
        rc, out = run(work, ["SHRINKINFO=DH0"])
        mh = T.parse_min_high(out)
        check(f"pfs-size {what} disksize: SHRINKINFO reports the block at the end",
              mh is not None and mh >= top_cyl, f"min high {mh}, block in cyl {top_cyl}; "
              + out.strip()[-120:])
        refused(f"pfs-size {what} disksize: shrink below allocated data refused",
                work, ["SHRINK=DH0", f"SIZE={half}", "FORCE"], "shrunk", need_rc=False)
        rc, out = run(work, ["GROW", "DH0", str(50 * heads * secs * 512), "FORCE"])
        new_n = (cyls + 50) * heads * secs
        ok = "grown" in out and pfs_get(img, 84) == new_n and \
             pfs_get(img, 68) == pfs_get(img0, 68) + 50 * heads * secs
        check(f"pfs-size {what} disksize: grow sets disksize to the partition size", ok,
              f"disksize {pfs_get(img, 84)} want {new_n}, free {pfs_get(img, 68)}; "
              + out.strip()[-120:])

    for opname, args, okw in (("grow", ["GROW", "DH0", str(50 * heads * secs * 512), "FORCE"], "grown"),
                              ("shrink", ["SHRINK=DH0", f"SIZE=-{heads * secs * 512}", "FORCE"], "shrunk")):
        copy(base, work)
        pfs_set(img, 4, 128 | 16); pfs_set(img, 84, nblk - 1000)
        refused(f"pfs-size {opname}: disksize contradicts the partition (MODE_SIZEFIELD set)",
                work, args, okw)

def case_sfs_refuse():
    heads, secs, lo, cyls, bsz = 4, 32, 3, 150, 512
    pbase = lo * heads * secs
    base, img0, st = mk_sfs("t0.hdf", 77, heads, secs, cyls, bsz)
    r0 = img0.rd(0, bsz)
    tb, bmbase = struct.unpack_from(">I", r0, 48)[0], struct.unpack_from(">I", r0, 96)[0]
    bib = (bsz - 12) * 8
    sfs_mark_used(img0, bsz, bmbase + (tb + bib - 1) // bib)   # forces relocation
    work = os.path.join(TMP, "t.hdf")
    img = T.Img(work, pbase)
    grow = ["GROW", "DH0", str(170 * heads * secs * 512), "FORCE"]
    copy(base, work)
    bm = bytearray(img.rd(bmbase, bsz)); bm[40] ^= 0xFF; img.wr(bmbase, bytes(bm))
    refused("sfs-refuse grow: old bitmap block with a bad checksum is not copied",
            work, grow, "grown")
    copy(base, work)
    bm = bytearray(img.rd(bmbase, bsz)); bm[0:4] = b"XXXX"; img.wr(bmbase, T.sfs_ck(bm, bsz))
    refused("sfs-refuse grow: old bitmap block with a wrong id is not copied",
            work, grow, "grown")
    for opname, args, okw in (("grow", grow, "grown"),
                              ("shrink", ["SHRINK=DH0", f"SIZE=-{heads * secs * 512}", "FORCE"], "shrunk")):
        copy(base, work)
        for blk in (0, tb - 1):
            r = bytearray(img.rd(blk, bsz)); struct.pack_into(">I", r, 96, tb + 50)
            img.wr(blk, T.sfs_ck(r, bsz))
        refused(f"sfs-refuse {opname}: bitmap base outside the volume", work, args, okw)

def main():
    global TMP, SHIM
    if not os.path.exists(HOSTBIN):
        print(f"missing {HOSTBIN} - run 'make linux' first"); return 1
    TMP = tempfile.mkdtemp(prefix="enginetest_")
    try:
        src = os.path.join(TMP, "shim.c")
        SHIM = os.path.join(TMP, "shim.so")
        with open(src, "w") as f: f.write(SHIM_SRC)
        subprocess.run(["gcc", "-shared", "-fPIC", "-O1", "-o", SHIM, src, "-ldl"], check=True)
        case_ffs_sweep(1)
        case_ffs_sweep(2)
        case_sfs_sweep(512, False)
        case_sfs_sweep(1024, True)
        case_pfs_sweep()
        case_sfs_size()
        case_ffs_refuse()
        case_ffs_boot()
        case_pfs_size()
        case_sfs_refuse()
    finally:
        shutil.rmtree(TMP, ignore_errors=True)
    print("ALL PASS" if fails == 0 else f"{fails} FAILED")
    return 0 if fails == 0 else 1

if __name__ == "__main__":
    sys.exit(main())
