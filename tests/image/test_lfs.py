# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 the io-qemu authors
"""Tests of the littlefs writer and reader (synthetic data only)."""
import os
import random
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools", "image"))
from ota_image import lfs  # noqa: E402


class RoundTrip(unittest.TestCase):
    def check(self, files, bs, bc, ps):
        img = lfs.build_image(files, bs, bc, ps)
        self.assertEqual(len(img), bs * bc)
        got, info = lfs.read_tree(img, bs, ps, bc)
        self.assertEqual(got, files)
        self.assertEqual(info["thread_pairs"], info["dir_pairs"])
        return img

    def test_sizes_around_block_edges_small_geometry(self):
        rnd = random.Random(7)
        bs, ps = 4096, 512
        edges = [0, 1, 7, bs - 8, bs - 4, bs - 3, bs, bs + 1, 2 * bs - 12, 2 * bs, 3 * bs + 5, 9 * bs + 100]
        files = {"f%02d" % i: rnd.randbytes(n) for i, n in enumerate(edges)}
        files["d/g"] = rnd.randbytes(5000)
        files["d/e/h"] = b"x"
        self.check(files, bs, 128, ps)

    def test_large_block_geometry(self):
        rnd = random.Random(8)
        bs, ps = 131072, 2048
        files = {"a.bin": rnd.randbytes(775548), "o/b.bin": rnd.randbytes(5616), "o/p/c": rnd.randbytes(3 * bs)}
        self.check(files, bs, 24, ps)

    def test_deterministic(self):
        files = {"a": b"abc" * 3000, "d/b": b"z"}
        self.assertEqual(lfs.build_image(files, 4096, 32, 512), lfs.build_image(files, 4096, 32, 512))

    def test_full_image_is_refused(self):
        with self.assertRaises(lfs.LfsError):
            lfs.build_image({"a": bytes(10 * 4096)}, 4096, 8, 512)

    def test_bad_paths_are_refused(self):
        for bad in ("", "/a", "a//b", "a/../b", "./a"):
            with self.assertRaises(lfs.LfsError, msg=bad):
                lfs.build_image({bad: b"x"}, 4096, 16, 512)

    def test_reader_rejects_a_flipped_data_byte_in_metadata(self):
        img = bytearray(self.check({"a": b"hello" * 100}, 4096, 16, 512))
        img[40] ^= 1          # inside the first commit of the root pair
        with self.assertRaises(lfs.LfsError):
            lfs.read_tree(bytes(img), 4096, 512, 16)

    def test_reader_rejects_a_broken_skip_pointer(self):
        rnd = random.Random(3)
        img = bytearray(lfs.build_image({"a": rnd.randbytes(4096 * 6)}, 4096, 32, 512))
        # the root pair uses blocks 0 and 1; file block index n sits at physical block 2 + n and, for n >= 1, begins with pointers
        img[4 * 4096] ^= 0x40
        with self.assertRaises(lfs.LfsError):
            lfs.read_tree(bytes(img), 4096, 512, 32)

    def test_capacity_formula(self):
        bs = 4096
        self.assertEqual(lfs.ctz_block_capacity(0, bs), bs)
        self.assertEqual(lfs.ctz_block_capacity(1, bs), bs - 4)
        self.assertEqual(lfs.ctz_block_capacity(2, bs), bs - 8)
        self.assertEqual(lfs.ctz_block_capacity(4, bs), bs - 12)


@unittest.skipUnless(os.environ.get("OTAIMAGE_LFS_SRC"), "set OTAIMAGE_LFS_SRC to a littlefs source folder to run the reference-implementation check")
class ReferenceImplementation(unittest.TestCase):
    """Mount the writer's image with the upstream C implementation (compiled here) and compare every file."""

    HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "lfs.h"
static uint8_t *disk; static size_t dl;
static int rd(const struct lfs_config*c, lfs_block_t b, lfs_off_t o, void*buf, lfs_size_t n){ if((size_t)b*c->block_size+o+n>dl) return LFS_ERR_IO; memcpy(buf,disk+(size_t)b*c->block_size+o,n); return 0;}
static int pr(const struct lfs_config*c, lfs_block_t b, lfs_off_t o, const void*buf, lfs_size_t n){ memcpy(disk+(size_t)b*c->block_size+o,buf,n); return 0;}
static int er(const struct lfs_config*c, lfs_block_t b){ memset(disk+(size_t)b*c->block_size,0xff,c->block_size); return 0;}
static int sy(const struct lfs_config*c){(void)c;return 0;}
static uint8_t rb[8192], pb[8192], la[32];
static lfs_t lfs; static const char*outd;
static void mkd(const char*p){ char t[1024]; snprintf(t,sizeof t,"%s",p); for(char*q=t+1;*q;q++) if(*q=='/'){*q=0; mkdir(t,0755); *q='/';} mkdir(t,0755);}
static int walk(const char*path){
  lfs_dir_t d; if(lfs_dir_open(&lfs,&d,path)<0) return 1; struct lfs_info i; int rc=0;
  while(lfs_dir_read(&lfs,&d,&i)>0){ if(i.name[0]=='.') continue;
    char p[1024]; snprintf(p,sizeof p,"%s%s%s",path,strcmp(path,"/")?"/":"",i.name);
    if(i.type==LFS_TYPE_DIR){ rc|=walk(p);} else { lfs_file_t f; if(lfs_file_open(&lfs,&f,p,LFS_O_RDONLY)<0){rc=1;continue;}
      char o[2048]; snprintf(o,sizeof o,"%s%s",outd,p); char od[2048]; snprintf(od,sizeof od,"%s",o); *strrchr(od,'/')=0; mkd(od);
      FILE*fo=fopen(o,"wb"); uint8_t buf[4096]; lfs_ssize_t n; while((n=lfs_file_read(&lfs,&f,buf,sizeof buf))>0) fwrite(buf,1,n,fo); fclose(fo); lfs_file_close(&lfs,&f);} }
  lfs_dir_close(&lfs,&d); return rc; }
int main(int argc,char**argv){ FILE*f=fopen(argv[1],"rb"); fseek(f,0,SEEK_END); dl=ftell(f); fseek(f,0,SEEK_SET); disk=malloc(dl); if(fread(disk,1,dl,f)!=dl) return 9; fclose(f);
  outd=argv[2]; unsigned bs=strtoul(argv[3],0,0), bc=strtoul(argv[4],0,0), ps=strtoul(argv[5],0,0);
  struct lfs_config cfg={.read=rd,.prog=pr,.erase=er,.sync=sy,.read_size=ps,.prog_size=ps,.block_size=bs,.block_count=bc,.block_cycles=200,.cache_size=ps,.lookahead_size=32,.read_buffer=rb,.prog_buffer=pb,.lookahead_buffer=la};
  if(lfs_mount(&lfs,&cfg)<0) return 1;
  if(argc>6){ lfs_file_t g; if(lfs_file_open(&lfs,&g,"/appended.bin",LFS_O_WRONLY|LFS_O_CREAT|LFS_O_TRUNC)<0) return 2;
    static uint8_t b[4096]; for(int i=0;i<atoi(argv[6]);i++){ memset(b,i,sizeof b); if(lfs_file_write(&lfs,&g,b,sizeof b)<0) return 3; } lfs_file_close(&lfs,&g);
    lfs_unmount(&lfs); if(lfs_mount(&lfs,&cfg)<0) return 4; }
  int rc=walk("/"); lfs_unmount(&lfs); return rc; }
'''

    def test_upstream_mount_read_and_append(self):
        src = os.environ["OTAIMAGE_LFS_SRC"]
        cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            self.skipTest("no C compiler")
        tmp = tempfile.mkdtemp()
        try:
            c = os.path.join(tmp, "h.c")
            with open(c, "w") as f:
                f.write(self.HARNESS)
            exe = os.path.join(tmp, "h")
            r = subprocess.run([cc, "-O1", "-I", src, "-o", exe, c, os.path.join(src, "lfs.c"), os.path.join(src, "lfs_util.c")],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[:500])
            rnd = random.Random(11)
            bs, bc, ps = 8192, 96, 2048
            files = {"a.bin": rnd.randbytes(20000), "o/b": rnd.randbytes(1), "o/p/c": rnd.randbytes(3 * bs + 9), "e": b""}
            img = os.path.join(tmp, "i.img")
            with open(img, "wb") as f:
                f.write(lfs.build_image(files, bs, bc, ps))
            for extra in ([], ["20"]):
                out = os.path.join(tmp, "o%d" % len(extra))
                os.makedirs(out)
                r = subprocess.run([exe, img, out, str(bs), str(bc), str(ps)] + extra, capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stderr)
                got = {}
                for root, _, fs in os.walk(out):
                    for n in fs:
                        p = os.path.join(root, n)
                        with open(p, "rb") as f:
                            got[os.path.relpath(p, out)] = f.read()
                got.pop("appended.bin", None)
                self.assertEqual(got, files)
        finally:
            shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
