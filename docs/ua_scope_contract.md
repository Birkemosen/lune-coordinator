# Contract: learned UA scope (Touch <-> V6)

Problem: a sync group holds one room on several loops. A learned UA per loop is ambiguous (group total or loop share). On 23 Dec 2026 V6 held 76.9 W/K on both loops of one group (priors 23.7), Touch summed them and saw 153.8 W/K.

## Field
`ua_scope`: "loop" | "group". Missing = "loop" (old data, old sender).

## Write: POST /zones/{n}/ua-learned (existing route and auth)
- Touch learns the room's UA. For a sync group it POSTs the GROUP TOTAL to every member loop with "scope":"group". For a single loop it POSTs with "scope":"loop" (or without the field).
- V6 stores the value and the scope together. A write without "scope" sets "loop".
- V6 accepts the field on a signed Touch write. Unknown values are refused (400).

## Read: GET /zones
- Every zone reports "ua_scope" next to "ua_learned_w_per_k". A V6 that reports the field supports the contract.

## Meaning on V6
- scope "group": the value is the total for the zone's sync group. Anywhere V6 uses the learned UA of one loop (effective UA, balancing, flow recommendation, house weighting) it must use value / number of group members, and the plausibility check against the prior must compare the total with the SUM of the members' priors.
- When a sync group is changed or dissolved, the learned UA and scope of the affected loops are cleared (the value belongs to the old group).

## Meaning on Touch
- Group member with "ua_scope":"group": use only the PRIMARY zone's value as the group's UA. Never sum member values.
- A room with more than one group (two manifolds): sum the primaries, one per group.
- "ua_scope":"loop": as today (per loop, summed).
- V6 without the field: for grouped rooms Touch ignores V6's learned value and uses its own.

## Touch implementation (this repository)
- Reads `ua_scope` from `GET /api/v1/zones` (`coordinator_model.h` `ZoneBinding::ua_scope`: 0 = field missing, 1 = loop, 2 = group).
- Room UA (`refresh_room_physics_aggregates`): a sync group counts once. Scope `group`: the primary's learned value is the group's UA (effective UA from the group's summed priors). Scope `loop`: the loops are summed. Field missing: V6's value for a group is ignored; Touch's own learned shares (`ua_own_w_per_k`, set by its daily learning, not overwritten by V6 polls) are summed, else the priors. A room of several groups (two manifolds) sums one value per group.
- Writes (`POST /api/v1/zones/{n}/ua-learned`, `"scope":"group"|"loop"`): a group's loops each get Touch's group total with `group`; a single loop its own value with `loop`. A group loop whose V6 does not report `group` while Touch has a learned value gets the group total again (at most every 30 min per loop), which also repairs old doubled values.
- Touch's own learned shares and the learning's trend and spread survive a restart or an update: written once a day, when a day was learned, to NVS `weather/ua_learn` (magic LTUL, version 1; an absent or other-version blob is ignored). Without it, a V6 that reports scope `group` gives the shares back (group total / loops).
- Replaces the 2.5 × priors heuristic of 24 Dec (`GROUP_UA_TOTAL_MAX_RATIO`, removed). Host tests: `tests/coordinator` `test_group_ua_scope`.
