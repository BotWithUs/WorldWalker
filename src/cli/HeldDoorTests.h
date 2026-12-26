#ifndef WORLDWALKER_CLI_HELDDOORTESTS_H
#define WORLDWALKER_CLI_HELDDOORTESTS_H

#include "data/DatasetLoader.h"
#include "data/HeldDoors.h"
#include "data/Transitions.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

// The rules of held_doors.json (data/HeldDoors.h) on a hand-made map, and the
// loader on hand-made files: no cache and no artifact. Run by `wwcli walltest`.
namespace ww::cli::held
{
    using ww::data::HeldDoor;
    using ww::data::PlacedHeldDoor;
    using ww::data::PlacedObject;
    using ww::data::Transition;
    using ww::data::TransitionModel;

    // Two leaves of one double door on the west edge of 100,200 and 100,201,
    // the same id again on the west edge of 101,200 (so its crossing lands on
    // the held door's own tile), once more far away, and one a floor up.
    inline constexpr std::int32_t kLeaf = 500;
    inline constexpr std::int32_t kOtherLeaf = 501;
    inline constexpr std::uint8_t kStraightWall = 0;
    inline constexpr std::uint8_t kWest = 0;

    inline HeldDoor heldLeaf()
    {
        return {kLeaf, 100, 200, 0, "Gate", "locked", "opened"};
    }

    inline std::vector<PlacedObject> placedObjects()
    {
        return {{kLeaf, 100, 200, 0, kStraightWall, kWest},
                {kOtherLeaf, 100, 201, 0, kStraightWall, kWest},
                {kLeaf, 101, 200, 0, kStraightWall, kWest},
                {kLeaf, 300, 400, 0, kStraightWall, kWest},
                {kLeaf, 100, 200, 1, kStraightWall, kWest},
                {900, 100, 200, 0, 10, 0}};
    }

    inline Transition hop(std::int32_t id, std::int32_t fromX, std::int32_t toX, std::int32_t y,
                          std::uint8_t plane = 0)
    {
        Transition t;
        t.objectId = id;
        t.originX = fromX;
        t.destX = toX;
        t.originY = y;
        t.destY = y;
        t.originPlane = plane;
        t.destPlane = plane;
        return t;
    }

    // Both ways through every door of placedObjects().
    inline TransitionModel derivedDoors()
    {
        return {{hop(kLeaf, 100, 99, 200), hop(kLeaf, 99, 100, 200),
                 hop(kOtherLeaf, 100, 99, 201), hop(kOtherLeaf, 99, 100, 201),
                 hop(kLeaf, 101, 100, 200), hop(kLeaf, 100, 101, 200),
                 hop(kLeaf, 300, 299, 400), hop(kLeaf, 299, 300, 400),
                 hop(kLeaf, 100, 99, 200, 1), hop(kLeaf, 99, 100, 200, 1)}};
    }

    inline bool hasHop(const TransitionModel &model, const Transition &wanted)
    {
        return std::ranges::any_of(model.transitions, [&wanted](const Transition &t)
        {
            return t.objectId == wanted.objectId && t.originX == wanted.originX
                && t.destX == wanted.destX && t.originY == wanted.originY
                && t.originPlane == wanted.originPlane;
        });
    }

    inline int expect(bool isOk, const char *what)
    {
        if (!isOk)
        {
            std::printf("walltest: held doors FAIL: %s\n", what);
        }
        return isOk ? 0 : 1;
    }

    // True when `action` throws and the message holds `text`.
    template <typename Action>
    bool throwsWith(Action action, const char *text)
    {
        try
        {
            action();
        }
        catch (const std::exception &e)
        {
            return std::string(e.what()).find(text) != std::string::npos;
        }
        return false;
    }

    inline int checkRemoval()
    {
        const std::vector<PlacedHeldDoor> held =
            ww::data::placeHeldDoors({heldLeaf()}, placedObjects());
        TransitionModel doors = derivedDoors();
        // The same id again, on the wall between the tile the held door leads
        // to and the one north of it.
        Transition corner = hop(kLeaf, 99, 99, 201);
        corner.destY = 200;
        Transition cornerBack = hop(kLeaf, 99, 99, 200);
        cornerBack.destY = 201;
        doors.transitions.push_back(corner);
        doors.transitions.push_back(cornerBack);
        const std::size_t before = doors.transitions.size();
        const ww::data::HeldDoorReport report = ww::data::removeHeldDoors(held, {}, doors);
        int failures = expect(!hasHop(doors, hop(kLeaf, 100, 99, 200)), "held on the way out");
        failures += expect(!hasHop(doors, hop(kLeaf, 99, 100, 200)), "held on the way in");
        failures += expect(hasHop(doors, hop(kOtherLeaf, 100, 99, 201)), "the other leaf is kept");
        failures += expect(hasHop(doors, hop(kLeaf, 101, 100, 200))
                               && hasHop(doors, hop(kLeaf, 100, 101, 200)),
                           "the same id on the next tile is kept");
        failures += expect(hasHop(doors, hop(kLeaf, 300, 299, 400)),
                           "the same id elsewhere is kept");
        failures += expect(hasHop(doors, hop(kLeaf, 100, 99, 200, 1)), "the floor above is kept");
        failures += expect(hasHop(doors, corner) && hasHop(doors, cornerBack),
                           "the same id beside the far side is kept");
        failures += expect(doors.transitions.size() == before - 2u, "nothing else is taken out");
        failures += expect(report.listed == 1u && report.held == 1u && report.hopsRemoved == 2u
                               && report.notDerived == 0u && report.withRow.empty(),
                           "the report counts a held door");
        return failures;
    }

    struct Step
    {
        std::int32_t dx{};
        std::int32_t dy{};
    };

    struct WallCase
    {
        std::uint8_t shape{};
        std::uint8_t rotation{};
        std::vector<Step> steps;  // off the door's tile, over its wall
    };

    // The steps each wall blocks, north being +y. Written out here on purpose:
    // taken from doorEdgeMask or wallEdgeOfStep, they would share its mistakes.
    inline std::vector<WallCase> wallCases()
    {
        return {{0, 0, {{-1, 0}}},           // straight: west, north, east, south
                {0, 1, {{0, 1}}},
                {0, 2, {{1, 0}}},
                {0, 3, {{0, -1}}},
                {1, 0, {{-1, 1}}},           // thin diagonal: NW, NE, SE, SW
                {1, 1, {{1, 1}}},
                {1, 2, {{1, -1}}},
                {1, 3, {{-1, -1}}},
                {2, 0, {{-1, 0}, {0, 1}}},   // corner: W+N, N+E, E+S, S+W
                {2, 1, {{0, 1}, {1, 0}}},
                {2, 2, {{1, 0}, {0, -1}}},
                {2, 3, {{0, -1}, {-1, 0}}},
                {3, 0, {{-1, 1}}},           // thick diagonal: as the thin one
                {3, 1, {{1, 1}}},
                {3, 2, {{1, -1}}},
                {3, 3, {{-1, -1}}}};
    }

    // The step off 100,200, or the one back onto it.
    inline Transition stepHop(const Step &step, bool isBack)
    {
        Transition t = hop(kLeaf, 100, 100 + step.dx, 200);
        t.destY = 200 + step.dy;
        if (isBack)
        {
            std::swap(t.originX, t.destX);
            std::swap(t.originY, t.destY);
        }
        return t;
    }

    // One hop over the edge `step` names, at a door standing as `wall` says:
    // taken out and refused in a map when the wall blocks it, else left alone.
    inline int checkStep(const WallCase &wall, const Step &step, bool isBack)
    {
        const std::vector<PlacedHeldDoor> held = ww::data::placeHeldDoors(
            {heldLeaf()}, {{kLeaf, 100, 200, 0, wall.shape, wall.rotation}});
        const bool isBlocked = std::ranges::any_of(wall.steps, [&step](const Step &s)
        { return s.dx == step.dx && s.dy == step.dy; });
        TransitionModel doors{{stepHop(step, isBack)}};
        const bool isRefused =
            throwsWith([&] { ww::data::requireHeldDoorsOut(held, {}, doors); }, "500");
        (void)ww::data::removeHeldDoors(held, {}, doors);
        if (doors.transitions.empty() == isBlocked && isRefused == isBlocked)
        {
            return 0;
        }
        std::printf("walltest: held doors FAIL: shape %d rotation %d, step %d,%d %s: must be %s, "
                    "was %s and %s\n",
                    wall.shape, wall.rotation, step.dx, step.dy, isBack ? "in" : "out",
                    isBlocked ? "held" : "kept", doors.transitions.empty() ? "held" : "kept",
                    isRefused ? "refused in a map" : "accepted in a map");
        return 1;
    }

    // Every shape and rotation a held door can have, against all eight steps
    // off its tile and back.
    inline int checkEveryWall()
    {
        static constexpr std::array<Step, 8> kSteps = {
            {{-1, -1}, {-1, 0}, {-1, 1}, {0, -1}, {0, 1}, {1, -1}, {1, 0}, {1, 1}}};
        int failures = 0;
        for (const WallCase &wall : wallCases())
        {
            try
            {
                for (const Step &step : kSteps)
                {
                    failures += checkStep(wall, step, false) + checkStep(wall, step, true);
                }
            }
            catch (const std::exception &e)
            {
                failures += expect(false, e.what());  // the wall was not taken for a door
            }
        }
        return failures;
    }

    // Locs on a bridge are stored a plane up. The square's x and y differ, so
    // a swapped index misses the marked tile.
    inline int checkBridgePlane()
    {
        constexpr std::uint8_t kBridge = 0x2;
        std::vector<std::uint8_t> rules(4u * 4096u, 0);
        rules[4096u + 5u * 64u + 9u] = kBridge;
        rules[7u * 64u + 9u] = kBridge;  // marked on plane 0: no bridge
        const auto walked = [&rules](std::int32_t x, std::int32_t y, std::uint8_t plane)
        {
            PlacedObject p{kLeaf, x, y, plane, kStraightWall, kWest};
            return ww::data::moveToWalkedPlane(rules, kBridge, p) ? static_cast<int>(p.plane) : -1;
        };
        int failures = expect(walked(64 + 5, 128 + 9, 1) == 0, "a door on a bridge moves down");
        failures += expect(walked(64 + 5, 128 + 9, 2) == 1, "a door above a bridge moves down");
        failures += expect(walked(64 + 5, 128 + 9, 0) == -1, "a door under a bridge is dropped");
        failures += expect(walked(64 + 9, 128 + 5, 1) == 1, "a door off the bridge stays");
        failures += expect(walked(64 + 7, 128 + 9, 1) == 1, "a plane-0 mark is no bridge");
        return failures;
    }

    // A door today's decoder does not call one: placed, but with no crossing.
    inline int checkNotDerived()
    {
        const std::vector<PlacedHeldDoor> held =
            ww::data::placeHeldDoors({heldLeaf()}, placedObjects());
        TransitionModel doors{{hop(kOtherLeaf, 100, 99, 201)}};
        const ww::data::HeldDoorReport report = ww::data::removeHeldDoors(held, {}, doors);
        const bool isRefused =
            throwsWith([&] { ww::data::requireHeldDoorsOut(held, {}, doors); }, "");
        return expect(report.held == 0u && report.notDerived == 1u && !isRefused,
                      "a door with no crossing is not an error");
    }

    inline int checkStale()
    {
        const auto place = [](HeldDoor door)
        { return [door] { (void)ww::data::placeHeldDoors({door}, placedObjects()); }; };
        HeldDoor wrongTile = heldLeaf();
        wrongTile.x = 102;
        HeldDoor wrongId = heldLeaf();
        wrongId.objectId = 502;
        HeldDoor wrongPlane = heldLeaf();
        wrongPlane.plane = 2;
        HeldDoor notWall = heldLeaf();
        notWall.objectId = 900;
        int failures = expect(throwsWith(place(wrongTile), "102,200"), "a wrong tile fails");
        failures += expect(throwsWith(place(wrongId), "502"), "a wrong id fails");
        failures += expect(throwsWith(place(wrongPlane), "100,200,2"), "a wrong plane fails");
        failures += expect(throwsWith(place(notWall), "900"), "an object that is no wall fails");
        for (const char *hint : {"held_doors.json", "delete the entry", "datasets/README.md"})
        {
            failures += expect(throwsWith(place(wrongId), hint), "a stale entry says what to do");
        }
        return failures;
    }

    inline int checkLeak()
    {
        const std::vector<PlacedHeldDoor> held =
            ww::data::placeHeldDoors({heldLeaf()}, placedObjects());
        const auto check = [&held](const TransitionModel &rows, const TransitionModel &map)
        { return [&held, rows, map] { ww::data::requireHeldDoorsOut(held, rows, map); }; };
        const Transition out = hop(kLeaf, 100, 99, 200);
        const Transition in = hop(kLeaf, 99, 100, 200);
        int failures = expect(throwsWith(check({}, {{out}}), "500"), "a leaked way out fails");
        failures += expect(throwsWith(check({}, {{in}}), "500"), "a leaked way in fails");
        failures += expect(throwsWith(check({{out}}, {{out, in}}), "500"),
                           "a row one way does not excuse the other way");
        failures += expect(throwsWith(check({{hop(kOtherLeaf, 100, 99, 200)}}, {{out}}), "500"),
                           "a row for another loc does not excuse it");
        failures += expect(!throwsWith(check({{out, in}}, {{out, in}}), ""), "rows are not a leak");
        return failures;
    }

    // A row and an entry for one door: the row's direction goes in, and only it.
    inline int checkRowWins()
    {
        const std::vector<PlacedHeldDoor> held =
            ww::data::placeHeldDoors({heldLeaf()}, placedObjects());
        const TransitionModel rows{{hop(kLeaf, 99, 100, 200)}};
        TransitionModel doors{{hop(kLeaf, 100, 99, 200)}};  // the deriver skips a row's origin
        const ww::data::HeldDoorReport report = ww::data::removeHeldDoors(held, rows, doors);
        TransitionModel baked = rows;
        baked.transitions.insert(baked.transitions.end(), doors.transitions.begin(),
                                 doors.transitions.end());
        const bool isRefused =
            throwsWith([&] { ww::data::requireHeldDoorsOut(held, rows, baked); }, "");
        return expect(hasHop(baked, rows.transitions[0]) && !isRefused
                          && report.withRow == std::vector<std::string>{"500 (Gate) at 100,200,0"},
                      "a curated row gets in")
             + expect(baked.transitions.size() == 1u, "the derived way back stays out");
    }

    // A row that clicks a held door but steps past its wall is not the door's
    // crossing, so only the report can show it.
    inline int checkRowBeside()
    {
        const std::vector<PlacedHeldDoor> held =
            ww::data::placeHeldDoors({heldLeaf()}, placedObjects());
        const auto rowsOf = [&held](const Transition &row)
        {
            TransitionModel doors;
            return ww::data::removeHeldDoors(held, {{row}}, doors).withRow;
        };
        Transition diagonal = stepHop({-1, 1}, false);
        const std::string text = "500 (Gate) at 100,200,0; not straight over its wall: "
                                 "100,200 -> 99,201, ";
        int failures = expect(rowsOf(diagonal) == std::vector{text + "no requirement"},
                              "a diagonal row is named");
        diagonal.requirements.push_back({});
        failures += expect(rowsOf(diagonal) == std::vector{text + "with a requirement"},
                           "a diagonal row's gate is named");
        failures += expect(rowsOf(hop(kLeaf, 102, 103, 200)).empty(),
                           "a row two tiles away is not the door's");
        failures += expect(rowsOf(hop(kOtherLeaf, 100, 101, 200)).empty(),
                           "a row for another loc is not the door's");
        failures += expect(rowsOf(hop(kLeaf, 100, 101, 200, 1)).empty(),
                           "a row a floor up is not the door's");
        return failures;
    }

    inline void writeText(const std::filesystem::path &path, const std::string &text)
    {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
    }

    inline int checkLoader(const std::filesystem::path &dir)
    {
        const std::string good =
            R"({"object_id": 500, "name": "Gate", "x": 100, "y": 200, "plane": 1,)"
            R"( "reason": "locked", "release_when": "opened"})";
        const std::filesystem::path file = dir / "held_doors.json";
        for (const char *other : {"transport_links.json", "teleport_chains.json",
                                  "spell_teleports.json", "item_teleports.json",
                                  "dialog_zones.json"})
        {
            writeText(dir / other, "[]");
        }
        writeText(dir / "f2p_zones.json",
                  R"({"zones": [{"name": "z", "source": "s", "min_x": 1, "min_y": 1, "max_x": 2,)"
                  R"( "max_y": 2, "plane": 0}]})");
        const auto load = [&dir] { return ww::data::loadDatasets(dir.string()); };
        writeText(file, "[" + good + "]");
        const ww::data::LoadedDatasets loaded = load();
        int failures = expect(loaded.heldDoors.size() == 1u && loaded.heldDoors[0].objectId == 500
                                  && loaded.heldDoors[0].x == 100 && loaded.heldDoors[0].y == 200
                                  && loaded.heldDoors[0].plane == 1,
                              "the loader reads an entry");
        // One entry with the given x, plane, reason and what follows it.
        const auto entry = [](const char *x, const char *plane, const char *reason, const char *end)
        {
            return std::string(R"([{"object_id": 500, "name": "G", "y": 2)") + x + R"(, "plane": )"
                 + plane + R"(, "reason": ")" + reason + "\"" + end + "}]";
        };
        const char *const kX = R"(, "x": 1)";
        const char *const kRelease = R"(, "release_when": "w")";
        const std::vector<std::pair<std::string, const char *>> bad = {
            {"{}", "must be an array"},
            {"[" + good, "parse error"},
            {"[" + good + "," + good + "]", "listed twice"},
            {entry("", "0", "r", kRelease), "'x'"},
            {entry(kX, "4", "r", kRelease), "0..3"},
            {entry(kX, "0", "", kRelease), "'reason'"},
            {entry(kX, "0", "r", ""), "'release_when'"},
        };
        for (const auto &[text, error] : bad)
        {
            writeText(file, text);
            failures += expect(throwsWith(load, error), error);
        }
        // A walker never reads the file, so a broken one cannot stop it.
        writeText(file, "{ broken");
        failures += expect(ww::data::loadGlobalTeleports(dir.string()).filesFound == 2u,
                           "the runtime load does not read held_doors.json");
        return failures;
    }

    inline int checkLoaderInTempDir()
    {
        std::error_code ec;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const std::filesystem::path dir = std::filesystem::temp_directory_path(ec)
                                        / ("wwcli-held-" + std::to_string(stamp));
        std::filesystem::create_directories(dir, ec);
        if (ec)
        {
            return expect(false, "cannot create a fixture directory");
        }
        int failures = 0;
        try
        {
            failures = checkLoader(dir);
        }
        catch (const std::exception &e)
        {
            failures = expect(false, e.what());
        }
        std::filesystem::remove_all(dir, ec);
        return failures;
    }

    // The shipped file, found by walking up from the working directory: the
    // bake would refuse a missing or a broken one, and CI does not bake.
    inline int checkShippedFile()
    {
        std::error_code ec;
        std::filesystem::path at = std::filesystem::current_path(ec);
        while (!std::filesystem::exists(at / "datasets" / "held_doors.json", ec)
               && at != at.parent_path())
        {
            at = at.parent_path();
        }
        if (!std::filesystem::exists(at / "datasets" / "held_doors.json", ec))
        {
            return expect(false, "no datasets/held_doors.json in the working directory or above "
                                 "it: run walltest from inside a checkout");
        }
        try
        {
            const ww::data::LoadedDatasets shipped =
                ww::data::loadDatasets((at / "datasets").string());
            std::printf("walltest: %zu held doors shipped\n", shipped.heldDoors.size());
            return expect(!shipped.heldDoors.empty(), "datasets/held_doors.json lists no door");
        }
        catch (const std::exception &e)
        {
            return expect(false, e.what());
        }
    }

    inline int runHeldDoorTests()
    {
        const int failures = checkRemoval() + checkEveryWall() + checkBridgePlane()
                           + checkNotDerived() + checkStale() + checkLeak() + checkRowWins()
                           + checkRowBeside() + checkLoaderInTempDir() + checkShippedFile();
        std::printf("walltest: held doors — %d failure(s)\n", failures);
        return failures;
    }
}

#endif  // WORLDWALKER_CLI_HELDDOORTESTS_H
