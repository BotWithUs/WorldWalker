#ifndef WORLDWALKER_CLI_SYNTHETICMAP_H
#define WORLDWALKER_CLI_SYNTHETICMAP_H

#include "format/Artifact.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace ww::cli
{
    // A hand-drawn map written out as a real artifact file, so a planner test
    // can state the ground it needs and still go through the production reader
    // and the C ABI. Everything is solid until opened. Rooms are plain open
    // boxes; two that touch along an edge are one area.
    //
    // The area graph is built here the way the bake defines it (format/
    // Artifact.h, Abstraction section): areas are cardinal floods, and a
    // local transition is an edge from the area of its origin tile, or of each
    // tile round it when the origin is solid, to the area it lands in. A
    // same-area transition is kept as an edge. There are no ALT landmarks.
    class SyntheticMap
    {
    public:
        struct Box
        {
            int32_t minX;
            int32_t minY;
            int32_t maxX;
            int32_t maxY;
        };

        struct Tile
        {
            int32_t x;
            int32_t y;
        };

        // Open the box's tiles on plane 0.
        void open(const Box &box);

        // A crossing from beside `origin` to `dest`, on plane 0. Returns its
        // transition index.
        uint32_t addDoor(const Tile &origin, const Tile &dest, float cost);

        // A teleport cast from anywhere. Returns its transition index.
        uint32_t addTeleport(const Tile &dest, float cost);

        // Gate the transition added last behind a skill level.
        void requireSkill(int32_t skill, int32_t level);

        void addWilderness(const Box &box);
        void addFreeLand(const Box &box);

        bool isOpen(int32_t x, int32_t y) const;

        const std::vector<format::TransitionRecord> &transitions() const
        {
            return transitionList;
        }

        // Write the artifact. Throws std::runtime_error when it cannot.
        void write(const std::string &path) const;

    private:
        using SquareKey = std::pair<int32_t, int32_t>;  // (squareY, squareX): the file's order
        using AreaGrids = std::map<SquareKey, std::vector<int32_t>>;

        struct AreaGraph
        {
            std::vector<format::AreaNodeRecord> nodes;
            std::vector<format::AreaEdgeRecord> edges;
            AreaGrids grids;
        };

        static int32_t areaIn(const AreaGrids &grids, int32_t x, int32_t y);
        void flood(int32_t x, int32_t y, AreaGraph &ioGraph) const;
        std::vector<int32_t> originAreas(const AreaGraph &graph,
                                         const format::TransitionRecord &tx) const;
        AreaGraph buildAreaGraph() const;

        std::vector<uint8_t> collisionSection() const;
        std::vector<uint8_t> transitionSection() const;
        std::vector<uint8_t> abstractionSection() const;
        std::vector<uint8_t> teleportSection() const;
        std::vector<uint8_t> freeLandSection() const;

        std::map<SquareKey, std::vector<uint32_t>> squares;
        std::vector<format::TransitionRecord> transitionList;
        std::vector<format::RequirementRecord> requirementList;
        std::vector<format::WildernessRegion> wildernessList;
        std::vector<format::F2pBoxRecord> freeLandList;
    };

    // Where a test writes the map called `name`: in the temporary folder, under
    // a name no other running wwcli uses, so two may run side by side.
    std::filesystem::path scratchMapPath(const std::string &name);
}

#endif  // WORLDWALKER_CLI_SYNTHETICMAP_H
