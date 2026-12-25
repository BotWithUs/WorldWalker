#include "cli/InstanceTests.h"

#include "c_api/worldwalker_c.h"
#include "format/Artifact.h"
#include "format/ArtifactReader.h"
#include "format/ClipFlags.h"
#include "format/Zlib.h"
#include "runtime/InstanceMap.h"
#include "runtime/WorldView.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <system_error>
#include <vector>

// Dynamic-region (instance) unit tests — see InstanceTests.h for why this layer
// exists and what it is guarding against.
namespace
{
    using ww::format::rotateClipWord;
    using ww::runtime::InstanceMap;

    // The eight wall-edge flags in the order their bits appear (clockwise from
    // NW), paired with the tile offset each one faces. This table is the only
    // place the geometry is stated; the rotation test derives everything else
    // from it plus InstanceMap's own rotateLocalX/Y.
    struct WallDir
    {
        int32_t dx;
        int32_t dy;
        uint32_t flag;
    };

    constexpr WallDir kWallDirs[] = {
        { -1,  1, ww::format::CLIP_WALL_NW },
        {  0,  1, ww::format::CLIP_WALL_N  },
        {  1,  1, ww::format::CLIP_WALL_NE },
        {  1,  0, ww::format::CLIP_WALL_E  },
        {  1, -1, ww::format::CLIP_WALL_SE },
        {  0, -1, ww::format::CLIP_WALL_S  },
        { -1, -1, ww::format::CLIP_WALL_SW },
        { -1,  0, ww::format::CLIP_WALL_W  },
    };

    constexpr int kWallDirCount = 8;

    uint32_t flagForOffset(int32_t dx, int32_t dy)
    {
        for (const WallDir &d : kWallDirs)
        {
            if (d.dx == dx && d.dy == dy)
            {
                return d.flag;
            }
        }
        return 0u;
    }

    int fail(const char *what)
    {
        std::printf("  FAIL: %s\n", what);
        return 1;
    }

    // Build the raw 26-bit descriptor the client publishes.
    int32_t packDescriptor(int32_t plane, int32_t chunkX, int32_t chunkY, int32_t rotation)
    {
        return (plane << 24) | (chunkX << 14) | (chunkY << 3) | (rotation << 1);
    }

    std::vector<int32_t> makeGrid(int32_t gridW, int32_t gridH)
    {
        return std::vector<int32_t>(
            static_cast<std::size_t>(4 * gridW * gridH), InstanceMap::kNoChunk);
    }

    void setCell(std::vector<int32_t> &outGrid, int32_t gridW, int32_t gridH,
                 int32_t plane, int32_t gx, int32_t gy, int32_t descriptor)
    {
        outGrid[static_cast<std::size_t>(((plane * gridW) + gx) * gridH + gy)] = descriptor;
    }

    // ---- Rotation ------------------------------------------------------

    // Cross-validate rotateClipWord against InstanceMap's tile rotation, which
    // is the only other statement of the same geometry.
    //
    // Take two adjacent tiles in the instance, P and its neighbour in direction
    // d. Rotate both back to their source-local positions. The edge between them
    // faces some direction s in source space. A wall stored on the source tile's
    // s edge is therefore the same physical wall as one on the instance tile's d
    // edge — so rotating the source's s flag must produce the instance's d flag.
    //
    // Nothing here restates "shift by two bits": if rotateClipWord and
    // rotateLocalX/Y ever disagree about which way a chunk turns, this fires.
    int checkRotationGeometry()
    {
        int failures = 0;
        for (int32_t rotation = 0; rotation <= 3; ++rotation)
        {
            // (3, 3) keeps every 8-neighbour inside the 0..7 chunk.
            constexpr int32_t px = 3;
            constexpr int32_t py = 3;
            const int32_t sx = InstanceMap::rotateLocalX(px, py, rotation);
            const int32_t sy = InstanceMap::rotateLocalY(px, py, rotation);
            for (int i = 0; i < kWallDirCount; ++i)
            {
                const WallDir &d = kWallDirs[i];
                const int32_t qx = InstanceMap::rotateLocalX(px + d.dx, py + d.dy, rotation);
                const int32_t qy = InstanceMap::rotateLocalY(px + d.dx, py + d.dy, rotation);
                const uint32_t sourceFlag = flagForOffset(qx - sx, qy - sy);
                if (sourceFlag == 0u)
                {
                    failures += fail("rotation produced a non-adjacent source offset");
                    continue;
                }
                if (rotateClipWord(sourceFlag, rotation) != d.flag)
                {
                    std::printf("  FAIL: rot=%d source flag 0x%X should rotate to 0x%X, got 0x%X\n",
                                rotation, sourceFlag, d.flag,
                                rotateClipWord(sourceFlag, rotation));
                    ++failures;
                }
            }
        }
        return failures;
    }

    // Rotation 0 is the identity, non-directional bits never move, and four
    // 90-degree steps return to the start.
    int checkRotationInvariants()
    {
        int failures = 0;
        const uint32_t wholeTile = ww::format::CLIP_BLOCKED | ww::format::CLIP_WATER
                                 | ww::format::CLIP_DOOR | ww::format::CLIP_OBJECT
                                 | ww::format::CLIP_PLANE_CHANGE;
        const uint32_t mixed = wholeTile | ww::format::CLIP_WALL_N | ww::format::CLIP_WALL_SE;

        if (rotateClipWord(mixed, 0) != mixed)
        {
            failures += fail("rotation 0 is not the identity");
        }
        for (int32_t rotation = 0; rotation <= 3; ++rotation)
        {
            if ((rotateClipWord(mixed, rotation) & ~ww::format::kClipWallMask)
                != (mixed & ~ww::format::kClipWallMask))
            {
                failures += fail("rotation disturbed a non-directional clip bit");
            }
            if (rotateClipWord(wholeTile, rotation) != wholeTile)
            {
                failures += fail("rotation changed a word with no wall bits");
            }
        }
        // Only the low two bits of rotation are significant, matching the 2-bit
        // wire field, so a full turn is a no-op.
        if (rotateClipWord(mixed, 4) != mixed)
        {
            failures += fail("rotation 4 did not wrap to the identity");
        }
        return failures;
    }

    // ---- Descriptor resolve --------------------------------------------

    // Unrotated 1:1 resolve with a zero origin — the player-owned-house shape.
    int checkIdentityResolve()
    {
        int failures = 0;
        constexpr int32_t gridW = 4;
        constexpr int32_t gridH = 4;
        std::vector<int32_t> grid = makeGrid(gridW, gridH);
        // Instance chunk (1, 2) on plane 0 was copied from source chunk (100, 200).
        setCell(grid, gridW, gridH, 0, 1, 2, packDescriptor(0, 100, 200, 0));

        InstanceMap map;
        map.assign(0, 0, gridW, gridH, grid.data(), grid.size());
        if (!map.isActive())
        {
            return fail("a well-formed grid did not activate the map");
        }
        // Tile (1*8 + 5, 2*8 + 3) sits at local (5, 3) of that chunk.
        const int64_t packed = map.sourceOfPacked(8 + 5, 16 + 3, 0);
        if (packed == InstanceMap::kNoSource)
        {
            return fail("identity resolve returned no source");
        }
        if (InstanceMap::srcTileX(packed) != 100 * 8 + 5
            || InstanceMap::srcTileY(packed) != 200 * 8 + 3
            || InstanceMap::srcPlane(packed) != 0
            || InstanceMap::srcRotation(packed) != 0)
        {
            std::printf("  FAIL: identity resolve gave (%d,%d,p%d,r%d), expected (%d,%d,p0,r0)\n",
                        InstanceMap::srcTileX(packed), InstanceMap::srcTileY(packed),
                        InstanceMap::srcPlane(packed), InstanceMap::srcRotation(packed),
                        100 * 8 + 5, 200 * 8 + 3);
            ++failures;
        }
        return failures;
    }

    // A rotated chunk must resolve through the client's own rotation switch:
    // local (x, y) reads source-local (y, 7 - x) at rotation 1.
    int checkRotatedResolve()
    {
        constexpr int32_t gridW = 2;
        constexpr int32_t gridH = 2;
        std::vector<int32_t> grid = makeGrid(gridW, gridH);
        setCell(grid, gridW, gridH, 0, 0, 0, packDescriptor(0, 50, 60, 1));

        InstanceMap map;
        map.assign(0, 0, gridW, gridH, grid.data(), grid.size());
        const int64_t packed = map.sourceOfPacked(5, 3, 0);   // local (5, 3)
        if (packed == InstanceMap::kNoSource)
        {
            return fail("rotated resolve returned no source");
        }
        const int32_t expectX = 50 * 8 + 3;        // rotateLocalX(5, 3, 1) == 3
        const int32_t expectY = 60 * 8 + (7 - 5);  // rotateLocalY(5, 3, 1) == 2
        if (InstanceMap::srcTileX(packed) != expectX
            || InstanceMap::srcTileY(packed) != expectY
            || InstanceMap::srcRotation(packed) != 1)
        {
            std::printf("  FAIL: rotated resolve gave (%d,%d,r%d), expected (%d,%d,r1)\n",
                        InstanceMap::srcTileX(packed), InstanceMap::srcTileY(packed),
                        InstanceMap::srcRotation(packed), expectX, expectY);
            return 1;
        }
        return 0;
    }

    // THE UNITS TRAP. originMap* are mapsquares, gridW/gridH are chunks, so the
    // origin must be promoted by << 3 before it is subtracted from a chunk
    // index. Drop that shift and the tile below lands far outside the grid and
    // resolves to nothing — which is exactly what this asserts against.
    int checkUnitsTrap()
    {
        constexpr int32_t originMapX = 40;   // MAPSQUARES -> chunk 320 -> tile 2560
        constexpr int32_t originMapY = 50;   // MAPSQUARES -> chunk 400 -> tile 3200
        constexpr int32_t gridW = 8;
        constexpr int32_t gridH = 8;
        std::vector<int32_t> grid = makeGrid(gridW, gridH);
        setCell(grid, gridW, gridH, 0, 0, 0, packDescriptor(0, 10, 20, 0));

        InstanceMap map;
        map.assign(originMapX, originMapY, gridW, gridH, grid.data(), grid.size());
        const int64_t packed = map.sourceOfPacked(2560 + 1, 3200 + 2, 0);
        if (packed == InstanceMap::kNoSource)
        {
            return fail("units trap: origin was not promoted from mapsquares to chunks");
        }
        if (InstanceMap::srcTileX(packed) != 10 * 8 + 1
            || InstanceMap::srcTileY(packed) != 20 * 8 + 2)
        {
            return fail("units trap: promoted origin resolved to the wrong source tile");
        }
        // One chunk short of the origin is outside the grid, not wrapped into it.
        if (map.sourceOfPacked(2560 - 1, 3200 + 2, 0) != InstanceMap::kNoSource)
        {
            return fail("units trap: a tile before the origin resolved to a source");
        }
        return 0;
    }

    // Holes, out-of-range planes and out-of-grid tiles are all routine "no
    // source" answers rather than errors or garbage coordinates.
    int checkHolesAndBounds()
    {
        int failures = 0;
        constexpr int32_t gridW = 2;
        constexpr int32_t gridH = 2;
        std::vector<int32_t> grid = makeGrid(gridW, gridH);   // every cell a hole
        setCell(grid, gridW, gridH, 1, 0, 0, packDescriptor(1, 7, 8, 0));

        InstanceMap map;
        map.assign(0, 0, gridW, gridH, grid.data(), grid.size());

        if (map.sourceOfPacked(0, 0, 0) != InstanceMap::kNoSource)
        {
            failures += fail("a hole descriptor resolved to a source");
        }
        if (map.sourceOfPacked(0, 0, 4) != InstanceMap::kNoSource
            || map.sourceOfPacked(0, 0, -1) != InstanceMap::kNoSource)
        {
            failures += fail("an out-of-range plane resolved to a source");
        }
        if (map.sourceOfPacked(16, 0, 1) != InstanceMap::kNoSource)
        {
            failures += fail("a tile past the grid width resolved to a source");
        }
        if (map.coversTile(16, 0, 1) || !map.coversTile(0, 0, 1))
        {
            failures += fail("coversTile disagreed with the grid footprint");
        }
        // Plane-major indexing: the same (gx, gy) on a different plane is a
        // different cell. Plane 1 is populated, plane 0 is not.
        if (map.sourceOfPacked(0, 0, 1) == InstanceMap::kNoSource)
        {
            failures += fail("plane-major indexing missed a populated cell");
        }
        return failures;
    }

    // Entries past the required 4 * gridW * gridH must never be consulted.
    // Append a distinctive descriptor beyond the end and confirm no tile in the
    // whole footprint reaches it.
    int checkStaleTailUnread(const std::vector<int32_t> &grid, int32_t gridW, int32_t gridH)
    {
        std::vector<int32_t> padded = grid;
        padded.push_back(packDescriptor(3, 1023, 2047, 3));
        InstanceMap map;
        map.assign(0, 0, gridW, gridH, padded.data(), padded.size());
        for (int32_t plane = 0; plane < 4; ++plane)
        {
            for (int32_t tileY = 0; tileY < gridH * 8; ++tileY)
            {
                for (int32_t tileX = 0; tileX < gridW * 8; ++tileX)
                {
                    const int64_t packed = map.sourceOfPacked(tileX, tileY, plane);
                    if (packed != InstanceMap::kNoSource
                        && InstanceMap::srcTileX(packed) == 1023 * 8)
                    {
                        return fail("a tile resolved through a stale tail entry");
                    }
                }
            }
        }
        return 0;
    }

    // The agent leaves the tail of its published chunk array stale rather than
    // clearing it every tick, so a grid shorter than 4 * gridW * gridH must be
    // refused outright — installing it partially would resolve tiles through the
    // PREVIOUS instance's descriptors.
    int checkCountDiscipline()
    {
        int failures = 0;
        constexpr int32_t gridW = 4;
        constexpr int32_t gridH = 4;
        const std::size_t required = static_cast<std::size_t>(4 * gridW * gridH);

        std::vector<int32_t> grid = makeGrid(gridW, gridH);
        setCell(grid, gridW, gridH, 0, 0, 0, packDescriptor(0, 1, 1, 0));

        InstanceMap shortMap;
        shortMap.assign(0, 0, gridW, gridH, grid.data(), required - 1);
        if (shortMap.isActive())
        {
            failures += fail("a short descriptor run was installed instead of refused");
        }

        failures += checkStaleTailUnread(grid, gridW, gridH);

        // An origin outside the addressable band is refused, not wrapped. A raw
        // `originMapX << 3` on a value this large truncates to a small chunk
        // index, which would resolve tiles near the wrapped position to
        // real-looking source chunks.
        InstanceMap wrappedMap;
        wrappedMap.assign(1 << 28, 0, gridW, gridH, grid.data(), grid.size());
        if (wrappedMap.isActive())
        {
            failures += fail("an origin past the addressable band was installed");
        }
        // Likewise a grid whose footprint would run off the end of the world:
        // WorldView's visited stamps stop at the same band, so accepting it
        // would make clipAt and the closed-set disagree. The last mapsquare
        // (255) starts at chunk 2040 and the band ends at 2048, so a grid wider
        // than 8 chunks there overhangs — while a narrow one at the same origin
        // is perfectly legal and must still be accepted.
        constexpr int32_t lastMapsquare = InstanceMap::kMapsquaresPerAxis - 1;
        constexpr int32_t overhangW = 16;
        std::vector<int32_t> wideGrid = makeGrid(overhangW, gridH);
        InstanceMap overhangMap;
        overhangMap.assign(lastMapsquare, 0, overhangW, gridH,
                           wideGrid.data(), wideGrid.size());
        if (overhangMap.isActive())
        {
            failures += fail("a grid overhanging the addressable band was installed");
        }
        InstanceMap edgeMap;
        edgeMap.assign(lastMapsquare, 0, gridW, gridH, grid.data(), grid.size());
        if (!edgeMap.isActive())
        {
            failures += fail("a legal grid in the last mapsquare was refused");
        }

        InstanceMap nullMap;
        nullMap.assign(0, 0, gridW, gridH, nullptr, 0);
        if (nullMap.isActive())
        {
            failures += fail("a null descriptor pointer produced an active map");
        }
        // clear() returns an installed map to the static-scene state — the
        // property SearchContext::recycle relies on so a recycled context cannot
        // inherit the previous borrower's instance.
        InstanceMap installed;
        installed.assign(0, 0, gridW, gridH, grid.data(), grid.size());
        if (!installed.isActive())
        {
            failures += fail("a well-formed grid failed to install");
        }
        installed.clear();
        if (installed.isActive()
            || installed.sourceOfPacked(0, 0, 0) != InstanceMap::kNoSource)
        {
            failures += fail("clear() left the map active");
        }
        return failures;
    }

    // ---- WorldView composition ------------------------------------------
    //
    // Everything above tests InstanceMap and rotateClipWord in isolation. The
    // thing production actually calls is WorldView::clipAt, which composes them
    // — resolve the source tile, read its baked word, rotate the directional
    // bits — and which owns the hole policy (a cell with no source chunk reads
    // as CLIP_BLOCKED rather than falling through to the unrelated static
    // terrain underneath). Neither the composition nor that policy is asserted
    // anywhere else, so the case below drives clipAt itself.
    //
    // ArtifactReader loads from a file, so the fixture is a real (tiny) .wwa
    // written to a temp path: header + one-entry section directory + a Collision
    // section holding one zlib-compressed square.

    // Serialize `words` (exactly one square, kClipWordsPerSquare entries) as a
    // complete artifact with a Collision section and nothing else.
    std::vector<uint8_t> buildCollisionArtifact(const std::vector<uint32_t> &words)
    {
        const std::vector<uint8_t> blob = ww::format::zlibCompress(
            reinterpret_cast<const uint8_t *>(words.data()),
            words.size() * sizeof(uint32_t));

        constexpr uint64_t kSectionOffset =
            sizeof(ww::format::ArtifactHeader) + sizeof(ww::format::SectionEntry);
        constexpr uint32_t kBlobOffset = sizeof(ww::format::CollisionSectionHeader)
                                       + sizeof(ww::format::CollisionSquareEntry);

        ww::format::ArtifactHeader header{};
        header.magic         = ww::format::kArtifactMagic;
        header.formatVersion = ww::format::kArtifactFormatVersion;
        header.sectionCount  = 1;

        ww::format::SectionEntry entry{};
        entry.id     = static_cast<uint32_t>(ww::format::SectionId::Collision);
        entry.offset = kSectionOffset;
        entry.length = kBlobOffset + blob.size();

        ww::format::CollisionSectionHeader section{};
        section.squareCount = 1;

        ww::format::CollisionSquareEntry square{};
        square.planeMask  = 0x1;
        square.blobOffset = kBlobOffset;
        square.blobLength = static_cast<uint32_t>(blob.size());
        square.rawLength  = static_cast<uint32_t>(words.size() * sizeof(uint32_t));

        std::vector<uint8_t> out;
        out.reserve(static_cast<std::size_t>(kSectionOffset + entry.length));
        const auto append = [&out](const void *src, std::size_t size)
        {
            const uint8_t *bytes = static_cast<const uint8_t *>(src);
            out.insert(out.end(), bytes, bytes + size);
        };
        append(&header, sizeof(header));
        append(&entry, sizeof(entry));
        append(&section, sizeof(section));
        append(&square, sizeof(square));
        append(blob.data(), blob.size());
        return out;
    }

    // The two source tiles the composition case reads through, chosen so the
    // instance's rotation-1 mapping (instance local (x, y) -> source local
    // (y, 7 - x)) lands on them from tiles well inside chunk (0, 0).
    constexpr int32_t kWallSourceX     = 3;   // holds CLIP_WALL_E
    constexpr int32_t kWallSourceY     = 2;
    constexpr int32_t kWallInstanceX   = 5;   // rotateLocal(5, 3, 1) == (3, 2)
    constexpr int32_t kWallInstanceY   = 3;
    constexpr int32_t kBlockedSourceX  = 4;   // holds CLIP_BLOCKED
    constexpr int32_t kBlockedSourceY  = 2;
    constexpr int32_t kBlockedInstanceX = 5;  // rotateLocal(5, 4, 1) == (4, 2)
    constexpr int32_t kBlockedInstanceY = 4;
    constexpr int32_t kHoleTileX       = 8;   // instance chunk (1, 0) is a hole
    constexpr int32_t kHoleTileY       = 0;

    std::size_t clipWordIndex(int32_t x, int32_t y, int32_t plane)
    {
        return (static_cast<std::size_t>(plane) * ww::format::kClipSize
                + static_cast<std::size_t>(x)) * ww::format::kClipSize
               + static_cast<std::size_t>(y);
    }

    // Assert clipAt against an installed InstanceMap: a rotated wall bit, a
    // whole-tile bit that rotation must leave alone, and a hole.
    int checkInstancedClipAt(ww::runtime::WorldView &view)
    {
        int failures = 0;
        // Before installing anything, the same tiles read their static words —
        // so the assertions below are about the instance, not about terrain
        // that was already there.
        if (view.clipAt(kWallInstanceX, kWallInstanceY, 0) != ww::format::CLIP_OPEN
            || view.clipAt(kHoleTileX, kHoleTileY, 0) != ww::format::CLIP_OPEN)
        {
            failures += fail("fixture: the static square under the instance was not open");
        }

        constexpr int32_t gridW = 2;
        constexpr int32_t gridH = 2;
        std::vector<int32_t> grid = makeGrid(gridW, gridH);
        // Instance chunk (0, 0) on plane 0 copies source chunk (0, 0) turned one
        // step; every other cell — including chunk (1, 0), which covers the hole
        // tile — stays kNoChunk.
        setCell(grid, gridW, gridH, 0, 0, 0, packDescriptor(0, 0, 0, 1));

        InstanceMap map;
        map.assign(0, 0, gridW, gridH, grid.data(), grid.size());
        if (!map.isActive())
        {
            return fail("composition: the fixture descriptor grid failed to install");
        }
        view.setInstance(&map);

        const uint32_t wallWant = rotateClipWord(ww::format::CLIP_WALL_E, 1);
        const uint32_t wallGot  = view.clipAt(kWallInstanceX, kWallInstanceY, 0);
        if (wallGot != wallWant)
        {
            std::printf("  FAIL: clipAt on a rotated instance tile gave 0x%X, expected 0x%X"
                        " (source WALL_E turned one step)\n", wallGot, wallWant);
            ++failures;
        }
        if (!view.isStandable(kWallInstanceX, kWallInstanceY, 0))
        {
            failures += fail("composition: a wall edge made a rotated instance tile unstandable");
        }
        if (view.clipAt(kBlockedInstanceX, kBlockedInstanceY, 0) != ww::format::CLIP_BLOCKED)
        {
            failures += fail("composition: rotation disturbed a whole-tile bit through clipAt");
        }
        if (view.isStandable(kBlockedInstanceX, kBlockedInstanceY, 0))
        {
            failures += fail("composition: a blocked source tile stayed standable in the instance");
        }
        // THE HOLE POLICY. The static square underneath is open, so anything
        // other than fully blocked here means clipAt fell through to terrain the
        // instance does not use.
        if (view.clipAt(kHoleTileX, kHoleTileY, 0) != ww::runtime::WorldView::kBlockedWord
            || view.isStandable(kHoleTileX, kHoleTileY, 0))
        {
            failures += fail("composition: a hole did not read as CLIP_BLOCKED");
        }
        view.setInstance(nullptr);
        return failures;
    }

    // Write the fixture artifact, open it through the production reader, and run
    // the composition assertions against a WorldView over it.
    int checkWorldViewComposition()
    {
        const std::filesystem::path path =
            std::filesystem::temp_directory_path() / "wwcli_instance_composition.wwa";
        int failures = 0;
        try
        {
            std::vector<uint32_t> words(ww::format::kClipWordsPerSquare, 0u);
            words[clipWordIndex(kWallSourceX, kWallSourceY, 0)] = ww::format::CLIP_WALL_E;
            words[clipWordIndex(kBlockedSourceX, kBlockedSourceY, 0)] = ww::format::CLIP_BLOCKED;
            const std::vector<uint8_t> bytes = buildCollisionArtifact(words);

            std::ofstream stream(path, std::ios::binary | std::ios::trunc);
            stream.write(reinterpret_cast<const char *>(bytes.data()),
                         static_cast<std::streamsize>(bytes.size()));
            stream.close();
            if (!stream)
            {
                return fail("composition: could not write the fixture artifact");
            }

            const ww::format::ArtifactReader reader(path.string());
            ww::runtime::WorldView view(reader);
            failures = checkInstancedClipAt(view);
        }
        catch (const std::exception &e)
        {
            std::printf("  FAIL: composition fixture threw: %s\n", e.what());
            failures = 1;
        }
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return failures;
    }

    // ---- Paths across the C ABI -----------------------------------------
    //
    // The C ABI takes UTF-8 paths. Both hosts keep the map in the user's
    // profile, so a user folder with non-English letters is an ordinary path,
    // and one the system code page may not even be able to spell. These cases
    // sit in this suite because it already owns a synthetic artifact and runs
    // without arguments.

    // Two teleports in one file and one in the other, so a load that read only
    // one of the files gives a count of its own.
    const char *const kPathSpellFixture = R"({ "teleports": [
        { "name": "A", "dest_x": 10, "dest_y": 10, "dest_plane": 0, "chain": [ { "wait": 1 } ] },
        { "name": "B", "dest_x": 20, "dest_y": 20, "dest_plane": 0, "chain": [ { "wait": 1 } ] }
    ] })";
    const char *const kPathItemFixture = R"({
      "lodestones": {
        "config": { "open_interface": 1465, "open_component": 34, "select_interface": 1092,
                    "open_wait": 6, "teleport_wait": 18 },
        "destinations": [
          { "name": "C", "x": 30, "y": 30, "plane": 0, "component": 17 }
        ]
      }
    })";
    // The same destination behind a gate the loader cannot parse.
    const char *const kPathBadRowFixture = R"({
      "lodestones": {
        "config": { "open_interface": 1465, "open_component": 34, "select_interface": 1092,
                    "open_wait": 6, "teleport_wait": 18 },
        "destinations": [
          { "name": "C", "x": 30, "y": 30, "plane": 0, "component": 17,
            "requirements": { "quest": 1 } }
        ]
      }
    })";
    constexpr uint32_t kPathSpellRows = 2;
    constexpr uint32_t kPathItemRows = 1;

    bool writeBytes(const std::filesystem::path &path, const void *data, std::size_t size)
    {
        std::ofstream stream(path, std::ios::binary | std::ios::trunc);
        stream.write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
        stream.close();
        return static_cast<bool>(stream);
    }

    bool writeText(const std::filesystem::path &path, const std::string &text)
    {
        return writeBytes(path, text.data(), text.size());
    }

    std::string utf8Of(const std::filesystem::path &path)
    {
        const std::u8string text = path.u8string();
        return std::string(text.begin(), text.end());
    }

    // The fixture artifact bakes no transitions, so every describable index is
    // a loaded teleport.
    uint32_t countRows(const ww_artifact *artifact)
    {
        WwTransitionInfo info{};
        uint32_t count = 0;
        while (ww_transition_describe(artifact, count, &info) == WW_OK)
        {
            ++count;
        }
        return count;
    }

    // One load through the C ABI: its rows and the exact ww_last_error text.
    int expectLoad(ww_artifact *artifact, const std::string &dir, const char *label,
                   uint32_t wantRows, const std::string &wantText)
    {
        // Leave a stale error behind, so a load that says nothing is caught.
        static_cast<void>(ww_artifact_open(nullptr));
        const ww_result result = ww_artifact_load_teleports(artifact, dir.c_str());
        const std::string text = ww_last_error();
        const uint32_t rows = countRows(artifact);
        if (result == WW_OK && rows == wantRows && text == wantText)
        {
            return 0;
        }
        std::printf("  FAIL: paths: %s: rc=%d rows=%u (expect %u) last_error=\"%s\" (expect \"%s\")\n",
                    label, static_cast<int>(result), rows, wantRows, text.c_str(),
                    wantText.c_str());
        return 1;
    }

    // Stage the map and both teleport files in `dir`, then open and load them.
    int checkFolder(const std::filesystem::path &dir, const char *label,
                    const std::vector<uint8_t> &artifactBytes)
    {
        std::filesystem::create_directories(dir);
        if (!writeBytes(dir / "map.wwa", artifactBytes.data(), artifactBytes.size())
            || !writeText(dir / "spell_teleports.json", kPathSpellFixture)
            || !writeText(dir / "item_teleports.json", kPathItemFixture))
        {
            return fail("paths: could not write the fixture folder");
        }
        ww_artifact *artifact = ww_artifact_open(utf8Of(dir / "map.wwa").c_str());
        if (artifact == nullptr)
        {
            std::printf("  FAIL: paths: %s: %s\n", label, ww_last_error());
            return 1;
        }
        const int failures = expectLoad(artifact, utf8Of(dir), label,
                                        kPathSpellRows + kPathItemRows, "");
        ww_artifact_close(artifact);
        return failures;
    }

    // The teleport files of a folder that already holds the fixtures, taken
    // away one at a time. Absent files stay WW_OK, but never silently.
    int checkMissingTeleportFiles(const std::filesystem::path &dir)
    {
        ww_artifact *artifact = ww_artifact_open(utf8Of(dir / "map.wwa").c_str());
        if (artifact == nullptr)
        {
            return fail("paths: the plain folder's map did not open");
        }
        const std::string text = utf8Of(dir);
        std::filesystem::remove(dir / "spell_teleports.json");
        int failures = expectLoad(artifact, text, "spell file missing", kPathItemRows,
                                  "ww_artifact_load_teleports: 1 teleport file(s) could not be opened: "
                                  "spell_teleports.json");
        if (!writeText(dir / "item_teleports.json", kPathBadRowFixture))
        {
            failures += fail("paths: could not write the bad-row fixture");
        }
        failures += expectLoad(artifact, text, "spell file missing, item row excluded", 0,
                               "ww_artifact_load_teleports: 1 teleport row(s) excluded: "
                               "item_teleports.json lodestones.destinations[0]: "
                               "requirements: unknown key 'quest'; "
                               "1 teleport file(s) could not be opened: spell_teleports.json");
        std::filesystem::remove(dir / "item_teleports.json");
        failures += expectLoad(artifact, text, "both files missing", 0,
                               "ww_artifact_load_teleports: 2 teleport file(s) could not be opened: "
                               "spell_teleports.json, item_teleports.json");
        ww_artifact_close(artifact);
        return failures;
    }

    // Bytes no UTF-8 text contains: an ordinary error, not an exception out of
    // the C ABI.
    int checkInvalidUtf8Path(const std::filesystem::path &plainDir)
    {
        const std::string bad = "wwcli_no_such_folder_\xFF\xFE";
        int failures = 0;
        ww_artifact *none = ww_artifact_open((bad + "/map.wwa").c_str());
        const std::string text = ww_last_error();
        if (none != nullptr || !text.starts_with("ww_artifact_open: ArtifactReader: cannot open "))
        {
            std::printf("  FAIL: paths: invalid UTF-8 open gave \"%s\"\n", text.c_str());
            ++failures;
        }
        ww_artifact_close(none);

        ww_artifact *artifact = ww_artifact_open(utf8Of(plainDir / "map.wwa").c_str());
        if (artifact == nullptr)
        {
            return failures + fail("paths: the plain folder's map did not open");
        }
        failures += expectLoad(artifact, bad, "invalid UTF-8 folder", 0,
                               "ww_artifact_load_teleports: 2 teleport file(s) could not be opened: "
                               "spell_teleports.json, item_teleports.json");
        ww_artifact_close(artifact);
        return failures;
    }

    // Text in the system code page, as the command-line tools get it from argv,
    // still opens. The byte is a letter in every single-byte Windows code page;
    // where it cannot name a folder there is nothing to test.
    int checkCodePagePath(const std::filesystem::path &root,
                          const std::vector<uint8_t> &artifactBytes)
    {
        const std::string narrowName = "local_\xE4";
        std::filesystem::path dir;
        try
        {
            dir = root / std::filesystem::path(narrowName);
            std::filesystem::create_directories(dir);
        }
        catch (const std::system_error &)
        {
            std::printf("instance: paths: code page case not applicable here\n");
            return 0;
        }
        if (!writeBytes(dir / "map.wwa", artifactBytes.data(), artifactBytes.size()))
        {
            return fail("paths: could not write the code page fixture");
        }
        ww_artifact *artifact = ww_artifact_open((dir / "map.wwa").string().c_str());
        if (artifact == nullptr)
        {
            std::printf("  FAIL: paths: code page folder: %s\n", ww_last_error());
            return 1;
        }
        ww_artifact_close(artifact);
        return 0;
    }

    int checkPathsThroughCApi()
    {
        // Unique per run, so parallel runs do not remove each other's folder.
        std::random_device entropy;
        const std::filesystem::path root = std::filesystem::temp_directory_path()
            / ("wwcli_paths_" + std::to_string(entropy()) + "_" + std::to_string(entropy()));
        int failures = 0;
        try
        {
            const std::vector<uint8_t> bytes = buildCollisionArtifact(
                std::vector<uint32_t>(ww::format::kClipWordsPerSquare, 0u));
            // Escapes, so the test does not depend on this file's encoding.
            failures += checkFolder(root / "plain", "plain folder", bytes);
            failures += checkFolder(root / L"J\u00F6rg", "Latin folder (J U+00F6 rg)", bytes);
            failures += checkFolder(root / L"\u0418\u0432\u0430\u043D",
                                    "Cyrillic folder (U+0418 0432 0430 043D)", bytes);
            failures += checkInvalidUtf8Path(root / "plain");
            failures += checkCodePagePath(root, bytes);
            failures += checkMissingTeleportFiles(root / "plain");
        }
        catch (const std::exception &e)
        {
            std::printf("  FAIL: paths: fixture threw: %s\n", e.what());
            ++failures;
        }
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        return failures;
    }
}

int runInstanceTests()
{
    std::printf("instance: dynamic-region resolve + wall rotation\n");
    int failures = 0;
    failures += checkRotationGeometry();
    failures += checkRotationInvariants();
    failures += checkIdentityResolve();
    failures += checkRotatedResolve();
    failures += checkUnitsTrap();
    failures += checkHolesAndBounds();
    failures += checkCountDiscipline();
    failures += checkWorldViewComposition();
    failures += checkPathsThroughCApi();

    if (failures == 0)
    {
        std::printf("instance: all checks passed\n");
        return 0;
    }
    std::printf("instance: %d check(s) FAILED\n", failures);
    return 1;
}
