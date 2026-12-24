#ifndef WORLDWALKER_RUNTIME_ROUTERULES_H
#define WORLDWALKER_RUNTIME_ROUTERULES_H

#include "format/Artifact.h"
#include "format/F2pLand.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <span>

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
}

#endif  // WORLDWALKER_RUNTIME_ROUTERULES_H
