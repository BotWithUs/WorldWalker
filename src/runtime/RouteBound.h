#ifndef WORLDWALKER_RUNTIME_ROUTEBOUND_H
#define WORLDWALKER_RUNTIME_ROUTEBOUND_H

#include "format/Artifact.h"
#include "format/ArtifactReader.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <utility>
#include <vector>

namespace ww::runtime
{
    // The least a route from a tile to the goal can cost, for RouteSearch to
    // steer by. It is the cost of the cheapest route when nothing stands in the
    // way inside an area: walk straight to a crossing of the area the tile is
    // in, take it, walk straight on in the area it leads to. A real route takes
    // crossings between the same areas and has walls to go round as well, so it
    // never costs less.
    //
    // It changes by no more than a step costs from one tile to the next, and by
    // no more than a crossing costs across it, so a search ordered by it seldom
    // meets a tile twice.
    class RouteBound
    {
    public:
        // A place the goal is `cost` away from: the goal itself, or any tile of
        // its area within `reach` of the origin of a crossing.
        struct Source
        {
            float x;
            float y;
            float reach;
            float cost;
            int32_t next;  // another source in the same area, or kNone
        };

        explicit RouteBound(const format::ArtifactReader &reader);

        // Aim at a goal. `admits` says which transitions the query may take.
        // Crossings that cannot be part of a route under `costLimit` are left
        // out, so a bound at or above the limit only means "too far".
        void aim(int32_t goalX, int32_t goalY, int32_t goalArea,
                 const std::function<bool(uint32_t)> &admits, float costLimit);

        // Append the sources that matter to the tiles of `area` in the map
        // square whose south-west tile is (minX, minY). None: no route from
        // there keeps under the limit.
        void collectNearSources(int32_t area, int32_t minX, int32_t minY,
                                std::vector<Source> &outSources) const;

        // The bound of a tile, given the sources that matter to it.
        static float boundAt(std::span<const Source> sources, int32_t x, int32_t y);

        std::size_t scratchBytes() const;

    private:
        static constexpr int32_t kNone = -1;

        // An area edge as this search reads it.
        struct Crossing
        {
            int32_t toArea;
            int32_t fromArea;
            float originX;
            float originY;
            float destX;
            float destY;
            float cost;
            uint32_t transitionIndex;
        };

        void indexCrossings();
        bool isWorthTaking(const Crossing &crossing, float cost) const;
        void addSource(int32_t area, const Source &source, float costLimit);

        const format::ArtifactReader *artifact;
        std::vector<Crossing> crossings;                 // sorted by toArea, built once
        std::vector<float> costTaking;                   // per crossing: to the goal, taking it now
        std::vector<std::pair<float, uint32_t>> open;    // min-heap of (cost, crossing)
        std::vector<Source> sources;                     // of this query
        std::vector<int32_t> firstSource;                // per area: into sources, or kNone
        std::vector<int32_t> sourceAreas;                // the areas set in firstSource
    };
}

#endif  // WORLDWALKER_RUNTIME_ROUTEBOUND_H
