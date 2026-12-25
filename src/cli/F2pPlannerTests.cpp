#include "cli/F2pPlannerTests.h"

#include "c_api/worldwalker_c.h"
#include "data/DatasetLoader.h"
#include "data/F2pZones.h"
#include "data/Transitions.h"
#include "format/Artifact.h"
#include "format/ArtifactReader.h"
#include "format/ClipFlags.h"
#include "format/F2pLand.h"
#include "format/MoveCategory.h"
#include "runtime/RuntimeTeleports.h"
#include "runtime/TileSearch.h"
#include "runtime/WorldView.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    using ww::format::MoveCategory;

    // The lodestones a free-to-play plan may seed: the eleven of cache enum
    // 12260 CHEEVO_LODESTONE_FREE, and the two newer ones the enum predates
    // that the wiki lists as free (tools/f2p/gen_members_flags.py,
    // CURATED_LODESTONES). Fort Forinthry, also newer, is members.
    const std::set<std::string> kFreeLodestones = {
        "Al Kharid", "Ashdale", "Burthorpe", "Draynor Village", "Edgeville", "Falador",
        "Lumbridge", "Port Sarim", "Taverley", "Varrock", "Wilderness Crater",
        "City of Um", "Wendlewick",
    };

    // A plan that cannot find its way out of members land must say so at once:
    // the live failure this exists for gave up after five re-plans.
    constexpr double kFastRefusalMs = 250.0;

    constexpr uint32_t kFreeToPlay = WW_RESTRICT_FREE_TO_PLAY;

    int fail(const std::string &message)
    {
        std::printf("f2p: FAIL %s\n", message.c_str());
        return 1;
    }

    int expect(bool isOk, const std::string &message)
    {
        return isOk ? 0 : fail(message);
    }

    // RAII over the C ABI handles, with the runtime teleports loaded.
    struct CHandles
    {
        ww_artifact     *artifact{nullptr};
        ww_context_pool *pool{nullptr};
        bool             isTeleportsLoaded{false};

        CHandles(const char *wwaPath, const std::string &datasetDir)
        {
            artifact = ww_artifact_open(wwaPath);
            if (artifact != nullptr)
            {
                isTeleportsLoaded = ww_artifact_load_teleports(artifact, datasetDir.c_str()) == WW_OK;
                pool = ww_context_pool_create(artifact, 1);
            }
        }

        ~CHandles()
        {
            ww_context_pool_destroy(pool);
            ww_artifact_close(artifact);
        }

        CHandles(const CHandles &) = delete;
        CHandles &operator=(const CHandles &) = delete;
    };

    struct Planned
    {
        bool                isFound{false};
        std::vector<WwStep> steps;
        float               cost{0.0f};
        double              ms{0.0};
    };

    Planned plan(CHandles &h, WwTile start, WwTile goal, uint32_t mask)
    {
        WwPath path{};
        Planned out;
        const WwGoal g{goal.x, goal.y, goal.plane, 0};
        const auto t0 = std::chrono::steady_clock::now();
        out.isFound = ww_query_moves(h.artifact, h.pool, start, g, nullptr, nullptr, &path, mask) == WW_OK;
        out.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        out.steps.assign(path.steps, path.steps + path.stepCount);
        out.cost = path.cost;
        ww_path_free(&path);
        return out;
    }

    Planned planEx(CHandles &h, WwTile start, WwTile goal)
    {
        WwPath path{};
        Planned out;
        out.isFound = ww_query_ex(h.artifact, h.pool, start, WwGoal{goal.x, goal.y, goal.plane, 0},
                                  nullptr, nullptr, &path) == WW_OK;
        out.steps.assign(path.steps, path.steps + path.stepCount);
        out.cost = path.cost;
        ww_path_free(&path);
        return out;
    }

    bool isSamePath(const Planned &a, const Planned &b)
    {
        return a.isFound == b.isFound && a.cost == b.cost && a.steps.size() == b.steps.size()
            && (a.steps.empty()
                || std::memcmp(a.steps.data(), b.steps.data(), a.steps.size() * sizeof(WwStep)) == 0);
    }

    std::string tileText(WwTile t)
    {
        return "(" + std::to_string(t.x) + "," + std::to_string(t.y) + ",p" + std::to_string(t.plane) + ")";
    }

    // What the planner layer reads besides the C handles: a reader carrying
    // the same transitions in the same order (the same artifact with the same
    // teleport files appended), and each runtime teleport's name.
    struct Fixture
    {
        ww::format::ArtifactReader reader;
        std::vector<std::string> labels;  // by transition index; empty for baked

        Fixture(const char *wwaPath, const std::string &datasetDir)
            : reader(wwaPath)
        {
            ww::runtime::loadGlobalTeleportsInto(reader, datasetDir);
            labels.assign(reader.bakedTransitions(), std::string());
            for (const ww::data::Transition &t : ww::data::loadGlobalTeleports(datasetDir).model.transitions)
            {
                labels.push_back(t.label);
            }
        }

        bool isMembersOnly(uint32_t i) const
        {
            return i < reader.membersOnly().size() && reader.membersOnly()[i] != 0u;
        }

        MoveCategory categoryOf(uint32_t i) const
        {
            return static_cast<MoveCategory>(reader.moveCategories()[i]);
        }
    };

    // ---- The free-to-play plan's invariants -----------------------------------

    // Every transition free to play, every walk on free land, every lodestone
    // one of the eleven.
    int checkFreeToPlayPlan(const Fixture &f, const Planned &p, const std::string &what)
    {
        int failures = 0;
        const ww::format::F2pLand &land = f.reader.f2pLand();
        for (const WwStep &s : p.steps)
        {
            if (s.kind == WW_STEP_KIND_WALK)
            {
                failures += expect(land.isFreeToPlay(s.targetX, s.targetY, s.plane),
                                   what + ": walks onto members land at "
                                       + tileText(WwTile{s.targetX, s.targetY, s.plane}));
                continue;
            }
            failures += expect(!f.isMembersOnly(s.transitionIndex),
                               what + ": takes members-only transition #" + std::to_string(s.transitionIndex));
            const auto &tx = f.reader.transitions()[s.transitionIndex];
            const bool isLodestone = static_cast<ww::data::TransitionKind>(tx.kind)
                                     == ww::data::TransitionKind::Lodestone;
            failures += expect(!isLodestone || kFreeLodestones.contains(f.labels[s.transitionIndex]),
                               what + ": seeds lodestone " + f.labels[s.transitionIndex]);
        }
        return failures;
    }

    bool usesTransition(const Planned &p, uint32_t index)
    {
        return std::any_of(p.steps.begin(), p.steps.end(), [&](const WwStep &s)
                           { return s.kind == WW_STEP_KIND_TRANSITION && s.transitionIndex == index; });
    }

    // ---- Test 1: charter ships ------------------------------------------------

    bool isCharterNpcRow(const ww::format::ArtifactReader &reader, const ww::format::TransitionRecord &tx)
    {
        if (tx.chainCount == 0u)
        {
            return false;
        }
        const ww::format::ChainStepRecord &first = reader.chainSteps()[tx.chainStart];
        return static_cast<ww::data::ChainStepKind>(first.kind) == ww::data::ChainStepKind::ClickNpc
            && first.f <= 4656 && first.g >= 4650;
    }

    int checkCharters(const Fixture &f, CHandles &h)
    {
        int failures = 0;
        std::size_t charters = 0;
        std::size_t traderNpcRows = 0;
        const auto txs = f.reader.transitions();
        for (uint32_t i = 0; i < txs.size(); ++i)
        {
            const bool isCharter = f.categoryOf(i) == MoveCategory::Charters;
            const bool isTrader = isCharterNpcRow(f.reader, txs[i]);
            charters += isCharter ? 1u : 0u;
            traderNpcRows += isTrader ? 1u : 0u;
            if ((isCharter || isTrader) && !f.isMembersOnly(i))
            {
                failures += fail("charters: #" + std::to_string(i) + " is not members-only");
            }
        }
        failures += expect(charters > 0 && traderNpcRows > 0,
                           "charters: no charter transitions found to test");
        const WwTile lumbridge{3222, 3218, 0};
        const WwTile brimhaven{2760, 3238, 0};
        const Planned members = plan(h, lumbridge, brimhaven, 0u);
        const Planned freeToPlay = plan(h, lumbridge, brimhaven, kFreeToPlay);
        failures += expect(members.isFound && isSamePath(members, planEx(h, lumbridge, brimhaven)),
                           "charters: Lumbridge -> Brimhaven with the bit clear must plan as before");
        failures += expect(!freeToPlay.isFound && freeToPlay.ms < kFastRefusalMs,
                           "charters: Lumbridge -> Brimhaven free-to-play must be refused at plan time");
        std::printf("f2p: test 1 charters: %zu charter, %zu trader-NPC rows members-only; "
                    "Lumbridge->Brimhaven members=%s (%zu steps) f2p=%s (%.1f ms)\n",
                    charters, traderNpcRows, members.isFound ? "found" : "NOT FOUND",
                    members.steps.size(), freeToPlay.isFound ? "FOUND" : "NOT_FOUND", freeToPlay.ms);
        return failures;
    }

    // ---- Test 2: the Taverley Dungeon entrance ------------------------------

    int checkTaverleyDungeon(const Fixture &f)
    {
        int failures = 0;
        std::size_t found = 0;
        const auto txs = f.reader.transitions();
        for (uint32_t i = 0; i < txs.size(); ++i)
        {
            const auto &tx = txs[i];
            if (tx.objectId == 66990 && tx.originX == 2879 && tx.originY == 3459 && tx.destY > 6400)
            {
                ++found;
                failures += expect(f.isMembersOnly(i), "loc 66990: #" + std::to_string(i)
                                                           + " into Taverley Dungeon is not members-only");
            }
        }
        failures += expect(found > 0, "loc 66990: the Taverley Dungeon entrance is not in the artifact");
        std::printf("f2p: test 2 loc 66990 -> Taverley Dungeon: %zu transition(s), members-only\n", found);
        return failures;
    }

    // ---- Tests 3 and 4: members goals --------------------------------------

    int checkRefused(CHandles &h, WwTile start, WwTile goal, const char *what)
    {
        const Planned members = plan(h, start, goal, 0u);
        const Planned freeToPlay = plan(h, start, goal, kFreeToPlay);
        std::printf("f2p: %s %s: members=%s f2p=%s (%.1f ms)\n", what, tileText(goal).c_str(),
                    members.isFound ? "found" : "NOT FOUND",
                    freeToPlay.isFound ? "FOUND" : "NOT_FOUND", freeToPlay.ms);
        return expect(!freeToPlay.isFound && freeToPlay.ms < kFastRefusalMs,
                      std::string(what) + ": a free-to-play plan must be refused at once");
    }

    int checkArrives(const Fixture &f, CHandles &h, WwTile start, WwTile goal, const char *what)
    {
        const Planned freeToPlay = plan(h, start, goal, kFreeToPlay);
        const Planned members = plan(h, start, goal, 0u);
        std::printf("f2p: %s %s -> %s: f2p=%s (%zu steps, cost %.1f, %.1f ms) members cost %.1f\n",
                    what, tileText(start).c_str(), tileText(goal).c_str(),
                    freeToPlay.isFound ? "found" : "NOT FOUND", freeToPlay.steps.size(),
                    static_cast<double>(freeToPlay.cost), freeToPlay.ms, static_cast<double>(members.cost));
        int failures = expect(freeToPlay.isFound, std::string(what) + ": a free-to-play plan must arrive");
        failures += expect(members.isFound && isSamePath(members, planEx(h, start, goal)),
                           std::string(what) + ": the bit-clear plan must equal ww_query_ex");
        return failures + checkFreeToPlayPlan(f, freeToPlay, what);
    }

    // The entrance a free account was sent to live on 2026-10-07 (by an old
    // walker with no F2pZones section): loc 66991, the stairs south of
    // Taverley (wiki: Taverley Dungeon, members = Yes). Its origin is free
    // land, so only the members-land destination makes the row members-only,
    // and a plan from Draynor bank to the inside must be refused at once
    // instead of clicking the stairs.
    int checkTaverleyStairs(const Fixture &f, CHandles &h)
    {
        int failures = 0;
        std::size_t found = 0;
        const auto txs = f.reader.transitions();
        for (uint32_t i = 0; i < txs.size(); ++i)
        {
            const auto &tx = txs[i];
            if (tx.objectId == 66991 && tx.originX == 2885 && tx.originY == 3395 && tx.destY > 6400)
            {
                ++found;
                failures += expect(f.isMembersOnly(i), "loc 66991: #" + std::to_string(i)
                                                           + " into Taverley Dungeon is not members-only");
            }
        }
        failures += expect(found > 0, "loc 66991: the Taverley Dungeon stairs are not in the artifact");
        std::printf("f2p: test 2 loc 66991 -> Taverley Dungeon: %zu transition(s), members-only\n", found);
        return failures + checkRefused(h, WwTile{3092, 3242, 0}, WwTile{2884, 9798, 0},
                                       "test 2 Draynor bank -> Taverley Dungeon");
    }

    int checkGoals(const Fixture &f, CHandles &h)
    {
        const WwTile lumbridge{3222, 3218, 0};
        int failures = 0;
        failures += checkRefused(h, lumbridge, WwTile{3304, 3110, 0}, "test 3 south of Shantay");
        failures += checkArrives(f, h, lumbridge, WwTile{3303, 3120, 0}, "test 3 Shantay north");
        // The brief's test 4 named the Digsite, which the wiki says is free
        // (Archaeology, 2020). The Wilderness Agility Course is members ground
        // with free land on every side.
        failures += checkRefused(h, lumbridge, WwTile{2998, 3955, 0}, "test 4 Wilderness Agility Course");
        failures += checkArrives(f, h, lumbridge, WwTile{3360, 3420, 0}, "test 4 Digsite (free)");
        return failures;
    }

    // ---- Test 5: positive controls -------------------------------------------

    int checkControls(const Fixture &f, CHandles &h)
    {
        struct Control
        {
            const char *name;
            WwTile start;
            WwTile goal;
        };
        const std::array<Control, 5> controls = {{
            {"test 5 Lumbridge->Varrock", {3222, 3218, 0}, {3212, 3428, 0}},
            {"test 5 Draynor->Edgeville", {3093, 3245, 0}, {3094, 3492, 0}},
            {"test 5 Falador->Taverley", {2965, 3380, 0}, {2895, 3450, 0}},
            {"test 5 Varrock->Wilderness", {3212, 3428, 0}, {3100, 3680, 0}},
            {"test 5 Burthorpe->Port Sarim", {2899, 3544, 0}, {3010, 3220, 0}},
        }};
        int failures = 0;
        for (const Control &c : controls)
        {
            failures += checkArrives(f, h, c.start, c.goal, c.name);
        }
        return failures;
    }

    // Exactly the eleven free lodestones survive the bit.
    int checkSeedableLodestones(const Fixture &f)
    {
        std::set<std::string> admitted;
        const auto txs = f.reader.transitions();
        for (uint32_t i = 0; i < txs.size(); ++i)
        {
            const bool isLodestone = static_cast<ww::data::TransitionKind>(txs[i].kind)
                                     == ww::data::TransitionKind::Lodestone;
            if (isLodestone && !f.isMembersOnly(i))
            {
                admitted.insert(f.labels[i]);
            }
        }
        std::string list;
        for (const std::string &name : admitted)
        {
            list += (list.empty() ? "" : ", ") + name;
        }
        std::printf("f2p: test 5 lodestones a free-to-play plan may seed (%zu): %s\n", admitted.size(),
                    list.c_str());
        return expect(admitted == kFreeLodestones, "lodestones: the seedable set must be the 13 free ones");
    }

    // ---- AreaSearch's prune is subsumed ---------------------------------------

    // An area wholly on members land needs no prune of its own: every baked
    // edge into it, and every teleport landing in it, has its destination on
    // members land and so is already members-only.
    int checkPruneSubsumed(const Fixture &f)
    {
        const auto classes = f.reader.areaLandClasses();
        const auto isMembersArea = [&](int32_t area)
        {
            return area >= 0 && static_cast<std::size_t>(area) < classes.size()
                && classes[static_cast<std::size_t>(area)] == static_cast<uint8_t>(ww::format::LandClass::Members);
        };
        int failures = 0;
        std::size_t edgesIn = 0;
        for (const ww::format::AreaEdgeRecord &e : f.reader.areaEdges())
        {
            if (isMembersArea(e.toArea))
            {
                ++edgesIn;
                failures += expect(f.isMembersOnly(e.transitionIndex),
                                   "prune: edge into members area " + std::to_string(e.toArea) + " via #"
                                       + std::to_string(e.transitionIndex) + " is admitted");
            }
        }
        ww::runtime::WorldView view(f.reader);
        std::size_t landings = 0;
        for (const uint32_t i : f.reader.globalOriginTransitions())
        {
            const auto &tx = f.reader.transitions()[i];
            if (isMembersArea(view.areaAt(tx.destX, tx.destY, tx.destPlane)))
            {
                ++landings;
                failures += expect(f.isMembersOnly(i), "prune: teleport #" + std::to_string(i)
                                                           + " landing in a members area is admitted");
            }
        }
        std::printf("f2p: AreaSearch prune subsumed: %zu edges and %zu teleports into wholly-members"
                    " areas, all members-only\n", edgesIn, landings);
        return failures;
    }

    // ---- The walk fence, on the real map ---------------------------------------

    bool isPathOnFreeLand(const ww::runtime::TilePath &path, const ww::format::F2pLand &land, int32_t plane)
    {
        return std::all_of(path.tiles.begin(), path.tiles.end(), [&](const ww::runtime::TilePoint &t)
                           { return land.isFreeToPlay(t.x, t.y, plane); });
    }

    // The step fence on the real map, with land made for the test: all of it
    // free but a 5x5 hole laid across the middle of the unfenced Lumbridge ->
    // Varrock walk. Fenced, the walk must go round the hole (open ground there
    // lets it) and never touch it. And the fence is one way: a walk that
    // starts in the hole may leave it.
    int checkWalkFence(const Fixture &f)
    {
        ww::runtime::WorldView view(f.reader);
        ww::runtime::TileSearch search(view);
        ww::runtime::TilePath open;
        if (!search.findPath(3222, 3218, 3212, 3428, 0, -1, open) || open.tiles.size() < 20)
        {
            return fail("fence: no unfenced Lumbridge -> Varrock walk to lay the hole across");
        }
        const ww::runtime::TilePoint mid = open.tiles[open.tiles.size() / 2];
        ww::format::F2pBoxRecord all{};
        all.maxX = 8191;
        all.maxY = 16383;
        all.planeMax = 3;
        ww::format::F2pBoxRecord hole = all;
        hole.minX = mid.x - 2;
        hole.minY = mid.y - 2;
        hole.maxX = mid.x + 2;
        hole.maxY = mid.y + 2;
        const ww::format::F2pLand land(std::span<const ww::format::F2pBoxRecord>(&all, 1),
                                       std::span<const ww::format::F2pBoxRecord>(&hole, 1));
        const ww::runtime::WalkFence fence{{}, &land};
        ww::runtime::TilePath fenced;
        ww::runtime::TilePath out;
        const bool isFenced = search.findPath(3222, 3218, 3212, 3428, 0, -1, fence, fenced);
        const bool isOut = search.findPath(mid.x, mid.y, 3212, 3428, 0, -1, fence, out);
        std::printf("f2p: walk fence: hole at (%d,%d) on the open walk (%zu tiles, cost %.1f);"
                    " fenced %s (%zu tiles, cost %.1f, %s the hole); from inside the hole %s\n",
                    mid.x, mid.y, open.tiles.size(), static_cast<double>(open.cost),
                    isFenced ? "found" : "none", fenced.tiles.size(), static_cast<double>(fenced.cost),
                    isFenced && isPathOnFreeLand(fenced, land, 0) ? "avoids" : "TOUCHES",
                    isOut ? "leaves" : "is STUCK");
        int failures = expect(isFenced && isPathOnFreeLand(fenced, land, 0),
                              "fence: the fenced walk must go round the hole");
        failures += expect(fenced.cost >= open.cost, "fence: a detour cannot be cheaper than the open walk");
        failures += expect(isOut, "fence: a walk starting on members land must be able to leave it");
        return failures;
    }

    // ---- Test 6: the Port Sarim -> Musa Point boat ----------------------------

    int checkMusaBoat(const Fixture &f, CHandles &h)
    {
        const auto txs = f.reader.transitions();
        std::vector<uint32_t> boats;
        for (uint32_t i = 0; i < f.reader.bakedTransitions(); ++i)
        {
            const auto &tx = txs[i];
            const bool isFromPortSarim = std::abs(tx.originX - 3028) <= 8 && std::abs(tx.originY - 3218) <= 8;
            const bool isToMusa = std::abs(tx.destX - 2955) <= 8 && std::abs(tx.destY - 3146) <= 8;
            if (isFromPortSarim && isToMusa && tx.originPlane == 0 && tx.destPlane == 0)
            {
                boats.push_back(i);
            }
        }
        if (boats.empty())
        {
            std::printf("f2p: test 6 boat SKIP (no Port Sarim -> Musa Point transition in this artifact;"
                        " it arrives with fix/port-sarim-musa-boat)\n");
            return 0;
        }
        const Planned p = plan(h, WwTile{3010, 3220, 0}, WwTile{2918, 3176, 0}, kFreeToPlay);
        const bool isBoatUsed = std::any_of(boats.begin(), boats.end(), [&](uint32_t i) { return usesTransition(p, i); });
        std::printf("f2p: test 6 Port Sarim -> Musa Point f2p=%s boat=%s\n", p.isFound ? "found" : "NOT FOUND",
                    isBoatUsed ? "used" : "not used");
        return expect(p.isFound && isBoatUsed, "boat: a free-to-play plan to Musa Point must take the boat")
             + checkFreeToPlayPlan(f, p, "test 6 boat");
    }

    // ---- Every free place can be reached and left ------------------------------

    // A free place the table cuts off from the towns is a mistake in a box, or
    // a crossing that is flagged and should not be. So: walk the whole map from
    // the free lodestones, over free land and crossings a free player may take,
    // both ways, and compare with the same walk that ignores the land.
    //
    // The land is the dataset's, not the artifact's, so the test speaks about
    // the table in this tree on any map.

    // Free ground a free player can enter and not walk out of (one-way in the
    // game, or a crossing this map does not have). docs/f2p-zones.md, "Places
    // without a way back", has the reason for each.
    constexpr std::array<WwTile, 13> kNoWayBack = {{
        {3055, 3903, 0},                                    // Wilderness north of the fence
        {1020, 1700, 0}, {1047, 1790, 0}, {1157, 1700, 0}, {1020, 1776, 0},  // City of Um
        {416, 661, 0}, {402, 650, 0}, {420, 682, 0},        // Death's office
        {2529, 4714, 0},                                    // Mage Arena bank
        {512, 1664, 0}, {577, 1664, 0},                     // Harvest Hollow
        {3082, 3572, 0},                                    // hut over a members dungeon
        {2826, 3522, 1},                                    // Burthorpe, upper floor
    }};

    // Smaller cut-off pieces are corners behind furniture, not places.
    constexpr std::size_t kSmallestPlace = 10;

    // Fewer tiles than this reached means the walk did not work, not that the
    // table is good: the free surface alone has more than 300,000.
    constexpr std::size_t kLeastReached = 300000;

    constexpr uint8_t kTileOpen = 0x10;      // standable
    constexpr uint8_t kTileFree = 0x20;      // free-to-play land
    constexpr uint8_t kTileCrossing = 0x40;  // some crossing starts or ends here

    // The four straight steps, with the wall bits that stop one: on the tile
    // left and on the tile entered.
    struct StraightStep
    {
        int32_t dx;
        int32_t dy;
        uint32_t leaveWall;
        uint32_t enterWall;
    };

    constexpr std::array<StraightStep, 4> kStraightSteps = {{
        {0, 1, ww::format::CLIP_WALL_N, ww::format::CLIP_WALL_S},
        {1, 0, ww::format::CLIP_WALL_E, ww::format::CLIP_WALL_W},
        {0, -1, ww::format::CLIP_WALL_S, ww::format::CLIP_WALL_N},
        {-1, 0, ww::format::CLIP_WALL_W, ww::format::CLIP_WALL_E},
    }};

    // One byte per tile of the whole map: bit d says straight step d is not
    // walled off on this tile's side, the rest are the kTile* bits. A diagonal
    // step needs both straight ones, so four directions find the same areas.
    class ReachGrid
    {
    public:
        ReachGrid(const ww::format::ArtifactReader &reader, const ww::format::F2pLand &land)
        {
            std::vector<uint32_t> words;
            const auto squares = reader.collisionSquares();
            tiles.assign(squares.size() * ww::format::kClipWordsPerSquare, 0u);
            for (std::size_t s = 0; s < squares.size(); ++s)
            {
                squareIndex[keyOf(squares[s].squareX, squares[s].squareY)] = s;
                origins.push_back({squares[s].squareX * ww::format::kClipSize,
                                   squares[s].squareY * ww::format::kClipSize, 0});
                if (reader.decompressSquare(squares[s].squareX, squares[s].squareY, words))
                {
                    fillSquare(s, words, land);
                }
            }
        }

        static constexpr std::size_t kNone = static_cast<std::size_t>(-1);

        std::size_t size() const
        {
            return tiles.size();
        }

        uint8_t at(std::size_t i) const
        {
            return tiles[i];
        }

        void mark(std::size_t i, uint8_t bit)
        {
            tiles[i] = static_cast<uint8_t>(tiles[i] | bit);
        }

        std::size_t indexOf(WwTile t) const
        {
            if (t.x < 0 || t.y < 0 || t.plane < 0 || t.plane >= ww::format::kClipPlanes)
            {
                return kNone;
            }
            const auto it = squareIndex.find(keyOf(t.x / ww::format::kClipSize, t.y / ww::format::kClipSize));
            if (it == squareIndex.end())
            {
                return kNone;
            }
            return it->second * ww::format::kClipWordsPerSquare
                 + static_cast<std::size_t>((t.plane * ww::format::kClipSize + t.x % ww::format::kClipSize)
                                                * ww::format::kClipSize
                                            + t.y % ww::format::kClipSize);
        }

        WwTile tileOf(std::size_t i) const
        {
            const WwTile &origin = origins[i / ww::format::kClipWordsPerSquare];
            const auto cell = static_cast<int32_t>(i % ww::format::kClipWordsPerSquare);
            constexpr int32_t kPerPlane = ww::format::kClipSize * ww::format::kClipSize;
            return {origin.x + cell % kPerPlane / ww::format::kClipSize,
                    origin.y + cell % ww::format::kClipSize, cell / kPerPlane};
        }

        // The tile straight step `dir` leads to, or kNone when a wall, the edge
        // of the map or a tile without every bit of `need` is in the way.
        std::size_t step(std::size_t i, std::size_t dir, uint8_t need) const
        {
            if ((tiles[i] & (1u << dir)) == 0u)
            {
                return kNone;
            }
            const StraightStep &d = kStraightSteps[dir];
            const std::size_t to = neighbour(i, d.dx, d.dy);
            const uint32_t back = 1u << ((dir + 2u) & 3u);
            return to != kNone && (tiles[to] & back) != 0u && (tiles[to] & need) == need ? to : kNone;
        }

    private:
        static int32_t keyOf(int32_t squareX, int32_t squareY)
        {
            return squareX << 16 | squareY;
        }

        std::size_t neighbour(std::size_t i, int32_t dx, int32_t dy) const
        {
            const auto x = static_cast<int32_t>(i / ww::format::kClipSize % ww::format::kClipSize) + dx;
            const auto y = static_cast<int32_t>(i % ww::format::kClipSize) + dy;
            if (x >= 0 && y >= 0 && x < ww::format::kClipSize && y < ww::format::kClipSize)
            {
                return static_cast<std::size_t>(static_cast<std::ptrdiff_t>(i) + dx * ww::format::kClipSize + dy);
            }
            const WwTile t = tileOf(i);
            return indexOf(WwTile{t.x + dx, t.y + dy, t.plane});
        }

        void fillSquare(std::size_t square, const std::vector<uint32_t> &words, const ww::format::F2pLand &land)
        {
            const std::size_t first = square * ww::format::kClipWordsPerSquare;
            for (std::size_t cell = 0; cell < words.size(); ++cell)
            {
                if ((words[cell] & ww::format::kClipStandBlockedMask) != 0u)
                {
                    continue;
                }
                uint8_t bits = kTileOpen;
                for (std::size_t dir = 0; dir < kStraightSteps.size(); ++dir)
                {
                    const bool isWalled = (words[cell] & kStraightSteps[dir].leaveWall) != 0u;
                    bits = static_cast<uint8_t>(bits | (isWalled ? 0u : 1u << dir));
                }
                const WwTile t = tileOf(first + cell);
                bits = static_cast<uint8_t>(bits | (land.isFreeToPlay(t.x, t.y, t.plane) ? kTileFree : 0u));
                tiles[first + cell] = bits;
            }
        }

        std::vector<uint8_t> tiles;
        std::vector<WwTile> origins;  // each square's south-west tile
        std::unordered_map<int32_t, std::size_t> squareIndex;
    };

    using CrossingEnds = std::vector<std::pair<WwTile, WwTile>>;
    using Hops = std::unordered_multimap<std::size_t, std::size_t>;

    // The tiles a crossing end can be used from: the tile itself, or when it
    // has none of `need` (it is the object's own tile) those around it.
    std::vector<std::size_t> standsAt(const ReachGrid &grid, WwTile t, uint8_t need)
    {
        const auto isGood = [&](std::size_t i)
        { return i != ReachGrid::kNone && (grid.at(i) & need) == need; };
        const std::size_t own = grid.indexOf(t);
        if (isGood(own))
        {
            return {own};
        }
        std::vector<std::size_t> out;
        for (int32_t n = 0; n < 9; ++n)
        {
            const std::size_t i = grid.indexOf(WwTile{t.x + n % 3 - 1, t.y + n / 3 - 1, t.plane});
            if (isGood(i))
            {
                out.push_back(i);
            }
        }
        return out;
    }

    // Every tile walked to from `from` over tiles with every bit of `need`,
    // taking the crossings of `ends`: as they go, or against them for the tiles
    // that lead to `from`.
    std::vector<uint8_t> flood(ReachGrid &grid, std::span<const WwTile> from, const CrossingEnds &ends,
                               bool isAgainst, uint8_t need)
    {
        Hops hops;
        for (const auto &[origin, dest] : ends)
        {
            for (const std::size_t a : standsAt(grid, isAgainst ? dest : origin, need))
            {
                grid.mark(a, kTileCrossing);
                for (const std::size_t b : standsAt(grid, isAgainst ? origin : dest, need))
                {
                    hops.emplace(a, b);
                }
            }
        }
        std::vector<uint8_t> isReached(grid.size(), 0u);
        std::vector<std::size_t> open;
        const auto reach = [&](std::size_t i)
        {
            if (i != ReachGrid::kNone && isReached[i] == 0u)
            {
                isReached[i] = 1u;
                open.push_back(i);
            }
        };
        for (const WwTile &t : from)
        {
            std::ranges::for_each(standsAt(grid, t, need), reach);
        }
        while (!open.empty())
        {
            const std::size_t at = open.back();
            open.pop_back();
            for (std::size_t dir = 0; dir < kStraightSteps.size(); ++dir)
            {
                reach(grid.step(at, dir, need));
            }
            if ((grid.at(at) & kTileCrossing) != 0u)
            {
                const auto [first, last] = hops.equal_range(at);
                std::for_each(first, last, [&](const auto &hop) { reach(hop.second); });
            }
        }
        return isReached;
    }

    using CrossingKey = std::array<int32_t, 4>;  // object, x, y, plane

    std::set<CrossingKey> flaggedCrossings(const ww::data::LoadedDatasets &datasets)
    {
        std::set<CrossingKey> out;
        for (const ww::data::Transition &t : datasets.model.transitions)
        {
            if (t.membersOverride == 1 && t.objectId > 0)
            {
                out.insert({t.objectId, t.originX, t.originY, t.originPlane});
            }
        }
        return out;
    }

    // The map's local crossings a free player may take as far as flags and
    // networks go. Land is left to the walk. The artifact's own flags count
    // too, and the dataset's by object and tile, so an older map is judged by
    // the flags of this tree.
    CrossingEnds usableCrossings(const Fixture &f, const std::set<CrossingKey> &flagged)
    {
        CrossingEnds out;
        const auto txs = f.reader.transitions();
        for (uint32_t i = 0; i < f.reader.bakedTransitions(); ++i)
        {
            const auto &tx = txs[i];
            const bool isGlobal = (tx.flags & ww::format::kTransitionFlagGlobalOrigin) != 0u;
            const int8_t flag = f.reader.membersOverrides()[i];
            const bool isMembers = flag == 1 || (flag < 0 && ww::format::isMembersNetwork(f.categoryOf(i)))
                || flagged.contains({tx.objectId, tx.originX, tx.originY, tx.originPlane});
            if (!isGlobal && !isMembers)
            {
                out.push_back({WwTile{tx.originX, tx.originY, tx.originPlane},
                               WwTile{tx.destX, tx.destY, tx.destPlane}});
            }
        }
        return out;
    }

    std::vector<WwTile> freeLodestoneLandings(const Fixture &f)
    {
        std::vector<WwTile> out;
        const auto txs = f.reader.transitions();
        for (std::size_t i = f.reader.bakedTransitions(); i < txs.size(); ++i)
        {
            const bool isLodestone = static_cast<ww::data::TransitionKind>(txs[i].kind)
                                     == ww::data::TransitionKind::Lodestone;
            if (isLodestone && kFreeLodestones.contains(f.labels[i]))
            {
                out.push_back(WwTile{txs[i].destX, txs[i].destY, txs[i].destPlane});
            }
        }
        return out;
    }

    ww::format::F2pLand datasetLand(const ww::data::F2pZonesModel &model)
    {
        const auto encode = [](const std::vector<ww::data::F2pBox> &boxes)
        {
            std::vector<ww::format::F2pBoxRecord> out;
            for (const ww::data::F2pBox &b : boxes)
            {
                ww::format::F2pBoxRecord r{};
                r.minX = b.minX;
                r.minY = b.minY;
                r.maxX = b.maxX;
                r.maxY = b.maxY;
                r.planeMin = b.planeMin;
                r.planeMax = b.planeMax;
                out.push_back(r);
            }
            return out;
        };
        return {encode(model.zones), encode(model.holes)};
    }

    // Where a walk got to: with the land and without it, there and back.
    struct Reached
    {
        std::vector<uint8_t> in;
        std::vector<uint8_t> back;
        std::vector<uint8_t> inAnyLand;
        std::vector<uint8_t> backAnyLand;
    };

    // The tiles of the free walking area around `first`, marked in `isSeen`.
    std::size_t areaSize(const ReachGrid &grid, std::size_t first, std::vector<uint8_t> &isSeen)
    {
        constexpr uint8_t kNeed = kTileOpen | kTileFree;
        std::vector<std::size_t> area{first};
        isSeen[first] = 1u;
        for (std::size_t head = 0; head < area.size(); ++head)
        {
            for (std::size_t dir = 0; dir < kStraightSteps.size(); ++dir)
            {
                const std::size_t to = grid.step(area[head], dir, kNeed);
                if (to != ReachGrid::kNone && isSeen[to] == 0u)
                {
                    isSeen[to] = 1u;
                    area.push_back(to);
                }
            }
        }
        return area.size();
    }

    int checkFreeAreas(const ReachGrid &grid, const Reached &r)
    {
        constexpr uint8_t kNeed = kTileOpen | kTileFree;
        std::vector<uint8_t> isSeen(grid.size(), 0u);
        std::size_t reached = 0;
        std::size_t unconnected = 0;
        int failures = 0;
        for (std::size_t i = 0; i < grid.size(); ++i)
        {
            if ((grid.at(i) & kNeed) != kNeed || isSeen[i] != 0u)
            {
                continue;
            }
            const std::size_t tiles = areaSize(grid, i, isSeen);
            const bool isJoined = r.in[i] != 0u && r.back[i] != 0u;
            reached += isJoined ? tiles : 0u;
            unconnected += r.inAnyLand[i] == 0u && r.backAnyLand[i] == 0u ? tiles : 0u;
            const std::string place = std::to_string(tiles) + " free tiles at " + tileText(grid.tileOf(i));
            const bool isPlace = tiles >= kSmallestPlace;
            failures += expect(!isPlace || r.in[i] != 0u || r.inAnyLand[i] == 0u,
                               "reach: the table cuts off the way into " + place);
            failures += expect(!isPlace || r.back[i] != 0u || r.backAnyLand[i] == 0u,
                               "reach: the table cuts off the way back from " + place);
        }
        std::printf("f2p: reach: %zu free tiles can be reached and left, %zu have no crossing in this map\n",
                    reached, unconnected);
        return failures + expect(reached >= kLeastReached, "reach: only " + std::to_string(reached)
                                                               + " free tiles reached, the walk is broken");
    }

    int checkReach(const Fixture &f, const std::filesystem::path &datasetDir)
    {
        const ww::data::LoadedDatasets datasets = ww::data::loadDatasets(datasetDir.string());
        const ww::format::F2pLand land = datasetLand(datasets.f2pZones);
        const CrossingEnds ends = usableCrossings(f, flaggedCrossings(datasets));
        const std::vector<WwTile> homes = freeLodestoneLandings(f);
        std::vector<WwTile> ways = homes;
        ways.insert(ways.end(), kNoWayBack.begin(), kNoWayBack.end());
        ReachGrid grid(f.reader, land);
        constexpr uint8_t kFree = kTileOpen | kTileFree;
        Reached r;
        r.in = flood(grid, homes, ends, false, kFree);
        r.back = flood(grid, ways, ends, true, kFree);
        r.inAnyLand = flood(grid, homes, ends, false, kTileOpen);
        r.backAnyLand = flood(grid, homes, ends, true, kTileOpen);
        return checkFreeAreas(grid, r);
    }

    // The map derives the Falador grapple wall by itself, open to all. A dataset
    // row takes a derived crossing's place only with the same two ends, so each
    // of the map's must have its row, or it stays open.
    int checkGrappleWallRows(const Fixture &f, const std::filesystem::path &datasetDir)
    {
        std::set<std::array<int32_t, 7>> rows;
        for (const ww::data::Transition &t : ww::data::loadDatasets(datasetDir.string()).model.transitions)
        {
            rows.insert({t.objectId, t.originX, t.originY, t.originPlane, t.destX, t.destY, t.destPlane});
        }
        std::size_t crossings = 0;
        int failures = 0;
        for (const auto &tx : f.reader.transitions().first(f.reader.bakedTransitions()))
        {
            if (tx.objectId != 213 && tx.objectId != 214)
            {
                continue;
            }
            ++crossings;
            failures += expect(rows.contains({tx.objectId, tx.originX, tx.originY, tx.originPlane, tx.destX,
                                              tx.destY, tx.destPlane}),
                               "grapple wall: no dataset row for the map's crossing at "
                                   + tileText(WwTile{tx.originX, tx.originY, tx.originPlane}));
        }
        std::printf("f2p: grapple wall: %zu crossings in the map\n", crossings);
        return failures + expect(crossings > 0, "grapple wall: the map has no such crossing to check");
    }

    // ---- An artifact without the section ---------------------------------------

    // No land: the bit still refuses the members networks, and nothing else
    // geographic (the documented old-artifact behaviour).
    int checkWithoutLand(const Fixture &f, CHandles &h)
    {
        int failures = 0;
        const auto txs = f.reader.transitions();
        for (uint32_t i = 0; i < txs.size(); ++i)
        {
            const bool isNetwork = ww::format::isMembersNetwork(f.categoryOf(i));
            if (isNetwork != f.isMembersOnly(i) && f.reader.membersOverrides()[i] < 0)
            {
                failures += fail("no land: #" + std::to_string(i) + " classified by geography");
            }
        }
        const Planned fort = plan(h, WwTile{3222, 3218, 0}, WwTile{3305, 3553, 0}, kFreeToPlay);
        failures += expect(fort.isFound, "no land: walks are not fenced, so Fort Forinthry still plans");
        std::printf("f2p: no F2pZones section: members networks refused, walks unfenced"
                    " (Fort Forinthry %s)\n", fort.isFound ? "plans" : "NOT FOUND");
        return failures;
    }

    int runAll(const Fixture &f, CHandles &h)
    {
        int failures = 0;
        failures += checkCharters(f, h);
        failures += checkTaverleyDungeon(f);
        failures += checkTaverleyStairs(f, h);
        failures += checkGoals(f, h);
        failures += checkControls(f, h);
        failures += checkSeedableLodestones(f);
        failures += checkPruneSubsumed(f);
        failures += checkWalkFence(f);
        failures += checkMusaBoat(f, h);
        return failures;
    }
}

int runF2pPlannerTests(const char *wwaPath, const std::filesystem::path &datasetDir)
{
    try
    {
        CHandles h(wwaPath, datasetDir.string());
        if (h.artifact == nullptr || h.pool == nullptr || !h.isTeleportsLoaded)
        {
            return fail(std::string("planner: cannot open the artifact or load teleports: ") + ww_last_error());
        }
        const Fixture f(wwaPath, datasetDir.string());
        const int reachFailures = checkReach(f, datasetDir) + checkGrappleWallRows(f, datasetDir);
        if (!f.reader.hasF2pZones())
        {
            const int failures = reachFailures + checkWithoutLand(f, h);
            std::printf("f2p: planner SKIP (the artifact has no F2pZones section)\n");
            return failures;
        }
        const int failures = reachFailures + runAll(f, h);
        std::printf("f2p: planner %s\n", failures == 0 ? "PASS" : "FAIL");
        return failures;
    }
    catch (const std::exception &e)
    {
        return fail(std::string("planner: ") + e.what());
    }
}
