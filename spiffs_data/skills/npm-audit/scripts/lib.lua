-- npm-audit: offline vulnerability audit of an npm package-lock.json against
-- a Trivy vulnerability database exported for the npm ecosystem, following
-- Trivy's `fs` scan of a lockfile:
--   * lockfile v1/v2/v3 read as a stream (the file may exceed 256 KB);
--     workspace links resolved (the link path takes the target package);
--     packages keyed name@version, dev-only packages skipped (Trivy's
--     default, no --include-dev-deps);
--   * advisories: every npm source of the DB (GitHub Security Advisory npm,
--     Node.js Security WG), merged by id; a version is affected when it
--     matches VulnerableVersions and no Patched/Unaffected version range
--     (npm range syntax: comparators, x-ranges, ~, ^, hyphen ranges, ||);
--   * Severity: the advisory source's vendor severity, else GitHub's for a
--     GHSA id, else NVD's, else the record's; CVSS NVD v3 > GHSA v3 > Red Hat v3;
--     Fixed_Version: patched versions joined by ", " (else the upper bounds
--     "< x" of the vulnerable ranges); PrimaryURL from the identifier.
-- Database files (text, one record per line, tab separated, see SKILL.md):
--   <db>/advisories.tsv  pkg, vuln id, source id, vulnerable, patched, unaffected
--   <db>/vulns.tsv       vuln id, severity, vendor severities, cvss, title
local M = {}

local fmt, concat, floor = string.format, table.concat, math.floor
local WINDOW = 32 * 1024

-- ---------------------------------------------------------------- lines
-- M.scan_lines(path, offset, f, stop): stream a text file in windows from
-- byte `offset` (0 or a line start); f(line) per line. With stop (checked
-- before each line), returns the byte offset of the first line not yet
-- passed to f when stop() is true, or nil at the end of the file.
local function scan_lines(path, off, f, stop)
  local base, rest = off or 0, ""      -- base: file offset of rest's first byte
  off = base
  while true do
    local chunk = storage.read(path, off, WINDOW)
    if not chunk or chunk == "" then break end
    off = off + #chunk
    local s = rest .. chunk
    local pos = 1
    while true do
      local nl = s:find("\n", pos, true)
      if not nl then break end
      if stop and stop() then return base + pos - 1 end
      f(s:sub(pos, nl - 1))
      pos = nl + 1
    end
    base = base + pos - 1
    rest = s:sub(pos)
  end
  if rest ~= "" then
    if stop and stop() then return base end
    f(rest)
  end
  return nil
end
M.scan_lines = scan_lines

-- M.each_line(path, f): stream a text file in windows; f(line) per line.
function M.each_line(path, f) scan_lines(path, 0, f) end

local function split_tab(line)
  local out, pos = {}, 1
  while true do
    local t = line:find("\t", pos, true)
    if not t then out[#out + 1] = line:sub(pos); break end
    out[#out + 1] = line:sub(pos, t - 1)
    pos = t + 1
  end
  return out
end
M.split_tab = split_tab

-- ---------------------------------------------------------------- JSON stream
-- A streaming JSON tokenizer over storage windows. M.json_stream(path, on)
-- calls on(event, value, path_stack) with events "key" (object key),
-- "value" (scalar), "open" / "close" (object or array). The stack holds the
-- keys (or array indices) leading to the current container.
local function unescape(s)
  if not s:find("\\", 1, true) then return s end
  return (s:gsub("\\(u?)(%x?%x?%x?%x?)", function(u, hex)
    if u == "u" and #hex == 4 then
      local cp = tonumber(hex, 16)
      if cp < 128 then return string.char(cp) end
      return "?"
    end
    return nil
  end):gsub("\\(.)", { n = "\n", t = "\t", r = "\r", b = "\b", f = "\f", ["\\"] = "\\", ['"'] = '"', ["/"] = "/" }))
end

-- on("open", ...) may return "skip": the container is then passed over
-- (brackets matched, strings respected) without events; or "raw": then
-- on("raw", text, keys, depth) gets the container's whole text instead of
-- its events when it can be cut out in one piece (see span_end) and returns
-- true when it took it; otherwise the container is tokenized as usual.
-- on("key", ...) may return "skip": the key's value (scalar or container) is
-- passed over. opts (optional):
--   state = a table returned by an earlier stopped call, to continue it;
--   stop  = function, checked between tokens; when it returns true the
--           stream stops and json_stream returns "stopped", state
--           ({offset, stack, expect_key}: where the next token starts).
-- Returns "done" at the end of the file.
local sbyte = string.byte
-- The end of the container that opens at s[i], found in C: the balanced
-- span of its bracket is the container when, with its (escape-free)
-- strings removed, it is still exactly balanced (so no string held a
-- bracket or a stray quote). nil when that cannot be shown (escapes, or the
-- container runs past the end of s): the caller then tokenizes it.
local BAL = { [123] = "^%b{}", [91] = "^%b[]" }
local function span_end(s, i)
  local pat = BAL[sbyte(s, i)]
  local _, e = s:find(pat, i)
  if not e then return nil end
  local span = s:sub(i, e)
  if span:find("\\", 1, true) then return nil end
  local clean = span:gsub('"[^"]*"', "")
  if clean:find('"', 1, true) or not clean:find(pat .. "$") then return nil end
  return e
end
M.span_end = span_end

function M.json_stream(path, on, opts)
  opts = opts or {}
  local total = storage.size(path)
  local st0 = opts.state
  local off = st0 and st0.offset or 0
  local buf, pos = "", 1
  local eof = false
  local function fill()
    if eof then return false end
    local chunk = storage.read(path, off, WINDOW)
    if not chunk or chunk == "" then eof = true; return false end
    off = off + #chunk
    buf = buf:sub(pos) .. chunk
    pos = 1
    if off >= total then eof = true end
    return true
  end
  fill()
  local stack = {}          -- containers: {kind = "o"|"a", key = <current key or index>}
  local keys = {}           -- path of keys for the callback
  local expect_key = false
  if st0 then
    for i, e in ipairs(st0.stack) do stack[i] = { kind = e[1], key = e[2] }; keys[i] = e[2] end
    expect_key = st0.expect_key
  end
  local stop = opts.stop
  local tick = 0
  local function set_key(k)
    local top = stack[#stack]
    top.key = k
    keys[#stack] = k
  end
  -- pass over the container that opens at pos
  local function skip_container()
    local e = span_end(buf, pos)
    if e then pos = e + 1; return end
    local depth = 0
    while true do
      local e = buf:find('[%[%]{}"]', pos)
      while not e do
        pos = #buf + 1
        if not fill() then error("npm-audit: unterminated container in " .. path) end
        e = buf:find('[%[%]{}"]', pos)
      end
      local ch = sbyte(buf, e)
      if ch == 34 then                      -- a string: to its closing (unescaped) quote
        pos = e + 1
        while true do
          local q = buf:find('"', pos, true)
          if not q then
            if not fill() then error("npm-audit: unterminated string in " .. path) end
          else
            local k = q - 1                   -- an odd run of backslashes escapes the quote
            while k >= pos and sbyte(buf, k) == 92 do k = k - 1 end
            if (q - 1 - k) % 2 == 0 then pos = q + 1; break end
            pos = q + 1
          end
        end
      elseif ch == 123 or ch == 91 then depth = depth + 1; pos = e + 1
      else
        depth = depth - 1; pos = e + 1
        if depth == 0 then return end
      end
    end
  end
  -- pass over the string that starts (with its quote) at pos
  local function skip_string()
    local _, q = buf:find('^"[^"\\]*"', pos)   -- an escape-free string in the buffer
    if q then pos = q + 1; return end
    pos = pos + 1
    while true do
      local q = buf:find('"', pos, true)
      if not q then
        pos = #buf + 1
        if not fill() then error("npm-audit: unterminated string in " .. path) end
      else
        local k = q - 1
        while k >= 1 and sbyte(buf, k) == 92 do k = k - 1 end
        pos = q + 1
        if (q - 1 - k) % 2 == 0 then return end
      end
    end
  end
  local function skip_value()
    local s = buf:find("[^%s:]", pos)
    while not s do
      if not fill() then return end
      s = buf:find("[^%s:]", pos)
    end
    pos = s
    local ch = sbyte(buf, pos)
    if ch == 123 or ch == 91 then skip_container()
    elseif ch == 34 then skip_string()
    else
      local e = buf:find("[%s,%]}]", pos)
      while not e and fill() do e = buf:find("[%s,%]}]", pos) end
      pos = e or (#buf + 1)
    end
  end
  while true do
    if stop then
      tick = tick + 1
      if tick >= 64 then
        tick = 0
        if stop() then
          local sv = {}
          for i, e in ipairs(stack) do sv[i] = { e.kind, e.key } end
          return "stopped", { offset = off - (#buf - pos + 1), stack = sv, expect_key = expect_key }
        end
      end
    end
    -- skip whitespace, commas, colons
    local s = buf:find("[^%s,:]", pos)
    while not s do
      if not fill() then return "done" end
      s = buf:find("[^%s,:]", pos)
    end
    pos = s
    local c = buf:sub(pos, pos)
    local top = stack[#stack]
    if c == "{" or c == "[" then
      if top and top.kind == "a" then top.key = top.key + 1; keys[#stack] = top.key end
      local r = on("open", c, keys, #stack)
      if r == "raw" then                     -- the callback takes the container's text
        local e = span_end(buf, pos)
        if e and on("raw", buf:sub(pos, e), keys, #stack) then pos = e + 1; r = "skipped"
        else r = nil end                     -- not shown whole, or refused: tokenize it
      end
      if r == "skip" or r == "skipped" then
        if r == "skip" then skip_container() end
        expect_key = top and top.kind == "o" or false
      else
        stack[#stack + 1] = { kind = (c == "{") and "o" or "a", key = (c == "[") and 0 or nil }
        expect_key = (c == "{")
        pos = pos + 1
      end
    elseif c == "}" or c == "]" then
      stack[#stack] = nil
      keys[#stack + 1] = nil
      on("close", c, keys, #stack)
      pos = pos + 1
      expect_key = stack[#stack] and stack[#stack].kind == "o" or false
    elseif c == '"' then
      local _, q, str = buf:find('^"([^"\\]*)"', pos)   -- an escape-free string in the buffer
      if q then pos = q
      else
        local j = pos + 1
        local e
        while true do
          e = buf:find('["\\]', j)
          while not e do
            local base = pos
            if not fill() then error("npm-audit: unterminated string in " .. path) end
            j = j - base + 1
            pos = 1
            e = buf:find('["\\]', j)
          end
          if buf:sub(e, e) == "\\" then
            if e + 1 > #buf then
              local base = pos
              fill(); e = e - base + 1; pos = 1
            end
            j = e + 2
          else break end
        end
        str = unescape(buf:sub(pos + 1, e - 1))
        pos = e
      end
      pos = pos + 1
      if expect_key and top and top.kind == "o" then
        set_key(str)
        if on("key", str, keys, #stack) == "skip" then
          skip_value()
          expect_key = true
        else
          expect_key = false
        end
      else
        if top and top.kind == "a" then top.key = top.key + 1; keys[#stack] = top.key end
        on("value", str, keys, #stack)
        expect_key = top and top.kind == "o"
      end
    else
      -- number, true, false, null
      local e = buf:find("[%s,%]}]", pos)
      while not e and not eof do
        local base = pos
        fill(); e = buf:find("[%s,%]}]", 1)
        if not e and eof then e = #buf + 1 end
        base = nil
      end
      e = e or (#buf + 1)
      local tok = buf:sub(pos, e - 1)
      local v
      if tok == "true" then v = true elseif tok == "false" then v = false elseif tok == "null" then v = nil
      else v = tonumber(tok) end
      pos = e
      if top and top.kind == "a" then top.key = top.key + 1; keys[#stack] = top.key end
      on("value", v, keys, #stack)
      expect_key = top and top.kind == "o"
    end
    if pos > WINDOW and pos > #buf // 2 then buf = buf:sub(pos); pos = 1 end
  end
end

-- ---------------------------------------------------------------- lockfile
local function name_from_path(p)
  local last
  local s = 1
  while true do
    local i, j = p:find("node_modules/", s, true)
    if not i then break end
    last = j; s = j + 1
  end
  if last then return p:sub(last + 1) end
  return p
end
M.name_from_path = name_from_path

-- The lockfile is read in two parts: a collector (the stream callback) that
-- keeps, per entry, only the fields Trivy uses (version, name, dev, link,
-- resolved), and lock_finish, which resolves workspace links and builds the
-- package list. Containers that cannot hold those fields (an entry's nested
-- objects such as dependencies or engines, and top-level sections other than
-- "packages" and a v1 "dependencies" tree) are skipped without tokenizing.
-- C (the collector's state) = {lockver, cur, curpath, nentries, v1deps} can
-- be saved between runs; closed entries go to `sink(path, entry)`.
local WANT = { version = true, name = true, resolved = true, dev = true, link = true }
-- the fields of one entry from its text (as M.json_stream cut it out, see
-- span_end: no escapes, balanced), with the tokenizer's semantics: a string,
-- number, true / false or null (nil) for version / name / resolved, a
-- boolean (value == true) for dev / link, later keys overriding earlier
-- ones, container values ignored. nil when the text is not in that form.
local function set_field(e, k, v)
  if k == "version" or k == "name" or k == "resolved" then e[k] = v
  elseif k == "dev" or k == "link" then e[k] = (v == true) end
end
local function entry_fields(t)
  local e, i, n = {}, 2, #t
  if t:find("^%s*}%s*$", 2) then return e end
  while true do
    local _, j, k = t:find('^%s*"([^"]*)"%s*:%s*', i)
    if not j then return nil end
    i = j + 1
    local b = sbyte(t, i)
    if b == 34 then
      local _, q, v = t:find('^"([^"]*)"', i)
      if not q then return nil end
      if WANT[k] then set_field(e, k, v) end
      i = q + 1
    elseif b == 123 or b == 91 then
      local q = span_end(t, i)
      if not q then return nil end
      i = q + 1
    else
      local _, q, tok = t:find("^([^%s,%]}]+)", i)
      if not q then return nil end
      local v
      if tok == "true" then v = true elseif tok == "false" then v = false elseif tok == "null" then v = nil
      else v = tonumber(tok) end
      if WANT[k] then set_field(e, k, v) end
      i = q + 1
    end
    local _, q, d = t:find("^%s*([,}])", i)
    if not q then return nil end
    i = q + 1
    if d == "}" then if i > n then return e end; return nil end
  end
end

local function lock_collector(opts, C, sink)
  local include_dev = opts.include_dev == true
  C = C or {}
  C.nentries = C.nentries or 0
  C.v1deps = C.v1deps or {}      -- lockfile v1: dependencies tree
  local v1deps = C.v1deps
  local function on(ev, val, keys, depth)
    if depth == 1 and ev == "value" and keys[1] == "lockfileVersion" then C.lockver = val end
    local k1 = keys[1]
    if k1 == "packages" then
      -- depth = containers open around the event: root, "packages", entry
      if ev == "key" then
        if depth == 3 and not WANT[val] then return "skip" end   -- integrity, license, engines, ...
      elseif ev == "open" then
        if depth == 2 and val == "{" then C.cur = {}; C.curpath = keys[2]; return "raw"
        elseif depth >= 3 then return "skip" end
      elseif ev == "raw" then                  -- an entry in one piece (else its events follow)
        local e = entry_fields(val)
        if not e then return false end
        C.nentries = C.nentries + 1
        if include_dev or not e.dev or e.link then sink(C.curpath, e) end
        C.cur = nil
        return true
      elseif ev == "value" and depth == 3 and C.cur then
        local k = keys[3]
        if k == "version" or k == "name" or k == "resolved" then C.cur[k] = val
        elseif k == "dev" or k == "link" then C.cur[k] = (val == true) end
      elseif ev == "close" and depth == 2 and C.cur then
        C.nentries = C.nentries + 1
        if include_dev or not C.cur.dev or C.cur.link then sink(C.curpath, C.cur) end
        C.cur = nil
      end
    elseif k1 == "dependencies" and C.lockver == 1 then
      -- v1: nested "dependencies" objects; path = chain of names
      if ev == "value" and (keys[depth] == "version" or keys[depth] == "dev") then
        local chain = {}
        for i = 2, depth - 1, 2 do chain[#chain + 1] = keys[i] end
        local id = concat(chain, "/node_modules/")
        local e = v1deps[id] or { name = chain[#chain] }
        v1deps[id] = e
        if keys[depth] == "version" then e.version = val else e.dev = (val == true) end
      end
    elseif ev == "open" and depth == 1 then
      return "skip"             -- a top-level section the scan does not read
    end
  end
  return C, on
end

-- elist: closed entries in file order, { {path, entry}, ... }
local function lock_finish(C, elist, include_dev)
  local entries, order = {}, {}
  for _, pe in ipairs(elist) do entries[pe[1]] = pe[2]; order[#order + 1] = pe[1] end
  local pkgs = {}      -- id -> {name, version, dev}
  local function add(name, version, dev)
    local id = name .. "@" .. tostring(version or "")
    local p = pkgs[id]
    if p then p.dev = p.dev and dev
    else pkgs[id] = { name = name, version = version or "", dev = dev } end
  end
  if next(entries) then
    -- resolve workspace links: the target (and everything under it) moves
    -- to the link's node_modules path
    local links = {}
    for _, p in ipairs(order) do
      local e = entries[p]
      if e.link and e.resolved then links[#links + 1] = { path = p, resolved = e.resolved } end
    end
    table.sort(links, function(a, b) return #a.resolved > #b.resolved end)
    local final = {}
    for _, p in ipairs(order) do final[p] = entries[p] end
    for _, p in ipairs(order) do
      for _, l in ipairs(links) do
        if p:sub(1, #l.resolved) == l.resolved then
          final[p] = nil
          final[l.path .. p:sub(#l.resolved + 1)] = entries[p]
          break
        end
      end
    end
    for p, e in pairs(final) do
      if p:sub(1, 12) == "node_modules" and not e.link then
        add(e.name or name_from_path(p), e.version, e.dev == true)
      end
    end
  else
    for _, e in pairs(C.v1deps) do add(e.name, e.version, e.dev == true) end
  end
  local list = {}
  for _, p in pairs(pkgs) do
    if include_dev or not p.dev then list[#list + 1] = p end
  end
  table.sort(list, function(a, b) if a.name ~= b.name then return a.name < b.name end return a.version < b.version end)
  return list, { lockfile_version = C.lockver, entries = C.nentries, packages = #list }
end

-- M.read_lock(path, opts) -> list of {name, version, dev} (one per
-- name@version, sorted), plus stats. opts.include_dev keeps dev packages.
-- Only the fields Trivy uses are kept: version, name, dev, link, resolved.
function M.read_lock(path, opts)
  opts = opts or {}
  local elist = {}
  local C, on = lock_collector(opts, nil, function(p, e) elist[#elist + 1] = { p, e } end)
  M.json_stream(path, on)
  return lock_finish(C, elist, opts.include_dev == true)
end

-- entries as text lines (for the resumable run): path and the five fields,
-- tab separated; a value is "" (absent), "s<text>", "n<number>" or "b0"/"b1"
local ESC = { ["\\"] = "\\\\", ["\t"] = "\\t", ["\n"] = "\\n", ["\r"] = "\\r" }
local UNESC = { ["\\\\"] = "\\", ["\\t"] = "\t", ["\\n"] = "\n", ["\\r"] = "\r" }
local function enc_val(v)
  local t = type(v)
  if v == nil then return "" end
  if t == "boolean" then return v and "b1" or "b0" end
  if t == "number" then return "n" .. fmt("%.17g", v) end
  return "s" .. tostring(v):gsub("[\\\t\n\r]", ESC)
end
local function dec_val(s)
  if s == "" then return nil end
  local k, r = s:sub(1, 1), s:sub(2)
  if k == "b" then return r == "1" end
  if k == "n" then return tonumber(r) end
  return (r:gsub("\\[\\tnr]", UNESC))
end
local EFIELDS = { "version", "name", "resolved", "dev", "link" }
local function entry_line(p, e)
  local out = { (p:gsub("[\\\t\n\r]", ESC)) }
  for i, k in ipairs(EFIELDS) do out[i + 1] = enc_val(e[k]) end
  return concat(out, "\t")
end
local function line_entry(line)
  local f = split_tab(line)
  local e = {}
  for i, k in ipairs(EFIELDS) do e[k] = dec_val(f[i + 1] or "") end
  return { (f[1]:gsub("\\[\\tnr]", UNESC)), e }
end

-- ---------------------------------------------------------------- semver
-- parse "1.2.3-pre.1+build" (a leading "v" or "=" is ignored) -> version
local function parse_version(s)
  s = s:match("^%s*[v=]*%s*(.-)%s*$")
  local core, pre = s:match("^([^%-+]*)%-?([^+]*)")
  local maj, min, pat = core:match("^(%d+)%.(%d+)%.(%d+)$")
  if not maj then return nil end
  local v = { tonumber(maj), tonumber(min), tonumber(pat), pre = {} }
  if pre and pre ~= "" and s:find("-", 1, true) then
    for id in pre:gmatch("[^.]+") do v.pre[#v.pre + 1] = tonumber(id) or id end
  end
  return v
end
M.parse_version = parse_version

local function cmp_pre(a, b)
  if #a == 0 and #b == 0 then return 0 end
  if #a == 0 then return 1 end
  if #b == 0 then return -1 end
  for i = 1, math.max(#a, #b) do
    local x, y = a[i], b[i]
    if x == nil then return -1 end
    if y == nil then return 1 end
    if x ~= y then
      local nx, ny = type(x) == "number", type(y) == "number"
      if nx and ny then return x < y and -1 or 1 end
      if nx then return -1 end
      if ny then return 1 end
      return x < y and -1 or 1
    end
  end
  return 0
end

local function cmp(a, b)
  for i = 1, 3 do
    if a[i] ~= b[i] then return a[i] < b[i] and -1 or 1 end
  end
  return cmp_pre(a.pre, b.pre)
end
M.compare = cmp

local function V(a, b, c, pre) return { a, b, c, pre = pre or {} } end
local ZERO_PRE = { 0 }     -- "-0": the lowest prerelease

-- a partial version "1", "1.2", "1.2.x", "*" -> major, minor, patch (nil = wildcard), pre
local function partial(s)
  s = s:match("^[v=]*(.-)$")
  if s == "" or s == "*" or s == "x" or s == "X" then return nil end
  local core, pre = s:match("^([^%-+]*)%-?([^+]*)")
  local parts = {}
  for p in core:gmatch("[^.]+") do parts[#parts + 1] = p end
  local nums = {}
  for i = 1, 3 do
    local p = parts[i]
    if p == nil or p == "x" or p == "X" or p == "*" then nums[i] = nil
    else nums[i] = tonumber(p) end
    if nums[i] == nil then for k = i + 1, 3 do nums[k] = nil end; break end
  end
  local prelist = {}
  if pre and pre ~= "" and s:find("-", 1, true) then
    for id in pre:gmatch("[^.]+") do prelist[#prelist + 1] = tonumber(id) or id end
  end
  return nums[1], nums[2], nums[3], prelist
end

-- one comparator -> list of {op, version} (all must hold)
local function comparator(op, ver)
  local M1, m, p, pre = partial(ver)
  if op == "=>" then op = ">=" elseif op == "=<" then op = "<=" elseif op == "~>" then op = "~" end
  if M1 == nil then   -- "*"
    if op == "<" or op == ">" then return { { "<", V(0, 0, 0, ZERO_PRE) } } end   -- matches nothing
    return {}
  end
  local full = (m ~= nil and p ~= nil)
  if op == "~" then
    local lo = V(M1, m or 0, p or 0, pre)
    local hi = (m ~= nil) and V(M1, m + 1, 0, ZERO_PRE) or V(M1 + 1, 0, 0, ZERO_PRE)
    return { { ">=", lo }, { "<", hi } }
  elseif op == "^" then
    local lo = V(M1, m or 0, p or 0, pre)
    local hi
    if M1 > 0 or m == nil then hi = V(M1 + 1, 0, 0, ZERO_PRE)
    elseif m > 0 or p == nil then hi = V(0, m + 1, 0, ZERO_PRE)
    else hi = V(0, 0, p + 1, ZERO_PRE) end
    return { { ">=", lo }, { "<", hi } }
  end
  if full then
    if op == "" or op == "=" then return { { "=", V(M1, m, p, pre) } } end
    return { { op, V(M1, m, p, pre) } }
  end
  -- x-range with an operator
  local lo = V(M1, m or 0, 0)
  local hi = (m ~= nil) and V(M1, m + 1, 0, ZERO_PRE) or V(M1 + 1, 0, 0, ZERO_PRE)
  if op == "" or op == "=" then return { { ">=", lo }, { "<", hi } }
  elseif op == ">=" then return { { ">=", lo } }
  elseif op == ">" then return { { ">=", hi } }
  elseif op == "<" then return { { "<", V(lo[1], lo[2], lo[3], ZERO_PRE) } }
  elseif op == "<=" then return { { "<", hi } }
  elseif op == "!=" then return { { "!x", lo, hi } } end
  return {}
end

local function holds(v, c)
  local op, w = c[1], c[2]
  if op == "!x" then return cmp(v, w) < 0 or cmp(v, c[3]) >= 0 end
  local r = cmp(v, w)
  if op == "=" then return r == 0 elseif op == "!=" then return r ~= 0
  elseif op == "<" then return r < 0 elseif op == "<=" then return r <= 0
  elseif op == ">" then return r > 0 elseif op == ">=" then return r >= 0 end
  return false
end

-- parse an npm range string -> list of AND-sets (OR of ANDs)
local range_cache = {}
local function parse_range(s)
  local cached = range_cache[s]
  if cached then return cached end
  local sets = {}
  for seg in (s .. "||"):gmatch("(.-)||") do
    local set = {}
    local a, b = seg:match("^%s*(%S+)%s+%-%s+(%S+)%s*$")
    if a then   -- hyphen range a - b
      for _, c in ipairs(comparator(">=", a)) do set[#set + 1] = c end
      local M1, m, p = partial(b)
      if M1 and m and p then set[#set + 1] = { "<=", V(M1, m, p) }
      elseif M1 then for _, c in ipairs(comparator("<=", b)) do set[#set + 1] = c end end
    else
      for op, ver in seg:gmatch("([<>=!~%^]*)%s*([%w%.%*%-+]+)") do
        for _, c in ipairs(comparator(op, ver)) do set[#set + 1] = c end
      end
    end
    sets[#sets + 1] = set
  end
  range_cache[s] = sets
  return sets
end
M.parse_range = parse_range

-- M.satisfies(version, range) -> true/false (nil if the version is not semver)
function M.satisfies(version, range)
  local v = type(version) == "table" and version or parse_version(version)
  if not v then return nil end
  for _, set in ipairs(parse_range(range)) do
    local ok = true
    for _, c in ipairs(set) do if not holds(v, c) then ok = false; break end end
    if ok then return true end
  end
  return false
end

-- Trivy's rule: affected when VulnerableVersions match (or are absent) and
-- no PatchedVersions / UnaffectedVersions range matches; an empty entry in
-- either list means "always report".
function M.is_vulnerable(version, vulnerable, patched, unaffected)
  for _, l in ipairs({ vulnerable, patched }) do
    for _, r in ipairs(l) do if r == "" then return true end end
  end
  local matched = false
  if #vulnerable > 0 then
    matched = M.satisfies(version, concat(vulnerable, " || "))
    if not matched then return false end
  end
  local secure = {}
  for _, r in ipairs(patched) do secure[#secure + 1] = r end
  for _, r in ipairs(unaffected) do secure[#secure + 1] = r end
  if #secure == 0 then return matched end
  local s = M.satisfies(version, concat(secure, " || "))
  if s == nil then return false end
  return not s
end

-- ---------------------------------------------------------------- database
local function list_field(s)
  local out = {}
  if s == nil or s == "-" then return out end
  for item in (s .. "|"):gmatch("(.-)|") do out[#out + 1] = item end
  return out
end

-- M.advisories(db_dir, names) -> name -> list of {id, source, vulnerable,
-- patched, unaffected}. As in Trivy, the advisories of all npm sources are
-- merged by vulnerability id, a later source (file order) replacing an
-- earlier one.
local function adv_name(line)
  local tab = line:find("\t", 1, true)
  return tab and line:sub(1, tab - 1)
end
local function adv_add(out, index, line)       -- a line whose package is wanted
  local name = adv_name(line)
  local f = split_tab(line)
  local l = out[name] or {}
  out[name] = l
  local a = { id = f[2], source = f[3], vulnerable = list_field(f[4]), patched = list_field(f[5]), unaffected = list_field(f[6]) }
  local key = name .. "\0" .. f[2]
  if index[key] then l[index[key]] = a else l[#l + 1] = a; index[key] = #l end
end
function M.advisories(db_dir, names)
  local out, index = {}, {}
  M.each_line(db_dir .. "/advisories.tsv", function(line)
    local name = adv_name(line)
    if name and names[name] then adv_add(out, index, line) end
  end)
  return out
end

local SEV = { [0] = "UNKNOWN", "LOW", "MEDIUM", "HIGH", "CRITICAL" }
local function kv_field(s)
  local out = {}
  if s == nil or s == "-" then return out end
  for k, v in s:gmatch("([^:,]+):([^,]+)") do out[k] = v end
  return out
end

-- M.vulns(db_dir, ids) -> id -> {severity, vendor = {src = level}, cvss = {src = score text}, title}
local vuln_id = adv_name
local function vuln_add(out, line)             -- a line whose id is wanted
  local f = split_tab(line)
  out[f[1]] = { severity = f[2] ~= "-" and f[2] or nil, vendor = kv_field(f[3]), cvss = kv_field(f[4]),
                title = (f[5] or ""):gsub("\\t", "\t"):gsub("\\n", "\n") }
end
function M.vulns(db_dir, ids)
  local out = {}
  M.each_line(db_dir .. "/vulns.tsv", function(line)
    local id = vuln_id(line)
    if id and ids[id] then vuln_add(out, line) end
  end)
  return out
end

-- ---------------------------------------------------------------- report
function M.primary_url(id)
  local low = id:lower()
  if id:sub(1, 4) == "CVE-" then return "https://avd.aquasec.com/nvd/" .. low end
  if id:sub(1, 5) == "GHSA-" then return "https://github.com/advisories/" .. id end
  return ""
end

function M.fixed_version(adv)
  local seen, out = {}, {}
  local function push(v) if not seen[v] then seen[v] = true; out[#out + 1] = v end end
  if #adv.patched > 0 then
    for _, v in ipairs(adv.patched) do push(v) end
  else
    for _, r in ipairs(adv.vulnerable) do
      for part in (r .. ","):gmatch("(.-),") do
        local s = part:match("^%s*(.-)%s*$")
        if s:sub(1, 2) ~= "<=" and s:sub(1, 1) == "<" then push((s:sub(2):match("^%s*(.-)%s*$"))) end
      end
    end
  end
  return concat(out, ", ")
end

-- severity: the advisory source's vendor severity, else GitHub's for a GHSA
-- id, else NVD's, else the record's own
function M.severity(v, source, id)
  local s = v.vendor[source or ""]
  if not s and id and id:sub(1, 5) == "GHSA-" then s = v.vendor.ghsa end
  s = s or v.vendor.nvd
  if s then return SEV[tonumber(s)] or "UNKNOWN" end
  return v.severity or "UNKNOWN"
end

function M.cvss_score(v, order)
  for _, src in ipairs(order or { "nvd", "ghsa", "redhat" }) do
    local s = v.cvss[src]
    if s and s ~= "" then return s end
  end
  return "N/A"
end

-- advisory matches of a package list: hits {pkg, adv} in package order, ids set
local function match(pkgs, advs)
  local hits, ids = {}, {}
  for _, p in ipairs(pkgs) do
    local seen = {}
    for _, a in ipairs(advs[p.name] or {}) do
      if not seen[a.id] and M.is_vulnerable(p.version, a.vulnerable, a.patched, a.unaffected) then
        seen[a.id] = true
        hits[#hits + 1] = { pkg = p, adv = a }
        ids[a.id] = true
      end
    end
  end
  return hits, ids
end

local function findings_of(hits, vulns, advs, st)
  local findings = {}
  for _, h in ipairs(hits) do
    local v = vulns[h.adv.id] or { vendor = {}, cvss = {}, title = "" }
    local fixed = M.fixed_version(h.adv)
    findings[#findings + 1] = {
      Package = h.pkg.name, Version = h.pkg.version, CVE_ID = h.adv.id,
      Severity = M.severity(v, h.adv.source, h.adv.id), CVSS_Score = M.cvss_score(v),
      Fixed_Version = fixed ~= "" and fixed or "N/A",
      Title = v.title ~= "" and v.title or "N/A", Url = M.primary_url(h.adv.id),
    }
  end
  st.advisory_packages = 0
  for _ in pairs(advs) do st.advisory_packages = st.advisory_packages + 1 end
  st.findings = #findings
  return findings, st
end

-- M.scan(opts) -> findings (all severities), stats
-- opts.lock (default /spiffs/package-lock.json), opts.db (default
-- /spiffs/data/trivy-npm), opts.include_dev; opts.pkgs, opts.lock_stats: an
-- already read package list (then the lockfile is not read)
function M.scan(opts)
  opts = opts or {}
  local pkgs, st = opts.pkgs, opts.lock_stats
  if not pkgs then pkgs, st = M.read_lock(opts.lock or "/spiffs/package-lock.json", opts) end
  local db = opts.db or "/spiffs/data/trivy-npm"
  local names = {}
  for _, p in ipairs(pkgs) do names[p.name] = true end
  local advs = M.advisories(db, names)
  local hits, ids = match(pkgs, advs)
  return findings_of(hits, M.vulns(db, ids), advs, st)
end

M.COLUMNS = { "Package", "Version", "CVE_ID", "Severity", "CVSS_Score", "Fixed_Version", "Title", "Url" }

local function csv_cell(s)
  s = tostring(s == nil and "" or s)
  if s:find('[,"\r\n]') then return '"' .. s:gsub('"', '""') .. '"' end
  return s
end
M.csv_cell = csv_cell

-- M.to_csv(findings, columns) -> CSV text (RFC 4180 quoting, \r\n-free)
function M.to_csv(findings, columns)
  columns = columns or M.COLUMNS
  local lines = { concat(columns, ",") }
  for _, f in ipairs(findings) do
    local cells = {}
    for i, c in ipairs(columns) do cells[i] = csv_cell(f[c]) end
    lines[#lines + 1] = concat(cells, ",")
  end
  return concat(lines, "\n") .. "\n"
end

-- keep opts.severities of all findings, sort, write the CSV; st gets the summary
local function report(all, st, opts)
  local keep = {}
  for _, s in ipairs(opts.severities or { "HIGH", "CRITICAL" }) do keep[s] = true end
  local rows = {}
  for _, f in ipairs(all) do if keep[f.Severity] then rows[#rows + 1] = f end end
  table.sort(rows, function(a, b)
    if a.Package ~= b.Package then return a.Package < b.Package end
    if a.Version ~= b.Version then return a.Version < b.Version end
    return a.CVE_ID < b.CVE_ID
  end)
  local out = opts.out or "/spiffs/security_audit.csv"
  assert(storage.write(out, M.to_csv(rows)))
  local by = {}
  for _, f in ipairs(all) do by[f.Severity] = (by[f.Severity] or 0) + 1 end
  st.by_severity = by
  st.rows = #rows
  st.out = out
  return rows, st
end

-- M.audit(opts) -> rows, summary: scan, keep opts.severities (default HIGH
-- and CRITICAL), sort by package / version / id, write opts.out (default
-- /spiffs/security_audit.csv). One call does everything (for a device run,
-- where the 30 s script limit may cut it short, use M.run).
function M.audit(opts)
  opts = opts or {}
  local all, st = M.scan(opts)
  return report(all, st, opts)
end

-- M.run(opts) -> status: the audit of M.audit, resumable across script runs
-- for the device's 30 s script limit. Each call budgets itself on the device
-- clock (timer.now_ms(); opts.t_start = timer.now_ms() at the top of the
-- script, opts.budget_ms default 14000), continues where the last one
-- stopped and saves its position in /spiffs/work/npm-audit_state.json:
--   lock: the lockfile stream, stopped between tokens at the budget; the
--     entries read so far go to /spiffs/work/npm-audit_entries.tsv;
--   prep: the entries -> package list (/spiffs/work/npm-audit_pkgs.tsv);
--   adv, vul: the two database scans, stopped between records at the budget;
--     the records of the audited packages (advisories) and of the matched ids
--     (vulnerabilities) go to /spiffs/work/npm-audit_{adv,vul}.tsv;
--   out: matching, fields and the CSV (as M.audit, from the kept records).
-- A step that cannot stop part way (prep, out) starts only while its time,
-- as measured when it last ran (else a guess), fits twice before
-- opts.hard_ms (22000) of the run; otherwise it waits for the next run.
-- Returns {done, phase, runs, ms, ...}; with done = true the CSV is written
-- and the summary of M.audit (packages, findings, by_severity, rows, out) is
-- included. A finished audit whose CSV is missing, or opts.restart, starts
-- over. Other opts as M.audit (lock, db, severities, out, include_dev).
local function read_upto(path, len)            -- the first len bytes (in windows)
  local parts, off = {}, 0
  while off < len do
    local c = storage.read(path, off, math.min(WINDOW, len - off))
    if not c or c == "" then break end
    parts[#parts + 1] = c; off = off + #c
  end
  return concat(parts)
end
-- append txt to a work file whose valid part is its first len bytes (a run
-- stopped by the script limit after an append may have left more)
local function append_at(path, len, txt)
  if (storage.size(path) or 0) ~= len then storage.write(path, read_upto(path, len)) end
  assert(storage.append(path, txt))
  return len + #txt
end
local function lines_of(text, f)
  for line in text:gmatch("([^\n]*)\n") do if line ~= "" then f(line) end end
end
local function pkg_line(p) return concat({ enc_val(p.name), enc_val(p.version), enc_val(p.dev) }, "\t") end
local function line_pkg(line)
  local f = split_tab(line)
  return { name = dec_val(f[1]), version = dec_val(f[2]), dev = dec_val(f[3]) }
end

function M.run(opts)
  opts = opts or {}
  local t_start = opts.t_start or timer.now_ms()
  local budget = opts.budget_ms or 14000
  local hard = opts.hard_ms or 22000
  local lock = opts.lock or "/spiffs/package-lock.json"
  local db = opts.db or "/spiffs/data/trivy-npm"
  local out = opts.out or "/spiffs/security_audit.csv"
  local statep = opts.state or "/spiffs/work/npm-audit_state.json"
  local work = statep:match("^(.*)/[^/]*$") .. "/npm-audit_"
  local entp = opts.entries or (work .. "entries.tsv")
  local pkgp, advp, vulp = work .. "pkgs.tsv", work .. "adv.tsv", work .. "vul.tsv"
  local function elapsed() return timer.now_ms() - t_start end
  local function stop() return elapsed() > budget end
  local size = assert(storage.size(lock), "cannot open " .. lock)
  local st = (not opts.restart) and storage.exists(statep) and json.decode(storage.read(statep)) or nil
  if st and (st.lock ~= lock or st.size ~= size or st.out ~= out or st.include_dev ~= (opts.include_dev == true)
             or st.db ~= db) then st = nil end
  if st and st.phase == "done" then
    if storage.exists(out) then
      local r = st.summary or {}
      r.done, r.phase, r.runs, r.ms, r.note = true, "done", st.runs, 0, "already complete"
      return r
    end
    st = nil                                  -- the CSV went missing: audit again
  end
  if st and st.phase == "db" then st.phase = "prep" end   -- a state saved by the earlier two-phase run
  if not st then
    st = { lock = lock, size = size, out = out, db = db, include_dev = opts.include_dev == true, phase = "lock",
           runs = 0, ent_len = 0 }
    storage.write(entp, "")
  end
  st.runs = st.runs + 1
  st.ms = st.ms or {}
  -- a step that cannot stop part way: only when it fits (twice its last time) in this run
  local function fits(step, guess)
    local e = elapsed()
    if e > budget then return false end
    return e + 2 * (st.ms[step] or guess) < hard or e < 1000
  end
  local function timed(step, f)
    local t0 = elapsed(); f(); st.ms[step] = elapsed() - t0
  end

  if st.phase == "lock" then
    local lines = {}
    local C, on = lock_collector(opts, st.collector, function(p, e) lines[#lines + 1] = entry_line(p, e) end)
    local res, pos = M.json_stream(lock, on, { state = st.stream, stop = stop })
    if #lines > 0 then
      local txt = concat(lines, "\n") .. "\n"
      st.ent_len = append_at(entp, st.ent_len, txt)
    end
    lines = nil
    st.collector, st.stream = C, pos
    if res == "done" then st.phase, st.stream = "prep", nil end
  end

  if st.phase == "prep" and fits("prep", budget / 3) then
    timed("prep", function()
      local elist = {}
      lines_of(read_upto(entp, st.ent_len), function(line) elist[#elist + 1] = line_entry(line) end)
      local pkgs, lst = lock_finish(st.collector, elist, opts.include_dev == true)
      elist = nil
      local lines = {}
      for i, p in ipairs(pkgs) do lines[i] = pkg_line(p) .. "\n" end
      local txt = concat(lines)
      storage.write(pkgp, txt)
      st.pkg_len, st.lock_stats = #txt, lst
      st.phase, st.collector, st.off = "adv", nil, 0
      st.adv_len, st.vul_len = 0, 0             -- (append_at empties a stale file)
    end)
  end

  local pkgs
  local function load_pkgs()
    if not pkgs then
      pkgs = {}
      lines_of(read_upto(pkgp, st.pkg_len), function(line) pkgs[#pkgs + 1] = line_pkg(line) end)
    end
    return pkgs
  end
  local function load_advs()
    local advs, index = {}, {}
    lines_of(read_upto(advp, st.adv_len), function(line) adv_add(advs, index, line) end)
    return advs
  end
  -- one database scan from st.off, stopped between records; kept lines appended to `keep_path`
  local function db_scan(path, keep_path, len_key, want, next_phase)
    local kept = {}
    local n = 0                               -- the clock is read every 16 records
    local pos = scan_lines(path, st.off, function(line)
      local k = adv_name(line)
      if k and want[k] then kept[#kept + 1] = line end
    end, function() n = n + 1; return n % 16 == 0 and stop() end)
    if #kept > 0 then
      local txt = concat(kept, "\n") .. "\n"
      st[len_key] = append_at(keep_path, st[len_key], txt)
    end
    if pos then st.off = pos else st.phase, st.off = next_phase, 0 end
  end

  if st.phase == "adv" and not stop() then
    local names = {}
    for _, p in ipairs(load_pkgs()) do names[p.name] = true end
    db_scan(db .. "/advisories.tsv", advp, "adv_len", names, "vul")
  end

  if st.phase == "vul" and not st.ids and not stop() then   -- the matched ids, once
    local _, ids = match(load_pkgs(), load_advs())
    st.ids = {}
    for id in pairs(ids) do st.ids[#st.ids + 1] = id end
    table.sort(st.ids)
  end
  if st.phase == "vul" and st.ids and not stop() then
    local ids = {}
    for _, id in ipairs(st.ids) do ids[id] = true end
    db_scan(db .. "/vulns.tsv", vulp, "vul_len", ids, "out")
  end

  if st.phase == "out" and fits("out", budget / 4) then
    timed("out", function()
      local advs = load_advs()
      local hits = match(load_pkgs(), advs)
      local vulns = {}
      lines_of(read_upto(vulp, st.vul_len), function(line) vuln_add(vulns, line) end)
      local lst = st.lock_stats
      local all = findings_of(hits, vulns, advs, lst)
      local _, sum = report(all, lst, { severities = opts.severities, out = out })
      st.phase, st.summary, st.lock_stats, st.ids = "done", sum, nil, nil
    end)
  end
  assert(storage.write(statep, json.encode(st)))
  local r = { done = st.phase == "done", phase = st.phase, runs = st.runs, ms = elapsed() }
  if st.summary then for k, v in pairs(st.summary) do r[k] = v end end
  if not r.done then
    r.entries_so_far = st.collector and st.collector.nentries
    r.lock_offset = st.stream and st.stream.offset
    r.db_offset = (st.phase == "adv" or st.phase == "vul") and st.off or nil
    r.note = "not finished: run the same script again"
  end
  return r
end

return M
