"""Minimal read-only reader for bbolt (BoltDB) files, enough to walk the
Trivy vulnerability database (trivy.db). Pages are read with mmap."""
import mmap
import struct

BRANCH, LEAF, META = 0x01, 0x02, 0x04
BUCKET_LEAF = 0x01
PAGE_HDR = 16


class Bolt:
    def __init__(self, path):
        self.f = open(path, "rb")
        self.m = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)
        metas = []
        # both meta pages; page size is in the meta itself (read page 0 at offset 0)
        for off in (0, None):
            if off is None:
                off = self._psize0
            magic, version, psize, flags, root, seq, freelist, pgid, txid = struct.unpack_from(
                "<IIII QQ QQQ", self.m, off + PAGE_HDR)
            if off == 0:
                self._psize0 = psize
            if magic == 0xED0CDAED:
                metas.append((txid, psize, root))
        txid, self.psize, self.root = max(metas)

    def _page(self, pgid):
        return pgid * self.psize

    def _iter_page(self, buf, base):
        """Yield (key, value, flags) from the tree rooted at the page at offset base in buf."""
        pid, flags, count, overflow = struct.unpack_from("<QHHI", buf, base)
        if flags & LEAF:
            for i in range(count):
                e = base + PAGE_HDR + i * 16
                fl, pos, ks, vs = struct.unpack_from("<IIII", buf, e)
                k = bytes(buf[e + pos:e + pos + ks])
                v = bytes(buf[e + pos + ks:e + pos + ks + vs])
                yield k, v, fl
        elif flags & BRANCH:
            for i in range(count):
                e = base + PAGE_HDR + i * 16
                pos, ks, child = struct.unpack_from("<IIQ", buf, e)
                yield from self._iter_page(self.m, self._page(child))
        else:
            raise ValueError(f"unexpected page flags {flags:#x}")

    def items(self, bucket_value=None):
        """Iterate a bucket: None = root bucket, else the raw bucket value."""
        if bucket_value is None:
            yield from self._iter_page(self.m, self._page(self.root))
            return
        root, _seq = struct.unpack_from("<QQ", bucket_value, 0)
        if root == 0:     # inline bucket: a page follows the header in the value
            yield from self._iter_page(bucket_value, 16)
        else:
            yield from self._iter_page(self.m, self._page(root))

    def bucket(self, parent_value, name):
        for k, v, fl in self.items(parent_value):
            if k == name and fl & BUCKET_LEAF:
                return v
        return None
