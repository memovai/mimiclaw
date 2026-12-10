"""software-dependency-audit on the device.

The task audits /root/package-lock.json (559 KB, npm lockfile v3) with an
offline vulnerability database: the Docker image downloads a Trivy DB
(db.zip, 84 MB; trivy.db is a 920 MB BoltDB file) and ships the trivy
binary. Neither fits or runs on the device, so:

* env_files() stages the task's inputs unchanged (package-lock.json,
  README.md) plus the npm part of the task's own Trivy database, converted
  on the host to two text tables (_trivy_npm.export_npm: every advisory of
  every npm:: bucket and every vulnerability record they reference, about
  290 KB + 470 KB). The conversion does not look at the lockfile.
* the luaskill arm ships `npm-audit`, a Lua implementation of Trivy's
  lockfile scan (link resolution, dev-dependency exclusion, npm range
  matching, severity / CVSS / fixed-version / URL rules), which streams the
  lockfile and the tables in 32 KB windows.

Device adaptation: measured on the board, device Lua runs this about 1000x
slower than the host, so one A.audit call (~25 s of device time, most of it
tokenizing the lockfile) hit the 30 s script limit. A.run is the same audit,
resumable: each run budgets itself on the device clock (~20 s), the lockfile
stream stops between tokens and saves its position and the entries read so
far in /spiffs/work/ (cleared by the runner before each run), and the
database scans and the CSV follow in the next run. Nested objects of lockfile
entries (dependencies, engines, ...) and unused fields are skipped without
tokenizing. Offline under DEVICE_SLOWDOWN=1200: 2 runs (18.7 s, 7.8 s),
CSV identical to the one-shot audit.
Second device bench (2026-09-25): the lock run took 23.6 s and every
database run hit the 30 s limit (the device is several times slower there
than the shim assumed, and that phase could not stop). Now: budget 14 s;
the database phase is split into steps that stop between records (package
list, advisories scan, vulnerabilities scan, each keeping only the records
it needs in /spiffs/work/ at a recorded length, then the CSV); a step that
cannot stop starts only if twice its last measured time fits before 22 s.
Lockfile entries are cut out whole in C (balanced-bracket match, checked
against the strings) and read with patterns, falling back to the tokenizer
when that cannot be shown safe (same entries). Offline: 2 runs at
DEVICE_SLOWDOWN=1200, 4-5 at 2500, 6 at 3600, CSV identical each time (also
with runs killed at random points).
"""
import pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from _trivy_npm import export_npm  # noqa: E402

TASK = "software-dependency-audit"
SPEC = dict(roots=["/root/"], out_dirs=[""],
            note="559 KB package-lock.json + npm export of the task's Trivy DB (760 KB text); security_audit.csv; verifier compares rows")
LIBS = ["npm-audit"]


def env_files(task_dir):
    env = pathlib.Path(task_dir) / "environment"
    files = [(p.name, p.read_bytes()) for p in sorted(env.iterdir())
             if p.is_file() and p.name != "Dockerfile"]
    adv, vul = export_npm()
    files.append(("data/trivy-npm/advisories.tsv", adv))
    files.append(("data/trivy-npm/vulns.tsv", vul))
    return files
