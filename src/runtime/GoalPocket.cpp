#include "runtime/GoalPocket.h"

#include "data/Transitions.h"
#include "format/Artifact.h"
#include "runtime/TileScan.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_set>
#include <utility>

namespace ww::runtime
{
    namespace
    {
        constexpr int32_t kAxisTiles =
            static_cast<int32_t>(WorldView::kSquaresPerAxis) * format::kClipSize;

        // Tiles on the map fit 14 bits an axis (WorldView::kSquaresPerAxis
        // squares of 64) and 2 bits of plane.
        uint32_t tileKey(int32_t x, int32_t y, int32_t plane)
        {
            return (static_cast<uint32_t>(plane) << 28) | (static_cast<uint32_t>(x) << 14)
                 | static_cast<uint32_t>(y);
        }
    }

    GoalPocket::GoalPocket(const format::ArtifactReader &reader, WorldView &view, TileSearch &tileSearch)
        : artifact(&reader),
          view(&view),
          tileSearch(&tileSearch)
    {
    }

    std::size_t GoalPocket::scratchBytes() const
    {
        return landings.capacity() * sizeof(landings[0]) + found.capacity() * sizeof(Tile);
    }

    void GoalPocket::indexLandings()
    {
        const std::span<const format::AreaEdgeRecord> edges = artifact->areaEdges();
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        for (std::size_t i = 0; i < edges.size(); ++i)
        {
            if (edges[i].transitionIndex >= transitions.size())
            {
                continue;
            }
            const format::TransitionRecord &tx = transitions[edges[i].transitionIndex];
            if (tx.destX >= 0 && tx.destX < kAxisTiles && tx.destY >= 0 && tx.destY < kAxisTiles
                && tx.destPlane < format::kClipPlanes)
            {
                landings.emplace_back(tileKey(tx.destX, tx.destY, tx.destPlane), static_cast<uint32_t>(i));
            }
        }
        std::sort(landings.begin(), landings.end());
    }

    void GoalPocket::add(const Tile &tile)
    {
        if (foundKeys.insert(tileKey(tile.x, tile.y, tile.plane)).second)
        {
            found.push_back(tile);
        }
    }

    // A step may be legal one way only (a fence, the free-to-play limit), so
    // each neighbour is asked for its own steps.
    void GoalPocket::addStepsInto(const Tile &tile, int32_t area, const RouteRules &rules)
    {
        const WalkFence fence{rules.fenceBoxes, rules.freeToPlay};
        for (int dir = 0; dir < 8; ++dir)
        {
            const Tile from{tile.x - TileSearch::kDx[dir], tile.y - TileSearch::kDy[dir], tile.plane};
            if (view->areaAt(from.x, from.y, from.plane) != area)
            {
                continue;
            }
            TileSteps steps;
            tileSearch->stepsFrom(from.x, from.y, from.plane, area, fence, steps);
            const auto end = steps.list.begin() + static_cast<std::ptrdiff_t>(steps.count);
            if (std::any_of(steps.list.begin(), end, [&](const TileStep &step) { return step.dir == dir; }))
            {
                add(from);
            }
        }
    }

    void GoalPocket::addCrossingsInto(const Tile &tile, int32_t area, const RouteRules &rules)
    {
        const uint32_t key = tileKey(tile.x, tile.y, tile.plane);
        auto it = std::lower_bound(landings.begin(), landings.end(), std::pair<uint32_t, uint32_t>{key, 0u});
        for (; it != landings.end() && it->first == key; ++it)
        {
            const format::AreaEdgeRecord &edge = artifact->areaEdges()[it->second];
            const format::TransitionRecord &tx = artifact->transitions()[edge.transitionIndex];
            if (edge.toArea != area || !rules.admits(edge.transitionIndex))
            {
                continue;
            }
            const auto plane = static_cast<int32_t>(tx.originPlane);
            forEachNearestRingTile(tx.originX, tx.originY, data::kTransitionApproachRadius,
                [&](int32_t x, int32_t y) { return rules.canInteractFrom(x, y, plane, edge.fromArea); },
                [&](int32_t x, int32_t y) { add({x, y, plane}); });
        }
    }

    bool GoalPocket::isShutIn(std::span<const RouteOrigin> origins, int32_t goalX, int32_t goalY,
                              int32_t goalPlane, const RouteRules &rules)
    {
        if (landings.empty())
        {
            indexLandings();
        }
        std::unordered_set<uint32_t> begins;
        for (const RouteOrigin &origin : origins)
        {
            if (view->areaAt(origin.x, origin.y, origin.plane) >= 0)
            {
                begins.insert(tileKey(origin.x, origin.y, origin.plane));
            }
        }
        found.clear();
        foundKeys.clear();
        add({goalX, goalY, goalPlane});
        bool isShut = true;
        for (std::size_t i = 0; i < found.size() && isShut; ++i)
        {
            const Tile tile = found[i];
            const int32_t area = view->areaAt(tile.x, tile.y, tile.plane);
            addStepsInto(tile, area, rules);
            addCrossingsInto(tile, area, rules);
            isShut = found.size() <= kMostTiles
                && !begins.contains(tileKey(tile.x, tile.y, tile.plane));
        }
        foundKeys = {};
        return isShut;
    }
}
