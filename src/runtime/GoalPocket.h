#ifndef WORLDWALKER_RUNTIME_GOALPOCKET_H
#define WORLDWALKER_RUNTIME_GOALPOCKET_H

#include "format/ArtifactReader.h"
#include "runtime/RouteRules.h"
#include "runtime/TileSearch.h"
#include "runtime/WorldView.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ww::runtime
{
    // Tells a goal nobody can get to. A search from the start cannot: with
    // teleports it has the whole world to look through first. So this one goes
    // backwards from the goal, over the steps and crossings that lead there. If
    // it runs out of tiles before it meets a place a route may begin, there is
    // no route.
    class GoalPocket
    {
    public:
        // A pocket larger than this is not recognised.
        static constexpr std::size_t kMostTiles = 1u << 15;

        GoalPocket(const format::ArtifactReader &reader, WorldView &view, TileSearch &tileSearch);

        // True only when no route from any of `origins` can arrive. False
        // proves nothing.
        bool isShutIn(std::span<const RouteOrigin> origins, int32_t goalX, int32_t goalY,
                      int32_t goalPlane, const RouteRules &rules);

        std::size_t scratchBytes() const;

    private:
        struct Tile
        {
            int32_t x;
            int32_t y;
            int32_t plane;
        };

        void indexLandings();
        void add(const Tile &tile);
        void addStepsInto(const Tile &tile, int32_t area, const RouteRules &rules);
        void addCrossingsInto(const Tile &tile, int32_t area, const RouteRules &rules);

        const format::ArtifactReader *artifact;
        WorldView *view;
        TileSearch *tileSearch;
        // (landing tile, edge index), sorted. Built on first use.
        std::vector<std::pair<uint32_t, uint32_t>> landings;
        std::vector<Tile> found;  // the pocket so far, in the order met
        std::unordered_set<uint32_t> foundKeys;
    };
}

#endif  // WORLDWALKER_RUNTIME_GOALPOCKET_H
