"""Export the npm part of a Trivy vulnerability database (trivy.db, BoltDB)
as two tab-separated text files a microcontroller can stream.

advisories.tsv  pkg  vuln_id  source_id  vulnerable  patched  unaffected
                (every advisory of every "npm::*" bucket; lists joined by
                "|", "-" when absent; lines grouped by package, buckets in
                the database's key order, as Trivy iterates them)
vulns.tsv       vuln_id  severity  vendor_severity  cvss_v3  title
                (every vulnerability record an npm advisory refers to;
                vendor_severity "src:level,..." with levels 0-4, cvss_v3
                "src:score,...", "-" when absent)

This is a format conversion of the task's own offline database: nothing is
selected by the lockfile under audit."""
import json
import os
import pathlib
import subprocess
import zipfile

from .boltdb import Bolt

URL = "https://huggingface.co/datasets/zodi1121/skillbench-software-db/resolve/main/db.zip"
CACHE = pathlib.Path.home() / ".cache" / "sb-trivy"


def trivy_db():
    db = CACHE / "x" / "db" / "trivy.db"
    if not db.exists():
        CACHE.mkdir(parents=True, exist_ok=True)
        z = CACHE / "db.zip"
        for _ in range(40):
            if z.exists() and z.stat().st_size >= 84027328:
                break
            subprocess.run(["curl", "-sL", "--retry", "3", "-C", "-", "-o", str(z), URL])
        with zipfile.ZipFile(z) as zf:
            zf.extractall(CACHE / "x")
    return db


def _clean(s):
    return (s or "").replace("\t", "\\t").replace("\r", "").replace("\n", "\\n")


def export_npm(out_dir=None):
    out_dir = pathlib.Path(out_dir or (CACHE / "npm-export"))
    adv_p, vul_p = out_dir / "advisories.tsv", out_dir / "vulns.tsv"
    if adv_p.exists() and vul_p.exists():
        return adv_p.read_bytes(), vul_p.read_bytes()
    out_dir.mkdir(parents=True, exist_ok=True)
    b = Bolt(str(trivy_db()))
    top = {k: v for k, v, fl in b.items()}
    sources = {}
    for k, v, fl in b.items(top[b"data-source"]):
        try:
            sources[k] = json.loads(v).get("ID", "")
        except Exception:
            pass
    rows = {}            # pkg -> list of lines, bucket order preserved
    ids = set()
    for bname in sorted(k for k in top if k.startswith(b"npm::")):
        src = sources.get(bname, "")
        for pkg, pv, fl in b.items(top[bname]):
            if not fl & 1:
                continue
            for vid, av, _ in b.items(pv):
                if not av:
                    continue
                a = json.loads(av)
                def lst(key):
                    x = a.get(key)
                    return "|".join(x) if x else "-"
                name, v = pkg.decode(), vid.decode()
                rows.setdefault(name, []).append("\t".join([name, v, src, lst("VulnerableVersions"),
                                                            lst("PatchedVersions"), lst("UnaffectedVersions")]))
                ids.add(v)
    with adv_p.open("w") as f:
        for name in sorted(rows):
            for line in rows[name]:
                f.write(line + "\n")
    lines = []
    for vid, vv, _ in b.items(top[b"vulnerability"]):
        v = vid.decode()
        if v not in ids:
            continue
        d = json.loads(vv)
        vendor = ",".join(f"{k}:{n}" for k, n in sorted((d.get("VendorSeverity") or {}).items())) or "-"
        cvss = ",".join(f"{k}:{json.dumps(c['V3Score'])}" for k, c in sorted((d.get("CVSS") or {}).items())
                        if c.get("V3Score") is not None) or "-"
        lines.append("\t".join([v, d.get("Severity") or "-", vendor, cvss, _clean(d.get("Title"))]))
    with vul_p.open("w") as f:
        for line in sorted(lines):
            f.write(line + "\n")
    return adv_p.read_bytes(), vul_p.read_bytes()
