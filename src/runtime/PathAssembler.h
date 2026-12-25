#ifndef WORLDWALKER_RUNTIME_PATHASSEMBLER_H
#define WORLDWALKER_RUNTIME_PATHASSEMBLER_H

#include "format/Artifact.h"
#include "format/ArtifactReader.h"
#include "runtime/AreaSearch.h"
#include "runtime/CapabilitySnapshot.h"
#include "runtime/TileSearch.h"
#include "runtime/WorldView.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ww::runtime
{
    // What the consumer should do at a Step's target.
    //   Walk       — move toward (targetX, targetY, plane); arriving there ends the step.
    //   Transition — at (targetX, targetY, plane) — a standable tile adjacent to the
    //                transition's object — interact with the artifact's TransitionRecord
    //                indexed by transitionIndex and run its embedded chain to arrive at
    //                the transition's destination tile.
    enum class StepKind : uint8_t
    {
        Walk       = 0,
        Transition = 1,
    };

    // One emitted action of an assembled Plan. Fixed-size POD so a later C ABI step
    // can mirror it byte-for-byte. transitionIndex is the artifact-relative index
    // into ArtifactReader::transitions() for Transition steps; UINT32_MAX for Walk.
    struct Step
    {
        StepKind kind;
        uint8_t  plane;
        uint16_t pad;             // zero-filled
        int32_t  targetX;
        int32_t  targetY;
        uint32_t transitionIndex;
    };

    static_assert(sizeof(Step) == 16, "Step must be 16 bytes (POD wire-shape)");

    // An assembled Plan from the query's start tile to its goal tile. cost is the
    // sum of walked tile cost (cardinal 1.0, diagonal sqrt(2)) and transition tick
    // cost; the two units are comparable for ordering but not yet rescaled to pure
    // ticks (open tuning per the implementation plan).
    struct Plan
    {
        std::vector<Step> steps;
        float cost{};
    };

    // Orchestrates AreaSearch + TileSearch into a Step list. The area-graph A*
    // produces the route; tile-level A* refines each area-segment to legal moves;
    // this class stitches them into short WALK steps and Transition steps.
    //
    // One instance per search context (ADR 0007). Borrows the artifact + searches
    // (which themselves borrow the same artifact / view), holds reusable scratch
    // for the area route and the tile path. Not thread-safe; everything borrowed
    // must outlive the assembler.
    class PathAssembler
    {
    public:
        PathAssembler(const format::ArtifactReader &reader, WorldView &view,
                      AreaSearch &areaSearch, TileSearch &tileSearch);

        PathAssembler(const PathAssembler &) = delete;
        PathAssembler &operator=(const PathAssembler &) = delete;
        PathAssembler(PathAssembler &&) = default;
        PathAssembler &operator=(PathAssembler &&) = default;

        // Assemble a Plan from (startX, startY, startPlane) to (goalX, goalY,
        // goalPlane). Returns false (outPlan.steps empty) when either endpoint is
        // unstandable / off-area, the area route cannot be found, no standable
        // interact-tile sits within range of any transition origin on the route,
        // or any refined segment is unreachable. A same-area query skips the
        // area-graph search entirely; a start == goal query yields an empty step
        // list and cost 0.
        //
        // The capability-aware overload forwards a CapabilitySnapshot to
        // AreaSearch so transitions whose Requirements are not satisfied are
        // excluded from the area route; nullptr is equivalent to the no-snapshot
        // overload. The snapshot is consulted only for inter-area transition
        // gating — same-area routing (pure walking) is unfiltered by design.
        //
        // A start the walker has no map for (an instance whose goal lies outside
        // it, or a tile in no baked square) is planned by assembleTeleportOut:
        // a global teleport first, then the normal route from its landing. A
        // blocked start, or one in a sealed pocket nothing routes out of, is
        // planned from a nearby linked tile by assembleFromStartStandIn.
        //
        // When the borrowed WorldView has a dynamic region installed, everything
        // above is bypassed for assembleInstanceRoute: the baked area graph does
        // not describe an instance's terrain, so the plan is pure tile-level
        // walking within the descriptor grid and the capability snapshot is
        // unused (there are no transitions to gate).
        bool assemble(int32_t startX, int32_t startY, int32_t startPlane,
                      int32_t goalX, int32_t goalY, int32_t goalPlane,
                      Plan &outPlan);
        bool assemble(int32_t startX, int32_t startY, int32_t startPlane,
                      int32_t goalX, int32_t goalY, int32_t goalPlane,
                      const CapabilitySnapshot *capabilities, Plan &outPlan);

    private:
        // Plan from a start the walker has no map for. The only way on is a
        // global teleport, so the plan is one: every teleport the capability
        // snapshot admits is seeded from the start, and the cheapest landing
        // that routes to the goal wins. The start counts as teleport-allowed,
        // since no wilderness box or no-teleport zone is known there; in combat
        // nothing can be cast, so the plan fails. Any installed instance is set
        // aside meanwhile: everything after the teleport is static world.
        bool assembleTeleportOut(int32_t startX, int32_t startY, int32_t startPlane,
                                 int32_t goalX, int32_t goalY, int32_t goalPlane,
                                 const CapabilitySnapshot *capabilities, Plan &outPlan);

        // Find the closest standable tile to (originX, originY) that belongs to
        // `area`. The transition's object tile is permitted to be blocked, so the
        // player walks to an adjacent walkable tile and interacts from there. The
        // origin tile itself wins when it qualifies; otherwise the innermost ring
        // with a candidate wins, and within it the tile nearest (nearX, nearY),
        // the player's cursor, so the approach walk is as short as it can be.
        bool resolveInteractTile(int32_t originX, int32_t originY, int32_t plane,
                                 int32_t area, int32_t nearX, int32_t nearY,
                                 int32_t &outX, int32_t &outY) const;

        // A tile a route to the goal may end on. area is -1 inside a dynamic
        // region, where nothing has a baked area.
        struct GoalTile
        {
            int32_t x;
            int32_t y;
            int32_t area;
            // Which step of the ranking found it and how far it is from the goal
            // (squared). Tiles that agree in both are equally good to end on.
            int32_t step{0};
            int32_t distanceSq{0};
        };

        // Tiles to end on for one goal, none twice.
        struct GoalTiles
        {
            // Tiles on the goal's own side; one more is kept for the fallback.
            static constexpr std::size_t kMaxOwnSide = 4;
            // As many as lie equally far from a goal within kGoalSnapRadius.
            static constexpr std::size_t kMaxTiles = 8;

            std::array<GoalTile, kMaxTiles> tiles{};
            std::size_t count{0};

            bool holdsArea(int32_t area) const
            {
                const std::span<const GoalTile> held = span();
                return std::any_of(held.begin(), held.end(),
                                   [&](const GoalTile &known) { return known.area == area; });
            }

            void add(const GoalTile &tile)
            {
                for (const GoalTile &known : span())
                {
                    if (known.x == tile.x && known.y == tile.y)
                    {
                        return;
                    }
                }
                tiles[count++] = tile;
            }

            std::span<const GoalTile> span() const
            {
                return {tiles.data(), count};
            }
        };

        // When the requested goal tile is blocked (off-area), the standable
        // tiles within kGoalSnapRadius to end on instead, best first:
        //   1. the nearest with no wall between it and the goal;
        //   2. the nearest on the goal's side of the walls, round a wall's end;
        //   3. the nearest of all, walls or not.
        // Of 1 and 2, the nearest in each area (in an instance, each patch of
        // ground that connects nearby), up to kMaxOwnSide. That one tile tells
        // whether a route gets there at all; equalGoalTiles has the others.
        // An object against a wall can only be used from its own side, and the
        // tile behind the wall is often just as near: a sink in a Seers' Village
        // house (2699,3472) sent every walk to the grass outside. The last is
        // there because the goal's own side can be out of reach (a locked door),
        // and a route that ends behind the wall beats none. Never a tile in one
        // of this plan's avoid boxes. Empty when the goal is buried too deep in
        // blocked terrain, or avoided ground, for any walkable stand-in.
        //
        // `requireArea` demands the stand-in also belong to a baked area — the
        // static-world case, where a tile with no area is unreachable by
        // definition. Inside a dynamic region nothing has a baked area, so the
        // instance path passes false.
        //
        // With requireArea, a stand-in in `startArea` or in an area any baked
        // edge touches is preferred to a nearer one in a sealed pocket: an NPC
        // behind a bar (the Blue Moon Inn's bartender at 3226,3399) stands with
        // the tiles beside him closed off by the counter, and snapping into
        // them left no route at all. The nearest tile of any area is the
        // fallback when nothing within reach is linked.
        GoalTiles resolveGoalTiles(int32_t goalX, int32_t goalY, int32_t plane, bool requireArea,
                                   int32_t startArea) const;

        // The tiles to end on for a goal in the static world: resolveGoalTiles
        // for a blocked one, else the goal itself, moved by snapOutOfPocket.
        GoalTiles standableGoals(int32_t goalX, int32_t goalY, int32_t plane,
                                 int32_t startArea) const;

        // The other tiles beside a blocked goal that rank equal to `found`, the
        // first of resolveGoalTiles' with a route: accepted by the same step, as
        // far from the goal, on the same side of the Wilderness line. On the same
        // patch of ground too, but not on that of a tile in `failed`, those tried
        // before it. Empty for a goal that was not blocked.
        GoalTiles equalGoalTiles(int32_t goalX, int32_t goalY, int32_t plane, int32_t startArea,
                                 std::span<const GoalTile> failed, const GoalTile &found) const;

        // Plan to the best of standableGoals that a route is found to, or to one
        // of its equalGoalTiles with a cheaper route (the order between them is
        // chance, and one can be a long way round). `improveTo(goal, ioBest,
        // ioHaveBest)` plans to one tile and replaces ioBest only with a cheaper
        // plan. False, outPlan untouched, when no tile has a route.
        template <typename ImproveFn>
        bool planToBestTile(int32_t goalX, int32_t goalY, int32_t goalPlane, int32_t startArea,
                            const ImproveFn &improveTo, Plan &outPlan);

        // assembleTeleportOut to one resolved goal tile, with any instance set
        // aside: improveTo for planToBestTile.
        void teleportToGoalTile(int32_t startX, int32_t startY, int32_t startPlane,
                                const GoalTile &goal, int32_t goalPlane,
                                const CapabilitySnapshot *capabilities,
                                Plan &ioBest, bool &ioHaveBest);

        // Standable, outside this plan's avoid boxes, in a baked area, and that
        // area is the start's or one some baked edge touches, so a route can get
        // there.
        bool isLinkedStandIn(int32_t x, int32_t y, int32_t plane, int32_t startArea) const;

        // `area` is not the start's and no baked edge touches it: nothing can
        // route into it.
        bool isSealedPocket(int32_t area, int32_t startArea) const;

        // A goal that can be stood on but sits in a sealed pocket is moved, like
        // a blocked goal, to a linked stand-in within kGoalSnapRadius. East
        // Ardougne's north bank goal 2614,3330 is the banker's tile behind the
        // booth row: standable, walled in, and every walk to it FAILED with no
        // route (live 2026-09-29). The stand-in is found by reachOutOfPocket, so
        // it is 2614,3332 across the booth, not 2614,3329 behind the south wall.
        // When nothing linked is in reach the goal is left as it is and the
        // query fails as it did before.
        void snapOutOfPocket(int32_t plane, int32_t startArea, int32_t &ioX, int32_t &ioY,
                             int32_t &ioArea) const;

        // Which end of the query reachOutOfPocket starts from. The rules differ:
        // a goal is only a tile to serve, so the reach may pass over objects
        // (a booth); the player's tile is where they really stand, so its own
        // wall bits are ignored and only tiles they can walk onto are entered.
        enum class ReachOrigin : uint8_t
        {
            Goal,
            Player,
        };

        // The nearest linked stand-in reachable from the origin by cardinal
        // steps that cross no wall edge, within kGoalSnapRadius, under the
        // origin's rules above. `otherEndArea`, the other endpoint's area,
        // counts as linked. False, outputs untouched, when none.
        bool reachOutOfPocket(ReachOrigin origin, int32_t originX, int32_t originY,
                              int32_t plane, int32_t otherEndArea, int32_t &outX,
                              int32_t &outY) const;

        // assemble for a start in the baked static world whose area is known.
        bool assembleStatic(int32_t startX, int32_t startY, int32_t startPlane,
                            int32_t startArea, int32_t goalX, int32_t goalY, int32_t goalPlane,
                            const CapabilitySnapshot *capabilities, Plan &outPlan);

        // assembleStatic to one resolved goal tile: improveTo for planToBestTile.
        void assembleToGoalTile(int32_t startX, int32_t startY, int32_t startPlane,
                                int32_t startArea, const GoalTile &goal, int32_t goalPlane,
                                const CapabilitySnapshot *capabilities,
                                Plan &ioBest, bool &ioHaveBest);

        // The player stands where the baked graph has no way out: on a blocked
        // tile (the Wendlewick mine's cave exit drops them on 3517,1694, inside
        // a rock the cache marks solid, and every walk from there FAILED with no
        // route, live 2026-09-30), or in a sealed pocket from which nothing
        // routes. Plan from the nearest linked tile reachOutOfPocket finds from
        // the player, with a first Walk step onto it. False, outPlan untouched,
        // when nothing linked is in reach or no route leaves the stand-in.
        bool assembleFromStartStandIn(int32_t startX, int32_t startY, int32_t startPlane,
                                      int32_t goalX, int32_t goalY, int32_t goalPlane,
                                      const CapabilitySnapshot *capabilities, Plan &outPlan);

        // Plan a route rowed over lake water (boat_water) when the player is
        // afloat, or when the goal is afloat and the player stands within
        // kBoardReachTiles of the water, replacing outPlan with Walk steps
        // planned with the view in boat mode. A start ashore gets a first Walk
        // step onto the nearest water, which the game rows the boat to; a goal
        // ashore is taken as the water tile nearest it within kShoreReachTiles.
        // False, with the view out of boat mode and outPlan untouched, when the
        // route is not a boat's or no rowable route exists.
        bool assembleBoatRoute(int32_t startX, int32_t startY, int32_t startPlane,
                               int32_t goalX, int32_t goalY, int32_t goalPlane, Plan &outPlan);

        // Plan a route wholly inside a dynamic region (instance), appending Walk
        // steps to outPlan. Returns false when either endpoint is outside the
        // descriptor grid, the planes differ, or no walkable route exists.
        bool assembleInstanceRoute(int32_t startX, int32_t startY, int32_t startPlane,
                                   int32_t goalX, int32_t goalY, int32_t goalPlane,
                                   Plan &outPlan);

        // The query's Wilderness rule, set by decideWilderness. A walk whose
        // start and goal both lie outside the Wilderness never enters it (PvP,
        // high-level monsters, item loss): every crossing that starts or lands
        // there is refused, as is every teleport landing there, and each walk
        // is fenced off its tiles. A start or goal inside lifts the rule, and
        // the route then enters only where its costs take it.
        //
        // Decided once per assemble from the query's own endpoints, never from
        // a sub-route's: a teleport landing is a sub-route start, and deciding
        // there would let a landing inside the Wilderness unlock it.
        void decideWilderness(bool isStartInside, int32_t goalX, int32_t goalY,
                              int32_t goalPlane);

        // The query's avoid areas (CapabilitySnapshot::avoidAreas) that hold
        // for this plan: every one except a box holding the start or the
        // goal, which is lifted, because a walk could otherwise never leave or
        // reach that tile. Decided once per assemble, from the start and goal
        // the caller gave, before either is moved to a tile beside it: a box
        // over such a tile still holds, and another side is looked for. Nor is
        // a sub-route's end one: a transition landing inside a box is refused,
        // not taken as a start.
        void decideAvoidBoxes(const CapabilitySnapshot *capabilities,
                              int32_t startX, int32_t startY, int32_t startPlane,
                              int32_t goalX, int32_t goalY, int32_t goalPlane);

        // fenceBoxes from the two decisions above.
        void rebuildFence();

        // True when the transition starts or lands in the Wilderness while
        // the rule is on, or in one of this plan's avoid boxes.
        bool isTransitionAvoided(uint32_t transitionIndex) const;

        // The boxes a walk inside `area` must not step into (the Wilderness
        // while its rule is on, and this plan's avoid boxes): empty when both
        // are off, or when the area's bounding box misses every box, so most
        // walks pay nothing for it. TileSearch::kAnyArea (a walk inside a
        // dynamic region, where no Wilderness rule applies) gets every box.
        std::span<const format::WildernessRegion> fenceBoxesFor(int32_t area) const;

        // The query's free-to-play rule, set by decideFreeToPlay: the land a
        // free-to-play query is held to, or null when the query is not
        // free-to-play or the artifact knows no free-to-play land. Members-only
        // transitions need no rule here; the snapshot already refuses them.
        void decideFreeToPlay(const CapabilitySnapshot *capabilities);

        // A free-to-play query to a goal off its land: nothing can reach it,
        // so the plan fails before any search runs.
        bool isGoalRefused(int32_t goalX, int32_t goalY, int32_t goalPlane) const;

        // The free-to-play land a walk inside `area` must not step off: null
        // when the rule is off or the area lies wholly on that land, so such
        // walks pay nothing for it.
        const format::F2pLand *freeToPlayFenceFor(int32_t area) const;

        // Refine (fromX, fromY) -> (toX, toY) inside `area` and append WALK
        // steps to outPlan. Each step's target advances at most kWalkStepTiles
        // along the refined path; the final step always lands on the end tile.
        // A zero-distance refinement appends nothing.
        bool appendWalkSegment(int32_t fromX, int32_t fromY, int32_t toX, int32_t toY,
                               int32_t plane, int32_t area, Plan &outPlan);

        // Take one baked area edge from the cursor: walk inside edge.fromArea to
        // the underlying transition's interact tile, emit the Transition step,
        // and snap the cursor to the transition's destination tile. The one
        // place a crossing is materialised — the area-route hop and the
        // near-goal-exit chain both come through here. Returns false on a bad
        // transition index, an illegal plane, a cursor that is not on the
        // transition's origin plane, no interact tile, or an unreachable walk.
        bool takeEdge(const format::AreaEdgeRecord &edge,
                      int32_t &cursorX, int32_t &cursorY, int32_t &cursorPlane,
                      Plan &outPlan);

        // One hop of the area route at areaPath.steps[pathIndex]: validate the
        // recorded edge index and take that edge. Returns false on any sub-step
        // failure (bad index, no interact-tile, unreachable).
        bool appendTransitionHop(std::size_t pathIndex,
                                 int32_t &cursorX, int32_t &cursorY, int32_t &cursorPlane,
                                 Plan &outPlan);

        // Run the seeded area-graph search startArea -> goalArea and stitch the
        // resulting area route into Walk/Transition steps, appending to outPlan
        // from (startX, startY, startPlane). `seeds` are the global-teleport
        // frontier seeds offered to the area search (empty = baked crossings
        // only). Returns false when no area route exists or a segment is
        // unreachable.
        bool assembleAreaRoute(int32_t startX, int32_t startY, int32_t startPlane,
                               int32_t startArea, int32_t goalX, int32_t goalY,
                               int32_t goalArea, const CapabilitySnapshot *capabilities,
                               std::span<const FrontierSeed> seeds, Plan &outPlan);

        // The baseline plan before any teleport-landing improvement: a pure
        // tile walk for a same-area query, otherwise the seeded area route.
        // Writes into outPlan (cleared first) and returns true on success.
        bool assembleBaseline(int32_t startX, int32_t startY, int32_t startPlane,
                              int32_t startArea, int32_t goalX, int32_t goalY,
                              int32_t goalArea, const CapabilitySnapshot *capabilities,
                              Plan &outPlan);

        // Emit a global-teleport Transition step at the cursor (cast in place)
        // and snap the cursor to the transition's destination. No-op when the
        // index is out of range or a plane is illegal.
        void emitGlobalTeleport(uint32_t transitionIndex,
                                int32_t &cursorX, int32_t &cursorY, int32_t &cursorPlane,
                                Plan &outPlan);

        // Populate seedScratch with one FrontierSeed per global-origin transition
        // whose Requirements the borrowed snapshot satisfies and whose dest tile
        // lands in a valid area. Cleared first; left empty when the caller has
        // already determined the start tile is not teleport-allowed.
        void buildGlobalTeleportSeeds(const CapabilitySnapshot *capabilities);

        // When AreaSearch recorded a frontier-seeded entry in areaPath, emit a
        // Transition step at the cursor (the start tile — global teleports cast
        // in place) and snap the cursor to the transition's destination tile.
        // No-op when the area route walked out of startArea normally or when the
        // recorded transition index is out of range.
        void emitLeadingTransition(int32_t &cursorX, int32_t &cursorY, int32_t &cursorPlane,
                                   Plan &outPlan);

        // A global teleport whose dest lands in the goal's area, paired with an
        // admissible lower-bound cost estimate (teleport cost + octile to goal)
        // used to order and prune candidates. seedIndex indexes seedScratch.
        struct TeleCandidate
        {
            float    estimate;
            uint32_t seedIndex;
        };

        // Cached metadata for one baked area edge whose underlying
        // transition's destination tile is within kNearGoalRadius of the
        // query's goal tile on the goal plane (an "exit near the goal").
        // Built once per assemble by scanNearGoalExits; the inner
        // teleport-landing loop matches by fromArea and prunes by
        // closingBound + seed.cost without re-fetching the underlying
        // TransitionRecord per pair.
        struct NearGoalEdge
        {
            int32_t edgeIdx;        // index into artifact->areaEdges()
            int32_t fromArea;       // hoisted from the AreaEdgeRecord
            // E.cost + octile(T.destX-goalX, T.destY-goalY). Adding
            // seed.cost yields an admissible lower bound on the realised
            // (teleport -> walk to edge interact tile -> edge -> closing
            // walk) plan for this pair; skipping when the bound already
            // beats the running best avoids the full assembleAreaRoute
            // call hidden inside tryTeleportNearGoalExit.
            float   closingBound;
        };

        // Fill nearGoalEdgeScratch with every baked, non-global area edge whose
        // transition lands within kNearGoalRadius of the goal on the goal
        // plane, via the reader's per-square edge buckets (3x3 squares around
        // the goal). Cleared first; the radius is goal-dependent.
        void scanNearGoalExits(int32_t goalX, int32_t goalY, int32_t goalPlane);

        // Order seedScratch's teleports by an admissible lower bound on the
        // plan they can produce (see improveWithTeleports), cheapest first,
        // into teleCandidateScratch.
        void rankTeleportCandidates(int32_t goalX, int32_t goalY, int32_t goalArea);

        // Teleport landing optimisation: realise, at tile level, every seedable
        // teleport as teleport -> baked area route -> closing walk (plus the
        // near-goal-exit chains), keeping the cheapest that beats ioBest.
        // Candidates are visited cheapest-bound first so the loop stops as soon
        // as no remaining one can win.
        void improveWithTeleports(int32_t startX, int32_t startY, int32_t startPlane,
                                  int32_t goalX, int32_t goalY, int32_t goalArea,
                                  const CapabilitySnapshot *capabilities,
                                  Plan &ioBest, bool &ioHaveBest);

        // Cast `seed` in place, then route from its destination to the goal
        // over baked crossings only. Writes into outAlt (cleared first).
        bool tryTeleportLanding(int32_t startX, int32_t startY, int32_t startPlane,
                                const FrontierSeed &seed,
                                int32_t goalX, int32_t goalY, int32_t goalArea,
                                const CapabilitySnapshot *capabilities, Plan &outAlt);

        // For every near-goal exit leaving `seed`'s landing area, price the
        // chained route (teleport -> walk -> exit -> closing route) and keep
        // it in ioBest when it wins. Pairs whose lower bound cannot beat
        // ioBest are skipped before any search runs.
        void tryNearGoalExits(int32_t startX, int32_t startY, int32_t startPlane,
                              const FrontierSeed &seed,
                              int32_t goalX, int32_t goalY, int32_t goalArea,
                              const CapabilitySnapshot *capabilities,
                              Plan &ioBest, bool &ioHaveBest);

        // Try a chained route — emit the global teleport in `seed`, walk inside
        // its destination area to `edge`'s origin, take `edge`, then run the
        // closing area route from `edge.toArea` to (goalX, goalY, goalArea).
        // Writes the resulting Plan into outAlt (cleared first) and returns
        // true on success. Failure leaves outAlt in an indeterminate state —
        // callers must treat outAlt as junk when the return is false. Used by
        // the teleport-landing optimisation to consider exits that AreaSearch
        // would not pick on area-cost alone but that drop the player next door
        // to the goal (the "dungeon-cape resource-dungeon" pattern called out
        // in improveWithTeleports).
        bool tryTeleportNearGoalExit(int32_t startX, int32_t startY, int32_t startPlane,
                                     const FrontierSeed &seed,
                                     const format::AreaEdgeRecord &edge,
                                     int32_t goalX, int32_t goalY, int32_t goalArea,
                                     const CapabilitySnapshot *capabilities,
                                     Plan &outAlt);

        const format::ArtifactReader *artifact;
        WorldView *view;
        AreaSearch *areaSearch;
        TileSearch *tileSearch;
        AreaPath areaPath;                       // reusable scratch for the area-level route
        TilePath tilePath;                       // reusable scratch for each refined segment
        std::vector<FrontierSeed> seedScratch;   // reusable scratch for global-teleport frontier seeds
        std::vector<TeleCandidate> teleCandidateScratch;  // reusable scratch for goal-area teleport ranking
        std::vector<NearGoalEdge> nearGoalEdgeScratch;   // reusable scratch for near-goal baked edges (idx + fromArea + closingBound)
        bool isWildernessAvoided{false};                 // the query in flight stays out of the Wilderness
        std::vector<format::WildernessRegion> avoidBoxes;  // the caller's avoid areas this plan holds to
        std::vector<format::WildernessRegion> fenceBoxes;  // Wilderness (when avoided) + avoidBoxes
        const format::F2pLand *freeToPlayLand{nullptr};  // the query in flight is held to this land
        std::vector<uint8_t> isAreaLinked;               // per area: some baked edge starts or ends in it
    };
}

#endif  // WORLDWALKER_RUNTIME_PATHASSEMBLER_H
