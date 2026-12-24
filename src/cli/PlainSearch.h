#ifndef WORLDWALKER_CLI_PLAINSEARCH_H
#define WORLDWALKER_CLI_PLAINSEARCH_H

#include "cli/SyntheticMap.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ww::cli
{
    // What the cheapest route over a hand-drawn map costs, worked out the
    // plainest way there is: Dijkstra over every tile, with no bound, no pages
    // and no plan to start from. It shares no code with the planner, only the
    // rules, stated again here, so a fault in the planner's search cannot
    // hide in both. Covers walking, doors, teleports and avoid areas on plane 0;
    // not requirements, the Wilderness or free land.
    class PlainSearch
    {
    public:
        // Looks at the tiles of `window` only; the map must lie inside it.
        PlainSearch(const SyntheticMap &map, const SyntheticMap::Box &window);

        // Cost of the cheapest route between two open tiles, or nothing when
        // there is none. As in a query, a box holding the start or the goal
        // does not count.
        std::optional<double> cheapest(const SyntheticMap::Tile &start, const SyntheticMap::Tile &goal,
                                       std::span<const SyntheticMap::Box> avoid);

        // Some door starts or ends in the tile's area. The planner moves a
        // start or goal out of an area that has none.
        bool isLinked(const SyntheticMap::Tile &tile) const;

    private:
        struct Hop
        {
            std::size_t from;
            std::size_t to;
            double cost;
        };

        bool isInWindow(int32_t x, int32_t y) const;
        std::size_t indexOf(int32_t x, int32_t y) const;
        SyntheticMap::Tile tileOf(std::size_t index) const;
        int32_t areaAt(int32_t x, int32_t y) const;
        bool isFree(int32_t x, int32_t y) const;
        void floodAreas();
        void linkAreas();
        void applyAvoid(std::span<const SyntheticMap::Box> avoid);
        bool isBesideAvoided(const SyntheticMap::Tile &tile) const;
        std::vector<Hop> hopsFor(const SyntheticMap::Tile &start) const;
        void addDoorHops(const format::TransitionRecord &tx, std::vector<Hop> &outHops) const;

        const SyntheticMap *map;
        SyntheticMap::Box window;
        std::size_t height;
        std::vector<int32_t> areas;      // per tile, -1 where solid
        std::vector<uint8_t> linked;     // per area
        std::vector<uint8_t> isAvoided;  // per tile, for the query in hand
        std::vector<double> margin;      // per tile, for the query in hand: what stepping on it adds
    };
}

#endif  // WORLDWALKER_CLI_PLAINSEARCH_H
