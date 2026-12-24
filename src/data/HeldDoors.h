#ifndef WORLDWALKER_DATA_HELDDOORS_H
#define WORLDWALKER_DATA_HELDDOORS_H

#include "data/DatasetOrigins.h"
#include "data/DoorEdges.h"
#include "data/Transitions.h"
#include "format/ClipFlags.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// Doors kept out of the map until somebody has cleared them (held_doors.json).
//
// The door deriver bakes a crossing for every wall loc the cache calls a door,
// so a door that is locked, or that asks for a level or a quest, becomes a free
// way through. A held door's derived crossings are taken out after derivation;
// its wall stays, so the walker goes round. A curated transport_links row for
// the same door is the release: it is never taken out.
//
// Header-only and free of the cache decoder, so wwcli tests the rules wwbuild
// bakes with.
namespace ww::data
{
    struct HeldDoor
    {
        int32_t     objectId{};
        int32_t     x{};
        int32_t     y{};
        uint8_t     plane{};
        std::string name;
        std::string reason;       // why it is held
        std::string releaseWhen;  // what clears it
    };

    // One loc placement in the cache, on the plane it is walked on.
    struct PlacedObject
    {
        int32_t objectId{};
        int32_t x{};
        int32_t y{};
        uint8_t plane{};
        uint8_t shape{};
        uint8_t rotation{};
    };

    // A listed door found in the cache, with the wall edges it stands on
    // (doorEdgeMask bits). The edges are what tell its crossings from those of
    // a door with the same id on a neighbouring tile.
    struct PlacedHeldDoor
    {
        HeldDoor door;
        uint32_t edges{};
    };

    struct HeldDoorReport
    {
        std::size_t listed{};
        std::size_t held{};         // doors with a derived crossing taken out
        std::size_t hopsRemoved{};  // directed crossings taken out
        std::size_t notDerived{};   // doors the cache gave no crossing for
        std::vector<std::string> withRow;  // one text per door a curated row clicks
    };

    inline std::string describeHeldDoor(const HeldDoor &door)
    {
        return std::to_string(door.objectId) + " (" + door.name + ") at " + std::to_string(door.x)
             + "," + std::to_string(door.y) + "," + std::to_string(static_cast<int>(door.plane));
    }

    // The wall edge a step of one tile crosses, as seen from the tile it
    // leaves; 0 when (dx, dy) is not such a step.
    inline uint32_t wallEdgeOfStep(int32_t dx, int32_t dy)
    {
        static constexpr uint32_t kEdges[3][3] = {
            {format::CLIP_WALL_SW, format::CLIP_WALL_W, format::CLIP_WALL_NW},
            {format::CLIP_WALL_S,  0u,                  format::CLIP_WALL_N},
            {format::CLIP_WALL_SE, format::CLIP_WALL_E, format::CLIP_WALL_NE},
        };
        const bool isStep = dx >= -1 && dx <= 1 && dy >= -1 && dy <= 1;
        return isStep ? kEdges[dx + 1][dy + 1] : 0u;
    }

    // True when `t` goes through `held`, either way: it clicks the door's loc
    // and steps over an edge the door stands on.
    inline bool isCrossingOf(const PlacedHeldDoor &held, const Transition &t)
    {
        const HeldDoor &door = held.door;
        const bool isSameLoc = !t.isGlobalOrigin && t.objectId == door.objectId
                            && t.originPlane == door.plane && t.destPlane == door.plane;
        if (!isSameLoc)
        {
            return false;
        }
        const bool isOut = t.originX == door.x && t.originY == door.y;
        const bool isIn = t.destX == door.x && t.destY == door.y;
        const uint32_t outEdge = isOut ? wallEdgeOfStep(t.destX - door.x, t.destY - door.y) : 0u;
        const uint32_t inEdge = isIn ? wallEdgeOfStep(t.originX - door.x, t.originY - door.y) : 0u;
        return ((outEdge | inEdge) & held.edges) != 0u;
    }

    // True when a curated row standing where `t` starts clicks this door, over
    // its wall or not. A row clicks nothing from two tiles away
    // (datasets/README.md, "Origin within a tile of the anchor").
    inline bool isClickOn(const HeldDoor &door, const Transition &t)
    {
        return !t.isGlobalOrigin && t.objectId == door.objectId && t.originPlane == door.plane
            && std::abs(t.originX - door.x) <= 1 && std::abs(t.originY - door.y) <= 1;
    }

    // The curated rows that click `held`, for the bake log; empty when none
    // does. A row that does not step straight over the door's wall is spelled
    // out: the hold does not see it as this door's, and it may still lead past.
    inline std::string describeRows(const PlacedHeldDoor &held, const TransitionModel &curated)
    {
        std::string beside;
        bool hasRow = false;
        for (const Transition &t : curated.transitions)
        {
            const bool isCrossing = isCrossingOf(held, t);
            const bool isClick = isClickOn(held.door, t);
            hasRow = hasRow || isCrossing || isClick;
            if (isClick && !isCrossing)
            {
                beside += "; not straight over its wall: " + std::to_string(t.originX) + ","
                        + std::to_string(t.originY) + " -> " + std::to_string(t.destX) + ","
                        + std::to_string(t.destY)
                        + (t.requirements.empty() ? ", no requirement" : ", with a requirement");
            }
        }
        return hasRow ? describeHeldDoor(held.door) + beside : std::string();
    }

    // Moves a loc from the plane the cache stores it on to the one it is walked
    // on. The cache stores a loc on a bridge one plane higher, as the decoder
    // undoes for its crossings. `renderRules` is the map square's, laid out
    // [plane * 4096 + x * 64 + y]; `bridgeBit` on plane 1 marks a bridge. False
    // when the loc lies under a bridge, where it is walked on no plane.
    inline bool moveToWalkedPlane(const std::vector<uint8_t> &renderRules, uint8_t bridgeBit,
                                  PlacedObject &ioPlaced)
    {
        const std::size_t planeOne = 4096u + static_cast<std::size_t>(ioPlaced.x & 63) * 64u
                                   + static_cast<std::size_t>(ioPlaced.y & 63);
        const bool isBridge = (renderRules.at(planeOne) & bridgeBit) != 0;
        if (isBridge && ioPlaced.plane == 0)
        {
            return false;
        }
        ioPlaced.plane = static_cast<uint8_t>(ioPlaced.plane - (isBridge ? 1 : 0));
        return true;
    }

    // Finds each listed door among `placed`. Throws, naming every entry at
    // fault, when one names no placement or one that is not a wall: a typo, or
    // a cache that has moved on, would otherwise hold nothing in silence.
    inline std::vector<PlacedHeldDoor> placeHeldDoors(const std::vector<HeldDoor> &doors,
                                                      const std::vector<PlacedObject> &placed)
    {
        std::vector<PlacedHeldDoor> out;
        std::string stale;
        for (const HeldDoor &door : doors)
        {
            uint32_t edges = 0u;
            for (const PlacedObject &p : placed)
            {
                const bool isDoor = p.objectId == door.objectId && p.x == door.x && p.y == door.y
                                 && p.plane == door.plane;
                edges |= isDoor ? doorEdgeMask(p.shape, p.rotation) : 0u;
            }
            if (edges == 0u)
            {
                stale += "\n  " + describeHeldDoor(door);
                continue;
            }
            out.push_back({door, edges});
        }
        if (!stale.empty())
        {
            throw std::runtime_error(
                "held_doors.json: no wall object in this cache for:" + stale
                + "\nFind the door's new id or tile and update its entry in held_doors.json, or "
                  "delete the entry if the door is gone. If the door has not moved, the cache may "
                  "be incomplete. See \"Held doors\" in datasets/README.md.");
        }
        return out;
    }

    // Takes every crossing of a held door out of the derived `ioDoors`.
    // `curated` is only read for the report.
    inline HeldDoorReport removeHeldDoors(const std::vector<PlacedHeldDoor> &held,
                                          const TransitionModel &curated, TransitionModel &ioDoors)
    {
        HeldDoorReport report;
        report.listed = held.size();
        for (const PlacedHeldDoor &h : held)
        {
            const auto isIts = [&h](const Transition &t) { return isCrossingOf(h, t); };
            const std::size_t removed = std::erase_if(ioDoors.transitions, isIts);
            report.hopsRemoved += removed;
            ++(removed > 0u ? report.held : report.notDerived);
            std::string rows = describeRows(h, curated);
            if (!rows.empty())
            {
                report.withRow.push_back(std::move(rows));
            }
        }
        return report;
    }

    // Throws, naming the doors, when a held door is still crossed in `baked` by
    // anything but a curated row. A curated row claims its origin tile and the
    // deriver never adds a second crossing there, so a crossing whose origin no
    // row for the same loc claims was derived.
    inline void requireHeldDoorsOut(const std::vector<PlacedHeldDoor> &held,
                                    const TransitionModel &curated, const TransitionModel &baked)
    {
        std::string leaked;
        for (const PlacedHeldDoor &h : held)
        {
            TransitionModel rows;
            std::ranges::copy_if(curated.transitions, std::back_inserter(rows.transitions),
                                 [&h](const Transition &t) { return isCrossingOf(h, t); });
            const DatasetOrigins released = collectDatasetOrigins(rows);
            const bool isLeaked = std::ranges::any_of(baked.transitions, [&](const Transition &t)
            {
                return isCrossingOf(h, t)
                    && !released.contains(datasetOriginKey(t.originX, t.originY, t.originPlane));
            });
            leaked += isLeaked ? "\n  " + describeHeldDoor(h.door) : std::string();
        }
        if (!leaked.empty())
        {
            throw std::runtime_error("held_doors: still a derived crossing in the map:" + leaked);
        }
    }
}

#endif  // WORLDWALKER_DATA_HELDDOORS_H
