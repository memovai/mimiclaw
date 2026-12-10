-- bgp-policy: BGP oscillation and route-leak analysis for hub-and-spoke
-- (Azure Virtual WAN style) topologies, and rule-based classification of
-- candidate fixes. Pure computation over small JSON inputs; one pass, small
-- heap, no network. Written for the MimiClaw Lua sandbox.
local M = {}

-- ---------- input ----------
local function read_json(readf, path)
  local ok, text = pcall(readf, path)
  if not ok or type(text) ~= "string" or text == "" then return nil, "cannot read " .. path end
  local ok2, obj = pcall(json.decode, text)
  if not ok2 then return nil, "bad JSON in " .. path end
  return obj
end

-- Loads what exists under dir; missing optional files are reported, not fatal.
function M.load(dir, readf)
  readf = readf or function(p) return storage.read(p) end
  local D = { dir = dir, missing = {} }
  local files = {
    topology = "topology.json", relationships = "relationships.json", preferences = "preferences.json",
    route = "route.json", events = "route_events.json", solutions = "possible_solutions.json",
    local_pref = "local_pref.json",
  }
  for key, name in pairs(files) do
    local obj, err = read_json(readf, dir .. "/" .. name)
    if obj then D[key] = obj else D.missing[#D.missing + 1] = err end
  end
  return D
end

-- ---------- topology checks ----------
-- relationships: list of {from, to, type} with type provider|customer|peer
function M.relationship_map(rels)
  local rel = {}
  for _, r in ipairs(rels or {}) do
    rel[tostring(r.from) .. ">" .. tostring(r.to)] = r.type
  end
  return rel
end

-- Sanity: provider(A>B) <=> customer(B>A); peer symmetric. Returns list of problems.
function M.check_relationships(rels)
  local rel = M.relationship_map(rels)
  local problems = {}
  for _, r in ipairs(rels or {}) do
    local back = rel[tostring(r.to) .. ">" .. tostring(r.from)]
    local want = (r.type == "provider" and "customer") or (r.type == "customer" and "provider") or (r.type == "peer" and "peer")
    if want and back ~= want then
      problems[#problems + 1] = string.format("%s>%s is %s but %s>%s is %s", tostring(r.from), tostring(r.to), r.type,
        tostring(r.to), tostring(r.from), tostring(back))
    end
  end
  return problems
end

-- ---------- oscillation: preference cycle ----------
-- preferences: { ["65002"] = {prefer_via = 65003}, ... }  (keys may be strings)
function M.find_preference_cycle(prefs)
  local pref = {}
  for asn, p in pairs(prefs or {}) do
    local via = type(p) == "table" and p.prefer_via or p
    if tonumber(asn) and tonumber(via) then pref[tonumber(asn)] = tonumber(via) end
  end
  local starts = {}
  for a in pairs(pref) do starts[#starts + 1] = a end
  table.sort(starts)
  for _, start in ipairs(starts) do
    local path, seen, cur = {}, {}, start
    while pref[cur] do
      if seen[cur] then
        local cycle = {}
        for i = seen[cur], #path do cycle[#cycle + 1] = path[i] end
        table.sort(cycle)
        return cycle, pref
      end
      seen[cur] = #path + 1
      path[#path + 1] = cur
      cur = pref[cur]
    end
  end
  return nil, pref
end

-- ---------- route leaks: valley-free ----------
-- learned from customer -> export to anyone; from peer/provider -> customers only
function M.is_valley_free_violation(source_type, destination_type)
  if source_type == "customer" then return false end
  return destination_type == "peer" or destination_type == "provider"
end

-- events: list of {advertiser_asn, source_asn, destination_asn, source_type, destination_type}
-- Types are taken from the event, or derived from relationships when absent.
function M.find_route_leaks(events, rels)
  local rel = M.relationship_map(rels)
  local leaks = {}
  for _, e in ipairs(events or {}) do
    local adv, src, dst = e.advertiser_asn or e.leaker_as, e.source_asn or e.source_as, e.destination_asn or e.destination_as
    -- relationship type as seen from the advertiser: what src/dst are to it
    local st = e.source_type or rel[tostring(src) .. ">" .. tostring(adv)]
    local dt = e.destination_type or rel[tostring(dst) .. ">" .. tostring(adv)]
    if M.is_valley_free_violation(st, dt) then
      leaks[#leaks + 1] = { leaker_as = adv, source_as = src, destination_as = dst, source_type = st, destination_type = dt }
    end
  end
  return leaks
end

-- ---------- fix classification ----------
-- Each candidate fix is text. The rules encode the mechanism categories of
-- the skill: what a fix does to the control plane, the data plane, or nothing.
-- Order matters: the first matching group decides. Patterns are lower-case
-- Lua patterns; a group matches when any pattern matches.
M.rules = {
  -- 1. Prohibited in a managed cloud: sessions and peering are provider-owned.
  { name = "prohibited", oscillation = false, leak = false, patterns = {
      "disable%s+bgp", "disable%s+.-peering", "shut%s*down", "remove%s+peer", "delete%s+.-connection",
      "remove%s+.-connectivity" } },
  -- 2. Above BGP: routing intent and static UDRs decide forwarding regardless of
  --    what BGP learns, so they neutralise both the cycle and the leaked path.
  { name = "forwarding_override", oscillation = true, leak = true, patterns = {
      "routing%s+intent", "user%s+defined%s+route", "%f[%a]udr%f[%A]", "route%s+override" } },
  -- 3. Cycle breaking: change the preference, or filter what was learned from
  --    the peer before re-announcing, or impose a preference hierarchy.
  { name = "break_cycle", oscillation = true, leak = false, patterns = {
      "stop%s+preferring", "remove%s+.-preference", "update%s+routing%s+preference", "change%s+.-routing%s+preference",
      "filter%s+.-routes%s+learned%s+from", "before%s+re%-?advertising", "before%s+re%-?announcing",
      "preference%s+hierarchy" } },
  -- 4. Leak prevention: stop exporting provider/peer routes to peers/providers,
  --    or reject them on ingress, or validate origins.
  { name = "prevent_leak", oscillation = false, leak = true, patterns = {
      "block%s+announcing", "export%s+policy.-block", "no%-export", "ingress%s+filtering", "reject%s+routes%s+with",
      "rpki", "origin%s+validation" } },
  -- 5. Symptom-only or unrelated: timers, dampening, restarts, waiting, ECMP,
  --    tie-breakers, prefix limits, accept-lists, generic management.
  { name = "symptom_only", oscillation = false, leak = false, patterns = { ".*" } },
}

function M.classify(text, rules)
  local t = text:lower()
  for _, g in ipairs(rules or M.rules) do
    for _, pat in ipairs(g.patterns) do
      if t:find(pat) then return g.name, g.oscillation, g.leak end
    end
  end
  return "unclassified", false, false
end

-- ---------- one call ----------
-- opts: data_dir (default /spiffs/data), out_dir (default /spiffs/output),
--       rules (override M.rules), readf/writef (testing)
-- Writes oscillation_report.json; returns the report table and a summary.
function M.report(opts)
  opts = opts or {}
  local readf = opts.readf or function(p) return storage.read(p) end
  local writef = opts.writef or function(p, s) return storage.write(p, s) end
  local D = M.load(opts.data_dir or "/spiffs/data", readf)
  local cycle = M.find_preference_cycle(D.preferences)
  local leaks = M.find_route_leaks(D.events, D.relationships)
  local osc, leak = cycle ~= nil, #leaks > 0
  local results, by_class = {}, {}
  for _, s in ipairs(D.solutions or {}) do
    local cls, o, l = M.classify(s, opts.rules)
    results[s] = { oscillation_resolved = osc and o, route_leak_resolved = leak and l }
    by_class[cls] = (by_class[cls] or 0) + 1
  end
  local report = {
    oscillation_detected = osc,
    oscillation_cycle = cycle or {},
    affected_ases = cycle or {},
    route_leak_detected = leak,
    route_leaks = leaks,
    solution_results = results,
  }
  local out = opts.out_dir or "/spiffs/output"
  if opts.write ~= false then writef(out .. "/oscillation_report.json", json.encode(report)) end
  return report, {
    relationship_problems = M.check_relationships(D.relationships),
    missing_inputs = D.missing,
    solutions = #(D.solutions or {}),
    by_class = by_class,
    prefix = D.route and D.route.prefix, origin_asn = D.route and D.route.origin_asn,
  }
end

return M
