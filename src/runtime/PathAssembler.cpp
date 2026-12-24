#include "runtime/PathAssembler.h"

#include "data/Transitions.h"
#include "format/Artifact.h"
#include "format/ClipFlags.h"
#include "runtime/BoatWater.h"
#include "runtime/InstanceMap.h"
#include "runtime/TeleportPolicy.h"
#include "runtime/TileScan.h"
#include "runtime/WorldView.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <span>
#include <utility>

namespace ww::runtime
{
    namespace
    {
        // Tunable: maximum tiles per emitted WALK step. Kept short on purpose:
        // the executor clicks ahead over a random stride of these steps
        // (Executor::chooseHop), so they are the points it picks its clicks
        // from, and a finer grid gives it more of them. The planner itself
        // stays deterministic; every random choice is the executor's.
        constexpr std::size_t kWalkStepTiles = 8;

        // How far from lake water a player ashore may stand for a goal on the
        // water to be planned as a boat route, its first step a click onto the
        // nearest water. Ed's shed, where the boat is rented, is 17 tiles from
        // the open lake (src/runtime/BoatWaterRuns.inc); 20 is the agent's
        // direct click reach.
        constexpr int32_t kBoardReachTiles = 20;

        // How far from a goal ashore a rowed route looks for the water tile to
        // end on, the shore nearest the goal.
        constexpr int32_t kShoreReachTiles = 32;

        // Chebyshev radius searched around a blocked goal tile for the nearest
        // standable stand-in. A flag dropped on a wall, a closed door, or the
        // footprint of an object (e.g. a ladder tile) is not itself standable;
        // rather than fail the whole query, snap the goal to the closest walkable
        // tile so the route lands the player as near the requested spot as the
        // collision allows. 3 reaches across a 2-wide object plus its wall ring.
        constexpr int32_t kGoalSnapRadius = 3;

        // Whether the straight line between two tiles of one plane misses every
        // box, both ends included.
        bool isLineClear(std::span<const format::WildernessRegion> boxes, int32_t fromX,
                         int32_t fromY, int32_t toX, int32_t toY, int32_t plane)
        {
            const int32_t length = std::max(std::abs(toX - fromX), std::abs(toY - fromY));
            for (int32_t i = 0; !boxes.empty() && i <= length; ++i)
            {
                const int32_t x = length == 0 ? fromX : fromX + (toX - fromX) * i / length;
                const int32_t y = length == 0 ? fromY : fromY + (toY - fromY) * i / length;
                if (isInAnyBox(boxes, x, y, plane))
                {
                    return false;
                }
            }
            return true;
        }

        // One cardinal step of the reach out of a sealed pocket, with the wall
        // bit checked on the source tile and the opposite bit on the target (a
        // step is walled off when either endpoint carries its bit; ClipFlags.h).
        struct ReachStep
        {
            int32_t dx;
            int32_t dy;
            uint32_t fromWall;
            uint32_t toWall;
        };

        constexpr ReachStep kReachSteps[4] = {
            {0, 1, format::CLIP_WALL_N, format::CLIP_WALL_S},
            {1, 0, format::CLIP_WALL_E, format::CLIP_WALL_W},
            {0, -1, format::CLIP_WALL_S, format::CLIP_WALL_N},
            {-1, 0, format::CLIP_WALL_W, format::CLIP_WALL_E},
        };

        // Side of the square box the reach explores: kGoalSnapRadius each way.
        constexpr int32_t kReachSide = 2 * kGoalSnapRadius + 1;
        constexpr std::size_t kReachTiles = static_cast<std::size_t>(kReachSide * kReachSide);

        // The tiles within kGoalSnapRadius of an origin that cardinal steps
        // reach without crossing a wall edge, nearest first.
        struct ReachField
        {
            int32_t originX{0};
            int32_t originY{0};
            std::array<uint8_t, kReachTiles> stepsPlusOne{};  // by slot; 0 = not reached
            std::array<std::pair<int32_t, int32_t>, kReachTiles> tiles{};
            std::size_t count{0};

            bool isInBox(int32_t x, int32_t y) const
            {
                return std::abs(x - originX) <= kGoalSnapRadius
                    && std::abs(y - originY) <= kGoalSnapRadius;
            }

            std::size_t slot(int32_t x, int32_t y) const
            {
                return static_cast<std::size_t>((x - originX + kGoalSnapRadius) * kReachSide
                                                + (y - originY + kGoalSnapRadius));
            }

            bool isReached(int32_t x, int32_t y) const
            {
                return isInBox(x, y) && stepsPlusOne[slot(x, y)] != 0u;
            }

            // Reached with no step out of the way: no wall between it and the
            // origin, not even one the reach had to go round.
            bool isReachedDirectly(int32_t x, int32_t y) const
            {
                return isReached(x, y)
                    && stepsPlusOne[slot(x, y)] - 1
                           == std::abs(x - originX) + std::abs(y - originY);
            }

            void add(int32_t x, int32_t y, uint8_t steps)
            {
                stepsPlusOne[slot(x, y)] = static_cast<uint8_t>(steps + 1u);
                tiles[count++] = {x, y};
            }
        };

        enum class ReachRule : uint8_t
        {
            OverObjects,  // from a goal: also enters tiles an object fills (a bank booth, a
                          // counter), so what is reached is the side it is served from
            Walk,         // from a tile to stand on: only standable tiles are entered
            Player,       // Walk, but the origin's own wall bits are not trusted, since the
                          // player really stands there
        };

        // Breadth-first over the box around the origin. `closed` are boxes a walk
        // may not enter (avoid areas).
        ReachField reachAround(WorldView &view, ReachRule rule,
                               std::span<const format::WildernessRegion> closed, int32_t originX,
                               int32_t originY, int32_t plane)
        {
            const bool isWalk = rule != ReachRule::OverObjects;
            ReachField field{originX, originY};
            field.add(originX, originY, 0u);
            for (std::size_t head = 0; head < field.count; ++head)
            {
                const auto [x, y] = field.tiles[head];
                const uint32_t fromClip = rule == ReachRule::Player && head == 0
                    ? 0u
                    : view.clipAt(x, y, plane);
                const uint8_t steps = field.stepsPlusOne[field.slot(x, y)];
                for (const ReachStep &step : kReachSteps)
                {
                    const int32_t nx = x + step.dx;
                    const int32_t ny = y + step.dy;
                    if (!field.isInBox(nx, ny) || field.isReached(nx, ny)
                        || (fromClip & step.fromWall) != 0u
                        || (view.clipAt(nx, ny, plane) & step.toWall) != 0u
                        || (isWalk
                            && (!view.isStandable(nx, ny, plane)
                                || isInAnyBox(closed, nx, ny, plane))))
                    {
                        continue;
                    }
                    field.add(nx, ny, steps);
                }
            }
            return field;
        }

        // Chebyshev radius from a baked transition's destination tile to the
        // goal tile (same plane only) below which the transition counts as a
        // "near-goal exit" — an alternative way to leave a teleport's landing
        // area that drops the player close to the goal. AreaSearch picks edges
        // by area-graph cost alone, so a single-edge exit that lands far from
        // the goal can beat a two-edge chain whose second edge drops you next
        // door. The teleport-landing loop tries each candidate in this radius
        // as an alternative second hop after the teleport, comparing realised
        // costs. ~1.5 screens — wide enough to catch the dungeon-cape resource
        // dungeon exits called out below, tight enough that only a handful of
        // edges qualify per query.
        constexpr int32_t kNearGoalRadius = 24;

        // Square half-width covering kNearGoalRadius: with a 64-tile mapsquare
        // the dest can sit at most one square away (worst case when the goal
        // hugs its own square's edge), so the exit scan visits a 3x3 grid.
        constexpr int kNearGoalSquareRadius = 1;

        constexpr uint32_t kNoTransitionIndex = std::numeric_limits<uint32_t>::max();

        // Sets a WorldView's instance aside for a scope and puts it back on
        // every exit, so a static-world plan made from inside an instance
        // cannot leave the view resolving through the wrong map.
        class InstanceSuspension
        {
        public:
            explicit InstanceSuspension(WorldView &target)
                : view(target),
                  saved(target.instanceMap())
            {
                view.setInstance(nullptr);
            }

            ~InstanceSuspension()
            {
                view.setInstance(saved);
            }

            InstanceSuspension(const InstanceSuspension &) = delete;
            InstanceSuspension &operator=(const InstanceSuspension &) = delete;

        private:
            WorldView &view;
            const InstanceMap *saved;
        };

        // Plane is stored as uint8_t on the wire but flows through the assembler
        // as int32_t. Reject anything outside the baked range so a malformed
        // transition or a logic error upstream never silently truncates into a
        // valid-looking plane byte (cpp-rules: don't paper over invariants with
        // unchecked casts — Step plane must be 0..3 by construction).
        bool isLegalPlane(int32_t plane)
        {
            return plane >= 0 && plane < format::kClipPlanes;
        }

        // Append a Walk step targeting (x, y, plane). Keeps the construction in one
        // place so the pad byte is always zero-initialized; returns false (without
        // mutating the plan) when the plane is out of range.
        bool pushWalk(Plan &plan, int32_t x, int32_t y, int32_t plane)
        {
            if (!isLegalPlane(plane))
            {
                return false;
            }
            plan.steps.push_back({StepKind::Walk, static_cast<uint8_t>(plane), 0u,
                                  x, y, kNoTransitionIndex});
            return true;
        }

        // True when a baked transition's destination is within kNearGoalRadius
        // (Chebyshev) of the goal tile on the same plane. Cross-plane edges
        // never qualify — octile distance across a plane band is meaningless,
        // and a transition whose destination plane disagrees with the goal
        // plane needs at least one more plane-changing hop the scan would not
        // see.
        bool isNearGoalExit(const format::TransitionRecord &t,
                            int32_t goalX, int32_t goalY, int32_t goalPlane)
        {
            if (static_cast<int32_t>(t.destPlane) != goalPlane)
            {
                return false;
            }
            const int32_t dx = std::abs(t.destX - goalX);
            const int32_t dy = std::abs(t.destY - goalY);
            return std::max(dx, dy) <= kNearGoalRadius;
        }

        // Adopt `candidate` as the best plan so far when it is the first one or
        // strictly cheaper than the incumbent. Moves out of candidate on adopt.
        void keepIfCheaper(Plan &candidate, Plan &ioBest, bool &ioHaveBest)
        {
            if (!ioHaveBest || candidate.cost < ioBest.cost)
            {
                ioBest = std::move(candidate);
                ioHaveBest = true;
            }
        }
    }

    PathAssembler::PathAssembler(const format::ArtifactReader &reader, WorldView &view,
                                 AreaSearch &areaSearch, TileSearch &tileSearch)
        : artifact(&reader),
          view(&view),
          areaSearch(&areaSearch),
          tileSearch(&tileSearch),
          isAreaLinked(reader.areaNodes().size(), 0u)
    {
        for (const format::AreaEdgeRecord &edge : reader.areaEdges())
        {
            for (const int32_t area : {edge.fromArea, edge.toArea})
            {
                if (area >= 0 && static_cast<std::size_t>(area) < isAreaLinked.size())
                {
                    isAreaLinked[static_cast<std::size_t>(area)] = 1u;
                }
            }
        }
    }

    // The origin tile (r=0) wins when it is itself standable and in-area;
    // otherwise the innermost ring with a qualifying tile does, ranked by
    // distance to the cursor, so the result is always a closest valid
    // neighbour of the object that costs the least walking to reach.
    bool PathAssembler::resolveInteractTile(int32_t originX, int32_t originY, int32_t plane,
                                            int32_t area, int32_t nearX, int32_t nearY,
                                            int32_t &outX, int32_t &outY) const
    {
        // Never inside an avoid box: the walk to it is fenced off box tiles.
        const auto standableInArea = [&](int32_t x, int32_t y)
        {
            return view->isStandable(x, y, plane) && view->areaAt(x, y, plane) == area
                && !isInAnyBox(avoidBoxes, x, y, plane);
        };
        return findNearestTile(originX, originY, data::kTransitionApproachRadius, true,
                               standableInArea, nearX, nearY, outX, outY);
    }

    // Unlike resolveInteractTile this is not pinned to a known area — a blocked
    // tile has no area of its own — so it accepts the closest standable
    // neighbour that belongs to any area. The centre is skipped: the caller
    // already knows the goal tile itself is blocked. The last pass ignores the
    // walls; it is the only one that can answer with a tile behind one.
    PathAssembler::GoalTiles PathAssembler::resolveGoalTiles(int32_t goalX, int32_t goalY,
                                                             int32_t plane, bool requireArea,
                                                             int32_t startArea) const
    {
        const auto standIn = [&](int32_t x, int32_t y)
        {
            return view->isStandable(x, y, plane) && !isInAnyBox(avoidBoxes, x, y, plane)
                && (!requireArea || view->areaAt(x, y, plane) >= 0);
        };
        const auto preferred = [&](int32_t x, int32_t y)
        {
            return requireArea ? isLinkedStandIn(x, y, plane, startArea) : standIn(x, y);
        };
        const ReachField reach = reachAround(*view, ReachRule::OverObjects, {}, goalX, goalY, plane);
        const auto direct = [&](int32_t x, int32_t y)
        {
            return reach.isReachedDirectly(x, y) && preferred(x, y);
        };
        const auto sameSide = [&](int32_t x, int32_t y)
        {
            return reach.isReached(x, y) && preferred(x, y);
        };
        GoalTiles out;
        // Where a route to one tile fails, so does one to any tile that can be
        // walked to from it: its area, or in an instance, where there are no
        // areas, what a walk reaches from it nearby. Avoid areas can cut one area
        // in two, so with any of them it is the ground nearby as well. Another
        // area beside the goal may still be open (a counter with a locked room
        // behind it).
        std::array<ReachField, GoalTiles::kMaxOwnSide> walkable{};
        const auto isTried = [&](int32_t x, int32_t y)
        {
            if (requireArea && avoidBoxes.empty())
            {
                return out.holdsArea(view->areaAt(x, y, plane));
            }
            const std::span<const ReachField> tried(walkable.data(), out.count);
            return std::any_of(tried.begin(), tried.end(),
                               [&](const ReachField &field) { return field.isReached(x, y); });
        };
        const auto addOwnSide = [&](const auto &accept)
        {
            const auto untried = [&](int32_t x, int32_t y)
            {
                return accept(x, y) && !isTried(x, y);
            };
            GoalTile tile{0, 0, -1};
            while (out.count < GoalTiles::kMaxOwnSide
                   && findNearestTile(goalX, goalY, kGoalSnapRadius, false, untried, tile.x, tile.y))
            {
                tile.area = requireArea ? view->areaAt(tile.x, tile.y, plane) : -1;
                walkable[out.count] =
                    reachAround(*view, ReachRule::Walk, avoidBoxes, tile.x, tile.y, plane);
                out.add(tile);
            }
        };
        addOwnSide(direct);
        addOwnSide(sameSide);
        GoalTile nearest{0, 0, -1};
        const bool isFound =
            findNearestTile(goalX, goalY, kGoalSnapRadius, false, preferred, nearest.x, nearest.y)
            || findNearestTile(goalX, goalY, kGoalSnapRadius, false, standIn, nearest.x, nearest.y);
        // Always held, also where isTried says a route would fail, so that no goal
        // loses the route it had: the Wilderness rule goes by the tile, and in an
        // instance a failed search rules this one out at no cost.
        if (isFound)
        {
            nearest.area = requireArea ? view->areaAt(nearest.x, nearest.y, plane) : -1;
            out.add(nearest);
        }
        return out;
    }

    bool PathAssembler::isLinkedStandIn(int32_t x, int32_t y, int32_t plane,
                                        int32_t startArea) const
    {
        if (!view->isStandable(x, y, plane) || isInAnyBox(avoidBoxes, x, y, plane))
        {
            return false;
        }
        const int32_t area = view->areaAt(x, y, plane);
        return area >= 0
            && (area == startArea || isAreaLinked[static_cast<std::size_t>(area)] != 0u);
    }

    bool PathAssembler::isSealedPocket(int32_t area, int32_t startArea) const
    {
        return area >= 0 && area != startArea
            && static_cast<std::size_t>(area) < isAreaLinked.size()
            && isAreaLinked[static_cast<std::size_t>(area)] == 0u;
    }

    // The first linked stand-in in the order reached, so from a goal it is on
    // the side the goal is served from, not behind a wall that happens to be
    // just as near.
    bool PathAssembler::reachOutOfPocket(ReachOrigin origin, int32_t originX, int32_t originY,
                                         int32_t plane, int32_t otherEndArea, int32_t &outX,
                                         int32_t &outY) const
    {
        const ReachField reach =
            reachAround(*view, origin == ReachOrigin::Player ? ReachRule::Player
                                                             : ReachRule::OverObjects,
                        avoidBoxes, originX, originY, plane);
        for (std::size_t i = 0; i < reach.count; ++i)
        {
            const auto [x, y] = reach.tiles[i];
            if (isLinkedStandIn(x, y, plane, otherEndArea))
            {
                outX = x;
                outY = y;
                return true;
            }
        }
        return false;
    }

    void PathAssembler::snapOutOfPocket(int32_t plane, int32_t startArea, int32_t &ioX,
                                        int32_t &ioY, int32_t &ioArea) const
    {
        int32_t x = ioX;
        int32_t y = ioY;
        if (!isSealedPocket(ioArea, startArea)
            || !reachOutOfPocket(ReachOrigin::Goal, ioX, ioY, plane, startArea, x, y))
        {
            return;
        }
        ioX = x;
        ioY = y;
        ioArea = view->areaAt(x, y, plane);
    }

    // Plan a route wholly inside a dynamic region (instance).
    //
    // None of the baked graph applies here. An instance is stitched from 8x8
    // chunks copied out of scattered source regions whose areas are unrelated to
    // each other, and the footprint the instance occupies is not baked at all —
    // so areaAt answers -1 for every tile in it and the area-level backbone has
    // nothing to route over. What survives is per-tile collision, which
    // WorldView resolves through the chunk descriptors. This is therefore a plain
    // tile-level A* with the area constraint off, split into Walk steps by the
    // same appendWalkSegment the static path uses.
    //
    // Three limits, deliberate rather than accidental:
    //   * No transitions. Doors, ladders and stairs inside the instance are baked
    //     as area edges, and there are no areas here, so they are not used. A
    //     player-owned house does not need them; a Dungeoneering floor will.
    //   * No plane changes, for the same reason — a plane change IS a transition.
    //   * Both endpoints must lie inside the descriptor grid. Routing between an
    //     instance and the overworld needs an exit transition nothing bakes yet.
    //     Failing here is the honest answer: the static tiles that happen to share
    //     the instance's coordinates describe unrelated terrain, so planning
    //     through them would walk the avatar into scenery.
    bool PathAssembler::assembleInstanceRoute(int32_t startX, int32_t startY, int32_t startPlane,
                                              int32_t goalX, int32_t goalY, int32_t goalPlane,
                                              Plan &outPlan)
    {
        const InstanceMap *map = view->instanceMap();
        if (map == nullptr
            || !map->coversTile(startX, startY, startPlane)
            || !map->coversTile(goalX, goalY, goalPlane)
            || startPlane != goalPlane)
        {
            return false;
        }
        if (!view->isStandable(startX, startY, startPlane))
        {
            return false;
        }
        GoalTiles goals;
        if (view->isStandable(goalX, goalY, goalPlane))
        {
            goals.add({goalX, goalY, -1});
        }
        else
        {
            // Same courtesy the static path extends: a goal on a wall or an
            // object footprint snaps to a standable neighbour so the route
            // still lands the player against the intended spot.
            goals = resolveGoalTiles(goalX, goalY, goalPlane, false, -1);
        }
        bool hasFailed = false;
        for (const GoalTile &goal : goals.span())
        {
            // Every search here starts from the player, so one that failed
            // answers for the other tiles too. Before the first one the answer
            // would be an earlier query's.
            if (hasFailed && tileSearch->isRuledOut(goal.x, goal.y, goalPlane))
            {
                continue;
            }
            // Appends nothing unless it finds a path.
            if (appendWalkSegment(startX, startY, goal.x, goal.y, startPlane,
                                  TileSearch::kAnyArea, outPlan))
            {
                return true;
            }
            hasFailed = true;
        }
        return false;
    }

    void PathAssembler::decideWilderness(bool isStartInside, int32_t goalX, int32_t goalY,
                                         int32_t goalPlane)
    {
        isWildernessAvoided = !isStartInside && !isInWilderness(*artifact, goalX, goalY, goalPlane);
        rebuildFence();
    }

    void PathAssembler::decideAvoidBoxes(const CapabilitySnapshot *capabilities,
                                         int32_t startX, int32_t startY, int32_t startPlane,
                                         int32_t goalX, int32_t goalY, int32_t goalPlane)
    {
        avoidBoxes.clear();
        if (capabilities != nullptr)
        {
            for (const format::WildernessRegion &box : capabilities->avoidAreas())
            {
                const std::span<const format::WildernessRegion> one(&box, 1u);
                const bool isEndpointInside = isInAnyBox(one, startX, startY, startPlane)
                    || isInAnyBox(one, goalX, goalY, goalPlane);
                if (!isEndpointInside)
                {
                    avoidBoxes.push_back(box);
                }
            }
        }
        rebuildFence();
    }

    void PathAssembler::rebuildFence()
    {
        fenceBoxes.clear();
        if (isWildernessAvoided)
        {
            const std::span<const format::WildernessRegion> wild = artifact->wildernessRegions();
            fenceBoxes.assign(wild.begin(), wild.end());
        }
        fenceBoxes.insert(fenceBoxes.end(), avoidBoxes.begin(), avoidBoxes.end());
    }

    bool PathAssembler::isTransitionAvoided(uint32_t transitionIndex) const
    {
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        if (transitionIndex >= transitions.size())
        {
            return false;
        }
        const format::TransitionRecord &tx = transitions[transitionIndex];
        return (isWildernessAvoided && touchesWilderness(*artifact, tx))
            || touchesBoxes(avoidBoxes, tx);
    }

    std::span<const format::WildernessRegion> PathAssembler::fenceBoxesFor(int32_t area) const
    {
        if (fenceBoxes.empty())
        {
            return {};
        }
        if (area == TileSearch::kAnyArea)
        {
            return fenceBoxes;
        }
        const std::span<const format::AreaNodeRecord> nodes = artifact->areaNodes();
        if (area < 0 || static_cast<std::size_t>(area) >= nodes.size())
        {
            return {};
        }
        const format::AreaNodeRecord &node = nodes[static_cast<std::size_t>(area)];
        for (const format::WildernessRegion &w : fenceBoxes)
        {
            const bool isOverlapping = node.plane >= w.planeMin && node.plane <= w.planeMax
                && node.minX <= w.maxX && node.maxX >= w.minX
                && node.minY <= w.maxY && node.maxY >= w.minY;
            if (isOverlapping)
            {
                return fenceBoxes;
            }
        }
        return {};
    }

    void PathAssembler::decideFreeToPlay(const CapabilitySnapshot *capabilities)
    {
        const bool isFreeToPlay = capabilities != nullptr
            && capabilities->isRestrictedToFreeToPlay() && artifact->hasF2pZones();
        freeToPlayLand = isFreeToPlay ? &artifact->f2pLand() : nullptr;
    }

    bool PathAssembler::isGoalRefused(int32_t goalX, int32_t goalY, int32_t goalPlane) const
    {
        return freeToPlayLand != nullptr && !freeToPlayLand->isFreeToPlay(goalX, goalY, goalPlane);
    }

    const format::F2pLand *PathAssembler::freeToPlayFenceFor(int32_t area) const
    {
        const std::span<const uint8_t> classes = artifact->areaLandClasses();
        if (freeToPlayLand == nullptr)
        {
            return nullptr;
        }
        const bool isWhollyFree = area >= 0 && static_cast<std::size_t>(area) < classes.size()
            && classes[static_cast<std::size_t>(area)]
                   == static_cast<uint8_t>(format::LandClass::FreeToPlay);
        return isWhollyFree ? nullptr : freeToPlayLand;
    }

    bool PathAssembler::isRowRefusedToFree(int32_t fromX, int32_t fromY, int32_t toX, int32_t toY,
                                           int32_t plane)
    {
        // Without boxes the answer never hangs on them: a failed row is a
        // failed row, and the caller's own search gives it.
        if (freeToPlayLand == nullptr || avoidBoxes.empty())
        {
            return false;
        }
        const WalkFence landOnly{{}, freeToPlayFenceFor(TileSearch::kAnyArea)};
        return !tileSearch->findPath(fromX, fromY, toX, toY, plane, TileSearch::kAnyArea, landOnly,
                                     tilePath);
    }

    PathAssembler::BoatRoute PathAssembler::assembleBoatRoute(int32_t startX, int32_t startY,
                                                              int32_t startPlane, int32_t goalX,
                                                              int32_t goalY, int32_t goalPlane,
                                                              Plan &outPlan)
    {
        const bool isStartAfloat = boat_water::isWater(startX, startY, startPlane);
        const bool isGoalAfloat = boat_water::isWater(goalX, goalY, goalPlane);
        if (startPlane != goalPlane || (!isStartAfloat && !isGoalAfloat))
        {
            return BoatRoute::NotABoats;
        }
        int32_t fromX = startX;
        int32_t fromY = startY;
        int32_t toX = goalX;
        int32_t toY = goalY;
        // The water tile for the end ashore, when there is one: the nearest
        // that isOpen takes.
        const auto takeWater = [&](const auto &isOpen)
        {
            return (isStartAfloat
                    || boat_water::nearestWater(startX, startY, startPlane, kBoardReachTiles, isOpen,
                                                fromX, fromY))
                && (isGoalAfloat
                    || boat_water::nearestWater(goalX, goalY, goalPlane, kShoreReachTiles, isOpen,
                                                toX, toY));
        };
        if (!takeWater([](int32_t, int32_t) { return true; }))
        {
            return BoatRoute::NotABoats;
        }
        // A player ashore clicks the boarding tile from where they stand, so
        // the line to it is held clear as well.
        const auto isClear = [&](int32_t x, int32_t y)
        {
            return isStartAfloat ? !isInAnyBox(avoidBoxes, x, y, goalPlane)
                                 : isLineClear(avoidBoxes, startX, startY, x, y, startPlane);
        };
        view->setBoatMode(true);
        const TilePoint nearestFrom{fromX, fromY};
        const TilePoint nearestTo{toX, toY};
        Plan rowed;
        const auto row = [&]()
        {
            return appendWalkSegment(fromX, fromY, toX, toY, startPlane, TileSearch::kAnyArea, rowed);
        };
        const bool isWaterClear = takeWater(isClear);
        bool isRowed = isWaterClear && row();
        if (!isRowed && isWaterClear && !(isStartAfloat && isGoalAfloat) && !avoidBoxes.empty())
        {
            // The boxes can cut the nearest tile off from the rest of the lake.
            // A failed search from the end afloat knows all the water that end
            // can reach; from the start it has just been made.
            if (isGoalAfloat)
            {
                const WalkFence fence{fenceBoxesFor(TileSearch::kAnyArea),
                                      freeToPlayFenceFor(TileSearch::kAnyArea)};
                tileSearch->findPath(goalX, goalY, fromX, fromY, goalPlane, TileSearch::kAnyArea,
                                     fence, tilePath);
            }
            const auto isReachable = [&](int32_t x, int32_t y)
            {
                return isClear(x, y) && !tileSearch->isRuledOut(x, y, goalPlane);
            };
            isRowed = takeWater(isReachable) && row();
        }
        // A box may take a route away, never open one to a free-to-play account
        // that has none without it. So the nearest tiles, which the boxes have
        // no say in, settle whether the trip is a boat's; a row between those
        // very tiles has shown it already.
        const bool isBetweenNearest = fromX == nearestFrom.x && fromY == nearestFrom.y
            && toX == nearestTo.x && toY == nearestTo.y;
        if (!(isRowed && isBetweenNearest)
            && isRowRefusedToFree(nearestFrom.x, nearestFrom.y, nearestTo.x, nearestTo.y, startPlane))
        {
            view->setBoatMode(false);
            return BoatRoute::NotABoats;
        }
        if (!isRowed)
        {
            view->setBoatMode(false);
            return avoidBoxes.empty() ? BoatRoute::NotABoats : BoatRoute::Blocked;
        }
        outPlan.steps.clear();
        outPlan.cost = rowed.cost;
        if (!isStartAfloat)
        {
            pushWalk(outPlan, fromX, fromY, startPlane);
            outPlan.cost += octileDistance(fromX - startX, fromY - startY);
        }
        outPlan.steps.insert(outPlan.steps.end(), rowed.steps.begin(), rowed.steps.end());
        return BoatRoute::Rowed;
    }

    bool PathAssembler::appendWalkSegment(int32_t fromX, int32_t fromY, int32_t toX, int32_t toY,
                                          int32_t plane, int32_t area, Plan &outPlan)
    {
        if (!isLegalPlane(plane))
        {
            return false;
        }
        const WalkFence fence{fenceBoxesFor(area), freeToPlayFenceFor(area)};
        if (!tileSearch->findPath(fromX, fromY, toX, toY, plane, area, fence, tilePath))
        {
            return false;
        }
        outPlan.cost += tilePath.cost;
        const std::size_t n = tilePath.tiles.size();
        if (n <= 1)
        {
            return true;  // start == end: refined path has one tile, no movement to emit
        }
        // Walk steps advance by at most kWalkStepTiles tiles each; the final
        // step always lands on the last tile so the segment terminates exactly.
        // Reserve up front so a long segment (kMaxExpansions tiles in the worst
        // case) does not trigger geometric grows on outPlan.steps mid-emit.
        const std::size_t stepCount = (n - 1u + kWalkStepTiles - 1u) / kWalkStepTiles;
        outPlan.steps.reserve(outPlan.steps.size() + stepCount);
        const bool isBoxedWater = view->isBoatMode() && !fence.boxes.empty();
        std::size_t cursor = 0;
        while (cursor < n - 1)
        {
            std::size_t next = std::min(cursor + kWalkStepTiles, n - 1);
            // The search's margin off a box goes by baked areas, which water
            // has none of, so a rowed route can hug a box. Its steps are cut
            // short instead, until the way the game takes to one stays out.
            const TilePoint &at = tilePath.tiles[cursor];
            while (isBoxedWater && next > cursor + 1
                   && tileSearch->canShortestWalkEnter(at.x, at.y, tilePath.tiles[next], plane,
                                                       fence.boxes,
                                                       static_cast<int32_t>(kWalkStepTiles)))
            {
                --next;
            }
            const TilePoint &tp = tilePath.tiles[next];
            if (!pushWalk(outPlan, tp.x, tp.y, plane))
            {
                return false;
            }
            cursor = next;
        }
        return true;
    }

    bool PathAssembler::takeEdge(const format::AreaEdgeRecord &edge,
                                 int32_t &cursorX, int32_t &cursorY, int32_t &cursorPlane,
                                 Plan &outPlan)
    {
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        if (edge.transitionIndex >= transitions.size())
        {
            return false;
        }
        const format::TransitionRecord &tx = transitions[edge.transitionIndex];
        const int32_t originPlane = static_cast<int32_t>(tx.originPlane);
        const int32_t destPlane   = static_cast<int32_t>(tx.destPlane);
        if (!isLegalPlane(originPlane) || !isLegalPlane(destPlane))
        {
            return false;
        }
        // Walks cannot cross planes (Step.plane invariant). The walk toward the
        // interact tile must therefore run on the transition's origin plane —
        // which had better match the cursor's plane, because each area is
        // single-plane and the cursor sits in edge.fromArea. A mismatch means
        // either (a) the artifact has an AreaEdge whose origin plane disagrees
        // with its fromArea's plane — a build bug — or (b) the cursor drifted
        // across a plane without a Transition step. Both are bugs in something
        // upstream of us; failing loud beats walking on the wrong plane.
        if (cursorPlane != originPlane)
        {
            return false;
        }
        int32_t interactX = 0;
        int32_t interactY = 0;
        if (!resolveInteractTile(tx.originX, tx.originY, originPlane, edge.fromArea,
                                 cursorX, cursorY, interactX, interactY))
        {
            return false;
        }
        if (!appendWalkSegment(cursorX, cursorY, interactX, interactY, originPlane,
                               edge.fromArea, outPlan))
        {
            return false;
        }
        outPlan.steps.push_back({StepKind::Transition,
                                 static_cast<uint8_t>(originPlane), 0u,
                                 interactX, interactY, edge.transitionIndex});
        outPlan.cost += edge.cost;
        cursorX = tx.destX;
        cursorY = tx.destY;
        cursorPlane = destPlane;
        return true;
    }

    bool PathAssembler::appendTransitionHop(std::size_t pathIndex,
                                            int32_t &cursorX, int32_t &cursorY, int32_t &cursorPlane,
                                            Plan &outPlan)
    {
        const std::span<const format::AreaEdgeRecord> edges = artifact->areaEdges();
        const int32_t edgeIdx = areaPath.steps[pathIndex].viaEdge;
        if (edgeIdx < 0 || static_cast<std::size_t>(edgeIdx) >= edges.size())
        {
            return false;
        }
        return takeEdge(edges[static_cast<std::size_t>(edgeIdx)],
                        cursorX, cursorY, cursorPlane, outPlan);
    }

    bool PathAssembler::assemble(int32_t startX, int32_t startY, int32_t startPlane,
                                 int32_t goalX, int32_t goalY, int32_t goalPlane,
                                 Plan &outPlan)
    {
        return assemble(startX, startY, startPlane, goalX, goalY, goalPlane, nullptr, outPlan);
    }

    // Enumerate every Global-origin transition the borrowed snapshot accepts and
    // whose destination tile lies in a valid baked area, emitting one seed per
    // accepted candidate. Cleared at entry so the caller can always read the
    // resulting span without preconditioning. Caller decides upstream whether
    // the start tile is teleport-allowed; this routine only sees transitions.
    void PathAssembler::buildGlobalTeleportSeeds(const CapabilitySnapshot *capabilities)
    {
        seedScratch.clear();
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        const std::span<const format::RequirementRecord> reqs = artifact->requirements();
        // Walk the pre-indexed global-origin list (built once at artifact
        // load, kept in sync by append/truncate) instead of the full
        // transition span. Cuts a per-query O(transitions) scan — typically
        // 15k+ entries — to O(globals), usually a few dozen.
        const std::span<const uint32_t> globals = artifact->globalOriginTransitions();
        for (uint32_t i : globals)
        {
            const format::TransitionRecord &tx = transitions[i];
            const uint64_t end = static_cast<uint64_t>(tx.requirementStart) + tx.requirementCount;
            if (end > reqs.size())
            {
                continue;
            }
            if (isExcluded(capabilities, i) || isTransitionAvoided(i)
                || !meetsRequirements(capabilities,
                                      reqs.subspan(tx.requirementStart, tx.requirementCount),
                                      static_cast<data::TransitionKind>(tx.kind)))
            {
                continue;
            }
            const int32_t destArea =
                view->areaAt(tx.destX, tx.destY, static_cast<int32_t>(tx.destPlane));
            if (destArea < 0)
            {
                continue;
            }
            seedScratch.push_back({destArea, tx.cost, i});
        }
    }

    void PathAssembler::emitGlobalTeleport(uint32_t transitionIndex,
                                           int32_t &cursorX, int32_t &cursorY,
                                           int32_t &cursorPlane, Plan &outPlan)
    {
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        if (transitionIndex >= transitions.size())
        {
            return;
        }
        const format::TransitionRecord &tx = transitions[transitionIndex];
        if (!isLegalPlane(cursorPlane) || !isLegalPlane(static_cast<int32_t>(tx.destPlane)))
        {
            return;
        }
        // A global teleport is cast in place: the Transition step sits at the
        // current cursor (start tile), then the cursor snaps to the dest.
        outPlan.steps.push_back({StepKind::Transition,
                                 static_cast<uint8_t>(cursorPlane), 0u,
                                 cursorX, cursorY, transitionIndex});
        outPlan.cost += tx.cost;
        cursorX = tx.destX;
        cursorY = tx.destY;
        cursorPlane = static_cast<int32_t>(tx.destPlane);
    }

    void PathAssembler::emitLeadingTransition(int32_t &cursorX, int32_t &cursorY,
                                              int32_t &cursorPlane, Plan &outPlan)
    {
        if (areaPath.leadingTransition < 0)
        {
            return;
        }
        emitGlobalTeleport(static_cast<uint32_t>(areaPath.leadingTransition),
                           cursorX, cursorY, cursorPlane, outPlan);
    }

    // The chained-route alternative the near-goal exit scan builds. Casts the
    // teleport, takes the near-goal edge from its landing area, then defers the
    // rest of the route to assembleAreaRoute from the edge's other side.
    // Skipping ahead to a near-goal edge (instead of letting AreaSearch pick the
    // area-cheapest first hop) is the whole point: a single-edge exit at the
    // far end of a huge landing area can win on area cost yet lose by a
    // factor of ten once the intra-area walk is materialised.
    bool PathAssembler::tryTeleportNearGoalExit(int32_t startX, int32_t startY, int32_t startPlane,
                                                 const FrontierSeed &seed,
                                                 const format::AreaEdgeRecord &edge,
                                                 int32_t goalX, int32_t goalY, int32_t goalArea,
                                                 const CapabilitySnapshot *capabilities,
                                                 Plan &outAlt)
    {
        const std::span<const format::TransitionRecord> txs = artifact->transitions();
        if (edge.transitionIndex >= txs.size())
        {
            return false;
        }
        const format::TransitionRecord &T = txs[edge.transitionIndex];

        // The seed's transition was requirement-gated upstream, but this exit
        // edge's was not: the near-goal scan filters on geometry only. Gate it
        // here like every other crossing — a skill-gated shortcut the snapshot
        // rejects must not ride into the plan via the chained alternative (the
        // executor would fail it, and every re-plan would rebuild it).
        const std::span<const format::RequirementRecord> reqs = artifact->requirements();
        const uint64_t reqEnd = static_cast<uint64_t>(T.requirementStart) + T.requirementCount;
        if (reqEnd > reqs.size()
            || isExcluded(capabilities, edge.transitionIndex)
            || isTransitionAvoided(edge.transitionIndex)
            || !meetsRequirements(capabilities,
                                  reqs.subspan(T.requirementStart, T.requirementCount),
                                  static_cast<data::TransitionKind>(T.kind)))
        {
            return false;
        }

        outAlt.steps.clear();
        outAlt.cost = 0.0f;

        // Cast the teleport in place: cursor snaps from the player's tile to
        // the seed's destination tile, on the seed's destination plane. takeEdge
        // then insists the landing plane is the edge's origin plane — a teleport
        // landing on plane P followed by an edge whose origin is plane Q has no
        // walk between them, and the area-edge bookkeeping never bridges that.
        int32_t cx = startX;
        int32_t cy = startY;
        int32_t cp = startPlane;
        emitGlobalTeleport(seed.transitionIndex, cx, cy, cp, outAlt);
        if (!takeEdge(edge, cx, cy, cp, outAlt))
        {
            return false;
        }

        // Closing route runs over baked crossings only — the one global
        // teleport was already emitted, so the sub-route must not teleport
        // again (mirrors the noSeeds reasoning in improveWithTeleports).
        const std::span<const FrontierSeed> noSeeds{};
        return assembleAreaRoute(cx, cy, cp, edge.toArea, goalX, goalY, goalArea,
                                  capabilities, noSeeds, outAlt);
    }

    // Bucketed lookup: ArtifactReader::nearGoalEdgeBucket pre-groups baked
    // edges by (destPlane, destSquareX, destSquareY), so the scan visits only
    // the 3x3 squares within kNearGoalRadius (24 tiles, less than one square
    // width) of the goal instead of every baked edge. Each surviving entry
    // caches fromArea (skips the inner loop's edge re-deref) and a closing
    // lower bound (E.cost + octile(T.dest, goal)) used to prune the per-(seed,
    // edge) pair before any A* work.
    void PathAssembler::scanNearGoalExits(int32_t goalX, int32_t goalY, int32_t goalPlane)
    {
        nearGoalEdgeScratch.clear();
        const std::span<const format::TransitionRecord> txs = artifact->transitions();
        const std::span<const format::AreaEdgeRecord> edges = artifact->areaEdges();
        const int goalSquareX = goalX >> 6;
        const int goalSquareY = goalY >> 6;
        for (int dsy = -kNearGoalSquareRadius; dsy <= kNearGoalSquareRadius; ++dsy)
        {
            for (int dsx = -kNearGoalSquareRadius; dsx <= kNearGoalSquareRadius; ++dsx)
            {
                const std::span<const uint32_t> bucket =
                    artifact->nearGoalEdgeBucket(goalPlane, goalSquareX + dsx, goalSquareY + dsy);
                for (uint32_t edgeIdx : bucket)
                {
                    const format::AreaEdgeRecord &E = edges[edgeIdx];
                    const format::TransitionRecord &T = txs[E.transitionIndex];
                    if (!isNearGoalExit(T, goalX, goalY, goalPlane))
                    {
                        continue;
                    }
                    const float closingBound =
                        E.cost + octileDistance(T.destX - goalX, T.destY - goalY);
                    nearGoalEdgeScratch.push_back({static_cast<int32_t>(edgeIdx),
                                                   E.fromArea, closingBound});
                }
            }
        }
    }

    // Builds the plan into a local scratch and moves it into outPlan only on
    // success. Any failure leaves outPlan empty + cost zero, so a caller that
    // (incorrectly) inspects outPlan.steps.size() instead of the boolean
    // return sees a clean empty plan rather than partial garbage from the
    // hops that succeeded before the failing one.
    bool PathAssembler::assemble(int32_t startX, int32_t startY, int32_t startPlane,
                                 int32_t goalX, int32_t goalY, int32_t goalPlane,
                                 const CapabilitySnapshot *capabilities, Plan &outPlan)
    {
        outPlan.steps.clear();
        outPlan.cost = 0.0f;
        isWildernessAvoided = false;
        avoidBoxes.clear();
        fenceBoxes.clear();
        view->setBoatMode(false);
        decideFreeToPlay(capabilities);
        if (!isLegalPlane(startPlane) || !isLegalPlane(goalPlane))
        {
            return false;
        }
        // Inside a dynamic region the baked area graph describes none of the
        // terrain under the player, so the whole area-level machinery below —
        // areaAt endpoints, teleport seeding, the near-goal edge scan — is
        // skipped rather than fed coordinates it cannot describe.
        if (view->isInstanced())
        {
            decideAvoidBoxes(capabilities, startX, startY, startPlane, goalX, goalY, goalPlane);
            if (assembleInstanceRoute(startX, startY, startPlane,
                                      goalX, goalY, goalPlane, outPlan))
            {
                return true;
            }
            // The goal is outside the instance, and an instance has no baked
            // way out: only a teleport leaves it.
            return assembleTeleportOut(startX, startY, startPlane, goalX, goalY, goalPlane,
                                       capabilities, outPlan);
        }
        if (!view->isBakedTile(startX, startY, startPlane))
        {
            decideAvoidBoxes(capabilities, startX, startY, startPlane, goalX, goalY, goalPlane);
            return assembleTeleportOut(startX, startY, startPlane, goalX, goalY, goalPlane,
                                       capabilities, outPlan);
        }
        // Afloat, or bound for the water from beside it: the lake is solid to
        // every walking plan, so only a rowed route crosses it.
        // Where the avoid areas block the water there is no route: a walking plan
        // would end on the shore.
        decideAvoidBoxes(capabilities, startX, startY, startPlane, goalX, goalY, goalPlane);
        const BoatRoute boat =
            assembleBoatRoute(startX, startY, startPlane, goalX, goalY, goalPlane, outPlan);
        if (boat != BoatRoute::NotABoats)
        {
            return boat == BoatRoute::Rowed;
        }
        const int32_t startArea = view->areaAt(startX, startY, startPlane);
        if (startArea >= 0
            && assembleStatic(startX, startY, startPlane, startArea, goalX, goalY, goalPlane,
                              capabilities, outPlan))
        {
            return true;
        }
        // A start in a linked area that found no route is a real "no route":
        // walking a few tiles would not change it.
        if (startArea >= 0 && !isSealedPocket(startArea, -1))
        {
            return false;
        }
        return assembleFromStartStandIn(startX, startY, startPlane, goalX, goalY, goalPlane,
                                        capabilities, outPlan);
    }

    bool PathAssembler::assembleFromStartStandIn(int32_t startX, int32_t startY,
                                                 int32_t startPlane, int32_t goalX,
                                                 int32_t goalY, int32_t goalPlane,
                                                 const CapabilitySnapshot *capabilities,
                                                 Plan &outPlan)
    {
        const int32_t goalArea = view->areaAt(goalX, goalY, goalPlane);
        int32_t standInX = startX;
        int32_t standInY = startY;
        const bool isFound = reachOutOfPocket(ReachOrigin::Player, startX, startY, startPlane,
                                              goalArea, standInX, standInY);
        if (!isFound || (standInX == startX && standInY == startY))
        {
            return false;
        }
        Plan fromStandIn;
        const int32_t standInArea = view->areaAt(standInX, standInY, startPlane);
        if (!assembleStatic(standInX, standInY, startPlane, standInArea, goalX, goalY, goalPlane,
                            capabilities, fromStandIn))
        {
            return false;
        }
        // The first step walks the player off the start onto the stand-in; the
        // game's own pathing moves them, as it does from any tile they stand on.
        outPlan.steps.clear();
        outPlan.steps.reserve(fromStandIn.steps.size() + 1u);
        if (!pushWalk(outPlan, standInX, standInY, startPlane))
        {
            outPlan.steps.clear();
            return false;
        }
        outPlan.steps.insert(outPlan.steps.end(), fromStandIn.steps.begin(),
                             fromStandIn.steps.end());
        outPlan.cost = octileDistance(standInX - startX, standInY - startY) + fromStandIn.cost;
        return true;
    }

    bool PathAssembler::assembleStatic(int32_t startX, int32_t startY, int32_t startPlane,
                                       int32_t startArea, int32_t goalX, int32_t goalY,
                                       int32_t goalPlane, const CapabilitySnapshot *capabilities,
                                       Plan &outPlan)
    {
        if (isGoalRefused(goalX, goalY, goalPlane))
        {
            return false;
        }
        const GoalTiles goals = standableGoals(goalX, goalY, goalPlane, startArea);
        for (const GoalTile &goal : goals.span())
        {
            if (assembleToGoalTile(startX, startY, startPlane, startArea, goal, goalPlane,
                                   capabilities, outPlan))
            {
                return true;
            }
        }
        return false;
    }

    PathAssembler::GoalTiles PathAssembler::standableGoals(int32_t goalX, int32_t goalY,
                                                           int32_t plane, int32_t startArea) const
    {
        GoalTile goal{goalX, goalY, view->areaAt(goalX, goalY, plane)};
        if (goal.area < 0)
        {
            return resolveGoalTiles(goalX, goalY, plane, true, startArea);
        }
        snapOutOfPocket(plane, startArea, goal.x, goal.y, goal.area);
        GoalTiles out;
        out.add(goal);
        return out;
    }

    bool PathAssembler::assembleToGoalTile(int32_t startX, int32_t startY, int32_t startPlane,
                                           int32_t startArea, const GoalTile &goal,
                                           int32_t goalPlane,
                                           const CapabilitySnapshot *capabilities, Plan &outPlan)
    {
        const auto [goalX, goalY, goalArea] = goal;
        decideWilderness(isInWilderness(*artifact, startX, startY, startPlane),
                         goalX, goalY, goalPlane);

        // Teleport seeds feed both the inter-area backbone search and the
        // goal-area landing optimisation, so build them once up front. In
        // combat nothing is seeded: the game refuses the cast, so the plan
        // walks and the executor re-plans once combat ends.
        seedScratch.clear();
        const bool teleportAllowed =
            isTeleportAllowed(*artifact, capabilities, startX, startY, startPlane);
        if (teleportAllowed)
        {
            buildGlobalTeleportSeeds(capabilities);
        }
        scanNearGoalExits(goalX, goalY, goalPlane);

        Plan best;
        bool haveBest = assembleBaseline(startX, startY, startPlane, startArea,
                                         goalX, goalY, goalArea, capabilities, best);
        if (teleportAllowed)
        {
            improveWithTeleports(startX, startY, startPlane, goalX, goalY, goalArea,
                                 capabilities, best, haveBest);
        }
        if (!haveBest)
        {
            return false;
        }
        outPlan = std::move(best);
        return true;
    }

    bool PathAssembler::assembleTeleportOut(int32_t startX, int32_t startY, int32_t startPlane,
                                            int32_t goalX, int32_t goalY, int32_t goalPlane,
                                            const CapabilitySnapshot *capabilities,
                                            Plan &outPlan)
    {
        outPlan.steps.clear();
        outPlan.cost = 0.0f;
        if (!isLegalPlane(startPlane) || isInCombat(capabilities))
        {
            return false;
        }
        if (isGoalRefused(goalX, goalY, goalPlane))
        {
            return false;
        }
        const InstanceSuspension suspension(*view);
        const GoalTiles goals = standableGoals(goalX, goalY, goalPlane, -1);
        for (const GoalTile &goal : goals.span())
        {
            if (teleportToGoalTile(startX, startY, startPlane, goal, goalPlane, capabilities,
                                   outPlan))
            {
                return true;
            }
        }
        return false;
    }

    bool PathAssembler::teleportToGoalTile(int32_t startX, int32_t startY, int32_t startPlane,
                                           const GoalTile &goal, int32_t goalPlane,
                                           const CapabilitySnapshot *capabilities, Plan &outPlan)
    {
        const auto [goalX, goalY, goalArea] = goal;
        // The start is an instance or unbaked ground, never a Wilderness box.
        decideWilderness(false, goalX, goalY, goalPlane);
        buildGlobalTeleportSeeds(capabilities);
        if (seedScratch.empty())
        {
            return false;
        }
        scanNearGoalExits(goalX, goalY, goalPlane);
        Plan best;
        bool haveBest = false;
        improveWithTeleports(startX, startY, startPlane, goalX, goalY, goalArea,
                             capabilities, best, haveBest);
        if (!haveBest)
        {
            return false;
        }
        outPlan = std::move(best);
        return true;
    }

    // Baseline route: a same-area query is a pure tile-level walk; otherwise
    // the seeded area-graph search (which already teleports across area
    // boundaries when that is cheaper).
    bool PathAssembler::assembleBaseline(int32_t startX, int32_t startY, int32_t startPlane,
                                         int32_t startArea, int32_t goalX, int32_t goalY,
                                         int32_t goalArea, const CapabilitySnapshot *capabilities,
                                         Plan &outPlan)
    {
        outPlan.steps.clear();
        outPlan.cost = 0.0f;
        bool ok = false;
        if (startArea == goalArea)
        {
            ok = appendWalkSegment(startX, startY, goalX, goalY, startPlane, startArea, outPlan);
            // A ride across the area (a magic carpet between two desert
            // stations) can beat the walk; the walk-aware search weighs it.
            Plan ride;
            const bool isRide = areaSearch->hasIntraAreaEdges(startArea)
                && assembleAreaRoute(startX, startY, startPlane, startArea, goalX, goalY,
                                     goalArea, capabilities, {}, ride);
            if (isRide)
            {
                keepIfCheaper(ride, outPlan, ok);
            }
        }
        else
        {
            ok = assembleAreaRoute(startX, startY, startPlane, startArea,
                                   goalX, goalY, goalArea, capabilities,
                                   std::span<const FrontierSeed>(seedScratch), outPlan);
        }
        if (!ok)
        {
            outPlan.steps.clear();
            outPlan.cost = 0.0f;
        }
        return ok;
    }

    // Ordering uses an admissible lower-bound estimate so the landing scan
    // stops as soon as no remaining candidate can beat the best realised plan:
    //   - lands in the goal area: cost + octile(dest, goal). octile is a
    //     valid tile lower bound *within one area* (a single coordinate
    //     band), so this is tight.
    //   - lands elsewhere: cost alone. A stairs/ladder warps between
    //     coordinate bands, so octile(dest, goal) across it is meaningless
    //     (it would wildly over-estimate and prune real routes); the
    //     teleport cost is the only band-safe lower bound. This stays loose
    //     but correct — and because the closing area route adds real cost,
    //     such candidates are only realised when the baseline already costs
    //     more than the bare teleport (i.e. exactly when a teleport can win).
    void PathAssembler::rankTeleportCandidates(int32_t goalX, int32_t goalY, int32_t goalArea)
    {
        const std::span<const format::TransitionRecord> txs = artifact->transitions();
        teleCandidateScratch.clear();
        for (std::size_t s = 0; s < seedScratch.size(); ++s)
        {
            const FrontierSeed &seed = seedScratch[s];
            const format::TransitionRecord &tx = txs[seed.transitionIndex];
            const float estimate = seed.destArea == goalArea
                ? seed.cost + octileDistance(tx.destX - goalX, tx.destY - goalY)
                : seed.cost;
            teleCandidateScratch.push_back({estimate, static_cast<uint32_t>(s)});
        }
        std::sort(teleCandidateScratch.begin(), teleCandidateScratch.end(),
                  [](const TeleCandidate &a, const TeleCandidate &b)
                  { return a.estimate < b.estimate; });
    }

    // The area graph only knows that a teleport "reaches some area", not which
    // one lands CLOSEST to the goal in tile terms — and it never seeds for a
    // same-area query at all. Both matter when the goal sits deep inside a
    // huge area (the overworld landmass is only a handful of areas): the
    // nearest lodestone can save a several-hundred-tile walk, and a teleport
    // that lands in a *different* area one stairs/ladder away (e.g. a
    // dungeon-cape resource-dungeon landing that climbs straight out next to
    // the goal) can beat both the walk and any lodestone. So consider, at tile
    // level, every seedable teleport, realising teleport -> baked area route ->
    // closing walk and keeping the cheapest that beats the baseline.
    void PathAssembler::improveWithTeleports(int32_t startX, int32_t startY, int32_t startPlane,
                                             int32_t goalX, int32_t goalY, int32_t goalArea,
                                             const CapabilitySnapshot *capabilities,
                                             Plan &ioBest, bool &ioHaveBest)
    {
        rankTeleportCandidates(goalX, goalY, goalArea);
        for (const TeleCandidate &cand : teleCandidateScratch)
        {
            if (ioHaveBest && cand.estimate >= ioBest.cost)
            {
                break;  // estimate is a lower bound; nothing cheaper remains
            }
            const FrontierSeed &seed = seedScratch[cand.seedIndex];
            Plan tele;
            if (tryTeleportLanding(startX, startY, startPlane, seed,
                                   goalX, goalY, goalArea, capabilities, tele))
            {
                keepIfCheaper(tele, ioBest, ioHaveBest);
            }
            tryNearGoalExits(startX, startY, startPlane, seed,
                             goalX, goalY, goalArea, capabilities, ioBest, ioHaveBest);
        }
    }

    // From the teleport's dest, route to the goal: a closing walk when it
    // landed in the goal area, otherwise teleport-dest area -> goal area over
    // baked crossings plus the closing walk. Both are exactly what
    // assembleAreaRoute produces (a same-area area search yields a single
    // trivial step and just the closing walk). The closing route uses baked
    // crossings only — the one global teleport is already emitted, so the
    // sub-route must not teleport again (which would double-count and tangle
    // the cost accounting).
    bool PathAssembler::tryTeleportLanding(int32_t startX, int32_t startY, int32_t startPlane,
                                           const FrontierSeed &seed,
                                           int32_t goalX, int32_t goalY, int32_t goalArea,
                                           const CapabilitySnapshot *capabilities, Plan &outAlt)
    {
        outAlt.steps.clear();
        outAlt.cost = 0.0f;
        int32_t cx = startX;
        int32_t cy = startY;
        int32_t cp = startPlane;
        emitGlobalTeleport(seed.transitionIndex, cx, cy, cp, outAlt);
        const std::span<const FrontierSeed> noSeeds{};
        return assembleAreaRoute(cx, cy, cp, seed.destArea, goalX, goalY, goalArea,
                                 capabilities, noSeeds, outAlt);
    }

    // AreaSearch picks the first hop out of seed.destArea on area-cost alone,
    // so a single direct edge to goalArea wins over a two-edge chain even when
    // the chain's intra-area walk is an order of magnitude shorter — the
    // dungeon-cape resource-dungeon landing is exactly that pattern. For each
    // baked transition whose dest tile is near the goal and whose fromArea is
    // the seed's landing area, build and price the chained route and keep it
    // if it beats the incumbent. nearGoalEdgeScratch was filtered against goal
    // plane + global flag at scan time, so the body is just an area-match
    // filter, a bound check, and the realised-cost build.
    void PathAssembler::tryNearGoalExits(int32_t startX, int32_t startY, int32_t startPlane,
                                         const FrontierSeed &seed,
                                         int32_t goalX, int32_t goalY, int32_t goalArea,
                                         const CapabilitySnapshot *capabilities,
                                         Plan &ioBest, bool &ioHaveBest)
    {
        const std::span<const format::AreaEdgeRecord> edges = artifact->areaEdges();
        for (const NearGoalEdge &nge : nearGoalEdgeScratch)
        {
            if (nge.fromArea != seed.destArea)
            {
                continue;
            }
            // Lower bound on the realised chained plan: teleport cost
            // (seed.cost) + edge cost + admissible closing walk (the octile
            // distance from the edge's destination tile to the goal, baked
            // into closingBound at scan time). Skip the full
            // tryTeleportNearGoalExit — which runs a fresh assembleAreaRoute
            // internally — when this bound already can't beat the best plan.
            const float pairBound = seed.cost + nge.closingBound;
            if (ioHaveBest && pairBound >= ioBest.cost)
            {
                continue;
            }
            Plan alt;
            if (!tryTeleportNearGoalExit(startX, startY, startPlane, seed, edges[nge.edgeIdx],
                                         goalX, goalY, goalArea, capabilities, alt))
            {
                continue;
            }
            keepIfCheaper(alt, ioBest, ioHaveBest);
        }
    }

    // Cursor tracks the player's notional tile as the route plays out: walks
    // advance it, transitions snap it to the destination, the closing walk drives
    // it to the goal. A leading global teleport (recorded by AreaSearch in
    // areaPath.leadingTransition) snaps the cursor from start to the teleport's
    // destination before any walking — the player casts in place.
    bool PathAssembler::assembleAreaRoute(int32_t startX, int32_t startY, int32_t startPlane,
                                          int32_t startArea, int32_t goalX, int32_t goalY,
                                          int32_t goalArea,
                                          const CapabilitySnapshot *capabilities,
                                          std::span<const FrontierSeed> seeds, Plan &outPlan)
    {
        // Walk-aware: rank each crossing by the walk to it as well as its own
        // cost, so a transport beside the player beats one across the area.
        const SearchEndpoints endpoints{ startX, startY, goalX, goalY };
        if (!areaSearch->findPath(startArea, goalArea, capabilities, seeds, &endpoints,
                                  isWildernessAvoided, avoidBoxes, areaPath))
        {
            return false;
        }
        int32_t cursorX = startX;
        int32_t cursorY = startY;
        int32_t cursorPlane = startPlane;
        emitLeadingTransition(cursorX, cursorY, cursorPlane, outPlan);
        for (std::size_t i = 1; i < areaPath.steps.size(); ++i)
        {
            if (!appendTransitionHop(i, cursorX, cursorY, cursorPlane, outPlan))
            {
                return false;
            }
        }
        return appendWalkSegment(cursorX, cursorY, goalX, goalY, cursorPlane, goalArea, outPlan);
    }
}
