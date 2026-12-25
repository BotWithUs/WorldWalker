#ifndef WORLDWALKER_RUNTIME_TILESEARCH_H
#define WORLDWALKER_RUNTIME_TILESEARCH_H

#include "format/Artifact.h"
#include "format/F2pLand.h"
#include "runtime/CapabilitySnapshot.h"
#include "runtime/WorldView.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ww::runtime
{
    // One walkable tile on a refined path. Plane is fixed for a whole TilePath
    // (a tile-level walk never changes plane — plane changes are transitions), so
    // it is not repeated per tile.
    struct TilePoint
    {
        int32_t x;
        int32_t y;
    };

    // A refined tile-level path on a single plane: standable tiles from start
    // (front) to goal (back), each adjacent pair a single legal 8-direction step,
    // plus the total movement cost (cardinal 1.0, diagonal ~1.414). tiles is empty
    // when no path was found.
    // `hops` are the gates it goes through, in order: each leaves
    // tiles[tileIndex] and lands on tiles[tileIndex + 1], and its cost is in
    // the total. Only a walk that asks for gates (WalkFence::isTakingGates)
    // has any.
    struct TileHopStep
    {
        std::size_t tileIndex;
        uint32_t transitionIndex;
    };

    struct TilePath
    {
        std::vector<TilePoint> tiles;
        std::vector<TileHopStep> hops;
        float cost{};
    };

    // Ground one walk must keep off. Empty (the default) fences nothing.
    //   boxes       never step onto a tile inside any of these boxes: the
    //               Wilderness boxes of a walk that must stay out of the
    //               Wilderness, and the query's avoid areas. An area can reach
    //               across a box edge with no transition in the way (the
    //               mainland walks north of the wall east of Varrock), so
    //               refusing the crossings alone does not keep a walk out.
    //   freeToPlay  when set, never step from a tile on this free-to-play land
    //               onto one off it: a free-to-play account's walk. One way
    //               only, so a start the land does not cover can still walk
    //               onto it; and the goal must be on it unless the start is
    //               off it too.
    //   isTakingGates  go through the gates admitGates admitted. Off, a walk is
    //               only steps, as it must be in an instance (the baked gates
    //               are elsewhere) or for a caller that clicks tiles.
    struct WalkFence
    {
        std::span<const format::WildernessRegion> boxes;
        const format::F2pLand *freeToPlay{nullptr};
        bool isTakingGates{false};

        bool isEmpty() const
        {
            return boxes.empty() && freeToPlay == nullptr;
        }
    };

    // A priority-queue entry: an open node index keyed by its A* f-score.
    // Namespace-scope so the .cpp's heap comparator can name it.
    struct OpenTile
    {
        float priority;
        int32_t node;
    };

    // A* over the directional collision grid — the tile-level refinement that
    // walks within one area of the abstract route (Phase 3 plan). Movement is the
    // eight compass steps; each is gated by the directional wall edges on both the
    // source and target tile and, for diagonals, an anti-corner-cut rule (a
    // diagonal is legal only when both flanking cardinal steps are independently
    // legal), faithfully matching the prior nav stack's canMove. The cost metric
    // and octile heuristic are consistent, so A* returns a least-cost path.
    //
    // One instance per search context (ADR 0007): it borrows a WorldView (whose
    // clip/area cache it drives) and reuses its node/heap/closed-set scratch
    // across queries. Not thread-safe; the borrowed WorldView must outlive it.
    class TileSearch
    {
    public:
        // areaConstraint value meaning "no constraint — expand over any standable
        // tile". Used when the baked area graph does not describe the terrain
        // being searched, which is the case inside a dynamic region (instance).
        static constexpr int32_t kAnyArea = -1;

        explicit TileSearch(WorldView &view);

        TileSearch(const TileSearch &) = delete;
        TileSearch &operator=(const TileSearch &) = delete;
        TileSearch(TileSearch &&) = default;
        TileSearch &operator=(TileSearch &&) = default;

        // The gates a walk may go through until the next call: every same-area
        // edge the bake kept that is no cheaper than the straight walk between
        // its ends (a cheaper one is a ride, AreaSearch's business), under the
        // rules any crossing obeys. `capabilities` refuses excluded transitions,
        // disabled moves, members-only ones on a free-to-play query, and unmet
        // requirements; null admits all. `refusedBoxes` (the Wilderness while it
        // is avoided, the query's avoid areas) refuses a gate that starts or
        // lands in one. None is admitted before the first call.
        void admitGates(const CapabilitySnapshot *capabilities,
                        std::span<const format::WildernessRegion> refusedBoxes);

        // The transitions admitGates admitted, for tests.
        std::vector<uint32_t> admittedGates() const;

        // Least-cost walkable path from (startX,startY) to (goalX,goalY) on one
        // plane. When areaConstraint >= 0 the search stays within that area id (the
        // within-area refinement); pass -1 to walk over any standable tile.
        // Returns false (outPath.tiles empty) when an endpoint is unstandable or
        // violates the area constraint, or the goal is unreachable within the
        // expansion budget; a start == goal query yields a single-tile path.
        bool findPath(int32_t startX, int32_t startY, int32_t goalX, int32_t goalY,
                      int32_t plane, int32_t areaConstraint, TilePath &outPath);

        // As above, but never crossing `fence` (WalkFence). An empty fence is
        // the plain search.
        bool findPath(int32_t startX, int32_t startY, int32_t goalX, int32_t goalY,
                      int32_t plane, int32_t areaConstraint, const WalkFence &fence,
                      TilePath &outPath);

        // Whether some least-step walk from start to `goal` on one plane
        // steps onto a tile inside one of `boxes`, `goal` itself included.
        // The steps are this search's eight, with its wall and corner rules,
        // but every one counts the same, as the game's own pathfinder counts
        // a walk: a walk click hands the route to that pathfinder, which may
        // take any of its least-step walks. Looks within `reach` steps of
        // start only, so a goal not reached there, or not standable, answers
        // true: nothing is shown clear.
        bool canShortestWalkEnter(int32_t startX, int32_t startY, TilePoint goal, int32_t plane,
                                  std::span<const format::WildernessRegion> boxes, int32_t reach);

        // The tile with the fewest steps left to `goal` among those that lie
        // on some least-step walk from start to `goal`, short of it, at least
        // minTiles (Chebyshev) and at most maxTiles in a straight line from
        // start, and that no least-step walk from start reaches through a box
        // tile, the tile itself included. Steps are counted as
        // canShortestWalkEnter counts them, within `reach` steps of start.
        // nullopt when there is no such tile, or start is not standable.
        std::optional<TilePoint> clearestStepTowards(int32_t startX, int32_t startY, TilePoint goal,
                                                     int32_t plane,
                                                     std::span<const format::WildernessRegion> boxes,
                                                     int32_t reach, int32_t minTiles, int32_t maxTiles);

        // The steps of the least-step walk from start to `goal` on one plane,
        // counted as canShortestWalkEnter counts them, when it takes at most
        // `limit` steps; nullopt when it takes more, there is none, or
        // either end is not standable.
        std::optional<int32_t> walkStepsWithin(int32_t startX, int32_t startY, TilePoint goal,
                                               int32_t plane, int32_t limit);

        // Whether the last findPath already proves there is no path from its
        // start to (x, y) under its constraint and fence: it failed after
        // visiting every tile it could reach, and that one is not among them.
        // False when it succeeded, ran out of budget or was refused outright.
        bool isRuledOut(int32_t x, int32_t y, int32_t plane) const;

    private:
        struct Node
        {
            int32_t x;
            int32_t y;
            float g;
            int32_t parent;
            int32_t viaGate;   // gates index this node was reached through, or -1
        };

        // A same-area edge as a step from its origin tile.
        struct Gate
        {
            uint64_t originKey;
            int32_t destX;
            int32_t destY;
            float cost;
            uint32_t transitionIndex;
            bool isAdmitted;
        };

        void indexGates();
        // Offer the admitted gates that start on the node's tile.
        void enqueueGates(int32_t curIndex, int32_t goalX, int32_t goalY, int32_t plane);

        bool acceptsEndpoints(int32_t startX, int32_t startY, int32_t goalX, int32_t goalY,
                              int32_t plane, int32_t areaConstraint);

        // currentFence's free-to-play side, for one tile. True when there is
        // no free-to-play fence.
        bool isOnFreeToPlayLand(int32_t x, int32_t y, int32_t plane) const;

        // What stepping onto (x, y) costs on top of the step itself, on a walk
        // fenced out of the Wilderness: a margin cost when a box tile that
        // (x, y)'s own area stands on lies within the margin. Nothing when
        // the walk is not fenced, or when every box tile near (x, y) is
        // unstandable or in another area (behind a wall, such as the
        // Edgeville ditch). See kFenceMargin in the .cpp.
        float fenceMarginCost(int32_t x, int32_t y, int32_t plane) const;

        // Legality + neighbor coordinates + neighbor clip word for direction
        // `dir` off (fx, fy) given the already-fetched fromFlags. Reads the
        // destination clip word exactly once (the source's wall bit is
        // tested off the hoisted fromFlags, and the standable + opposite-
        // side wall bit + stand-blocked all come from the single fetched
        // toFlags). On success writes outNx/outNy; returns false on any
        // blocker. The area-constraint check is the only remaining view
        // call beyond clipAt.
        bool tryStep(int32_t fx, int32_t fy, uint32_t fromFlags, int dir,
                     int32_t plane, int32_t areaConstraint,
                     int32_t &outNx, int32_t &outNy);

        // One step `dir` off (fx, fy) with no area or fence, under expand()'s
        // corner rule: a diagonal only when both flanking cardinals are legal.
        bool canStep(int32_t fx, int32_t fy, int dir, int32_t plane, int32_t &outNx,
                     int32_t &outNy);

        // Least-step counts over the (2 * reach + 1)-square window centred on
        // (centreX, centreY), up to `limit` steps: out of (ox, oy), or into it
        // when `isInbound`. -1 where not reached. Indexed by windowCell.
        void stepCounts(int32_t ox, int32_t oy, int32_t centreX, int32_t centreY, int32_t plane,
                        int32_t reach, int32_t limit, bool isInbound,
                        std::vector<int32_t> &outCounts);

        // Per cell of that window, given fromStart (stepCounts out of the
        // centre): 1 where some least-step walk from the centre steps onto a
        // box tile, the cell itself included. A cell is reached through a box
        // when it is in one, or when a cell one step nearer that steps onto
        // it is.
        std::vector<uint8_t> boxReachedCells(int32_t centreX, int32_t centreY, int32_t plane,
                                             std::span<const format::WildernessRegion> boxes,
                                             int32_t reach, const std::vector<int32_t> &fromStart);

        // Try to enqueue (nx, ny) as a new open node parented at curIndex
        // with g-cost curG + stepCost. No-op when the tile is already
        // settled. Used by expand() to share the heap-push body between
        // cardinals and diagonals.
        void enqueueNeighbor(int32_t curIndex, float curG, int32_t nx, int32_t ny,
                             float stepCost, int32_t goalX, int32_t goalY, int32_t plane,
                             int32_t viaGate = -1);

        void expand(int32_t curIndex, int32_t goalX, int32_t goalY, int32_t plane, int32_t areaConstraint);
        void reconstruct(int32_t endIndex, TilePath &outPath) const;

        WorldView *view;
        std::vector<Gate> gates;                 // sorted by originKey
        std::vector<uint64_t> gateFilter;        // one bit per tile modulo 256: clear = no gate starts there
        std::vector<Node> nodes;                 // node arena (scratch)
        std::vector<OpenTile> openHeap;          // binary min-heap of open node indices (scratch)
        bool isReachExhausted{false};            // the last findPath failed with nothing left to visit
        // Phase 2: the closed set is now an epoch-stamped grid backed by
        // WorldView (per-(square, plane) uint32 stamps). The epoch is bumped
        // at the top of each findPath via view.beginTileSearch() so prior
        // marks read as stale without wiping anything. visitedEpoch holds
        // the current value for this findPath; isTileClosed / markTileClosed
        // on WorldView use it as the comparison key.
        uint32_t visitedEpoch{0};
        WalkFence currentFence;                  // borrowed for one findPath
        bool isExpandingFromFreeToPlay{false};   // expand()'s source tile is free-to-play land
    };
}

#endif  // WORLDWALKER_RUNTIME_TILESEARCH_H
