# One exact search over tiles and crossings, capped by the two-level plan

The two-level planner ([ADR 0002](0002-hpa-star-hierarchical-pathfinding.md)) picks the crossings first and walks the legs between them second. It therefore picks them without knowing what the walks cost, and goes wrong in three ways:

1. The walk to a crossing is priced as a straight line. A door five tiles away through a wall may be two hundred tiles away on foot.
2. Each area remembers one arrival, the cheapest. In an area the size of a kingdom, the cheapest way in can be far from the way out.
3. The search never leaves the goal's area and comes back, so two towns on one landmass are only ever joined by walking.

After the two-level plan is built, `RouteSearch` runs one A\* whose nodes are tiles and whose edges are both walking steps and crossings. It starts from the player's tile and from every teleport landing the query may use, and looks only for a route cheaper than the plan it already has. Its route replaces the plan only when it is cheaper, so **a plan never gets dearer than the two-level one**.

**The rules are not restated.** Legal steps, walls, the fence round the Wilderness and avoid areas (with its margin cost) and the free-to-play limit come from `TileSearch::stepsFrom`; whether a crossing may be used, and from which tiles, from the same `PathAssembler` functions the two-level route uses.

**The bound.** A crossing can start and land anywhere, so straight-line distance to the goal says nothing about what is left to pay. `RouteBound` instead works backwards from the goal over the area graph: the cost of the cheapest route if nothing stood in the way inside an area. Real walls only add to that, so it never overestimates. From one tile to the next it changes by no more than the step or crossing costs. It is worth having: a typical walk settles about 10,000 tiles instead of 300,000.

**Teleports.** Pricing every teleport on its own, each with an area search and tile walks, was most of the cost of a plan. The exact search starts from all of their landings at once, so that pass now runs only when the search gave up. Where two routes cost the same, the plan may now take the other one.

**A goal nobody can reach.** Closed off by avoid areas, say, such a goal would make the search look through every place a teleport lands. When there is no plan to beat, `GoalPocket` first searches a little way backwards from the goal. If it runs out of tiles without meeting the start, a teleport's landing or a crossing in, there is no route. A closed-off region of more than 32,768 tiles is not recognised and takes the long way.

**Why not the alternatives.** Baking real distances between crossings needs a table that is quadratic in the crossings of one landmass, and avoid areas and the free-to-play limit change those distances per query. Searching the area graph again with learned leg costs repairs the first fault only.

**Limits.** `RouteSearch::kTileCap` ends a search that settles 2,000,000 tiles. The two-level plan is then kept. When there is none, teleports are still priced one at a time, and if that finds nothing the query fails with `WW_ERR_NOT_FOUND` although a route may exist; `ww_last_error` then says that the search gave up, not that there is no route. 99 in 100 of about 40,000 queries between places all over the map settled under 270,000 tiles. A few reach the limit, all seen starting or ending in one stretch of 11 million tiles that no teleport lands in and the area graph does not link to the mainland. Real routes across it are missed, as they were before this search. The mainland and every teleport together reach about 1.7 million tiles, so the limit has to be looked at again if the map grows. What is kept between plans is bounded (`scratchBytes`, about 15 MB at most); a very large search borrows more and gives it back. Without a teleport to cast, a goal the area graph knows no way to still fails at once. Instances and rowed routes are walks over one grid and do not use the search.
