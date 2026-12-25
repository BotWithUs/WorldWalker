#ifndef WORLDWALKER_BUILD_HOPWORTH_H
#define WORLDWALKER_BUILD_HOPWORTH_H

#include "data/DoorOptions.h"
#include "data/OpCheck.h"
#include "data/Transitions.h"
#include "format/ClipFlags.h"
#include "format/WallApproach.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <string>
#include <string_view>

// Which crossings between two tiles of one area the bake keeps as an edge.
//
// Header-only so `wwcli walltest` checks the rule without the baker.
namespace ww::build
{
    // A transition whose two ends share an area is still an edge when its
    // destination lies more than this many tiles (Chebyshev) from its origin:
    // a ride across the area can beat walking it. Every magic carpet station
    // sits in the desert's one area, so dropping them all left the carpets
    // unplannable.
    inline constexpr int32_t kMinIntraAreaHopTiles = 32;

    // A shorter same-area hop is an edge only when no walk of at most this
    // cost joins its two sides. The fill puts both sides of a gate in one area
    // whenever some way round exists, however long: Varrock's east gate is one
    // tile across and over 200 round, and dropping it sent every walk that way.
    //
    // With no requirement it must also be a plain door or gate: one tile
    // across, and its option no obstacle's (Jump, Squeeze, Climb, ...). The
    // game asks for an Agility level at nearly every obstacle, so one the data
    // leaves ungated is a missing gate, and an edge would send players to a
    // shortcut they cannot use. Give the row its requirement and it counts.
    inline constexpr float kMaxWalkRoundTiles = 10.0f;

    inline bool isLongHop(const ww::data::Transition &t)
    {
        const int32_t span = std::max(std::abs(t.destX - t.originX),
                                      std::abs(t.destY - t.originY));
        return t.originPlane == t.destPlane && span > kMinIntraAreaHopTiles;
    }

    // Whether `text`, as normalizedOption writes it, is what an obstacle
    // offers rather than a door or gate.
    inline bool isObstacleOption(const std::string &text)
    {
        constexpr std::string_view kVerbs[] = {
            "jump", "squeeze", "climb", "crawl", "traverse", "cross", "step", "swing",
            "balance", "vault", "scale", "leap", "grapple", "slash",
        };
        return std::any_of(std::begin(kVerbs), std::end(kVerbs),
                           [&](std::string_view verb) { return text.starts_with(verb); });
    }

    // A hop one tile across whose option, on the loc or anything it morphs
    // into, is not an obstacle's.
    inline bool isPlainDoor(const ww::data::Transition &t, const ww::data::OpTable *opTable)
    {
        if (std::max(std::abs(t.destX - t.originX), std::abs(t.destY - t.originY)) > 1)
        {
            return false;
        }
        const auto offersObstacle = [&](int32_t locId)
        {
            const auto it = opTable->locs.find(locId);
            return it != opTable->locs.end()
                && std::any_of(it->second.options.begin(), it->second.options.end(),
                               [&](const ww::data::OptionText &option)
                               {
                                   return option.slot == t.optionIndex
                                       && isObstacleOption(ww::data::normalizedOption(option.text));
                               });
        };
        if (opTable == nullptr)
        {
            return true;
        }
        const auto def = opTable->locs.find(t.objectId);
        return !offersObstacle(t.objectId)
            && (def == opTable->locs.end()
                || std::none_of(def->second.morphs.begin(), def->second.morphs.end(), offersObstacle));
    }

    enum class HopWorth : uint8_t
    {
        Edge,
        WalkSuffices,
        UngatedObstacle,
    };

    // What a hop is worth as an edge from its destination's area to itself: an
    // edge when it is long, or when walking round it is and the hop can be
    // trusted. `areaAt` gives a tile's area, negative for none.
    //
    // A short hop must also start in that area. A door between two areas can be
    // clicked from either side, but one who stands on the far side already is
    // where it leads. A blocked origin (the object's own tile) is in no area,
    // so it has no near side to measure from and stays dropped.
    template <typename ClipAt, typename AreaAt>
    HopWorth judgeHop(ClipAt &&clipAt, AreaAt &&areaAt, const ww::data::Transition &t,
                      const ww::data::OpTable *opTable)
    {
        const int plane = static_cast<int>(t.originPlane);
        if (isLongHop(t))
        {
            return HopWorth::Edge;
        }
        // A walk no dearer than the hop is never worth an edge either.
        const float limit = std::max(kMaxWalkRoundTiles, t.cost);
        if (areaAt(t.originX, t.originY, plane) != areaAt(t.destX, t.destY, plane)
            || format::isWalkWithin(clipAt, t.originX, t.originY,
                                    t.destX, t.destY, plane, limit))
        {
            return HopWorth::WalkSuffices;
        }
        const bool isTrusted = !t.requirements.empty() || isPlainDoor(t, opTable);
        return isTrusted ? HopWorth::Edge : HopWorth::UngatedObstacle;
    }
}

#endif  // WORLDWALKER_BUILD_HOPWORTH_H
