#ifndef WORLDWALKER_BUILD_HELDDOORPLACEMENTS_H
#define WORLDWALKER_BUILD_HELDDOORPLACEMENTS_H

#include "build/CacheClient.h"
#include "build/TerrainFloor.h"
#include "data/HeldDoors.h"

#include <set>
#include <utility>
#include <vector>

namespace ww::build
{
    // Every loc placed in the map squares `doors` name, doors or not. The
    // crossings cannot stand in for this: a held door is often one the decoder
    // does not call a door yet, and that must not read as a stale entry.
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
                if (ww::data::moveToWalkedPlane(terrain.renderRules, kRenderRuleBridge, p))
                {
                    placed.push_back(p);
                }
            }
        }
        return placed;
    }
}

#endif  // WORLDWALKER_BUILD_HELDDOORPLACEMENTS_H
