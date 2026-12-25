#ifndef WORLDWALKER_DATA_CROSSINGDERIVER_H
#define WORLDWALKER_DATA_CROSSINGDERIVER_H

#include "build/CacheClient.h"
#include "build/CollisionLookup.h"
#include "data/DatasetOrigins.h"
#include "data/OpCheck.h"
#include "data/Transitions.h"

#include <cstddef>
#include <map>
#include <string>
#include <vector>

namespace ww::data
{
    // Doors to name in the bake log, grouped by their option texts: one
    // "loc <id> @ x,y,plane" line per door.
    using DoorsByText = std::map<std::string, std::vector<std::string>>;

    // Counts from deriveDoorTransitions, for build-log visibility.
    struct CrossingReport
    {
        std::size_t doorCrossings{};      // CrossingKind::Door records seen
        std::size_t blockedOrigin{};      // skipped: the door's loc tile is not standable
        std::size_t noOption{};           // skipped: the door loc has no clickable option (varbit-only)
        std::size_t noEdge{};             // skipped: no blocked wall edge to a standable neighbour
        std::size_t droppedDatasetConflict{}; // hops suppressed because a dataset transition shares the origin
        std::size_t foreignEdgeSkipped{}; // blocked edges on the door tile that are NOT the door's own
        std::size_t emitted{};            // directed Transport transitions returned (2 per crossable edge)
        std::size_t impassable{};         // skipped: every option of the door is a known dead end
        std::size_t unreviewed{};         // kept: an option text is on neither list in data/DoorOptions.h
        std::size_t retargeted{};         // doors that click another slot than the cache's first
        std::size_t unverified{};         // kept: the door's id is not in the definitions
        DoorsByText impassableByText;
        DoorsByText unreviewedByText;
    };

    // Derive same-plane door Transitions from the cache crossings (ADR 0003/0009).
    // A door is a wall loc on a standable tile L whose blocked wall edges separate
    // L from its neighbours; for each blocked edge to a standable neighbour N this
    // emits TWO directed Transport transitions, L->N and N->L, both interacting
    // with the door's loc id (the executor resolves the loc within a tile of the
    // origin). The two sides already land in different areas (the wall blocks the
    // flood fill), so these edges are what lets the planner cross a closed door.
    //
    // Reads wall bits + standability from `lookup` (the same collision the area
    // graph is built over). Object-footprint doors (a blocked loc tile, e.g. some
    // shape-9 doors) carry no wall bits here and are skipped — climb-overs and such
    // come from the curated transport-links dataset instead. The returned
    // transitions are raw (uncosted, unsnapped); feed them through
    // finalizeTransitions. *outReport (nullable) receives the counts.
    //
    // `datasetOrigins` is authoritative, per ADR 0003 and exactly as in
    // deriveVerticalTransitions: a hop whose origin tile + plane is already
    // claimed by a curated transition is dropped. Without this a curated gated
    // door only won on an exact endpoint match in finalizeTransitions, so a
    // curated entry that corrected the destination left the derived hop with the
    // wrong destination standing beside it.
    //
    // `opTable` (nullable, from --op-defs) holds the option texts. With it, a
    // door whose every option is a known dead end is not derived, and the others
    // click the option that lets a player through (data/DoorOptions.h). Without
    // it every door with any option is derived, dead ends included. Only a door
    // that would make a hop is checked and counted.
    TransitionModel deriveDoorTransitions(const std::vector<ww::build::Crossing> &crossings,
                                          const ww::build::CollisionLookup &lookup,
                                          const DatasetOrigins &datasetOrigins,
                                          const OpTable *opTable,
                                          CrossingReport *outReport);

    // Prints the doors dropped, and those kept with an unreviewed text: a count
    // per text, then each door.
    void printDoorOptions(const CrossingReport &report);
}

#endif  // WORLDWALKER_DATA_CROSSINGDERIVER_H
