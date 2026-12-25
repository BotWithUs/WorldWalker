#include "runtime/RouteSearch.h"

#include "data/Transitions.h"
#include "format/Artifact.h"
#include "runtime/TeleportPolicy.h"
#include "runtime/TileScan.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace ww::runtime
{
    namespace
    {
        constexpr uint32_t kTileBits = 12;
        constexpr float kUnreached = std::numeric_limits<float>::infinity();
        constexpr uint32_t kTileMask = (1u << kTileBits) - 1u;
        constexpr int32_t kAxisSquares = static_cast<int32_t>(WorldView::kSquaresPerAxis);

        // Drained buckets kept for reuse, and the most open tiles one may
        // have room for: together about 1 MB.
        constexpr std::size_t kSpareBuckets = 128;
        constexpr std::size_t kSpareBucketTiles = 1024;

        bool isOnMap(int32_t squareX, int32_t squareY, int32_t plane)
        {
            return squareX >= 0 && squareY >= 0 && squareX < kAxisSquares && squareY < kAxisSquares
                && plane >= 0 && plane < format::kClipPlanes;
        }

        std::size_t squareSlot(int32_t squareX, int32_t squareY, int32_t plane)
        {
            return static_cast<std::size_t>((plane * kAxisSquares + squareY) * kAxisSquares + squareX);
        }
    }

    RouteSearch::RouteSearch(const format::ArtifactReader &reader, WorldView &view,
                             TileSearch &tileSearch)
        : artifact(&reader),
          view(&view),
          tileSearch(&tileSearch),
          bound(reader),
          pocket(reader, view, tileSearch)
    {
    }

    std::size_t RouteSearch::scratchBytes() const
    {
        std::size_t bytes = pages.capacity() * sizeof(pages[0]) + pages.size() * sizeof(Page)
            + grounds.capacity() * sizeof(grounds[0])
            + slots.capacity() * sizeof(Slot) + arrivals.capacity() * sizeof(Arrival)
            + edgesByOrigin.capacity() * sizeof(edgesByOrigin[0])
            + buckets.capacity() * sizeof(buckets[0]) + bound.scratchBytes()
            + pocket.scratchBytes();
        for (const std::unique_ptr<Page> &page : pages)
        {
            bytes += page->ownCrossings.spots.capacity() * sizeof(CrossingSpot)
                + page->nearAreas.capacity() * sizeof(NearArea)
                + page->nearSources.capacity() * sizeof(RouteBound::Source);
        }
        for (const std::unique_ptr<Ground> &ground : grounds)
        {
            bytes += sizeof(Ground) + ground->crossings.spots.capacity() * sizeof(CrossingSpot);
        }
        for (const std::vector<Open> &spare : spareBuckets)
        {
            bytes += spare.capacity() * sizeof(Open);
        }
        return bytes;
    }

    void RouteSearch::indexEdgeOrigins()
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
            const int32_t squareX = tx.originX >> kSquareShift;
            const int32_t squareY = tx.originY >> kSquareShift;
            const auto plane = static_cast<int32_t>(tx.originPlane);
            if ((tx.flags & format::kTransitionFlagGlobalOrigin) == 0u && isOnMap(squareX, squareY, plane))
            {
                edgesByOrigin.emplace_back(static_cast<uint32_t>(squareSlot(squareX, squareY, plane)),
                                           static_cast<uint32_t>(i));
            }
        }
        std::sort(edgesByOrigin.begin(), edgesByOrigin.end());
    }

    void RouteSearch::begin(const RouteRules &queryRules, float costLimit)
    {
        if (slots.empty())
        {
            slots.assign(squareSlot(0, 0, format::kClipPlanes), Slot{});
            indexEdgeOrigins();
        }
        rules = &queryRules;
        limit = costLimit;
        isGoalReached = false;
        firstBucket = 0;
        settledCount = 0;
    }

    // Also run before a search, so one that was cut short by an exception (a
    // corrupt map square) leaves nothing behind for the next.
    void RouteSearch::finish()
    {
        for (std::size_t i = 0; i < pageCount; ++i)
        {
            const Page &page = *pages[i];
            slots[squareSlot(page.squareX, page.squareY, page.plane)].page = 0u;
        }
        if (grounds.size() > kKeptGrounds)
        {
            grounds.clear();
            std::fill(slots.begin(), slots.end(), Slot{});
        }
        pageCount = 0;
        pages.resize(std::min(pages.size(), kKeptPages));
        arrivals.clear();
        buckets.clear();
        rules = nullptr;
    }

    WalkFence RouteSearch::fenceOf(const Page &page) const
    {
        // A step off the page's edge lands one tile outside it, and the
        // margin round a fence is felt two tiles further on.
        constexpr int32_t kReach = 1 + TileSearch::kFenceReach;
        const int32_t minX = page.squareX << kSquareShift;
        const int32_t minY = page.squareY << kSquareShift;
        WalkFence fence;
        for (const format::WildernessRegion &box : rules->fenceBoxes)
        {
            const bool isNear = page.plane >= box.planeMin && page.plane <= box.planeMax
                && box.minX <= minX + kSquareMask + kReach && box.maxX >= minX - kReach
                && box.minY <= minY + kSquareMask + kReach && box.maxY >= minY - kReach;
            if (isNear)
            {
                fence.boxes = rules->fenceBoxes;
                break;
            }
        }
        const bool isWhollyFree = rules->freeToPlay != nullptr
            && rules->freeToPlay->classify(std::max(minX - 1, 0), std::max(minY - 1, 0),
                                           minX + kSquareMask + 1, minY + kSquareMask + 1, page.plane)
                   == format::LandClass::FreeToPlay;
        fence.freeToPlay = isWhollyFree ? nullptr : rules->freeToPlay;
        return fence;
    }

    // No avoid box reaches the page either (each is a fence box too), so what
    // is found here holds for every query.
    const RouteSearch::Ground *RouteSearch::groundOf(const Page &page, Slot &slot)
    {
        if (!page.fence.boxes.empty() || page.fence.freeToPlay != nullptr)
        {
            return nullptr;
        }
        if (slot.ground == 0u)
        {
            auto ground = std::make_unique<Ground>();
            fillSteps(page, *ground);
            findCrossings(page, ground->crossings);
            grounds.push_back(std::move(ground));
            slot.ground = static_cast<uint16_t>(grounds.size());
        }
        return grounds[slot.ground - 1u].get();
    }

    void RouteSearch::fillSteps(const Page &page, Ground &outGround)
    {
        TileSteps steps;
        for (std::size_t tile = 0; tile < kPageTiles; ++tile)
        {
            const int32_t x = (page.squareX << kSquareShift) + static_cast<int32_t>(tile >> kSquareShift);
            const int32_t y = (page.squareY << kSquareShift) + static_cast<int32_t>(tile & kSquareMask);
            const int32_t area = view->areaAt(x, y, page.plane);
            uint32_t mask = 0;
            // No route stands on a tile of no area, and -1 would mean any.
            if (area >= 0)
            {
                tileSearch->stepsFrom(x, y, page.plane, area, page.fence, steps);
                for (std::size_t i = 0; i < steps.count; ++i)
                {
                    mask |= 1u << steps.list[i].dir;
                }
            }
            outGround.steps[tile] = static_cast<uint8_t>(mask);
        }
    }

    uint32_t RouteSearch::openPage(int32_t squareX, int32_t squareY, int32_t plane, std::size_t slot)
    {
        if (pageCount == pages.size())
        {
            pages.push_back(std::make_unique<Page>());
        }
        Page &page = *pages[pageCount];
        page.squareX = squareX;
        page.squareY = squareY;
        page.plane = plane;
        page.nearAreas.clear();
        page.nearSources.clear();
        page.labels.fill({kUnreached, 0u, 0.0f, 0});
        page.fence = fenceOf(page);
        page.ground = groundOf(page, slots[slot]);
        if (page.ground == nullptr)
        {
            findCrossings(page, page.ownCrossings);
        }
        ++pageCount;
        slots[slot].page = static_cast<uint16_t>(pageCount);
        return static_cast<uint32_t>(pageCount - 1u);
    }

    RouteSearch::Cell RouteSearch::cellAt(int32_t x, int32_t y, int32_t plane)
    {
        const int32_t squareX = x >> kSquareShift;
        const int32_t squareY = y >> kSquareShift;
        const std::size_t slot = squareSlot(squareX, squareY, plane);
        const uint32_t page = slots[slot].page != 0u ? slots[slot].page - 1u
                                                     : openPage(squareX, squareY, plane, slot);
        return (page << kTileBits)
             | static_cast<uint32_t>(((x & kSquareMask) << kSquareShift) | (y & kSquareMask));
    }

    RouteTile RouteSearch::tileOf(Cell cell) const
    {
        const Page &page = *pages[cell >> kTileBits];
        const auto tile = static_cast<int32_t>(cell & kTileMask);
        return {(page.squareX << kSquareShift) + (tile >> kSquareShift),
                (page.squareY << kSquareShift) + (tile & kSquareMask), page.plane, RouteTile::kWalked};
    }

    // Every crossing that can be used from a tile of this page. Its object may
    // stand just over the page's edge, so the squares round it are looked at.
    void RouteSearch::findCrossings(const Page &page, Crossings &outCrossings)
    {
        outCrossings.spots.clear();
        outCrossings.isSpot.fill(0u);
        for (int32_t squareY = page.squareY - 1; squareY <= page.squareY + 1; ++squareY)
        {
            for (int32_t squareX = page.squareX - 1; squareX <= page.squareX + 1; ++squareX)
            {
                if (!isOnMap(squareX, squareY, page.plane))
                {
                    continue;
                }
                const auto key = static_cast<uint32_t>(squareSlot(squareX, squareY, page.plane));
                auto it = std::lower_bound(edgesByOrigin.begin(), edgesByOrigin.end(),
                                           std::pair<uint32_t, uint32_t>{key, 0u});
                for (; it != edgesByOrigin.end() && it->first == key; ++it)
                {
                    addCrossing(page, it->second, outCrossings);
                }
            }
        }
        std::sort(outCrossings.spots.begin(), outCrossings.spots.end(),
                  [](const CrossingSpot &a, const CrossingSpot &b)
                  { return a.tile != b.tile ? a.tile < b.tile : a.edge < b.edge; });
    }

    void RouteSearch::addCrossing(const Page &page, uint32_t edgeIndex, Crossings &outCrossings)
    {
        const format::AreaEdgeRecord &edge = artifact->areaEdges()[edgeIndex];
        const format::TransitionRecord &tx = artifact->transitions()[edge.transitionIndex];
        const int32_t minX = page.squareX << kSquareShift;
        const int32_t minY = page.squareY << kSquareShift;
        constexpr int32_t kReach = data::kTransitionApproachRadius;
        const bool isInReach = tx.originX >= minX - kReach && tx.originX <= minX + kSquareMask + kReach
            && tx.originY >= minY - kReach && tx.originY <= minY + kSquareMask + kReach;
        if (!isInReach)
        {
            return;
        }
        const auto accept = [&](int32_t x, int32_t y)
        {
            return rules->canInteractFrom(x, y, page.plane, edge.fromArea);
        };
        const auto add = [&](int32_t x, int32_t y)
        {
            if (x >> kSquareShift == page.squareX && y >> kSquareShift == page.squareY)
            {
                const auto tile = static_cast<uint32_t>(((x & kSquareMask) << kSquareShift)
                                                        | (y & kSquareMask));
                outCrossings.spots.push_back({tile, edgeIndex});
                outCrossings.isSpot[tile / 64u] |= uint64_t{1} << (tile % 64u);
            }
        };
        forEachNearestRingTile(tx.originX, tx.originY, kReach, accept, add);
    }

    void RouteSearch::enqueue(const Open &open, float expectedCost)
    {
        const std::size_t bucket =
            std::max(static_cast<std::size_t>(expectedCost * kBucketsPerUnit), firstBucket);
        if (bucket >= buckets.size())
        {
            buckets.resize(bucket + 1u);
        }
        std::vector<Open> &queue = buckets[bucket];
        if (queue.capacity() == 0u && !spareBuckets.empty())
        {
            queue = std::move(spareBuckets.back());
            spareBuckets.pop_back();
        }
        queue.push_back(open);
    }

    float RouteSearch::boundOf(Cell cell, int32_t area)
    {
        Page &page = *pages[cell >> kTileBits];
        auto found = std::find_if(page.nearAreas.begin(), page.nearAreas.end(),
                                  [&](const NearArea &known) { return known.area == area; });
        if (found == page.nearAreas.end())
        {
            const std::size_t first = page.nearSources.size();
            bound.collectNearSources(area, page.squareX << kSquareShift, page.squareY << kSquareShift,
                                     page.nearSources);
            page.nearAreas.push_back({area, first, page.nearSources.size() - first});
            found = page.nearAreas.end() - 1;
        }
        const RouteTile at = tileOf(cell);
        return RouteBound::boundAt(std::span(page.nearSources).subspan(found->first, found->count),
                                   at.x, at.y);
    }

    void RouteSearch::offer(Cell cell, int32_t area, float cost, uint32_t from)
    {
        Label &label = pages[cell >> kTileBits]->labels[cell & kTileMask];
        if (label.cost == kUnreached && label.bound == 0.0f)
        {
            label.bound = boundOf(cell, area);
            label.area = area;
        }
        if (cost + label.bound >= limit || cost >= label.cost)
        {
            return;
        }
        label.cost = cost;
        label.from = from;
        if (cell == goalCell)
        {
            isGoalReached = true;
            limit = cost;  // from here on only a cheaper way in is of interest
            return;
        }
        enqueue({cell, cost}, cost + label.bound);
    }

    void RouteSearch::seed(std::span<const RouteOrigin> origins)
    {
        for (std::size_t i = 0; i < origins.size(); ++i)
        {
            const RouteOrigin &at = origins[i];
            const int32_t area = view->areaAt(at.x, at.y, at.plane);
            if (view->isStandable(at.x, at.y, at.plane) && area >= 0)
            {
                offer(cellAt(at.x, at.y, at.plane), area, at.cost, kOriginFlag | static_cast<uint32_t>(i));
            }
        }
    }

    void RouteSearch::takeCrossings(const Open &open, const Crossings &crossings)
    {
        const std::span<const format::AreaEdgeRecord> edges = artifact->areaEdges();
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        const uint32_t tile = open.cell & kTileMask;
        auto it = std::lower_bound(crossings.spots.begin(), crossings.spots.end(), tile,
                                   [](const CrossingSpot &spot, uint32_t t) { return spot.tile < t; });
        for (; it != crossings.spots.end() && it->tile == tile; ++it)
        {
            const format::AreaEdgeRecord &edge = edges[it->edge];
            const format::TransitionRecord &tx = transitions[edge.transitionIndex];
            const auto plane = static_cast<int32_t>(tx.destPlane);
            const float cost = open.cost + edge.cost;
            if (cost >= limit || !view->isStandable(tx.destX, tx.destY, plane)
                || view->areaAt(tx.destX, tx.destY, plane) != edge.toArea
                || !rules->admits(edge.transitionIndex))
            {
                continue;
            }
            const Cell landing = cellAt(tx.destX, tx.destY, plane);
            if (cost < pages[landing >> kTileBits]->labels[landing & kTileMask].cost)
            {
                arrivals.push_back({open.cell, it->edge});
                offer(landing, edge.toArea, cost,
                      kFirstArrival + static_cast<uint32_t>(arrivals.size() - 1u));
            }
        }
    }

    void RouteSearch::walkByMask(const Open &open, uint32_t mask)
    {
        const auto tile = static_cast<int32_t>(open.cell & kTileMask);
        const int32_t localX = tile >> kSquareShift;
        const int32_t localY = tile & kSquareMask;
        const bool isInside = localX > 0 && localX < kSquareMask && localY > 0 && localY < kSquareMask;
        const RouteTile at = isInside ? RouteTile{} : tileOf(open.cell);
        const int32_t area = pages[open.cell >> kTileBits]->labels[open.cell & kTileMask].area;
        for (; mask != 0u; mask &= mask - 1u)
        {
            const int dir = std::countr_zero(mask);
            const int32_t dx = TileSearch::kDx[dir];
            const int32_t dy = TileSearch::kDy[dir];
            const Cell cell = isInside ? open.cell + static_cast<Cell>(dx * format::kClipSize + dy)
                                       : cellAt(at.x + dx, at.y + dy, at.plane);
            offer(cell, area, open.cost + TileSearch::kStepCost[dir], static_cast<uint32_t>(dir));
        }
    }

    void RouteSearch::walkByRule(const Open &open, const WalkFence &fence)
    {
        const RouteTile at = tileOf(open.cell);
        const int32_t area = pages[open.cell >> kTileBits]->labels[open.cell & kTileMask].area;
        TileSteps steps;
        tileSearch->stepsFrom(at.x, at.y, at.plane, area, fence, steps);
        for (std::size_t i = 0; i < steps.count; ++i)
        {
            const TileStep &step = steps.list[i];
            offer(cellAt(step.x, step.y, at.plane), area, open.cost + step.cost,
                  static_cast<uint32_t>(step.dir));
        }
    }

    void RouteSearch::settle(const Open &open)
    {
        ++settledCount;
        // A page never moves once made, though the list of them may grow.
        const Page &page = *pages[open.cell >> kTileBits];
        const uint32_t tile = open.cell & kTileMask;
        if (page.ground != nullptr)
        {
            walkByMask(open, page.ground->steps[tile]);
        }
        else
        {
            walkByRule(open, page.fence);
        }
        const Crossings &crossings = page.ground != nullptr ? page.ground->crossings : page.ownCrossings;
        if ((crossings.isSpot[tile / 64u] >> (tile % 64u) & 1u) != 0u)
        {
            takeCrossings(open, crossings);
        }
    }

    // False when the tile cap was reached first.
    bool RouteSearch::drain()
    {
        for (; firstBucket < buckets.size() && static_cast<float>(firstBucket) < limit * kBucketsPerUnit;
             ++firstBucket)
        {
            // By index: a step towards the goal often lands in this bucket.
            const std::size_t bucket = firstBucket;
            for (std::size_t i = 0; i < buckets[bucket].size(); ++i)
            {
                const Open open = buckets[bucket][i];
                const Label &label = pages[open.cell >> kTileBits]->labels[open.cell & kTileMask];
                if (open.cost > label.cost || open.cost + label.bound >= limit)
                {
                    continue;
                }
                if (settledCount >= tileCap)
                {
                    return false;
                }
                settle(open);
            }
            std::vector<Open> drained = std::move(buckets[bucket]);
            if (spareBuckets.size() < kSpareBuckets && drained.capacity() <= kSpareBucketTiles)
            {
                drained.clear();
                spareBuckets.push_back(std::move(drained));
            }
        }
        return true;
    }

    void RouteSearch::reconstruct(Route &outRoute)
    {
        outRoute.tiles.clear();
        outRoute.cost = pages[goalCell >> kTileBits]->labels[goalCell & kTileMask].cost;
        Cell cell = goalCell;
        while (true)
        {
            RouteTile tile = tileOf(cell);
            const uint32_t from = pages[cell >> kTileBits]->labels[cell & kTileMask].from;
            if ((from & kOriginFlag) != 0u)
            {
                outRoute.tiles.push_back(tile);
                outRoute.origin = from & ~kOriginFlag;
                break;
            }
            if (from >= kFirstArrival)
            {
                const Arrival &arrival = arrivals[from - kFirstArrival];
                tile.viaEdge = static_cast<int32_t>(arrival.edge);
                cell = arrival.from;
            }
            else
            {
                cell = cellAt(tile.x - TileSearch::kDx[from], tile.y - TileSearch::kDy[from], tile.plane);
            }
            outRoute.tiles.push_back(tile);
        }
        std::reverse(outRoute.tiles.begin(), outRoute.tiles.end());
    }

    RouteResult RouteSearch::findRoute(std::span<const RouteOrigin> origins, const RouteTile &goal,
                                       const RouteRules &queryRules, float costLimit, Route &outRoute)
    {
        finish();
        begin(queryRules, costLimit);
        bound.aim(goal.x, goal.y, view->areaAt(goal.x, goal.y, goal.plane), queryRules.admits,
                  costLimit);
        goalCell = cellAt(goal.x, goal.y, goal.plane);
        seed(origins);
        // Nothing queued: no crossings lead from any origin's area to the goal's.
        const bool isShutIn = !buckets.empty() && !isGoalReached
            && costLimit == std::numeric_limits<float>::infinity()
            && pocket.isShutIn(origins, goal.x, goal.y, goal.plane, queryRules);
        const bool isComplete = isShutIn || drain();
        const bool isFound = isComplete && isGoalReached;
        if (isFound)
        {
            reconstruct(outRoute);
        }
        finish();
        if (!isComplete)
        {
            return RouteResult::GaveUp;
        }
        return isFound ? RouteResult::Found : RouteResult::NothingCheaper;
    }
}
