#ifndef WORLDWALKER_CLI_ROUTECHOICETESTS_H
#define WORLDWALKER_CLI_ROUTECHOICETESTS_H

// `wwcli routes [<artifact.wwa> [<teleport_dir>]]` - that a plan is the
// cheapest one the map allows, not only the one the area graph guessed.
//
// Layer 1 needs no artifact: small hand-drawn maps (cli/SyntheticMap.h) on
// which the cheap route is known by construction, planned through the C ABI.
//   - a crossing that looks near but is a long walk away;
//   - two arrivals in one area, where the dearer one is right;
//   - a same-area query whose best route leaves the area and comes back,
//     and each thing that must close it: an avoid box, an excluded
//     transition, a disabled move, an unmet requirement, the free-to-play
//     limit and the Wilderness;
//   - a first leg that is cut off while another way in exists;
//   - a start off the map, which teleports in first;
//   - a crossing between two tiles of one area;
//   - an instance, whose plan stays a plain walk;
//   - the exact search's tile cap being hit, which keeps the plan it had, or
//     without one is told apart from "no route", in the error text too;
//   - a goal closed off by avoid areas, refused unless something lands inside.
// Every plan's steps are also checked to join up. Then costs are compared with
// a plain search over every tile (cli/RouteAgreementTests.h).
//
// Layer 2, with an artifact: long walks people reported, each held to a cost
// a shorter route is known to reach; a closed-off goal that must be refused
// in seconds; and a limit on the memory a planning context keeps. Prints
// "artifact SKIP" without one.
//
// Returns 0 when every check passes.
int runRouteChoiceTests(const char *wwaPath, const char *teleportDir);

#endif  // WORLDWALKER_CLI_ROUTECHOICETESTS_H
