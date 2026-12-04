---
name: bgp-policy
description: Detect BGP oscillation (preference cycles) and route leaks (valley-free violations) in hub-and-spoke cloud topologies from small JSON inputs, and classify candidate fixes by mechanism (prohibited, forwarding override, cycle breaking, leak prevention, symptom-only). One call writes the report.
---

# BGP Policy Analysis

Inputs are small JSON files describing an AS-level view of a Virtual WAN
style network: `topology.json` (edges), `relationships.json`
(provider/customer/peer per directed edge), `preferences.json` (which
next hop each AS prefers), `route.json` (prefix and origin),
`route_events.json` (observed advertisements), `possible_solutions.json`
(candidate fixes as text).

## Library
- `local B = skill.load("bgp-policy")`
- `B.report(opts)` — the whole task: reads the inputs from `opts.data_dir`
  (default `/spiffs/data`), detects the preference cycle and the valley-free
  violations, classifies every candidate fix, writes
  `oscillation_report.json` to `opts.out_dir` (default `/spiffs/output`) in
  the task's format, and returns `report, summary` (summary lists missing
  inputs, relationship asymmetries, and how many fixes fell in each class).
- `B.find_preference_cycle(prefs)`, `B.find_route_leaks(events, rels)`,
  `B.check_relationships(rels)`, `B.classify(text)` — the pieces.
- `B.rules` — the ordered classification table; pass `opts.rules` to use
  an edited copy.

## The rules (why a fix does or does not work)
1. **Prohibited**: disabling BGP, shutting down or removing peering.
   Sessions and peering are provider-owned in a managed cloud; these fix
   nothing and break other traffic.
2. **Forwarding override**: routing intent and user-defined routes decide
   forwarding above BGP, so they neutralise both the cycle and the leaked
   path.
3. **Cycle breaking**: stop preferring the peer, filter routes learned from
   the peer before re-advertising, or impose a preference hierarchy.
   Fixes oscillation only.
4. **Leak prevention**: block announcing provider routes to the peer,
   no-export communities, ingress filtering by AS_PATH, RPKI origin
   validation. Fixes the leak only.
5. **Symptom-only**: timers, dampening, restarts, waiting for convergence,
   ECMP, AS-PATH or MED tie-breakers, prefix limits, accept-lists, generic
   route maps. Fix neither.

## Example
```lua
local B = skill.load("bgp-policy")
local report, summary = B.report({})
return { oscillation = report.oscillation_detected, cycle = report.oscillation_cycle,
         leaks = #report.route_leaks, classes = summary.by_class,
         problems = summary.relationship_problems, missing = summary.missing_inputs }
```
The report is complete after this one call; only re-run with edited
`opts.rules` if the task's own definitions of a fix differ from the five
classes above.

## Origin
packaged
