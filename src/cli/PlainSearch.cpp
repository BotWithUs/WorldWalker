#include "cli/PlainSearch.h"

#include "format/Artifact.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <queue>
#include <span>
#include <utility>
#include <vector>

namespace ww::cli
{
    namespace
    {
        constexpr double kDiagonal = 1.41421356;
        // A tile this near avoided ground of its own area costs extra to step on.
        constexpr int32_t kMargin = 2;
        constexpr double kMarginCost = 3.0;

        bool isInside(const SyntheticMap::Box &box, const SyntheticMap::Tile &tile)
        {
            return tile.x >= box.minX && tile.x <= box.maxX && tile.y >= box.minY && tile.y <= box.maxY;
        }

        bool isGlobal(const format::TransitionRecord &tx)
        {
            return (tx.flags & format::kTransitionFlagGlobalOrigin) != 0u;
        }
    }

    PlainSearch::PlainSearch(const SyntheticMap &drawn, const SyntheticMap::Box &bounds)
        : map(&drawn),
          window(bounds),
          height(static_cast<std::size_t>(bounds.maxY - bounds.minY + 1)),
          areas(static_cast<std::size_t>(bounds.maxX - bounds.minX + 1) * height, -1),
          isAvoided(areas.size(), uint8_t{0}),
          margin(areas.size(), 0.0)
    {
        floodAreas();
        linkAreas();
    }

    bool PlainSearch::isInWindow(int32_t x, int32_t y) const
    {
        return isInside(window, {x, y});
    }

    std::size_t PlainSearch::indexOf(int32_t x, int32_t y) const
    {
        return static_cast<std::size_t>(x - window.minX) * height + static_cast<std::size_t>(y - window.minY);
    }

    SyntheticMap::Tile PlainSearch::tileOf(std::size_t index) const
    {
        return {window.minX + static_cast<int32_t>(index / height),
                window.minY + static_cast<int32_t>(index % height)};
    }

    int32_t PlainSearch::areaAt(int32_t x, int32_t y) const
    {
        return isInWindow(x, y) ? areas[indexOf(x, y)] : -1;
    }

    bool PlainSearch::isFree(int32_t x, int32_t y) const
    {
        return areaAt(x, y) >= 0 && isAvoided[indexOf(x, y)] == 0u;
    }

    void PlainSearch::floodAreas()
    {
        int32_t areaCount = 0;
        for (std::size_t first = 0; first < areas.size(); ++first)
        {
            const SyntheticMap::Tile at = tileOf(first);
            if (areas[first] >= 0 || !map->isOpen(at.x, at.y))
            {
                continue;
            }
            std::vector<SyntheticMap::Tile> found{at};
            areas[first] = areaCount;
            while (!found.empty())
            {
                const SyntheticMap::Tile tile = found.back();
                found.pop_back();
                for (const auto &[dx, dy] : {std::pair{0, 1}, std::pair{1, 0}, std::pair{0, -1}, std::pair{-1, 0}})
                {
                    const SyntheticMap::Tile next{tile.x + dx, tile.y + dy};
                    if (isInWindow(next.x, next.y) && map->isOpen(next.x, next.y) && areaAt(next.x, next.y) < 0)
                    {
                        areas[indexOf(next.x, next.y)] = areaCount;
                        found.push_back(next);
                    }
                }
            }
            ++areaCount;
        }
        linked.assign(static_cast<std::size_t>(areaCount), uint8_t{0});
    }

    void PlainSearch::linkAreas()
    {
        std::vector<Hop> hops;
        for (const format::TransitionRecord &tx : map->transitions())
        {
            if (!isGlobal(tx))
            {
                addDoorHops(tx, hops);
            }
        }
        for (const Hop &hop : hops)
        {
            linked[static_cast<std::size_t>(areas[hop.from])] = 1u;
            linked[static_cast<std::size_t>(areas[hop.to])] = 1u;
        }
    }

    bool PlainSearch::isLinked(const SyntheticMap::Tile &tile) const
    {
        const int32_t area = areaAt(tile.x, tile.y);
        return area >= 0 && linked[static_cast<std::size_t>(area)] != 0u;
    }

    void PlainSearch::applyAvoid(std::span<const SyntheticMap::Box> avoid)
    {
        std::fill(isAvoided.begin(), isAvoided.end(), uint8_t{0});
        std::fill(margin.begin(), margin.end(), 0.0);
        if (avoid.empty())
        {
            return;
        }
        for (std::size_t i = 0; i < isAvoided.size(); ++i)
        {
            const SyntheticMap::Tile tile = tileOf(i);
            const bool isHeld = std::any_of(avoid.begin(), avoid.end(), [&](const SyntheticMap::Box &box)
                                            { return isInside(box, tile); });
            isAvoided[i] = isHeld ? uint8_t{1} : uint8_t{0};
        }
        for (std::size_t i = 0; i < margin.size(); ++i)
        {
            margin[i] = areas[i] >= 0 && isBesideAvoided(tileOf(i)) ? kMarginCost : 0.0;
        }
    }

    bool PlainSearch::isBesideAvoided(const SyntheticMap::Tile &tile) const
    {
        const int32_t area = areaAt(tile.x, tile.y);
        for (int32_t x = tile.x - kMargin; x <= tile.x + kMargin; ++x)
        {
            for (int32_t y = tile.y - kMargin; y <= tile.y + kMargin; ++y)
            {
                if (areaAt(x, y) == area && isAvoided[indexOf(x, y)] != 0u)
                {
                    return true;
                }
            }
        }
        return false;
    }

    // A door is used from its own tile when that is open, else from any tile
    // round it. One that starts or lands on avoided ground is not used.
    void PlainSearch::addDoorHops(const format::TransitionRecord &tx, std::vector<Hop> &outHops) const
    {
        const bool isOriginAvoided =
            isInWindow(tx.originX, tx.originY) && isAvoided[indexOf(tx.originX, tx.originY)] != 0u;
        if (isOriginAvoided || !isFree(tx.destX, tx.destY))
        {
            return;
        }
        const int32_t reach = areaAt(tx.originX, tx.originY) >= 0 ? 0 : 1;
        for (int32_t x = tx.originX - reach; x <= tx.originX + reach; ++x)
        {
            for (int32_t y = tx.originY - reach; y <= tx.originY + reach; ++y)
            {
                if (isFree(x, y))
                {
                    outHops.push_back({indexOf(x, y), indexOf(tx.destX, tx.destY), static_cast<double>(tx.cost)});
                }
            }
        }
    }

    // Every door, and every teleport as a door at the start. By tile they
    // start from.
    std::vector<PlainSearch::Hop> PlainSearch::hopsFor(const SyntheticMap::Tile &start) const
    {
        std::vector<Hop> hops;
        for (const format::TransitionRecord &tx : map->transitions())
        {
            if (!isGlobal(tx))
            {
                addDoorHops(tx, hops);
            }
            else if (isFree(tx.destX, tx.destY))
            {
                hops.push_back({indexOf(start.x, start.y), indexOf(tx.destX, tx.destY),
                                static_cast<double>(tx.cost)});
            }
        }
        std::sort(hops.begin(), hops.end(), [](const Hop &a, const Hop &b) { return a.from < b.from; });
        return hops;
    }

    std::optional<double> PlainSearch::cheapest(const SyntheticMap::Tile &start, const SyntheticMap::Tile &goal,
                                                std::span<const SyntheticMap::Box> avoid)
    {
        std::vector<SyntheticMap::Box> held;
        std::copy_if(avoid.begin(), avoid.end(), std::back_inserter(held), [&](const SyntheticMap::Box &box)
                     { return !isInside(box, start) && !isInside(box, goal); });
        applyAvoid(held);
        const std::vector<Hop> hops = hopsFor(start);
        std::vector<double> best(areas.size(), std::numeric_limits<double>::infinity());
        using Open = std::pair<double, std::size_t>;
        std::priority_queue<Open, std::vector<Open>, std::greater<>> open;
        const auto offer = [&](std::size_t index, double cost)
        {
            if (cost < best[index])
            {
                best[index] = cost;
                open.emplace(cost, index);
            }
        };
        const std::size_t end = indexOf(goal.x, goal.y);
        offer(indexOf(start.x, start.y), 0.0);
        while (!open.empty())
        {
            const auto [cost, index] = open.top();
            open.pop();
            if (index == end)
            {
                return cost;
            }
            if (cost > best[index])
            {
                continue;
            }
            const SyntheticMap::Tile at = tileOf(index);
            for (int32_t dx = -1; dx <= 1; ++dx)
            {
                for (int32_t dy = -1; dy <= 1; ++dy)
                {
                    // A diagonal needs the tile on either side of it free too.
                    if ((dx != 0 || dy != 0) && isFree(at.x + dx, at.y + dy) && isFree(at.x + dx, at.y)
                        && isFree(at.x, at.y + dy))
                    {
                        const double step = dx != 0 && dy != 0 ? kDiagonal : 1.0;
                        const SyntheticMap::Tile next{at.x + dx, at.y + dy};
                        offer(indexOf(next.x, next.y), cost + step + margin[indexOf(next.x, next.y)]);
                    }
                }
            }
            auto hop = std::lower_bound(hops.begin(), hops.end(), index,
                                        [](const Hop &h, std::size_t from) { return h.from < from; });
            for (; hop != hops.end() && hop->from == index; ++hop)
            {
                offer(hop->to, cost + hop->cost);
            }
        }
        return std::nullopt;
    }
}
