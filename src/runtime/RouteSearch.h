#ifndef WORLDWALKER_RUNTIME_ROUTESEARCH_H
#define WORLDWALKER_RUNTIME_ROUTESEARCH_H

#include "format/Artifact.h"
#include "format/ArtifactReader.h"
#include "format/F2pLand.h"
#include "runtime/RouteBound.h"
#include "runtime/TileSearch.h"
#include "runtime/WorldView.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace ww::runtime
{
    // A place a route may begin: the start tile, or the landing of a global
    // teleport cast on the start tile.
    struct RouteOrigin
    {
        static constexpr uint32_t kOnFoot = std::numeric_limits<uint32_t>::max();

        int32_t x;
        int32_t y;
        int32_t plane;
        float cost;                         // paid to be there
        uint32_t transitionIndex{kOnFoot};  // the teleport, or kOnFoot for the start
    };

    // The rules one query holds its route to. The search owns none of them:
    // single steps are TileSearch's, and the rest is asked of the caller, so a
    // route found here obeys exactly what a route assembled any other way does.
    struct RouteRules
    {
        std::span<const format::WildernessRegion> fenceBoxes;       // ground no step may enter
        const format::F2pLand *freeToPlay{nullptr};                 // land no step may leave
        std::function<bool(uint32_t transitionIndex)> admits;       // may this crossing be taken
        // May a crossing whose edge starts in `area` be used from this tile.
        std::function<bool(int32_t x, int32_t y, int32_t plane, int32_t area)> canInteractFrom;
    };

    // One tile of a found route. `viaEdge` is the AreaEdge taken to land on it,
    // or kWalked for a step from the tile before.
    struct RouteTile
    {
        static constexpr int32_t kWalked = -1;

        int32_t x;
        int32_t y;
        int32_t plane;
        int32_t viaEdge;
    };

    struct Route
    {
        std::size_t origin{};            // index of the RouteOrigin it begins at
        std::vector<RouteTile> tiles;    // from that origin to the goal, both included
        float cost{};
    };

    enum class RouteResult : uint8_t
    {
        Found,           // outRoute is the cheapest route, and under the limit
        NothingCheaper,  // no route costs less than the limit
        GaveUp,          // the tile cap was reached first; nothing is known
    };

    // A* over tiles and crossings together: a node is a tile, and its
    // edges are the walking steps off it and the baked crossings that can be
    // used from it. The two-level planner (AreaSearch, then TileSearch) has to
    // choose the crossings before it knows what the walks between them cost.
    // This search knows, so it settles which route is cheapest; it is run after
    // the two-level plan and capped by that plan's cost (ADR 0012).
    //
    // RouteBound says what is left to pay at the least, crossings included.
    // Open tiles are queued in buckets by cost so far plus that bound. A tile
    // met again more cheaply is queued again, and every tile under the limit
    // is looked at before the answer is given, so neither the order inside a
    // bucket nor a rough bound can cost a route.
    //
    // One instance per search context, not thread-safe. Scratch is one page per
    // (map square, plane) touched, reused by the next search; what a large
    // search needed beyond kKeptPages is freed when it ends.
    class RouteSearch
    {
    public:
        // Most tiles one search may settle. Measured, see ADR 0012.
        static constexpr std::size_t kTileCap = 2'000'000;

        RouteSearch(const format::ArtifactReader &reader, WorldView &view, TileSearch &tileSearch);

        // The cheapest route from any of `origins` to the goal tile that costs
        // less than `costLimit` (infinity: any route). outRoute is written only
        // for RouteResult::Found.
        RouteResult findRoute(std::span<const RouteOrigin> origins, const RouteTile &goal,
                              const RouteRules &rules, float costLimit, Route &outRoute);

        // Tiles the last findRoute settled, for tests and measurements.
        std::size_t settledTiles() const
        {
            return settledCount;
        }

        // Lower (or restore) the tile cap, so a test can reach it.
        void setTileCap(std::size_t cap)
        {
            tileCap = cap;
        }

        // Bytes of scratch held between searches.
        std::size_t scratchBytes() const;

    private:
        static constexpr int32_t kSquareShift = 6;
        static constexpr int32_t kSquareMask = format::kClipSize - 1;
        static constexpr std::size_t kPageTiles =
            static_cast<std::size_t>(format::kClipSize) * format::kClipSize;
        // 120 pages of 66 KB and 900 squares of ground of 5 KB: 12 MB.
        static constexpr std::size_t kKeptPages = 120;
        static constexpr std::size_t kKeptGrounds = 900;
        static constexpr float kBucketsPerUnit = 4.0f;

        // How a tile was reached (Page::from): a step direction 0..7, then
        // the search's crossings, then its origins.
        static constexpr uint32_t kFirstArrival = 8;
        static constexpr uint32_t kOriginFlag = 1u << 31;

        // A tile as (page << 12 | tile in page).
        using Cell = uint32_t;

        struct CrossingSpot
        {
            uint32_t tile;  // in the page
            uint32_t edge;
        };

        // The cheapest way to a tile found so far.
        struct Label
        {
            float cost;
            uint32_t from;
            float bound;   // the least that is left to pay from here
            int32_t area;  // with `bound`, set when the tile is first reached
        };

        // The part of a page's nearSources that is for one area.
        struct NearArea
        {
            int32_t area;
            std::size_t first;
            std::size_t count;
        };

        // The crossings that can be used from one square's tiles. Whether
        // this query may take one is asked when a search reaches it.
        struct Crossings
        {
            std::vector<CrossingSpot> spots;               // sorted by tile
            std::array<uint64_t, kPageTiles / 64u> isSpot;  // one bit a tile
        };

        // What a square with no fence near offers. It depends on the map
        // alone, so it outlives the search.
        struct Ground
        {
            std::array<uint8_t, kPageTiles> steps;  // bit d: the step in direction d is legal
            Crossings crossings;
        };

        struct Page
        {
            int32_t squareX;
            int32_t squareY;
            int32_t plane;
            WalkFence fence;                      // empty where no step can meet it
            const Ground *ground;                 // nullptr where a fence is near
            Crossings ownCrossings;               // used without a ground
            std::vector<NearArea> nearAreas;      // those met so far
            std::vector<RouteBound::Source> nearSources;
            std::array<Label, kPageTiles> labels;
        };

        struct Open
        {
            Cell cell;
            float cost;
        };

        // What is held for one (plane, square): index + 1, 0 when none.
        struct Slot
        {
            uint16_t page;
            uint16_t ground;
        };

        struct Arrival
        {
            Cell from;
            uint32_t edge;
        };

        void indexEdgeOrigins();
        void begin(const RouteRules &rules, float costLimit);
        void finish();
        Cell cellAt(int32_t x, int32_t y, int32_t plane);
        uint32_t openPage(int32_t squareX, int32_t squareY, int32_t plane, std::size_t slot);
        WalkFence fenceOf(const Page &page) const;
        const Ground *groundOf(const Page &page, Slot &slot);
        void fillSteps(const Page &page, Ground &outGround);
        void findCrossings(const Page &page, Crossings &outCrossings);
        void addCrossing(const Page &page, uint32_t edgeIndex, Crossings &outCrossings);
        RouteTile tileOf(Cell cell) const;
        float boundOf(Cell cell, int32_t area);
        void offer(Cell cell, int32_t area, float cost, uint32_t from);
        void enqueue(const Open &open, float expectedCost);
        void seed(std::span<const RouteOrigin> origins);
        void settle(const Open &open);
        void walkByMask(const Open &open, uint32_t mask);
        void walkByRule(const Open &open, const WalkFence &fence);
        void takeCrossings(const Open &open, const Crossings &crossings);
        bool drain();
        void reconstruct(Route &outRoute);

        const format::ArtifactReader *artifact;
        WorldView *view;
        TileSearch *tileSearch;
        // Edge indices grouped by the (plane, square) their crossing starts in.
        std::vector<std::pair<uint32_t, uint32_t>> edgesByOrigin;

        std::vector<Slot> slots;                    // per (plane, square)
        std::vector<std::unique_ptr<Page>> pages;   // the first pageCount are in use
        std::size_t pageCount{0};
        std::vector<std::unique_ptr<Ground>> grounds;
        RouteBound bound;
        std::vector<Arrival> arrivals;              // crossings taken by this search
        std::vector<std::vector<Open>> buckets;     // open tiles by expected cost
        std::size_t firstBucket{0};                 // nothing open lies before it
        std::vector<std::vector<Open>> spareBuckets;

        const RouteRules *rules{nullptr};           // borrowed for one findRoute
        Cell goalCell{0};
        float limit{0.0f};                          // nothing at or above it is queued
        bool isGoalReached{false};
        std::size_t settledCount{0};
        std::size_t tileCap{kTileCap};
    };
}

#endif  // WORLDWALKER_RUNTIME_ROUTESEARCH_H
