#ifndef WORLDWALKER_BUILD_HELDDOORPLACEMENTS_H
#define WORLDWALKER_BUILD_HELDDOORPLACEMENTS_H

#include "build/CacheClient.h"
#include "build/TerrainFloor.h"
#include "data/HeldDoors.h"

#include <cstddef>
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

namespace ww::build
{
    // Every loc placed in the map squares `doors` name, doors or not. The
    // crossings cannot stand in for this: a held door is often one the decoder
    // does not call a door yet, and that must not read as a stale entry.
    //
    // The cache stores a loc on a bridge one plane above where it is walked, so
    // the plane is lowered there, as the decoder does for its crossings.
    inline std::vector<ww::data::PlacedObject>
    placedObjectsNear(const CacheClient &cache, const std::vector<ww::data::HeldDoor> &doors)
    {
        std::set<std::pair<int, int>> squares;
        for (const ww::data::HeldDoor &door : doors)
        {
            squares.emplace(door.x >> 6, door.y >> 6);
        }
        std::vector<ww::data::PlacedObject> placed;
        for (const auto &[squareX, squareY] : squares)
        {
            SquareTerrain terrain;
            readSquareTerrain(cache, squareX, squareY, terrain);
            for (ww::data::PlacedObject p : cache.placedObjects(squareX, squareY))
            {
                const std::size_t planeOne = 4096u + static_cast<std::size_t>(p.x & 63) * 64u
                                           + static_cast<std::size_t>(p.y & 63);
                const bool isBridge = (terrain.renderRules[planeOne] & kRenderRuleBridge) != 0;
                if (isBridge && p.plane == 0)
                {
                    continue;  // under the bridge: walked on no plane
                }
                p.plane = static_cast<std::uint8_t>(p.plane - (isBridge ? 1 : 0));
                placed.push_back(p);
            }
        }
        return placed;
    }
}

#endif  // WORLDWALKER_BUILD_HELDDOORPLACEMENTS_H
