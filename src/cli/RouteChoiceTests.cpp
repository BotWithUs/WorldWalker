#include "cli/RouteChoiceTests.h"

#include "c_api/worldwalker_c.h"
#include "cli/RouteAgreementTests.h"
#include "cli/SyntheticMap.h"
#include "format/Artifact.h"
#include "format/ArtifactReader.h"
#include "runtime/CapabilitySnapshot.h"
#include "runtime/InstanceMap.h"
#include "runtime/PathAssembler.h"
#include "runtime/RouteSearch.h"
#include "runtime/SearchContext.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace
{
    using ww::cli::SyntheticMap;

    constexpr std::uint32_t kOnFoot = (1u << WW_MOVE_TELEPORTS) | (1u << WW_MOVE_LODESTONES);

    // The longest walk one Walk step may cover.
    constexpr std::int32_t kMaxWalkStep = 8;

    // Where the hand-drawn maps sit: map square (10, 10).
    constexpr std::int32_t kBase = 640;

    // RAII over the C ABI handles the suite drives.
    struct CHandles
    {
        ww_artifact     *artifact{nullptr};
        ww_context_pool *pool{nullptr};

        CHandles(const char *wwaPath, const char *teleportDir)
        {
            artifact = ww_artifact_open(wwaPath);
            if (artifact != nullptr && teleportDir != nullptr)
            {
                ww_artifact_load_teleports(artifact, teleportDir);
            }
            pool = artifact != nullptr ? ww_context_pool_create(artifact, 1) : nullptr;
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
        ww_result           status{WW_ERR_INTERNAL};
        std::vector<WwStep> steps;
        float               cost{0.0f};
    };

    struct Query
    {
        WwTile                      start{};
        WwTile                      goal{};
        const WwCapabilitySnapshot *capabilities{nullptr};
        const WwInstanceChunks     *instance{nullptr};
        std::uint32_t               disabledMoves{0};
        std::span<const std::uint32_t> excluded;
        std::span<const WwArea>     avoid;
    };

    Planned plan(CHandles &h, const Query &q)
    {
        WwPlanOptions options{};
        options.structSize = sizeof(WwPlanOptions);
        options.disabledMoves = q.disabledMoves;
        options.excludedTransitions = q.excluded.empty() ? nullptr : q.excluded.data();
        options.excludedTransitionCount = q.excluded.size();
        options.avoidAreas = q.avoid.empty() ? nullptr : q.avoid.data();
        options.avoidAreaCount = q.avoid.size();
        WwPath path{};
        Planned out;
        out.status = ww_query_opts(h.artifact, h.pool, q.start,
                                   WwGoal{ q.goal.x, q.goal.y, q.goal.plane, 0 }, q.capabilities,
                                   q.instance, &options, &path);
        out.steps.assign(path.steps, path.steps + path.stepCount);
        out.cost = path.cost;
        ww_path_free(&path);
        return out;
    }

    bool usesTransition(const Planned &p, std::uint32_t index)
    {
        return std::any_of(p.steps.begin(), p.steps.end(), [&](const WwStep &s)
                           { return s.kind == WW_STEP_KIND_TRANSITION && s.transitionIndex == index; });
    }

    std::size_t transitionCount(const Planned &p)
    {
        return static_cast<std::size_t>(std::count_if(p.steps.begin(), p.steps.end(), [](const WwStep &s)
                                                      { return s.kind == WW_STEP_KIND_TRANSITION; }));
    }

    int report(bool isPass, const char *name, const std::string &detail)
    {
        std::printf("  routes: %s %-34s %s\n", isPass ? "PASS" : "FAIL", name, detail.c_str());
        return isPass ? 0 : 1;
    }

    std::string describe(const Planned &p)
    {
        if (p.status != WW_OK)
        {
            return "no route (status " + std::to_string(p.status) + ")";
        }
        std::string text = "cost " + std::to_string(p.cost) + ", crossings";
        for (const WwStep &s : p.steps)
        {
            text += s.kind == WW_STEP_KIND_TRANSITION ? " " + std::to_string(s.transitionIndex) : "";
        }
        return text;
    }

    std::int32_t spanBetween(const WwTile &a, const WwTile &b)
    {
        return std::max(std::abs(a.x - b.x), std::abs(a.y - b.y));
    }

    // The steps join up from start to goal: each walk ends on open ground at
    // most kMaxWalkStep on, each crossing is taken from where the walk before
    // it stopped, on or beside its origin, and the last step ends on the goal.
    bool isJoinedUp(const SyntheticMap &map, const Query &q, const Planned &p)
    {
        WwTile at = q.start;
        for (const WwStep &s : p.steps)
        {
            const WwTile target{ s.targetX, s.targetY, static_cast<std::int32_t>(s.plane) };
            if (s.kind == WW_STEP_KIND_WALK)
            {
                if (spanBetween(at, target) > kMaxWalkStep || !map.isOpen(target.x, target.y))
                {
                    return false;
                }
                at = target;
                continue;
            }
            const ww::format::TransitionRecord &tx = map.transitions()[s.transitionIndex];
            const bool isGlobal = (tx.flags & ww::format::kTransitionFlagGlobalOrigin) != 0u;
            const bool isBeside = spanBetween(target, WwTile{ tx.originX, tx.originY, 0 }) <= 1;
            if (spanBetween(at, target) != 0 || !(isGlobal || isBeside))
            {
                return false;
            }
            at = WwTile{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane) };
        }
        return spanBetween(at, q.goal) == 0;
    }

    // A synthetic map written to a temporary file and opened through the ABI.
    class OpenedMap
    {
    public:
        OpenedMap(const SyntheticMap &source, const char *name)
            : map(source),
              path(std::filesystem::temp_directory_path() / name)
        {
            map.write(path.string());
            handles = std::make_unique<CHandles>(path.string().c_str(), nullptr);
            if (handles->pool == nullptr)
            {
                throw std::runtime_error(std::string(name) + ": " + ww_last_error());
            }
        }

        ~OpenedMap()
        {
            handles.reset();
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }

        OpenedMap(const OpenedMap &) = delete;
        OpenedMap &operator=(const OpenedMap &) = delete;

        // Plan `q`, print it, and pass when the cost lies in [low, high] and
        // the steps join up.
        int expectCost(const char *name, const Query &q, float low, float high, Planned &outPlan)
        {
            outPlan = plan(*handles, q);
            const bool isJoined = outPlan.status == WW_OK
                && (q.instance != nullptr || isJoinedUp(map, q, outPlan));
            const bool isPass = isJoined && outPlan.cost >= low && outPlan.cost <= high;
            std::string detail = describe(outPlan) + ", want " + std::to_string(low) + ".."
                + std::to_string(high);
            detail += outPlan.status == WW_OK && !isJoined ? ", STEPS DO NOT JOIN UP" : "";
            return report(isPass, name, detail);
        }

        int expectCost(const char *name, const Query &q, float low, float high)
        {
            Planned ignored;
            return expectCost(name, q, low, high, ignored);
        }

        std::string file() const
        {
            return path.string();
        }

        CHandles &abi()
        {
            return *handles;
        }

    private:
        SyntheticMap map;
        std::filesystem::path path;
        std::unique_ptr<CHandles> handles;
    };

    SyntheticMap::Tile at(std::int32_t x, std::int32_t y)
    {
        return { kBase + x, kBase + y };
    }

    SyntheticMap::Box box(std::int32_t minX, std::int32_t minY, std::int32_t maxX, std::int32_t maxY)
    {
        return { kBase + minX, kBase + minY, kBase + maxX, kBase + maxY };
    }

    WwTile tile(std::int32_t x, std::int32_t y)
    {
        return { kBase + x, kBase + y, 0 };
    }

    // ---- The detour map ---------------------------------------------------
    //
    // One area folded back on itself: two corridors joined at their far end,
    // so six tiles apart is a walk of about 190. A side hall has a door from
    // the lower corridor beside the start and one to the upper corridor beside
    // the goal, a trip of about 26 that leaves the area and comes back.

    constexpr SyntheticMap::Box kLowerCorridor = { kBase + 5, kBase + 5, kBase + 105, kBase + 7 };
    constexpr SyntheticMap::Box kUpperCorridor = { kBase + 5, kBase + 11, kBase + 105, kBase + 13 };
    constexpr SyntheticMap::Box kCorridorJoin = { kBase + 103, kBase + 8, kBase + 105, kBase + 10 };
    constexpr SyntheticMap::Box kHallMiddle = { kBase + 14, kBase + 30, kBase + 16, kBase + 32 };

    constexpr WwTile kFoldStart{ kBase + 8, kBase + 6, 0 };
    constexpr WwTile kFoldGoal{ kBase + 8, kBase + 12, 0 };

    constexpr std::uint32_t kDoorIn = 0;
    constexpr std::uint32_t kDoorOut = 1;
    constexpr std::int32_t kGatedSkill = 7;
    constexpr std::int32_t kGatedLevel = 50;

    constexpr float kFoldWalkLow = 185.0f;
    constexpr float kFoldWalkHigh = 200.0f;
    constexpr float kHallTripLow = 24.0f;
    constexpr float kHallTripHigh = 28.0f;

    SyntheticMap foldedCorridor()
    {
        SyntheticMap map;
        map.open(kLowerCorridor);
        map.open(kUpperCorridor);
        map.open(kCorridorJoin);
        map.open(box(5, 30, 25, 32));
        map.addDoor(at(8, 7), at(6, 31), 3.0f);
        map.addDoor(at(24, 31), at(8, 11), 3.0f);
        map.requireSkill(kGatedSkill, kGatedLevel);
        return map;
    }

    int moveCategoryOf(CHandles &h, std::uint32_t transitionIndex)
    {
        WwTransitionInfo info{};
        return ww_transition_describe(h.artifact, transitionIndex, &info) == WW_OK ? info.moveCategory
                                                                                  : 0;
    }

    int checkFoldRefusals(OpenedMap &map)
    {
        int failures = 0;
        Query avoiding{ kFoldStart, kFoldGoal };
        const WwArea hall{ 0, kHallMiddle.minX, kHallMiddle.minY, kHallMiddle.maxX, kHallMiddle.maxY };
        avoiding.avoid = std::span(&hall, 1);
        failures += map.expectCost("avoid box across the hall", avoiding, kFoldWalkLow, kFoldWalkHigh);

        const WwArea landing{ 0, kBase + 5, kBase + 30, kBase + 7, kBase + 32 };
        avoiding.avoid = std::span(&landing, 1);
        failures += map.expectCost("avoid box on a landing", avoiding, kFoldWalkLow, kFoldWalkHigh);

        for (const std::uint32_t door : { kDoorIn, kDoorOut })
        {
            Query excluding{ kFoldStart, kFoldGoal };
            excluding.excluded = std::span(&door, 1);
            failures += map.expectCost("excluded transition", excluding, kFoldWalkLow, kFoldWalkHigh);
        }

        Query disabling{ kFoldStart, kFoldGoal };
        disabling.disabledMoves = 1u << moveCategoryOf(map.abi(), kDoorIn);
        failures += map.expectCost("disabled move", disabling, kFoldWalkLow, kFoldWalkHigh);
        return failures;
    }

    int checkFoldRequirement(OpenedMap &map)
    {
        WwCapabilityEntry level{ kGatedSkill, kGatedLevel };
        WwCapabilitySnapshot account{};
        account.skills = &level;
        account.skillCount = 1;
        Query q{ kFoldStart, kFoldGoal };
        q.capabilities = &account;
        int failures = map.expectCost("requirement met", q, kHallTripLow, kHallTripHigh);
        level.value = kGatedLevel - 1;
        failures += map.expectCost("requirement not met", q, kFoldWalkLow, kFoldWalkHigh);
        return failures;
    }

    // Leaving the area and coming back, and each thing that forbids it.
    int checkFoldedCorridor()
    {
        OpenedMap map(foldedCorridor(), "wwcli_routes_fold.wwa");
        const Query q{ kFoldStart, kFoldGoal };
        Planned p;
        int failures = map.expectCost("leaves the area and returns", q, kHallTripLow, kHallTripHigh, p);
        failures += report(usesTransition(p, kDoorIn) && usesTransition(p, kDoorOut),
                           "goes through the hall", describe(p));
        failures += checkFoldRefusals(map);
        failures += checkFoldRequirement(map);
        return failures;
    }

    int checkFreeToPlay()
    {
        SyntheticMap drawn = foldedCorridor();
        drawn.addFreeLand(box(0, 0, 127, 20));
        OpenedMap map(drawn, "wwcli_routes_free.wwa");
        Query q{ kFoldStart, kFoldGoal };
        int failures = map.expectCost("members account", q, kHallTripLow, kHallTripHigh);
        q.disabledMoves = WW_RESTRICT_FREE_TO_PLAY;
        failures += map.expectCost("free-to-play limit", q, kFoldWalkLow, kFoldWalkHigh);
        return failures;
    }

    // The doors land clear of the Wilderness, but the walk between them would
    // cross it, so only the fence on single steps can refuse the hall.
    int checkWilderness()
    {
        SyntheticMap drawn = foldedCorridor();
        drawn.addWilderness(kHallMiddle);
        OpenedMap map(drawn, "wwcli_routes_wild.wwa");
        const Query q{ kFoldStart, kFoldGoal };
        return map.expectCost("Wilderness across the hall", q, kFoldWalkLow, kFoldWalkHigh);
    }

    // A start with no map under it: the teleport lands at the corridor's
    // start, and the route from there is again the one through the hall. The
    // goal is 32 tiles past the hall's way out.
    int checkTeleportIn()
    {
        constexpr float kTeleportCost = 10.0f;
        SyntheticMap drawn = foldedCorridor();
        const std::uint32_t teleport = drawn.addTeleport(at(8, 6), kTeleportCost);
        OpenedMap map(drawn, "wwcli_routes_teleport.wwa");
        const Query q{ WwTile{ 5000, 5000, 0 }, tile(40, 12) };
        Planned p;
        int failures = map.expectCost("teleport in, then the hall", q, 66.0f, 69.0f, p);
        failures += report(usesTransition(p, teleport), "teleport comes first", describe(p));
        return failures;
    }

    // A crossing between the two corridors is an edge from the area to itself.
    int checkSameAreaCrossing()
    {
        constexpr float kGateCost = 13.0f;
        SyntheticMap drawn;
        drawn.open(kLowerCorridor);
        drawn.open(kUpperCorridor);
        drawn.open(kCorridorJoin);
        const std::uint32_t gate = drawn.addDoor(at(20, 7), at(20, 11), kGateCost);
        OpenedMap map(drawn, "wwcli_routes_gate.wwa");
        const Query q{ kFoldStart, kFoldGoal };
        Planned p;
        int failures = map.expectCost("same-area crossing", q, 35.0f, 40.0f, p);
        failures += report(usesTransition(p, gate), "goes through the gate", describe(p));
        return failures;
    }

    // Inside an instance the plan is a walk over the copied tiles and nothing
    // else, although the ground it was copied from has the two doors.
    int checkInstance()
    {
        constexpr std::int32_t kInstanceSquare = 30;
        constexpr std::int32_t kGridW = 16;
        constexpr std::int32_t kGridH = 8;
        constexpr std::int32_t kSourceChunk = kBase / 8;
        std::vector<std::int32_t> grid(static_cast<std::size_t>(4 * kGridW * kGridH),
                                       ww::runtime::InstanceMap::kNoChunk);
        for (std::int32_t gx = 0; gx < kGridW; ++gx)
        {
            for (std::int32_t gy = 0; gy < kGridH; ++gy)
            {
                grid[static_cast<std::size_t>(gx * kGridH + gy)] =
                    ((kSourceChunk + gx) << 14) | ((kSourceChunk + gy) << 3);
            }
        }
        const WwInstanceChunks chunks{ kInstanceSquare, kInstanceSquare, kGridW, kGridH, grid.data(),
                                       grid.size() };
        constexpr std::int32_t kShift = kInstanceSquare * 64 - kBase;
        OpenedMap map(foldedCorridor(), "wwcli_routes_instance.wwa");
        Query q{ WwTile{ kFoldStart.x + kShift, kFoldStart.y + kShift, 0 },
                 WwTile{ kFoldGoal.x + kShift, kFoldGoal.y + kShift, 0 } };
        q.instance = &chunks;
        Planned p;
        int failures = map.expectCost("instance stays a walk", q, kFoldWalkLow, kFoldWalkHigh, p);
        failures += report(transitionCount(p) == 0, "instance takes no crossing", describe(p));
        return failures;
    }

    // Avoid areas one tile thick that close a square ring round a goal.
    std::array<WwArea, 4> moatRound(const WwTile &goal)
    {
        constexpr std::int32_t kReach = 4;
        const std::int32_t minX = goal.x - kReach;
        const std::int32_t minY = goal.y - kReach;
        const std::int32_t maxX = goal.x + kReach;
        const std::int32_t maxY = goal.y + kReach;
        return { { { goal.plane, minX, maxY, maxX, maxY },
                   { goal.plane, minX, minY, maxX, minY },
                   { goal.plane, minX, minY, minX, maxY },
                   { goal.plane, maxX, minY, maxX, maxY } } };
    }

    // An avoid box cuts the corridor on the way to the nearer door. The other
    // door still leads in.
    struct CutLeg
    {
        SyntheticMap  map;
        WwTile        start{ kBase + 30, kBase + 6, 0 };
        WwTile        goal{ kBase + 10, kBase + 41, 0 };
        WwArea        avoid{ 0, kBase + 34, kBase + 5, kBase + 36, kBase + 7 };
        std::uint32_t otherDoor{0};
    };

    CutLeg cutLeg()
    {
        CutLeg cut;
        cut.map.open(box(5, 5, 60, 7));
        cut.map.open(box(5, 40, 12, 42));
        cut.map.addDoor(at(40, 6), at(8, 41), 3.0f);
        cut.otherDoor = cut.map.addDoor(at(6, 6), at(12, 41), 3.0f);
        return cut;
    }

    // The search gives up at its cap and the plan is the one the area graph
    // led to, whole; with the cap back the same context finds the short way.
    int checkTileCap()
    {
        constexpr std::size_t kTinyCap = 10;
        OpenedMap map(foldedCorridor(), "wwcli_routes_cap.wwa");
        const ww::format::ArtifactReader reader(map.file());
        ww::runtime::SearchContext context(reader);
        ww::runtime::RouteSearch &search = context.assembler.exactSearch();
        const auto costUnder = [&](std::size_t cap)
        {
            search.setTileCap(cap);
            ww::runtime::Plan planned;
            const bool isOk = context.assembler.assemble(kFoldStart.x, kFoldStart.y, 0, kFoldGoal.x,
                                                         kFoldGoal.y, 0, planned);
            return isOk ? planned.cost : -1.0f;
        };
        const float capped = costUnder(kTinyCap);
        const std::size_t cappedTiles = search.settledTiles();
        const float open = costUnder(ww::runtime::RouteSearch::kTileCap);
        const std::string detail = "capped " + std::to_string(capped) + " after "
            + std::to_string(cappedTiles) + " tiles, open " + std::to_string(open);
        return report(capped >= kFoldWalkLow && capped <= kFoldWalkHigh && cappedTiles == kTinyCap,
                      "cap hit keeps the plan", detail)
            + report(open >= kHallTripLow && open <= kHallTripHigh, "search works after a cap", detail);
    }

    // With no plan to keep, a search cut short says so, and the next query's
    // answer is its own: refused for good without the other door, then found.
    int checkTileCapWithoutPlan()
    {
        constexpr std::size_t kTinyCap = 10;
        const CutLeg cut = cutLeg();
        OpenedMap map(cut.map, "wwcli_routes_cap_cut.wwa");
        const ww::format::ArtifactReader reader(map.file());
        ww::runtime::SearchContext context(reader);
        ww::runtime::RouteSearch &search = context.assembler.exactSearch();
        ww::format::WildernessRegion box{};
        box.minX = cut.avoid.minX;
        box.minY = cut.avoid.minY;
        box.maxX = cut.avoid.maxX;
        box.maxY = cut.avoid.maxY;
        ww::runtime::CapabilitySnapshot account;
        account.admitEveryRequirement();
        account.setAvoidBoxes(std::span(&box, 1));
        const auto isPlanned = [&]
        {
            ww::runtime::Plan planned;
            return context.assembler.assemble(cut.start.x, cut.start.y, 0, cut.goal.x, cut.goal.y, 0,
                                              &account, planned);
        };

        search.setTileCap(kTinyCap);
        const bool isCutShort = !isPlanned() && context.assembler.hasGivenUp();
        int failures = report(isCutShort && search.settledTiles() == kTinyCap, "cap hit without a plan",
                              "after " + std::to_string(search.settledTiles()) + " tiles");
        search.setTileCap(ww::runtime::RouteSearch::kTileCap);
        failures += report(isPlanned() && !context.assembler.hasGivenUp(), "found once the cap is back", "");
        search.setTileCap(kTinyCap);
        isPlanned();
        search.setTileCap(ww::runtime::RouteSearch::kTileCap);
        account.excludeTransition(cut.otherDoor);
        failures += report(!isPlanned() && !context.assembler.hasGivenUp(), "refused for good after a cap hit", "");
        return failures;
    }

    // The real cap, through the C ABI. The start's field has more tiles than a
    // search may settle, and the only door out of it is closed off. The goal's
    // field is too large for the goal to be recognised as shut in.
    int checkGaveUpText()
    {
        constexpr std::int32_t kFieldTiles = 1472;
        static_assert(static_cast<std::size_t>(kFieldTiles) * kFieldTiles > ww::runtime::RouteSearch::kTileCap);
        SyntheticMap drawn;
        drawn.open(box(0, 0, kFieldTiles - 1, kFieldTiles - 1));
        drawn.open(box(1600, 0, 1799, 199));
        drawn.open(box(1600, 300, 1610, 310));
        drawn.addDoor(at(700, 700), at(1700, 100), 3.0f);
        OpenedMap map(drawn, "wwcli_routes_vast.wwa");
        const std::array<WwArea, 4> moat = moatRound(tile(700, 700));
        Query q{ tile(2, 2), tile(1750, 150) };
        q.avoid = moat;
        const Planned cut = plan(map.abi(), q);
        const std::string cutText = ww_last_error();
        int failures = report(cut.status == WW_ERR_NOT_FOUND && cut.steps.empty()
                                  && cutText.find("gave up") != std::string::npos,
                              "text of a search that gave up", cutText);

        const Planned none = plan(map.abi(), Query{ tile(2, 2), tile(1605, 305) });
        const std::string noneText = ww_last_error();
        failures += report(none.status == WW_ERR_NOT_FOUND
                               && noneText == "ww_query: no route from start to goal",
                           "text of the refusal after it", noneText);
        return failures;
    }


    // The moat is refused, and only while nothing lands inside it.
    int checkShutInGoal()
    {
        constexpr float kTeleportCost = 10.0f;
        constexpr float kDoorCost = 3.0f;
        SyntheticMap field;
        field.open(box(2, 2, 60, 60));
        field.addTeleport(at(50, 50), kTeleportCost);
        const std::array<WwArea, 4> moat = moatRound(tile(40, 40));
        Query q{ tile(10, 10), tile(40, 40) };
        q.avoid = moat;

        OpenedMap shut(field, "wwcli_routes_moat.wwa");
        const Planned refused = plan(shut.abi(), q);
        int failures = report(refused.status == WW_ERR_NOT_FOUND, "goal inside a moat", describe(refused));

        SyntheticMap withDoor = field;
        withDoor.addDoor(at(12, 12), at(41, 41), kDoorCost);
        OpenedMap doored(withDoor, "wwcli_routes_moat_door.wwa");
        failures += doored.expectCost("a crossing lands in the moat", q, 7.0f, 11.0f);

        SyntheticMap withLanding = field;
        withLanding.addTeleport(at(41, 41), kTeleportCost);
        OpenedMap landed(withLanding, "wwcli_routes_moat_landing.wwa");
        failures += landed.expectCost("a teleport lands in the moat", q, 11.0f, 15.0f);
        return failures;
    }

    // ---- The other maps -----------------------------------------------------

    // Of two doors to the goal's room, the one five tiles off as the crow
    // flies is round the fold, and the one 42 tiles along the corridor is not.
    int checkLongLeg()
    {
        SyntheticMap drawn;
        drawn.open(kLowerCorridor);
        drawn.open(kUpperCorridor);
        drawn.open(kCorridorJoin);
        drawn.open(box(5, 40, 12, 42));
        drawn.addDoor(at(8, 11), at(8, 41), 3.0f);
        const std::uint32_t reachable = drawn.addDoor(at(50, 6), at(12, 41), 3.0f);
        OpenedMap map(drawn, "wwcli_routes_leg.wwa");
        const Query q{ kFoldStart, tile(10, 41) };
        Planned p;
        int failures = map.expectCost("near door is a long walk away", q, 46.0f, 48.0f, p);
        failures += report(usesTransition(p, reachable), "takes the farther door", describe(p));
        return failures;
    }

    // The door beside the start enters the long hall at the wrong end; the one
    // 32 tiles off enters it beside the way out. The way out is a solid
    // object, used from the tiles round it.
    int checkTwoArrivals()
    {
        SyntheticMap drawn;
        drawn.open(box(5, 5, 60, 7));
        drawn.open(box(5, 20, 110, 22));
        drawn.open(box(5, 40, 12, 42));
        drawn.addDoor(at(9, 7), at(5, 21), 3.0f);
        const std::uint32_t dearer = drawn.addDoor(at(40, 7), at(105, 21), 3.0f);
        drawn.addDoor(at(111, 21), at(8, 41), 3.0f);
        drawn.open(box(5, 60, 12, 62));
        OpenedMap map(drawn, "wwcli_routes_arrivals.wwa");
        const Query q{ tile(8, 6), tile(10, 41) };
        Planned p;
        int failures = map.expectCost("dearer arrival is right", q, 45.0f, 47.0f, p);
        failures += report(usesTransition(p, dearer), "takes the dearer arrival", describe(p));

        const Planned none = plan(map.abi(), Query{ tile(8, 6), tile(10, 61) });
        failures += report(none.status == WW_ERR_NOT_FOUND && none.steps.empty(),
                           "room with no way in", describe(none));
        return failures;
    }

    int checkCutLeg()
    {
        const CutLeg cut = cutLeg();
        OpenedMap map(cut.map, "wwcli_routes_cut.wwa");
        Query q{ cut.start, cut.goal };
        q.avoid = std::span(&cut.avoid, 1);
        Planned p;
        int failures = map.expectCost("cut leg, other door", q, 28.0f, 30.0f, p);
        failures += report(usesTransition(p, cut.otherDoor), "takes the other door", describe(p));

        q.excluded = std::span(&cut.otherDoor, 1);
        const Planned none = plan(map.abi(), q);
        failures += report(none.status == WW_ERR_NOT_FOUND, "cut leg, no other door", describe(none));
        return failures;
    }

    // ---- Reported walks -------------------------------------------------------

    // A route this cheap is known to exist on foot, found by a separate exact
    // planner that shares no code with this one. The bound leaves room for a
    // later map to move a door or two, not for the old answer (`was`, on the map
    // the walk was reported on).
    struct ReportedWalk
    {
        const char *name;
        WwTile      start;
        WwTile      goal;
        float       bound;
        float       was;
    };

    constexpr ReportedWalk kReportedWalks[] = {
        {"Varrock to Falador", {3211, 3450, 0}, {2992, 3358, 0}, 235.0f, 338.6f},
        {"Falador to Varrock", {2992, 3358, 0}, {3211, 3450, 0}, 235.0f, 339.2f},
        {"Varrock to Al Kharid lodestone", {3211, 3450, 0}, {3296, 3184, 0}, 200.0f, 308.5f},
        {"Edgeville lodestone to Mort'ton", {3066, 3505, 0}, {3491, 3281, 0}, 530.0f, 1198.9f},
        {"Seers' Village to Falador", {2725, 3491, 0}, {2964, 3380, 0}, 350.0f, 527.8f},
        {"Pollnivneach to Gnome Stronghold", {3355, 2979, 0}, {2441, 3469, 0}, 240.0f, 332.0f},
        {"Port Sarim lodestone to Menaphos", {3010, 3215, 0}, {3187, 2783, 0}, 250.0f, 367.4f},
    };

    int checkReportedWalks(const char *wwaPath, const char *teleportDir)
    {
        CHandles h(wwaPath, teleportDir);
        if (h.pool == nullptr)
        {
            return report(false, "open artifact", ww_last_error());
        }
        int failures = 0;
        for (const ReportedWalk &walk : kReportedWalks)
        {
            Query q{ walk.start, walk.goal };
            q.disabledMoves = kOnFoot;
            const Planned p = plan(h, q);
            failures += report(p.status == WW_OK && p.cost <= walk.bound, walk.name,
                               describe(p) + ", want at most " + std::to_string(walk.bound) + " (was "
                                   + std::to_string(walk.was) + ")");
        }
        return failures;
    }

    // What a context keeps for the exact search stays bounded, whatever it
    // has planned: the reported walks, then walks right across the map.
    int checkKeptMemory(const char *wwaPath)
    {
        constexpr std::size_t kMostBytes = std::size_t{16} << 20;
        constexpr std::array<std::array<WwTile, 2>, 4> kAcross{ {
            { { { 34, 3211, 0 }, { 3360, 9408, 0 } } },
            { { { 2259, 6823, 0 }, { 3848, 7742, 0 } } },
            { { { 754, 2199, 0 }, { 2137, 3363, 1 } } },
            { { { 2992, 3358, 0 }, { 5532, 2380, 0 } } },
        } };
        const ww::format::ArtifactReader reader(wwaPath);
        ww::runtime::SearchContext context(reader);
        const ww::runtime::RouteSearch &search = context.assembler.exactSearch();
        std::size_t mostKept = 0;
        std::size_t mostTiles = 0;
        const auto planOne = [&](const WwTile &start, const WwTile &goal)
        {
            ww::runtime::Plan planned;
            context.assembler.assemble(start.x, start.y, start.plane, goal.x, goal.y, goal.plane, planned);
            mostKept = std::max(mostKept, search.scratchBytes());
            mostTiles = std::max(mostTiles, search.settledTiles());
            context.view.trimCache();
        };
        for (const ReportedWalk &walk : kReportedWalks)
        {
            planOne(walk.start, walk.goal);
        }
        for (const std::array<WwTile, 2> &walk : kAcross)
        {
            planOne(walk[0], walk[1]);
        }
        return report(mostTiles > 0 && mostKept <= kMostBytes, "memory kept between plans",
                      std::to_string(mostKept) + " bytes at most, after up to " + std::to_string(mostTiles)
                          + " tiles");
    }

    // With every teleport to try, a goal shut in by avoid areas once took
    // half a minute to refuse.
    int checkShutInGoalOnMap(const char *wwaPath, const char *teleportDir)
    {
        constexpr double kMostSeconds = 5.0;
        CHandles h(wwaPath, teleportDir);
        if (h.pool == nullptr)
        {
            return report(false, "open artifact", ww_last_error());
        }
        Query q{ WwTile{ 3222, 3218, 0 }, WwTile{ 3246, 3404, 0 } };
        const std::array<WwArea, 4> moat = moatRound(q.goal);
        q.avoid = moat;
        const auto begun = std::chrono::steady_clock::now();
        const Planned p = plan(h, q);
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - begun).count();
        return report(p.status == WW_ERR_NOT_FOUND && seconds < kMostSeconds, "shut-in goal, refused soon",
                      describe(p) + " in " + std::to_string(seconds) + " s");
    }
}

int runRouteChoiceTests(const char *wwaPath, const char *teleportDir)
{
    std::printf("routes: the cheapest route the map allows\n");
    int failures = 0;
    try
    {
        failures += checkLongLeg();
        failures += checkTwoArrivals();
        failures += checkFoldedCorridor();
        failures += checkFreeToPlay();
        failures += checkWilderness();
        failures += checkCutLeg();
        failures += checkTeleportIn();
        failures += checkSameAreaCrossing();
        failures += checkInstance();
        failures += checkTileCap();
        failures += checkTileCapWithoutPlan();
        failures += checkShutInGoal();
        failures += checkGaveUpText();
        failures += runRouteAgreementTests();
        if (wwaPath != nullptr)
        {
            failures += checkReportedWalks(wwaPath, teleportDir);
            failures += checkShutInGoalOnMap(wwaPath, teleportDir);
            failures += checkKeptMemory(wwaPath);
        }
        else
        {
            std::printf("  routes: artifact SKIP (pass one to check the reported walks)\n");
        }
    }
    catch (const std::exception &e)
    {
        std::printf("  routes: FAIL threw: %s\n", e.what());
        ++failures;
    }
    std::printf("routes: %d check(s) failed\n", failures);
    return failures == 0 ? 0 : 1;
}
