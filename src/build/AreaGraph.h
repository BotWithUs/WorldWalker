#ifndef WORLDWALKER_BUILD_AREAGRAPH_H
#define WORLDWALKER_BUILD_AREAGRAPH_H

#include "build/CollisionBuilder.h"
#include "build/CollisionLookup.h"
#include "data/OpCheck.h"
#include "data/Transitions.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ww::build
{
    // One flood-filled area: a maximal set of cardinally walk-connected tiles on
    // a single plane. The area id is this node's index in AreaGraphModel::nodes.
    struct AreaNode
    {
        uint8_t plane{};
        uint32_t tileCount{};
        int32_t centroidX{};
        int32_t centroidY{};
        int32_t minX{};
        int32_t minY{};
        int32_t maxX{};
        int32_t maxY{};
    };

    // A coarse graph edge: traversing transition `transitionIndex` moves from
    // `fromArea` to `toArea`. transitionIndex indexes the finalized transition
    // list the artifact also serializes, so the planner can recover the full
    // transition (object, chain, requirements) for the refine/execute step.
    struct AreaEdge
    {
        int32_t fromArea{};
        int32_t toArea{};
        uint32_t transitionIndex{};
        float cost{};
    };

    // The area-id grid for one (square, plane): kClipSize*kClipSize int32 ids in
    // x-major then y order, -1 for blocked / unreachable tiles.
    struct AreaGrid
    {
        int squareX{};
        int squareY{};
        int plane{};
        std::vector<int32_t> ids;
    };

    struct AreaGraphModel
    {
        std::vector<AreaNode> nodes;  // indexed by area id
        std::vector<AreaEdge> edges;  // sorted by (fromArea, toArea)
        std::vector<AreaGrid> grids;  // sorted by (squareY, squareX, plane)
    };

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

    // Build-log accounting for buildAreaGraph.
    struct AreaGraphReport
    {
        std::size_t areaCount{};
        std::size_t edgeCount{};
        std::size_t gridCount{};
        std::size_t largestArea{};          // tiles in the biggest area
        std::size_t resolvedTransitions{};  // transitions that produced >=1 edge
        std::size_t unresolvedOrigin{};     // local transitions whose origin touched no area
        std::size_t unresolvedDest{};       // local transitions whose dest tile is in no area
        std::size_t intraAreaSkipped{};     // edges dropped because from == to (a short walk joins them)
        std::size_t intraAreaKept{};        // from == to edges kept: the hop, or the walk round it, is long

        std::size_t intraAreaOnly{};        // local transitions whose EVERY origin area was the dest area
        std::size_t intraAreaUngated{};     // edges dropped though the walk round is long: an ungated obstacle
        std::size_t globalSkipped{};        // global-origin transitions (seeded at the frontier)
        std::size_t verticalApproachPinned{}; // stairs/ladders pinned to the room beneath the landing
    };

    // Flood-fill the collision grid into per-plane areas and derive coarse edges
    // from `transitions` (which must be the finalized list serialized into the
    // artifact, so edge transitionIndex values line up). *outReport (nullable)
    // receives the counts. `opTable` (nullable) names the options, for telling
    // an obstacle one tile across from a door; without it such a one counts as
    // a door.
    AreaGraphModel buildAreaGraph(const CollisionModel &collision, const CollisionLookup &lookup,
                                  const ww::data::TransitionModel &transitions,
                                  const ww::data::OpTable *opTable,
                                  AreaGraphReport *outReport);
}

#endif  // WORLDWALKER_BUILD_AREAGRAPH_H
