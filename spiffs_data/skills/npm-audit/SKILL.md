---
name: npm-audit
description: Offline security audit of an npm package-lock.json against a Trivy vulnerability database exported for npm (text tables on SPIFFS). Reproduces Trivy's lockfile scan - workspace links, dev-dependency exclusion, npm version ranges, severity/CVSS/fixed-version/URL rules - and writes a CSV report.
---

# npm dependency audit (Trivy method, offline)

Trivy cannot run here, so this library does what `trivy fs package-lock.json
--scanners vuln --offline-scan` does, over the npm part of the Trivy DB:

1. **Packages**: the lockfile (v2/v3 `packages`, v1 `dependencies`) is
   streamed in 32 KB windows (it may be larger than one `storage.read`).
   Workspace links (`"link": true`, `resolved: "workspaces/x"`) take the
   target package and everything under it. Name = the entry's `name`, else
   the path after the last `node_modules/`. One package per `name@version`;
   a package is dev only if every occurrence is `dev` - dev packages are
   skipped (Trivy's default).
2. **Advisories**: every npm source in the DB (GitHub Security Advisory npm,
   Node.js Security WG), merged by vulnerability id (later source wins, as
   Trivy's DB iteration does). Affected when the version satisfies
   `VulnerableVersions` (npm range syntax, `||` = or) and no
   `PatchedVersions`/`UnaffectedVersions` range.
3. **Fields**: Severity = the advisory source's vendor severity, else
   GitHub's for GHSA ids, else NVD's, else the record's; CVSS = v3 score
   NVD > GHSA > Red Hat, else `N/A`; Fixed_Version = patched versions joined
   by `", "` (else the `< x` bounds of the vulnerable ranges), else `N/A`;
   Url = `https://avd.aquasec.com/nvd/<cve-id lowercase>` for CVEs,
   `https://github.com/advisories/<id>` for GHSA ids; Title = record title.

## Database files (`/spiffs/data/trivy-npm/`)
- `advisories.tsv`: `pkg <TAB> vuln_id <TAB> source_id <TAB> vulnerable
  <TAB> patched <TAB> unaffected` (lists joined by `|`, `-` = none)
- `vulns.tsv`: `vuln_id <TAB> severity <TAB> vendor severities
  (src:0-4,...) <TAB> cvss v3 (src:score,...) <TAB> title`

## Library
- `local A = skill.load("npm-audit")`
- `A.run(opts)` -> status: the whole task, **resumable** for the 30 s script
  limit (on the device the lockfile and the database scans take longer than
  one run). Each run budgets itself on the device clock (pass `t_start =
  timer.now_ms()` taken at the top of the script; `budget_ms` default 14000),
  stops between lockfile tokens and between database records, saves its
  position in `/spiffs/work/npm-audit_state.json` (and what it kept in
  `/spiffs/work/npm-audit_*.tsv`) and returns `{done, phase, runs, ms, ...}`
  (`phase`: lock, prep, adv, vul, out, done). **Run the same script again
  until it returns `done = true`** (2 to about 6 runs, depending on the
  device's speed); the CSV is written in the last run, and the result then
  has the summary of `A.audit`. Same opts as `A.audit`; `restart = true`
  starts over.
- `A.audit(opts)` -> `rows, stats`: the whole task in one call (no time
  budget). `opts.lock` (default `/spiffs/package-lock.json`), `opts.db`
  (default `/spiffs/data/trivy-npm`), `opts.severities` (default
  `{"HIGH","CRITICAL"}`), `opts.out` (default `/spiffs/security_audit.csv`,
  columns `Package,Version,CVE_ID,Severity,CVSS_Score,Fixed_Version,Title,Url`,
  CSV-quoted), `opts.include_dev`. `stats` has package counts and findings
  by severity.
- `A.scan(opts)` -> all findings (every severity), stats.
- `A.read_lock(path, opts)` -> `{ {name, version, dev}, ... }`, stats.
- `A.satisfies(version, range)`, `A.is_vulnerable(version, vulnerable,
  patched, unaffected)`, `A.compare(a, b)` (parsed versions),
  `A.parse_version(s)` - npm semver.
- `A.to_csv(findings, columns)`, `A.json_stream(path, on, opts)` (streaming
  JSON events, resumable), `A.each_line(path, f)`, `A.scan_lines(path,
  offset, f, stop)` (lines from a byte offset; returns where it stopped).

## Example (one script, run repeatedly until done)
```lua
local t_start = timer.now_ms()
local A = skill.load("npm-audit")
return A.run({ t_start = t_start, lock = "/spiffs/package-lock.json",
               out = "/spiffs/security_audit.csv" })
```
Set `timeout_ms = 30000` on `lua_run_script`.

## Origin
packaged
