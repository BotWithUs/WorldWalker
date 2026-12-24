#include "data/CrossingDeriver.h"

#include "data/CrossingStamp.h"
#include "data/DatasetOrigins.h"
// doorEdgeMask: the wall bits the door loc itself contributes to its tile.
// Gating hop emission on that mask keeps a foreign bit on the door tile — a
// perpendicular wall loc, or a neighbour's wall reflected onto it — from
// minting a phantom crossing "through" a wall the door does not open.
#include "data/DoorEdges.h"
#include "data/DoorOptions.h"
#include "data/Transitions.h"
#include "format/ClipFlags.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace ww::data
{
    namespace
    {
        // One of the eight wall edges of a tile, paired with the step (dx, dy) to
        // the neighbour across it. A door's blocked edge means you cross it by
        // interacting with the door rather than walking. Mirrors the wall-bit
        // layout in format::ClipFlags and the executor's wall checks.
        struct WallEdge
        {
            uint32_t bit;
            int dx;
            int dy;
        };

        constexpr WallEdge kWallEdges[] = {
            {format::CLIP_WALL_N,  0,  1},
            {format::CLIP_WALL_NE, 1,  1},
            {format::CLIP_WALL_E,  1,  0},
            {format::CLIP_WALL_SE, 1, -1},
            {format::CLIP_WALL_S,  0, -1},
            {format::CLIP_WALL_SW,-1, -1},
            {format::CLIP_WALL_W, -1,  0},
            {format::CLIP_WALL_NW,-1,  1},
        };

        // Build one raw Transport transition origin->dest carrying the door loc
        // already stamped onto `loc` (see stampCrossingLoc).
        Transition makeDoorHop(const Transition &loc, int fromX, int fromY,
                               int toX, int toY, int plane)
        {
            Transition t = loc;
            t.kind = TransitionKind::Transport;
            t.isGlobalOrigin = false;
            t.originX = fromX;
            t.originY = fromY;
            t.originPlane = static_cast<uint8_t>(plane);
            t.destX = toX;
            t.destY = toY;
            t.destPlane = static_cast<uint8_t>(plane);
            return t;
        }

        std::string describeDoor(const ww::build::Crossing &c)
        {
            return "loc " + std::to_string(c.objectId) + " @ " + std::to_string(c.worldX) + ","
                 + std::to_string(c.worldY) + "," + std::to_string(static_cast<int>(c.plane));
        }

        // The door's own blocked edges with a standable tile on the other side:
        // the ones a click can take the player across.
        std::vector<WallEdge> crossableEdges(const ww::build::Crossing &c,
                                             const ww::build::CollisionLookup &lookup,
                                             CrossingReport &ioReport)
        {
            const uint32_t clip = lookup.clipAt(c.worldX, c.worldY, c.plane);
            const uint32_t ownEdges = doorEdgeMask(c.shape, c.rotation);
            std::vector<WallEdge> edges;
            for (const WallEdge &e : kWallEdges)
            {
                if ((clip & e.bit) == 0u)
                {
                    continue;
                }
                // Only the door's own edge(s) are crossable by clicking it; a
                // foreign blocked edge on the same tile stays a wall.
                if ((ownEdges & e.bit) == 0u)
                {
                    ++ioReport.foreignEdgeSkipped;
                    continue;
                }
                if (lookup.isWalkable(c.worldX + e.dx, c.worldY + e.dy, c.plane))
                {
                    edges.push_back(e);
                }
            }
            return edges;
        }

        // Points `ioLoc` at the option that lets a player through the door.
        // False, with the door reported, when all it has are dead ends.
        bool usePassingOption(const ww::build::Crossing &c, const OpTable &table,
                              Transition &ioLoc, CrossingReport &ioReport)
        {
            const DoorChoice choice = chooseDoorOption(table, c.objectId, ioLoc.optionIndex);
            if (choice.verdict == DoorVerdict::Impassable)
            {
                ++ioReport.impassable;
                ioReport.impassableByText[choice.texts].push_back(describeDoor(c));
                return false;
            }
            if (choice.verdict == DoorVerdict::Unreviewed)
            {
                ++ioReport.unreviewed;
                ioReport.unreviewedByText[choice.texts].push_back(describeDoor(c));
            }
            ioReport.unverified += choice.verdict == DoorVerdict::UnknownDefinition ? 1u : 0u;
            ioReport.retargeted += choice.slot != ioLoc.optionIndex ? 1u : 0u;
            ioLoc.optionIndex = choice.slot;
            return true;
        }

        void printDoorsByText(const char *tag, const DoorsByText &doors)
        {
            for (const auto &[texts, rows] : doors)
            {
                std::printf("    %s %4zu  %s\n", tag, rows.size(), texts.c_str());
            }
            for (const auto &[texts, rows] : doors)
            {
                for (const std::string &row : rows)
                {
                    std::printf("    - %s %s: %s\n", tag, texts.c_str(), row.c_str());
                }
            }
        }
    }

    TransitionModel deriveDoorTransitions(const std::vector<ww::build::Crossing> &crossings,
                                          const ww::build::CollisionLookup &lookup,
                                          const DatasetOrigins &datasetOrigins,
                                          const OpTable *opTable,
                                          CrossingReport *outReport)
    {
        TransitionModel result;
        CrossingReport report;

        for (const ww::build::Crossing &c : crossings)
        {
            if (c.kind != static_cast<uint8_t>(ww::build::CrossingKind::Door))
            {
                continue;
            }
            ++report.doorCrossings;

            // The clickable loc, stamped once and copied into every hop. A door
            // with no option slot cannot be opened by the executor, so no hop is
            // derived through it (the planner would route into a stall).
            Transition loc;
            if (!stampCrossingLoc(c, loc))
            {
                ++report.noOption;
                continue;
            }

            const int lx = c.worldX;
            const int ly = c.worldY;
            const int plane = c.plane;

            // The door loc must sit on a standable tile to be an origin we can
            // walk to and click. Object-footprint doors (blocked loc tile) carry
            // no wall bits anyway and are left to the dataset.
            if (!lookup.isWalkable(lx, ly, plane))
            {
                ++report.blockedOrigin;
                continue;
            }

            const std::vector<WallEdge> edges = crossableEdges(c, lookup, report);
            if (edges.empty())
            {
                ++report.noEdge;
                continue;
            }
            // Asked only here, so the log names just the doors a player could
            // otherwise be sent through.
            if (opTable != nullptr && !usePassingOption(c, *opTable, loc, report))
            {
                continue;
            }

            for (const WallEdge &e : edges)
            {
                const int nx = lx + e.dx;
                const int ny = ly + e.dy;
                // Both directions: stand on either side, click the same door
                // loc. Each direction is suppressed on its own origin, since a
                // curated entry claims one side of a door, not both.
                const uint64_t fromKey =
                    datasetOriginKey(lx, ly, static_cast<uint8_t>(plane));
                const uint64_t backKey =
                    datasetOriginKey(nx, ny, static_cast<uint8_t>(plane));
                if (datasetOrigins.find(fromKey) == datasetOrigins.end())
                {
                    result.transitions.push_back(makeDoorHop(loc, lx, ly, nx, ny, plane));
                    ++report.emitted;
                }
                else
                {
                    ++report.droppedDatasetConflict;
                }
                if (datasetOrigins.find(backKey) == datasetOrigins.end())
                {
                    result.transitions.push_back(makeDoorHop(loc, nx, ny, lx, ly, plane));
                    ++report.emitted;
                }
                else
                {
                    ++report.droppedDatasetConflict;
                }
            }
        }

        if (outReport != nullptr)
        {
            *outReport = report;
        }
        return result;
    }

    void printDoorOptions(const CrossingReport &report)
    {
        std::printf("  door options: %zu doors dropped (every option is a dead end), "
                    "%zu moved to the option that opens them, %zu unverified (id not in the export)\n",
                    report.impassable, report.retargeted, report.unverified);
        std::printf("  door options: UNLISTED = %zu%s\n", report.unreviewed,
                    report.unreviewed == 0u ? ""
                                            : " doors kept with an option text nobody has "
                                              "reviewed; add it to data/DoorOptions.h");
        printDoorsByText("UNLISTED", report.unreviewedByText);
        printDoorsByText("dropped", report.impassableByText);
    }
}
