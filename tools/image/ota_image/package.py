# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Open an OTA package (folder or ZIP) and validate every entry against its manifest."""
import hashlib
import json
import os
import re
import zipfile

from .errors import Refusal
from . import fmt

_MD5_RE = re.compile(r"^[0-9a-fA-F]{32}$")


class Entry:
    def __init__(self, name, size, md5, mode, addr, path):
        self.name, self.size, self.md5, self.mode, self.addr, self.path = name, size, md5.lower(), mode, addr, path
        self.data = None

    def addresses(self):
        """Absolute addresses of a burn-mode 2 entry (comma separated, decimal or 0x hex)."""
        out = []
        for part in self.addr.split(","):
            part = part.strip()
            try:
                out.append(int(part, 0))
            except ValueError:
                raise Refusal("E-ADDR", "entry %s: burn address %r is not a number" % (self.name, self.addr))
        if not out:
            raise Refusal("E-ADDR", "entry %s: burn mode 2 without an address" % self.name)
        return out


def _check_path(entry_name, path):
    parts = path.split("/")
    if not path or path.startswith("/") or "\\" in path or any(p in ("", ".", "..") for p in parts):
        raise Refusal("E-ENTRY-NAME", "entry %s: file-system path %r is not a clean relative path" % (entry_name, path))


def parse_manifest(raw):
    try:
        doc = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as e:
        raise Refusal("E-MANIFEST", "manifest is not valid JSON: %s" % e)
    if not isinstance(doc, list) or not doc:
        raise Refusal("E-MANIFEST", "manifest must be a non-empty JSON list of entries")
    entries, names, paths = [], set(), set()
    for i, e in enumerate(doc):
        if not isinstance(e, dict):
            raise Refusal("E-MANIFEST", "manifest item %d is not an object" % i)
        for k, typ in ((fmt.KEY_NAME, str), (fmt.KEY_SIZE, int), (fmt.KEY_MD5, str),
                       (fmt.KEY_MODE, int), (fmt.KEY_ADDR, str), (fmt.KEY_PATH, str)):
            if k not in e or isinstance(e[k], bool) or not isinstance(e[k], typ):
                raise Refusal("E-MANIFEST", "manifest item %d: key %s missing or not a %s" % (i, k, typ.__name__))
        name = e[fmt.KEY_NAME]
        if not name or "/" in name or "\\" in name or name in (".", "..") or "\x00" in name:
            raise Refusal("E-ENTRY-NAME", "entry name %r is not a plain file name" % name)
        if name in names:
            raise Refusal("E-MANIFEST", "entry name %s appears twice in the manifest" % name)
        names.add(name)
        if e[fmt.KEY_SIZE] < 0 or not _MD5_RE.match(e[fmt.KEY_MD5]):
            raise Refusal("E-MANIFEST", "entry %s: bad size or md5 field" % name)
        mode = e[fmt.KEY_MODE]
        if mode not in (fmt.MODE_TABLE, fmt.MODE_ABSOLUTE, fmt.MODE_FILESYSTEM):
            raise Refusal("E-BURNMODE", "entry %s: burn mode %r is not one of 1, 2, 3" % (name, mode))
        if mode == fmt.MODE_TABLE and e[fmt.KEY_ADDR] != fmt.ADDR_TABLE:
            raise Refusal("E-BURNMODE", "entry %s: burn mode 1 with address field %r (only %r is understood)"
                          % (name, e[fmt.KEY_ADDR], fmt.ADDR_TABLE))
        if mode == fmt.MODE_FILESYSTEM:
            if e[fmt.KEY_ADDR] != fmt.ADDR_FILESYSTEM:
                raise Refusal("E-BURNMODE", "entry %s: burn mode 3 with address field %r (only %r is understood)"
                              % (name, e[fmt.KEY_ADDR], fmt.ADDR_FILESYSTEM))
            _check_path(name, e[fmt.KEY_PATH])
            if e[fmt.KEY_PATH] in paths:
                raise Refusal("E-MANIFEST", "file-system path %s appears twice" % e[fmt.KEY_PATH])
            paths.add(e[fmt.KEY_PATH])
        ent = Entry(name, e[fmt.KEY_SIZE], e[fmt.KEY_MD5], mode, e[fmt.KEY_ADDR], e[fmt.KEY_PATH])
        if mode == fmt.MODE_ABSOLUTE:
            ent.addresses()
        entries.append(ent)
    return entries


class Package:
    """A package opened read-only.  `label` is the base name only (no directories are recorded)."""

    def __init__(self, path):
        self.label = os.path.basename(os.path.normpath(path))
        self._zip = None
        self._prefix = ""
        self._dir = None
        if os.path.isdir(path):
            self.kind = "dir"
            self._dir = path
            mp = os.path.join(path, fmt.MANIFEST_NAME)
            if not os.path.isfile(mp):
                raise Refusal("E-MANIFEST", "package folder has no %s" % fmt.MANIFEST_NAME)
            with open(mp, "rb") as f:
                raw = f.read()
        elif os.path.isfile(path) and zipfile.is_zipfile(path):
            self.kind = "zip"
            self._zip = zipfile.ZipFile(path)
            hits = [n for n in self._zip.namelist() if n == fmt.MANIFEST_NAME or n.endswith("/" + fmt.MANIFEST_NAME)]
            if len(hits) != 1:
                raise Refusal("E-MANIFEST", "ZIP holds %d manifests named %s (need exactly one)" % (len(hits), fmt.MANIFEST_NAME))
            self._prefix = hits[0][:-len(fmt.MANIFEST_NAME)]
            raw = self._zip.read(hits[0])
        else:
            raise Refusal("E-MANIFEST", "package must be a folder or a ZIP file")
        self.manifest_sha256 = hashlib.sha256(raw).hexdigest()
        self.entries = parse_manifest(raw)
        self.by_name = {e.name: e for e in self.entries}

    def close(self):
        if self._zip:
            self._zip.close()

    def load(self, entry):
        """Read one entry and check it against the manifest (size first, then md5)."""
        if self.kind == "dir":
            p = os.path.join(self._dir, entry.name)
            if not os.path.isfile(p):
                raise Refusal("E-ENTRY-MISSING", "entry %s is listed in the manifest but is not in the package" % entry.name)
            size = os.path.getsize(p)
            self._check_size(entry, size)
            with open(p, "rb") as f:
                data = f.read()
        else:
            try:
                info = self._zip.getinfo(self._prefix + entry.name)
            except KeyError:
                raise Refusal("E-ENTRY-MISSING", "entry %s is listed in the manifest but is not in the package" % entry.name)
            self._check_size(entry, info.file_size)
            data = self._zip.read(info)
        self._check_size(entry, len(data))
        got = hashlib.md5(data).hexdigest()
        if got != entry.md5:
            raise Refusal("E-MD5", "entry %s: md5 %s does not match the manifest md5 %s" % (entry.name, got, entry.md5))
        entry.data = data
        return data

    @staticmethod
    def _check_size(entry, size):
        if size < entry.size:
            raise Refusal("E-SIZE-SHORT", "entry %s is truncated: %d bytes present, the manifest says %d" % (entry.name, size, entry.size))
        if size > entry.size:
            raise Refusal("E-SIZE-LONG", "entry %s is longer than the manifest says: %d bytes present, the manifest says %d" % (entry.name, size, entry.size))

    def load_all(self):
        for e in self.entries:
            self.load(e)

    def filesystem_signature(self):
        """What the NAND file system must hold: (path, size, md5) of every burn-mode 3 entry."""
        return sorted((e.path, e.size, e.md5) for e in self.entries if e.mode == fmt.MODE_FILESYSTEM)
