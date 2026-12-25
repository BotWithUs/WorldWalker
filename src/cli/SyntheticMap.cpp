#include "cli/SyntheticMap.h"

#include "data/Transitions.h"
#include "format/ClipFlags.h"
#include "format/Zlib.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ww::cli
{
    namespace
    {
        constexpr int32_t kSquareShift = 6;
        constexpr std::size_t kTilesPerGrid =
            static_cast<std::size_t>(format::kClipSize) * format::kClipSize;

        // Any loc id: a door needs one to be classified as a door.
        constexpr int32_t kDoorLoc = 1;

        // Index in one (square, plane 0) grid: x-major, then y, in both the
        // clip words and the area grids.
        std::size_t localIndex(int32_t x, int32_t y)
        {
            const auto lx = static_cast<std::size_t>(x & (format::kClipSize - 1));
            const auto ly = static_cast<std::size_t>(y & (format::kClipSize - 1));
            return lx * static_cast<std::size_t>(format::kClipSize) + ly;
        }

        template <typename T>
        void append(std::vector<uint8_t> &out, const T &pod)
        {
            const auto *first = reinterpret_cast<const uint8_t *>(&pod);
            out.insert(out.end(), first, first + sizeof(T));
        }

        template <typename T>
        void appendAll(std::vector<uint8_t> &out, const std::vector<T> &pods)
        {
            for (const T &pod : pods)
            {
                append(out, pod);
            }
        }

        template <typename T>
        std::vector<uint8_t> compress(const std::vector<T> &values)
        {
            return format::zlibCompress(reinterpret_cast<const uint8_t *>(values.data()),
                                        values.size() * sizeof(T));
        }
    }

    void SyntheticMap::open(const Box &box)
    {
        for (int32_t x = box.minX; x <= box.maxX; ++x)
        {
            for (int32_t y = box.minY; y <= box.maxY; ++y)
            {
                std::vector<uint32_t> &words = squares[{y >> kSquareShift, x >> kSquareShift}];
                if (words.empty())
                {
                    words.assign(format::kClipWordsPerSquare,
                                 static_cast<uint32_t>(format::CLIP_BLOCKED));
                }
                words[localIndex(x, y)] = static_cast<uint32_t>(format::CLIP_OPEN);
            }
        }
    }

    bool SyntheticMap::isOpen(int32_t x, int32_t y) const
    {
        const auto it = squares.find({y >> kSquareShift, x >> kSquareShift});
        return it != squares.end()
            && it->second[localIndex(x, y)] == static_cast<uint32_t>(format::CLIP_OPEN);
    }

    uint32_t SyntheticMap::addDoor(const Tile &origin, const Tile &dest, float cost)
    {
        format::TransitionRecord tx{};
        tx.kind = static_cast<uint8_t>(data::TransitionKind::Transport);
        tx.originX = origin.x;
        tx.originY = origin.y;
        tx.destX = dest.x;
        tx.destY = dest.y;
        tx.objectId = kDoorLoc;
        tx.cost = cost;
        tx.costQuick = cost;
        tx.requirementStart = static_cast<uint32_t>(requirementList.size());
        transitionList.push_back(tx);
        return static_cast<uint32_t>(transitionList.size() - 1u);
    }

    uint32_t SyntheticMap::addTeleport(const Tile &dest, float cost)
    {
        const uint32_t index = addDoor({0, 0}, dest, cost);
        format::TransitionRecord &tx = transitionList.back();
        tx.kind = static_cast<uint8_t>(data::TransitionKind::Spell);
        tx.flags = format::kTransitionFlagGlobalOrigin;
        tx.objectId = 0;
        return index;
    }

    void SyntheticMap::requireSkill(int32_t skill, int32_t level)
    {
        format::RequirementRecord req{};
        req.kind = static_cast<uint8_t>(data::RequirementKind::Skill);
        req.id = skill;
        req.amount = level;
        requirementList.push_back(req);
        ++transitionList.back().requirementCount;
    }

    void SyntheticMap::addWilderness(const Box &box)
    {
        format::WildernessRegion region{};
        region.minX = box.minX;
        region.minY = box.minY;
        region.maxX = box.maxX;
        region.maxY = box.maxY;
        region.baseY = box.minY;
        region.baseLevel = 1;
        region.stepY = 8;
        region.planeMax = 3;
        wildernessList.push_back(region);
    }

    void SyntheticMap::addFreeLand(const Box &box)
    {
        format::F2pBoxRecord land{};
        land.minX = box.minX;
        land.minY = box.minY;
        land.maxX = box.maxX;
        land.maxY = box.maxY;
        land.planeMax = 3;
        freeLandList.push_back(land);
    }

    int32_t SyntheticMap::areaIn(const AreaGrids &grids, int32_t x, int32_t y)
    {
        const auto it = grids.find({y >> kSquareShift, x >> kSquareShift});
        return it == grids.end() ? -1 : it->second[localIndex(x, y)];
    }

    void SyntheticMap::flood(int32_t x, int32_t y, AreaGraph &ioGraph) const
    {
        const auto area = static_cast<int32_t>(ioGraph.nodes.size());
        format::AreaNodeRecord node{};
        node.minX = x;
        node.maxX = x;
        node.minY = y;
        node.maxY = y;
        std::vector<Tile> queue{{x, y}};
        ioGraph.grids[{y >> kSquareShift, x >> kSquareShift}][localIndex(x, y)] = area;
        for (std::size_t head = 0; head < queue.size(); ++head)
        {
            const Tile at = queue[head];
            node.minX = std::min(node.minX, at.x);
            node.maxX = std::max(node.maxX, at.x);
            node.minY = std::min(node.minY, at.y);
            node.maxY = std::max(node.maxY, at.y);
            for (const Tile &next : {Tile{at.x, at.y + 1}, Tile{at.x + 1, at.y},
                                     Tile{at.x, at.y - 1}, Tile{at.x - 1, at.y}})
            {
                if (isOpen(next.x, next.y) && areaIn(ioGraph.grids, next.x, next.y) < 0)
                {
                    ioGraph.grids[{next.y >> kSquareShift, next.x >> kSquareShift}]
                                 [localIndex(next.x, next.y)] = area;
                    queue.push_back(next);
                }
            }
        }
        node.tileCount = static_cast<uint32_t>(queue.size());
        node.centroidX = (node.minX + node.maxX) / 2;
        node.centroidY = (node.minY + node.maxY) / 2;
        ioGraph.nodes.push_back(node);
    }

    std::vector<int32_t> SyntheticMap::originAreas(const AreaGraph &graph,
                                                   const format::TransitionRecord &tx) const
    {
        const int32_t own = areaIn(graph.grids, tx.originX, tx.originY);
        if (own >= 0)
        {
            return {own};
        }
        std::vector<int32_t> areas;
        for (int32_t dx = -1; dx <= 1; ++dx)
        {
            for (int32_t dy = -1; dy <= 1; ++dy)
            {
                const int32_t area = areaIn(graph.grids, tx.originX + dx, tx.originY + dy);
                if (area >= 0 && std::find(areas.begin(), areas.end(), area) == areas.end())
                {
                    areas.push_back(area);
                }
            }
        }
        return areas;
    }

    SyntheticMap::AreaGraph SyntheticMap::buildAreaGraph() const
    {
        AreaGraph graph;
        for (const auto &[key, words] : squares)
        {
            graph.grids[key].assign(kTilesPerGrid, -1);
        }
        for (const auto &[key, words] : squares)
        {
            for (std::size_t i = 0; i < kTilesPerGrid; ++i)
            {
                const int32_t x = (key.second << kSquareShift)
                                + static_cast<int32_t>(i / format::kClipSize);
                const int32_t y = (key.first << kSquareShift)
                                + static_cast<int32_t>(i % format::kClipSize);
                if (isOpen(x, y) && areaIn(graph.grids, x, y) < 0)
                {
                    flood(x, y, graph);
                }
            }
        }
        for (std::size_t i = 0; i < transitionList.size(); ++i)
        {
            const format::TransitionRecord &tx = transitionList[i];
            const int32_t toArea = areaIn(graph.grids, tx.destX, tx.destY);
            if ((tx.flags & format::kTransitionFlagGlobalOrigin) != 0u || toArea < 0)
            {
                continue;
            }
            for (const int32_t fromArea : originAreas(graph, tx))
            {
                graph.edges.push_back({fromArea, toArea, static_cast<uint32_t>(i), tx.cost});
            }
        }
        std::stable_sort(graph.edges.begin(), graph.edges.end(),
                         [](const format::AreaEdgeRecord &a, const format::AreaEdgeRecord &b)
        {
            return a.fromArea != b.fromArea ? a.fromArea < b.fromArea : a.toArea < b.toArea;
        });
        return graph;
    }

    std::vector<uint8_t> SyntheticMap::collisionSection() const
    {
        std::vector<format::CollisionSquareEntry> table;
        std::vector<uint8_t> blobs;
        const std::size_t blobStart = sizeof(format::CollisionSectionHeader)
                                    + squares.size() * sizeof(format::CollisionSquareEntry);
        for (const auto &[key, words] : squares)
        {
            const std::vector<uint8_t> blob = compress(words);
            format::CollisionSquareEntry entry{};
            entry.squareX = static_cast<uint16_t>(key.second);
            entry.squareY = static_cast<uint16_t>(key.first);
            entry.planeMask = 0xF;
            entry.blobOffset = static_cast<uint32_t>(blobStart + blobs.size());
            entry.blobLength = static_cast<uint32_t>(blob.size());
            entry.rawLength = static_cast<uint32_t>(words.size() * sizeof(uint32_t));
            table.push_back(entry);
            blobs.insert(blobs.end(), blob.begin(), blob.end());
        }
        std::vector<uint8_t> out;
        append(out, format::CollisionSectionHeader{static_cast<uint32_t>(table.size()), 0u});
        appendAll(out, table);
        appendAll(out, blobs);
        return out;
    }

    std::vector<uint8_t> SyntheticMap::transitionSection() const
    {
        std::vector<uint8_t> out;
        append(out, format::TransitionSectionHeader{static_cast<uint32_t>(transitionList.size()),
                                                    static_cast<uint32_t>(requirementList.size()),
                                                    0u, 0u});
        appendAll(out, transitionList);
        appendAll(out, requirementList);
        return out;
    }

    std::vector<uint8_t> SyntheticMap::abstractionSection() const
    {
        const AreaGraph graph = buildAreaGraph();
        std::vector<format::AreaGridEntry> table;
        std::vector<uint8_t> blobs;
        const std::size_t blobStart = sizeof(format::AbstractionSectionHeader)
                                    + graph.nodes.size() * sizeof(format::AreaNodeRecord)
                                    + graph.edges.size() * sizeof(format::AreaEdgeRecord)
                                    + graph.grids.size() * sizeof(format::AreaGridEntry);
        for (const auto &[key, ids] : graph.grids)
        {
            const std::vector<uint8_t> blob = compress(ids);
            format::AreaGridEntry entry{};
            entry.squareX = static_cast<uint16_t>(key.second);
            entry.squareY = static_cast<uint16_t>(key.first);
            entry.blobOffset = static_cast<uint32_t>(blobStart + blobs.size());
            entry.blobLength = static_cast<uint32_t>(blob.size());
            entry.rawLength = static_cast<uint32_t>(ids.size() * sizeof(int32_t));
            table.push_back(entry);
            blobs.insert(blobs.end(), blob.begin(), blob.end());
        }
        std::vector<uint8_t> out;
        append(out, format::AbstractionSectionHeader{static_cast<uint32_t>(graph.nodes.size()),
                                                     static_cast<uint32_t>(graph.edges.size()),
                                                     static_cast<uint32_t>(table.size()), 0u});
        appendAll(out, graph.nodes);
        appendAll(out, graph.edges);
        appendAll(out, table);
        appendAll(out, blobs);
        return out;
    }

    std::vector<uint8_t> SyntheticMap::teleportSection() const
    {
        constexpr uint32_t kStandardCutoff = 20;
        std::vector<uint8_t> out;
        append(out, format::TeleportAllowedSectionHeader{
                        static_cast<uint32_t>(wildernessList.size()), 0u, kStandardCutoff, 0u});
        appendAll(out, wildernessList);
        return out;
    }

    std::vector<uint8_t> SyntheticMap::freeLandSection() const
    {
        std::vector<uint8_t> out;
        append(out, format::F2pZonesSectionHeader{static_cast<uint32_t>(freeLandList.size()),
                                                  0u, 0u, 0u});
        appendAll(out, freeLandList);
        return out;
    }

    void SyntheticMap::write(const std::string &path) const
    {
        std::vector<std::pair<format::SectionId, std::vector<uint8_t>>> sections;
        sections.emplace_back(format::SectionId::Collision, collisionSection());
        sections.emplace_back(format::SectionId::Transitions, transitionSection());
        sections.emplace_back(format::SectionId::Abstraction, abstractionSection());
        sections.emplace_back(format::SectionId::TeleportAllowed, teleportSection());
        if (!freeLandList.empty())
        {
            sections.emplace_back(format::SectionId::F2pZones, freeLandSection());
        }

        format::ArtifactHeader header{};
        header.magic = format::kArtifactMagic;
        header.formatVersion = format::kArtifactFormatVersion;
        header.sectionCount = static_cast<uint32_t>(sections.size());
        std::vector<uint8_t> out;
        append(out, header);
        uint64_t offset = sizeof(header) + sections.size() * sizeof(format::SectionEntry);
        for (const auto &[id, body] : sections)
        {
            append(out, format::SectionEntry{static_cast<uint32_t>(id), 0u, offset, body.size()});
            offset += body.size();
        }
        for (const auto &[id, body] : sections)
        {
            appendAll(out, body);
        }
        std::ofstream stream(path, std::ios::binary | std::ios::trunc);
        stream.write(reinterpret_cast<const char *>(out.data()),
                     static_cast<std::streamsize>(out.size()));
        stream.close();
        if (!stream)
        {
            throw std::runtime_error("SyntheticMap: cannot write " + path);
        }
    }

    std::filesystem::path scratchMapPath(const std::string &name)
    {
        static const std::string run = std::to_string(std::random_device{}());
        return std::filesystem::temp_directory_path() / (run + "_" + name);
    }
}
