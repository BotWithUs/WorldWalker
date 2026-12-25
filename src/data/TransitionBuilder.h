#ifndef WORLDWALKER_DATA_TRANSITIONBUILDER_H
#define WORLDWALKER_DATA_TRANSITIONBUILDER_H

#include "build/CollisionLookup.h"
#include "data/Transitions.h"

#include <cstddef>
#include <vector>

namespace ww::data
{
    // A raw transition dropped as dangling, by its index in the input model, and
    // which of its ends has no walkable tile in reach (possibly both).
    struct DanglingRow
    {
        std::size_t index{};
        bool isOriginClosed{};
        bool isDestClosed{};
    };

    // Per-stage counts produced by finalizeTransitions, for build-log visibility.
    struct TransitionReport
    {
        std::size_t input{};            // raw transitions in
        std::size_t kept{};             // finalized transitions out
        std::size_t droppedDangling{};  // an endpoint had no walkable tile within the snap radius
        std::size_t droppedSelfLoop{};  // origin == dest after snapping (degenerate edge)
        std::size_t droppedDuplicate{}; // collapsed by content-fingerprint dedup
        std::size_t droppedNoLoc{};     // local origin naming object_id 0: nothing the host can click
        std::size_t snappedDest{};      // dest moved to a nearby walkable tile
        std::vector<DanglingRow> dangling;  // the droppedDangling rows, in input order
    };

    // Finalize raw transitions: assign tick cost (chain waits + per-kind default),
    // snap each dest to the nearest walkable tile within a small radius, and dedup
    // by full content fingerprint. Local-origin kinds (Transport/FairyRing/chains)
    // interact with an object, so their origin tile is kept as-is (the executor
    // clicks it) but the edge is dropped as dangling when no walkable approach tile
    // lies within the radius, dropped as a self-loop when its raw origin equals
    // its dest, and dropped as locless when it names object_id 0. The collision
    // lookup decides walkability and must cover the same cache the artifact
    // bakes. *outReport (nullable) receives the counts.
    TransitionModel finalizeTransitions(const TransitionModel &raw,
                                        const ww::build::CollisionLookup &collision,
                                        TransitionReport *outReport);
}

#endif  // WORLDWALKER_DATA_TRANSITIONBUILDER_H
