# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""A small littlefs (disk format 2.x) image writer and reader, standard library only.

Format source: the public littlefs v2 on-disk specification (SPEC.md of the
littlefs project, BSD-3-Clause).  Nothing in this file is taken from any
device firmware.  Every constant below is a field of that public format.

Writer scope: one image holding a directory tree of regular files.  Each
directory is one metadata pair whose first block carries one commit, and the
second block is left erased, which is what the reference implementation
leaves behind for a freshly created directory.  Files are written as CTZ
skip-list files (empty files as an inline file with no bytes).  The
directories are threaded through their soft tails, so that the reference
implementation's allocator finds every used block.

Reader scope: enough to read what this writer produces and what the
reference implementation produces for a plain tree of files (it follows
CREATE and DELETE splices, soft tails and the CRC chain).  It is used to
verify built images, not to repair damaged ones.
"""
import struct
import zlib

# --- littlefs v2 on-disk constants (SPEC.md) -------------------------------
LFS_DISK_VERSION = 0x00020000        # on-disk version 2.0 (major 2, minor 0)
NAME_MAX_DEFAULT = 255               # superblock name_max written by the reference formatter
FILE_MAX_DEFAULT = 0x7fffffff        # superblock file_max
ATTR_MAX_DEFAULT = 1022              # superblock attr_max
SUPERBLOCK_NAME = b"littlefs"        # magic name of the superblock entry
NULL_BLOCK = 0xffffffff

T_REG = 0x001
T_DIR = 0x002
T_SUPERBLOCK = 0x0ff
T_DIRSTRUCT = 0x200
T_INLINESTRUCT = 0x201
T_CTZSTRUCT = 0x202
T_CREATE = 0x401
T_DELETE = 0x4ff
T_CRC = 0x500
T_SOFTTAIL = 0x600
T_HARDTAIL = 0x601
ID_NONE = 0x3ff
TAG_SIZE_MAX = 0x3fe                 # a CRC tag covers at most this many bytes of padding


class LfsError(Exception):
    pass


def lfs_crc(crc, data):
    """littlefs CRC-32: reflected polynomial 0xedb88320, no final inversion."""
    return zlib.crc32(data, crc ^ 0xffffffff) ^ 0xffffffff


def mktag(type_, id_, size):
    return (type_ << 20) | (id_ << 10) | size


def tag_type3(tag):
    return (tag >> 20) & 0x700


def tag_type1(tag):
    return (tag >> 20) & 0x700


def tag_id(tag):
    return (tag >> 10) & 0x3ff


def tag_size(tag):
    return tag & 0x3ff


def tag_dsize(tag):
    # a delete tag carries no data and its size field is not a length
    return 4 + (0 if tag_size(tag) == 0x3ff else tag_size(tag))


def ctz(n):
    return (n & -n).bit_length() - 1


def _alignup(x, a):
    return -(-x // a) * a


def ctz_block_capacity(index, block_size):
    """Bytes of file data held by block number `index` of a CTZ skip list."""
    if index == 0:
        return block_size
    return block_size - 4 * (ctz(index) + 1)


class Geometry:
    def __init__(self, block_size, block_count, prog_size):
        if block_size < 128 or block_size % prog_size or prog_size < 16:
            raise LfsError("bad littlefs geometry: block_size=%d prog_size=%d" % (block_size, prog_size))
        if block_count < 4:
            raise LfsError("littlefs needs at least 4 blocks, got %d" % block_count)
        self.block_size = block_size
        self.block_count = block_count
        self.prog_size = prog_size


class _Commit:
    """One metadata block under construction (one commit, then CRC padding)."""

    def __init__(self, geo, rev):
        self.geo = geo
        self.buf = bytearray(struct.pack("<I", rev))
        self.crc = lfs_crc(0xffffffff, bytes(self.buf))
        self.ptag = 0xffffffff
        self.end = geo.block_size - 8

    def attr(self, tag, data=b""):
        dsize = 4 + len(data)
        if len(self.buf) + dsize > self.end:
            raise LfsError("directory does not fit one metadata block (%d entries too many for block_size %d)"
                           % (len(self.buf), self.geo.block_size))
        raw = struct.pack(">I", (tag & 0x7fffffff) ^ self.ptag)
        self.buf += raw
        self.crc = lfs_crc(self.crc, raw)
        self.buf += data
        self.crc = lfs_crc(self.crc, data)
        self.ptag = tag & 0x7fffffff

    def finish(self):
        geo = self.geo
        end = _alignup(min(len(self.buf) + 8, geo.block_size), geo.prog_size)
        while len(self.buf) < end:
            off = len(self.buf) + 4
            noff = min(end - off, TAG_SIZE_MAX) + off
            if noff < end:
                noff = min(noff, end - 8)
            tag = mktag(T_CRC, ID_NONE, noff - off)
            raw = struct.pack(">I", tag ^ self.ptag)
            self.crc = lfs_crc(self.crc, raw)
            self.buf += raw + struct.pack("<I", self.crc)
            self.buf += b"\xff" * (noff - len(self.buf))   # padding is not covered by the CRC
            self.ptag = tag
            self.crc = 0xffffffff
        out = bytes(self.buf)
        return out + b"\xff" * (geo.block_size - len(out))


class _Dir:
    def __init__(self, path, pair):
        self.path = path
        self.pair = pair            # (block, block)
        self.entries = []           # (kind, name, payload)
        self.tail = None


def build_image(files, block_size, block_count, prog_size, rev=1):
    """Return a littlefs image (bytes) holding `files`.

    files: dict {posix path without leading slash: bytes}.  Parent directories
    are created.  Raises LfsError when the tree does not fit.
    """
    geo = Geometry(block_size, block_count, prog_size)
    image = bytearray(b"\xff" * (block_size * block_count))
    next_block = [0]

    def alloc():
        b = next_block[0]
        if b >= block_count:
            raise LfsError("littlefs image full: needs more than %d blocks" % block_count)
        next_block[0] += 1
        return b

    def alloc_pair():
        a = alloc()
        b = alloc()
        return (a, b)

    dirs = {"": _Dir("", alloc_pair())}
    order = [dirs[""]]

    def get_dir(path):
        if path in dirs:
            return dirs[path]
        parent, _, leaf = path.rpartition("/")
        pd = get_dir(parent)
        d = _Dir(path, alloc_pair())
        dirs[path] = d
        order.append(d)
        pd.entries.append(("dir", leaf, d))
        return d

    seen = set()
    for path in sorted(files):
        parts = path.split("/")
        if not path or path.startswith("/") or any(p in ("", ".", "..") for p in parts):
            raise LfsError("bad littlefs path %r" % path)
        for p in parts:
            if len(p.encode()) > NAME_MAX_DEFAULT:
                raise LfsError("littlefs name too long: %r" % p)
        if path in seen:
            raise LfsError("duplicate littlefs path %r" % path)
        seen.add(path)
        d = get_dir("/".join(parts[:-1]))
        data = bytes(files[path])
        if len(data) == 0:
            d.entries.append(("file", parts[-1], (None, 0)))
            continue
        blocks = []
        pos = 0
        index = 0
        while pos < len(data):
            cap = ctz_block_capacity(index, block_size)
            blocks.append((alloc(), data[pos:pos + cap], index))
            pos += cap
            index += 1
        ids = [b for b, _, _ in blocks]
        for blk, chunk, idx in blocks:
            hdr = b""
            if idx:
                for j in range(ctz(idx) + 1):
                    hdr += struct.pack("<I", ids[idx - (1 << j)])
            payload = hdr + chunk
            image[blk * block_size:blk * block_size + len(payload)] = payload
        d.entries.append(("file", parts[-1], (ids[-1], len(data))))

    # soft-tail thread through every directory, root first
    for i, d in enumerate(order):
        d.tail = order[i + 1].pair if i + 1 < len(order) else None

    for d in order:
        c = _Commit(geo, rev)
        id_ = 0
        if d.path == "":
            c.attr(mktag(T_CREATE, 0, 0))
            c.attr(mktag(T_SUPERBLOCK, 0, len(SUPERBLOCK_NAME)), SUPERBLOCK_NAME)
            c.attr(mktag(T_INLINESTRUCT, 0, 24),
                   struct.pack("<6I", LFS_DISK_VERSION, block_size, block_count,
                               NAME_MAX_DEFAULT, FILE_MAX_DEFAULT, ATTR_MAX_DEFAULT))
            id_ = 1
        for kind, name, payload in d.entries:
            nb = name.encode()
            c.attr(mktag(T_CREATE, id_, 0))
            if kind == "dir":
                c.attr(mktag(T_DIR, id_, len(nb)), nb)
                c.attr(mktag(T_DIRSTRUCT, id_, 8), struct.pack("<2I", *payload.pair))
            else:
                head, size = payload
                c.attr(mktag(T_REG, id_, len(nb)), nb)
                if head is None:
                    c.attr(mktag(T_INLINESTRUCT, id_, 0))
                else:
                    c.attr(mktag(T_CTZSTRUCT, id_, 8), struct.pack("<2I", head, size))
            id_ += 1
        if d.tail is not None:
            c.attr(mktag(T_SOFTTAIL, ID_NONE, 8), struct.pack("<2I", *d.tail))
        blk = c.finish()
        image[d.pair[0] * block_size:(d.pair[0] + 1) * block_size] = blk
    return bytes(image)


def blocks_needed(sizes, block_size):
    """Lower bound of data blocks for files of the given sizes (excludes metadata)."""
    total = 0
    for size in sizes:
        if size == 0:
            continue
        n, pos = 0, 0
        while pos < size:
            pos += ctz_block_capacity(n, block_size)
            n += 1
        total += n
    return total


# --- reader -----------------------------------------------------------------
class Image:
    def __init__(self, data, block_size, block_count=None):
        self.data = data
        self.block_size = block_size
        self.block_count = block_count if block_count else len(data) // block_size

    def block(self, n):
        if n >= self.block_count:
            raise LfsError("block %d out of range" % n)
        return self.data[n * self.block_size:(n + 1) * self.block_size]


def _fetch_block(img, blk, prog_size):
    """Return (rev, tags) of the valid commits of one metadata block, or None."""
    data = img.block(blk)
    rev = struct.unpack_from("<I", data, 0)[0]
    off = 4
    ptag = 0xffffffff
    crc = lfs_crc(0xffffffff, data[:4])
    pending = []
    good = []
    while off + 4 <= len(data):
        raw = data[off:off + 4]
        tag = struct.unpack(">I", raw)[0] ^ ptag
        if tag & 0x80000000:
            break
        dsize = tag_dsize(tag)
        if off + dsize > len(data):
            break
        crc = lfs_crc(crc, raw)
        if tag_type1(tag) == (T_CRC & 0x700):
            if off + 8 > len(data):
                break
            if struct.unpack_from("<I", data, off + 4)[0] != crc:
                break
            good.extend(pending)
            pending = []
            off += dsize
            ptag = tag ^ (((tag >> 20) & 1) << 31)
            crc = 0xffffffff
            continue
        body = data[off + 4:off + dsize]
        crc = lfs_crc(crc, body)
        pending.append((tag, body))
        off += dsize
        ptag = tag
    if not good:
        return None
    return rev, good


def _fetch_pair(img, pair, prog_size):
    cands = []
    for blk in pair:
        if blk == NULL_BLOCK or blk >= img.block_count:
            continue
        r = _fetch_block(img, blk, prog_size)
        if r is not None:
            cands.append(r)
    if not cands:
        raise LfsError("metadata pair %r has no valid commit" % (pair,))
    best = cands[0]
    for c in cands[1:]:
        if ((c[0] - best[0]) & 0xffffffff) < 0x80000000 and c[0] != best[0]:
            best = c
    return best[1]


def _entries(tags):
    ents = []
    tail = None
    for tag, body in tags:
        t = (tag >> 20) & 0x7ff
        i = tag_id(tag)
        if t == T_CREATE:
            ents.insert(i, {})
        elif t == T_DELETE:
            del ents[i]
        elif i < ID_NONE and i >= len(ents):
            # a compacted block carries no CREATE tags: the id count is the highest id seen
            ents.extend({} for _ in range(i + 1 - len(ents)))
        if t in (T_CREATE, T_DELETE):
            continue
        if t in (T_REG, T_DIR, T_SUPERBLOCK):
            ents[i]["type"] = t
            ents[i]["name"] = bytes(body)
        elif t in (T_DIRSTRUCT, T_INLINESTRUCT, T_CTZSTRUCT):
            ents[i]["struct"] = (t, bytes(body))
        elif (t & 0x700) == T_SOFTTAIL:
            tail = struct.unpack("<2I", body)
    return ents, tail


def _read_ctz(img, head, size):
    if size == 0:
        return b""
    bs = img.block_size
    # block index of the last byte
    idxs = []
    n = 0
    pos = 0
    while pos < size:
        pos += ctz_block_capacity(n, bs)
        n += 1
    last = n - 1
    chain = {last: head}
    cur = head
    cur_idx = last
    # walk back through pointer 0 of each block to collect every block
    while cur_idx > 0:
        blk = img.block(cur)
        prev = struct.unpack_from("<I", blk, 0)[0]
        cur_idx -= 1
        cur = prev
        chain[cur_idx] = cur
    out = bytearray()
    remaining = size
    for i in range(last + 1):
        blk = img.block(chain[i])
        hdr = 0 if i == 0 else 4 * (ctz(i) + 1)
        if i:
            for j in range(ctz(i) + 1):
                want = chain[i - (1 << j)]
                got = struct.unpack_from("<I", blk, 4 * j)[0]
                if got != want:
                    raise LfsError("skip pointer %d of block index %d is %d, expected %d" % (j, i, got, want))
        take = min(remaining, bs - hdr)
        out += blk[hdr:hdr + take]
        remaining -= take
    return bytes(out)


def read_tree(data, block_size, prog_size=None, block_count=None):
    """Return {path: bytes} for every regular file; raises LfsError on any inconsistency."""
    img = Image(data, block_size, block_count)
    prog_size = prog_size or 16
    tags = _fetch_pair(img, (0, 1), prog_size)
    ents, tail = _entries(tags)
    if not ents or ents[0].get("type") != T_SUPERBLOCK or ents[0]["name"] != SUPERBLOCK_NAME:
        raise LfsError("no littlefs superblock in blocks 0/1")
    sb = struct.unpack("<6I", ents[0]["struct"][1])
    if (sb[0] >> 16) != 2:
        raise LfsError("littlefs major version %d not supported" % (sb[0] >> 16))
    if sb[1] != block_size:
        raise LfsError("superblock block_size %d differs from %d" % (sb[1], block_size))
    if block_count is not None and sb[2] != block_count:
        raise LfsError("superblock block_count %d differs from %d" % (sb[2], block_count))
    info = {"version": sb[0], "block_size": sb[1], "block_count": sb[2], "name_max": sb[3],
            "file_max": sb[4], "attr_max": sb[5]}
    files = {}
    used = set([0, 1])
    visited = set()

    def walk(pair, prefix, first):
        if pair in visited:
            raise LfsError("directory loop at pair %r" % (pair,))
        visited.add(pair)
        used.update(pair)
        t = _fetch_pair(img, pair, prog_size)
        es, dtail = _entries(t)
        for e in es:
            if e.get("type") == T_SUPERBLOCK:
                continue
            name = e["name"].decode()
            path = prefix + name
            st = e.get("struct")
            if e["type"] == T_DIR:
                if st is None or st[0] != T_DIRSTRUCT:
                    raise LfsError("directory %s has no dir struct" % path)
                walk(struct.unpack("<2I", st[1]), path + "/", False)
            else:
                if st is None:
                    raise LfsError("file %s has no struct" % path)
                if st[0] == T_INLINESTRUCT:
                    files[path] = bytes(st[1])
                elif st[0] == T_CTZSTRUCT:
                    head, size = struct.unpack("<2I", st[1])
                    files[path] = _read_ctz(img, head, size)
                else:
                    raise LfsError("file %s has struct type 0x%x" % (path, st[0]))
        return dtail

    walk((0, 1), "", True)
    # every directory must also be reachable through the soft-tail thread
    thread = []
    pair = (0, 1)
    seen_t = set()
    while pair is not None and pair[0] != NULL_BLOCK:
        if pair in seen_t:
            raise LfsError("tail thread loop at %r" % (pair,))
        seen_t.add(pair)
        thread.append(pair)
        _, nt = _entries(_fetch_pair(img, pair, prog_size))
        pair = tuple(nt) if nt else None
    info["thread_pairs"] = len(thread)
    info["dir_pairs"] = len(visited)
    if set(thread) != set(visited):
        raise LfsError("soft-tail thread covers %d directories, the tree has %d" % (len(thread), len(visited)))
    return files, info
