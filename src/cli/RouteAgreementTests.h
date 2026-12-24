#ifndef WORLDWALKER_CLI_ROUTEAGREEMENTTESTS_H
#define WORLDWALKER_CLI_ROUTEAGREEMENTTESTS_H

// Part of `wwcli routes`: plans cost exactly what a plain search over every
// tile says the cheapest route costs (cli/PlainSearch.h). What makes the
// planner's exact search quick (the bound, the pages, the cached ground) must
// not change its answers, and a fault there shows only as a route that is a
// little too dear.
//   - a tile reached again by a cheaper way;
//   - a crossing used from the tile across a map square's edge from its object;
//   - an avoid area just across a map square's edge, whose margin still costs;
//   - drawn-at-random maps over six map squares, from a fixed seed, with
//     doors, teleports and avoid areas.
//
// Prints a line per check and returns how many failed.
int runRouteAgreementTests();

#endif  // WORLDWALKER_CLI_ROUTEAGREEMENTTESTS_H
