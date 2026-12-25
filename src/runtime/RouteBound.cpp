#include "runtime/RouteBound.h"

#include "data/Transitions.h"
#include "runtime/TileSearch.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>
#include <utility>

namespace ww::runtime
{
    namespace
    {
        // A crossing may be used from any tile this near its origin.
        constexpr float kOriginReach = static_cast<float>(data::kTransitionApproachRadius);
        // Costs are sums of rounded floats. This keeps the bound under the
        // cost of a route that really is a straight line.
        constexpr float kRoundingGuard = 0.9999f;

        float octile(float dx, float dy)
        {
            const float hi = std::max(dx, dy);
            const float lo = std::min(dx, dy);
            return hi + (TileSearch::kDiagCost - 1.0f) * lo;
        }

        // Least walk between a point and any tile within `reach` of another.
        float distanceToReach(float dx, float dy, float reach)
        {
            return octile(std::max(std::abs(dx) - reach, 0.0f), std::max(std::abs(dy) - reach, 0.0f));
        }

        float costFrom(const RouteBound::Source &source, float x, float y)
        {
            return source.cost + distanceToReach(x - source.x, y - source.y, source.reach);
        }
    }

    RouteBound::RouteBound(const format::ArtifactReader &reader)
        : artifact(&reader)
    {
    }

    std::size_t RouteBound::scratchBytes() const
    {
        return crossings.capacity() * sizeof(Crossing) + costTaking.capacity() * sizeof(float)
            + open.capacity() * sizeof(open[0]) + sources.capacity() * sizeof(Source)
            + (firstSource.capacity() + sourceAreas.capacity()) * sizeof(int32_t);
    }

    void RouteBound::indexCrossings()
    {
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        const std::size_t areaCount = artifact->areaNodes().size();
        firstSource.assign(areaCount, kNone);
        for (const format::AreaEdgeRecord &edge : artifact->areaEdges())
        {
            const bool isSound = edge.transitionIndex < transitions.size()
                && edge.fromArea >= 0 && static_cast<std::size_t>(edge.fromArea) < areaCount
                && edge.toArea >= 0 && static_cast<std::size_t>(edge.toArea) < areaCount;
            if (!isSound)
            {
                continue;
            }
            const format::TransitionRecord &tx = transitions[edge.transitionIndex];
            crossings.push_back({edge.toArea, edge.fromArea,
                                 static_cast<float>(tx.originX), static_cast<float>(tx.originY),
                                 static_cast<float>(tx.destX), static_cast<float>(tx.destY),
                                 edge.cost, edge.transitionIndex});
        }
        std::stable_sort(crossings.begin(), crossings.end(),
                         [](const Crossing &a, const Crossing &b) { return a.toArea < b.toArea; });
    }

    // False when walking to the goal, or to a source found earlier, does as
    // well from every tile the crossing can be taken from.
    bool RouteBound::isWorthTaking(const Crossing &crossing, float cost) const
    {
        const float acrossReach = octile(kOriginReach, kOriginReach);
        for (int32_t i = firstSource[static_cast<std::size_t>(crossing.fromArea)]; i != kNone;
             i = sources[static_cast<std::size_t>(i)].next)
        {
            const Source &source = sources[static_cast<std::size_t>(i)];
            if (costFrom(source, crossing.originX, crossing.originY) + acrossReach <= cost)
            {
                return false;
            }
        }
        return true;
    }

    // A new source brings the goal nearer to every crossing that lands in its
    // area.
    void RouteBound::addSource(int32_t area, const Source &source, float costLimit)
    {
        int32_t &first = firstSource[static_cast<std::size_t>(area)];
        if (first == kNone)
        {
            sourceAreas.push_back(area);
        }
        sources.push_back(source);
        sources.back().next = first;
        first = static_cast<int32_t>(sources.size() - 1u);
        auto it = std::lower_bound(crossings.begin(), crossings.end(), area,
                                   [](const Crossing &c, int32_t a) { return c.toArea < a; });
        for (; it != crossings.end() && it->toArea == area; ++it)
        {
            const auto index = static_cast<std::size_t>(it - crossings.begin());
            const float cost = it->cost + costFrom(source, it->destX, it->destY);
            if (cost < costTaking[index] && cost < costLimit)
            {
                costTaking[index] = cost;
                open.emplace_back(cost, static_cast<uint32_t>(index));
                std::push_heap(open.begin(), open.end(), std::greater<>{});
            }
        }
    }

    // Dijkstra backwards from the goal over the crossings, with straight walks
    // between them.
    void RouteBound::aim(int32_t goalX, int32_t goalY, int32_t goalArea,
                         const std::function<bool(uint32_t)> &admits, float costLimit)
    {
        if (firstSource.empty())
        {
            indexCrossings();
        }
        for (const int32_t area : sourceAreas)
        {
            firstSource[static_cast<std::size_t>(area)] = kNone;
        }
        sourceAreas.clear();
        sources.clear();
        open.clear();
        costTaking.assign(crossings.size(), std::numeric_limits<float>::infinity());
        if (goalArea < 0 || static_cast<std::size_t>(goalArea) >= firstSource.size())
        {
            return;
        }
        addSource(goalArea, {static_cast<float>(goalX), static_cast<float>(goalY), 0.0f, 0.0f, kNone},
                  costLimit);
        while (!open.empty())
        {
            std::pop_heap(open.begin(), open.end(), std::greater<>{});
            const auto [cost, index] = open.back();
            open.pop_back();
            const Crossing &crossing = crossings[index];
            if (cost > costTaking[index] || !isWorthTaking(crossing, cost)
                || !admits(crossing.transitionIndex))
            {
                continue;
            }
            addSource(crossing.fromArea,
                      {crossing.originX, crossing.originY, kOriginReach, cost, kNone}, costLimit);
        }
    }

    // Leaves out a source when another one serves every tile of the square at
    // least as well.
    void RouteBound::collectNearSources(int32_t area, int32_t minX, int32_t minY,
                                        std::vector<Source> &outSources) const
    {
        if (area < 0 || static_cast<std::size_t>(area) >= firstSource.size())
        {
            return;
        }
        constexpr float kHalf = static_cast<float>(format::kClipSize - 1) / 2.0f;
        const float centreX = static_cast<float>(minX) + kHalf;
        const float centreY = static_cast<float>(minY) + kHalf;
        const int32_t first = firstSource[static_cast<std::size_t>(area)];
        float best = std::numeric_limits<float>::infinity();
        for (int32_t i = first; i != kNone; i = sources[static_cast<std::size_t>(i)].next)
        {
            const Source &source = sources[static_cast<std::size_t>(i)];
            best = std::min(best, source.cost + octile(std::abs(source.x - centreX) + kHalf,
                                                       std::abs(source.y - centreY) + kHalf));
        }
        for (int32_t i = first; i != kNone; i = sources[static_cast<std::size_t>(i)].next)
        {
            const Source &source = sources[static_cast<std::size_t>(i)];
            const float nearest = source.cost
                + distanceToReach(source.x - centreX, source.y - centreY, kHalf + source.reach);
            if (nearest <= best)
            {
                outSources.push_back(source);
            }
        }
    }

    float RouteBound::boundAt(std::span<const Source> sources, int32_t x, int32_t y)
    {
        float best = std::numeric_limits<float>::infinity();
        for (const Source &source : sources)
        {
            best = std::min(best, costFrom(source, static_cast<float>(x), static_cast<float>(y)));
        }
        return best * kRoundingGuard;
    }
}
