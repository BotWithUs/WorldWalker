#include "cli/AvoidTests.h"

#include "c_api/worldwalker_c.h"
#include "runtime/BoatWater.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace
{
    // Walk-only planning: every teleport category off, so a route is the
    // baked graph's and a box on the ground is the only thing in its way.
    constexpr std::uint32_t kNoTeleports = (1u << WW_MOVE_TELEPORTS) | (1u << WW_MOVE_LODESTONES)
        | (1u << WW_MOVE_FAIRY_RINGS) | (1u << WW_MOVE_SPIRIT_TREES) | (1u << WW_MOVE_GLIDERS)
        | (1u << WW_MOVE_CHARTERS) | (1u << WW_MOVE_MAGIC_CARPETS) | (1u << WW_MOVE_OTHER_CHAINS);

    // Lodestones only: spell and item teleports off, so a long trip lands on
    // the lodestone nearest the goal.
    constexpr std::uint32_t kLodestonesOnly = 1u << WW_MOVE_TELEPORTS;

    constexpr WwTile kLumbridge{ 3222, 3218, 0 };
    constexpr WwTile kVarrockSquare{ 3212, 3428, 0 };
    constexpr WwTile kLumbridgeBank{ 3208, 3220, 2 };  // castle top floor, up either staircase
    constexpr WwTile kBurthorpe{ 2899, 3544, 0 };

    // At most this many crossings are boxed one at a time in the sweep.
    constexpr std::size_t kMaxBoxedCrossings = 12;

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

    // A query's outcome, copied out of the C ABI's buffer, plus its links.
    struct Planned
    {
        ww_result                status{WW_ERR_INTERNAL};
        std::vector<WwStep>      steps;
        float                    cost{0.0f};
        bool                     isPathZeroed{false};
        std::string              error;
        ww_result                linkStatus{WW_ERR_INTERNAL};
        std::vector<WwRouteLink> links;
    };

    Planned plan(CHandles &h, const WwTile &start, const WwTile &goal, const WwPlanOptions *options)
    {
        WwPath path{};
        Planned out;
        out.status = ww_query_opts(h.artifact, h.pool, start, WwGoal{ goal.x, goal.y, goal.plane, 0 },
                                   nullptr, nullptr, options, &path);
        out.error = out.status == WW_OK ? std::string() : std::string(ww_last_error());
        out.isPathZeroed = path.steps == nullptr && path.stepCount == 0 && path.cost == 0.0f;
        out.steps.assign(path.steps, path.steps + path.stepCount);
        out.cost = path.cost;
        WwRouteLink *links = nullptr;
        std::size_t linkCount = 0;
        out.linkStatus = ww_path_links(h.artifact, &path, &links, &linkCount);
        if (links != nullptr)
        {
            out.links.assign(links, links + linkCount);
        }
        ww_free(links);
        ww_path_free(&path);
        return out;
    }

    WwPlanOptions avoiding(std::span<const WwArea> areas, std::uint32_t disabledMoves)
    {
        WwPlanOptions o{};
        o.structSize = sizeof(WwPlanOptions);
        o.disabledMoves = disabledMoves;
        o.avoidAreas = areas.empty() ? nullptr : areas.data();
        o.avoidAreaCount = areas.size();
        return o;
    }

    WwArea boxAround(const WwTile &centre, std::int32_t radius)
    {
        return WwArea{ centre.plane, centre.x - radius, centre.y - radius, centre.x + radius,
                       centre.y + radius };
    }

    bool isIn(const WwArea &a, const WwTile &t)
    {
        const bool isOnPlane = a.plane == WW_AREA_ALL_PLANES || a.plane == t.plane;
        return isOnPlane && t.x >= a.minX && t.x <= a.maxX && t.y >= a.minY && t.y <= a.maxY;
    }

    bool isInAny(std::span<const WwArea> areas, const WwTile &t)
    {
        return std::any_of(areas.begin(), areas.end(), [&](const WwArea &a) { return isIn(a, t); });
    }

    WwTile tileOf(const WwStep &s)
    {
        return WwTile{ s.targetX, s.targetY, static_cast<std::int32_t>(s.plane) };
    }

    // Whether the straight line a -> b (on one plane, Chebyshev steps, both
    // ends included) touches a box: what a walk click from a to b could cut.
    bool isLineInAny(std::span<const WwArea> areas, const WwTile &a, const WwTile &b)
    {
        const std::int32_t len = std::max(std::abs(b.x - a.x), std::abs(b.y - a.y));
        for (std::int32_t i = 0; i <= len; ++i)
        {
            const std::int32_t x = len == 0 ? a.x : a.x + (b.x - a.x) * i / len;
            const std::int32_t y = len == 0 ? a.y : a.y + (b.y - a.y) * i / len;
            if (isInAny(areas, WwTile{ x, y, a.plane }))
            {
                return true;
            }
        }
        return false;
    }

    // Everything of `p` that enters a box: a step target, the line walked to a
    // target from the previous one, or a transition's origin or landing.
    // Each is counted and the first is named in outWhy.
    int countEntries(CHandles &h, const Planned &p, const WwTile &start,
                     std::span<const WwArea> areas, std::string &outWhy)
    {
        int entries = 0;
        const auto note = [&](const std::string &why)
        {
            outWhy = entries++ == 0 ? why : outWhy;
        };
        WwTile prev = start;
        for (std::size_t i = 0; i < p.steps.size(); ++i)
        {
            const WwTile at = tileOf(p.steps[i]);
            if (isInAny(areas, at))
            {
                note("step " + std::to_string(i) + " target in a box");
            }
            if (prev.plane == at.plane && isLineInAny(areas, prev, at))
            {
                note("line to step " + std::to_string(i) + " crosses a box");
            }
            prev = at;
            if (p.steps[i].kind != WW_STEP_KIND_TRANSITION)
            {
                continue;
            }
            WwTransitionInfo info{};
            if (ww_transition_describe(h.artifact, p.steps[i].transitionIndex, &info) != WW_OK)
            {
                note("step " + std::to_string(i) + " transition not describable");
                continue;
            }
            const bool isOriginIn = info.origin != WW_TRANSITION_ORIGIN_GLOBAL && isInAny(areas, info.originTile);
            if (isOriginIn || isInAny(areas, info.destTile))
            {
                note("step " + std::to_string(i) + " transition starts or lands in a box");
            }
            prev = info.destTile;
        }
        return entries;
    }

    bool isSamePath(const Planned &a, const Planned &b)
    {
        return a.status == b.status && a.cost == b.cost && a.steps.size() == b.steps.size()
            && (a.steps.empty()
                || std::memcmp(a.steps.data(), b.steps.data(), a.steps.size() * sizeof(WwStep)) == 0);
    }

    bool usesTransition(const Planned &p, std::uint32_t transitionIndex)
    {
        return std::any_of(p.steps.begin(), p.steps.end(), [&](const WwStep &s)
                           { return s.kind == WW_STEP_KIND_TRANSITION && s.transitionIndex == transitionIndex; });
    }

    std::string tileText(const WwTile &t)
    {
        return "(" + std::to_string(t.x) + "," + std::to_string(t.y) + ",p" + std::to_string(t.plane) + ")";
    }

    int report(bool isPass, const std::string &line)
    {
        std::printf("  avoid: %s %s\n", isPass ? "PASS" : "FAIL", line.c_str());
        return isPass ? 0 : 1;
    }

    // The walk target nearest the middle of `p` that lies at least `clear`
    // tiles (Chebyshev) from both ends, on the start's plane.
    bool pickMidWalkTarget(const Planned &p, const WwTile &start, const WwTile &goal,
                           std::int32_t clear, WwTile &outTile)
    {
        const std::size_t mid = p.steps.size() / 2;
        for (std::size_t off = 0; off <= mid; ++off)
        {
            for (const std::size_t i : { mid - off, mid + off })
            {
                if (i >= p.steps.size() || p.steps[i].kind != WW_STEP_KIND_WALK)
                {
                    continue;
                }
                const WwTile t = tileOf(p.steps[i]);
                const auto far = [&](const WwTile &e)
                { return std::max(std::abs(t.x - e.x), std::abs(t.y - e.y)) >= clear; };
                if (t.plane == start.plane && far(start) && far(goal))
                {
                    outTile = t;
                    return true;
                }
            }
        }
        return false;
    }

    // A: a box on the middle of a long walk. Failure: no route, any entry
    // into the box, the same path as without it, or a cheaper one.
    int testDetour(CHandles &h)
    {
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const Planned base = plan(h, kLumbridge, kVarrockSquare, &none);
        WwTile mid{};
        if (base.status != WW_OK || !pickMidWalkTarget(base, kLumbridge, kVarrockSquare, 20, mid))
        {
            return report(false, "detour: no baseline Lumbridge->Varrock walk (status "
                                     + std::to_string(base.status) + " " + base.error + ")");
        }
        const WwArea box[] = { boxAround(mid, 4) };
        const WwPlanOptions opts = avoiding(box, kNoTeleports);
        const Planned avoided = plan(h, kLumbridge, kVarrockSquare, &opts);
        std::string why;
        const int baseEntries = countEntries(h, base, kLumbridge, box, why);
        why.clear();
        const int entries = countEntries(h, avoided, kLumbridge, box, why);
        const bool isPass = baseEntries > 0 && avoided.status == WW_OK && entries == 0
            && !isSamePath(base, avoided) && avoided.cost >= base.cost;
        return report(isPass, "detour: Lumbridge->Varrock, 9x9 box at " + tileText(mid)
                                  + ": baseline entries=" + std::to_string(baseEntries)
                                  + " (expect > 0) status=" + std::to_string(avoided.status)
                                  + " (expect 0) entries=" + std::to_string(entries) + " (expect 0) "
                                  + why + " cost " + std::to_string(base.cost) + " -> "
                                  + std::to_string(avoided.cost));
    }

    // B: each local crossing the castle-bank route takes, boxed one at a
    // time (its origin tile, every plane). Failure: a refusal other than no
    // route, the boxed crossing still used, or any entry into the box; or no
    // crossing to box at all (the test would have tested nothing).
    int testBoxedCrossings(CHandles &h)
    {
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const Planned base = plan(h, kLumbridge, kLumbridgeBank, &none);
        int failures = 0;
        std::size_t boxed = 0;
        int detours = 0;
        for (const WwStep &s : base.steps)
        {
            WwTransitionInfo info{};
            const bool isLocal = s.kind == WW_STEP_KIND_TRANSITION
                && ww_transition_describe(h.artifact, s.transitionIndex, &info) == WW_OK
                && info.origin != WW_TRANSITION_ORIGIN_GLOBAL;
            if (!isLocal || boxed >= kMaxBoxedCrossings)
            {
                continue;
            }
            ++boxed;
            const WwArea box[] = { WwArea{ WW_AREA_ALL_PLANES, info.originTile.x, info.originTile.y,
                                           info.originTile.x, info.originTile.y } };
            const WwPlanOptions opts = avoiding(box, kNoTeleports);
            const Planned p = plan(h, kLumbridge, kLumbridgeBank, &opts);
            std::string why;
            const int entries = p.status == WW_OK ? countEntries(h, p, kLumbridge, box, why) : 0;
            const bool isPass = (p.status == WW_OK && entries == 0 && !usesTransition(p, s.transitionIndex))
                || p.status == WW_ERR_NOT_FOUND;
            detours += p.status == WW_OK ? 1 : 0;
            failures += report(isPass, "crossing " + std::to_string(s.transitionIndex) + " origin "
                                           + tileText(info.originTile) + " boxed: status="
                                           + std::to_string(p.status) + " (expect 0 or 2) entries="
                                           + std::to_string(entries) + " (expect 0) " + why);
        }
        failures += report(boxed > 0 && detours > 0,
                           "crossings boxed=" + std::to_string(boxed) + " (expect > 0), detoured="
                               + std::to_string(detours) + " (expect > 0: the castle has two staircases)");
        return failures;
    }

    // The ring of boxes two tiles thick at Chebyshev distance 6..7 round `g`,
    // on every plane. Any walk from outside to `g` must step on it.
    std::vector<WwArea> ringAround(const WwTile &g)
    {
        return {
            WwArea{ WW_AREA_ALL_PLANES, g.x - 7, g.y + 6, g.x + 7, g.y + 7 },
            WwArea{ WW_AREA_ALL_PLANES, g.x - 7, g.y - 7, g.x + 7, g.y - 6 },
            WwArea{ WW_AREA_ALL_PLANES, g.x - 7, g.y - 5, g.x - 6, g.y + 5 },
            WwArea{ WW_AREA_ALL_PLANES, g.x + 6, g.y - 5, g.x + 7, g.y + 5 },
        };
    }

    // C: no route outside the boxes. Failure: a route (it could only cross
    // the ring), a status other than NOT_FOUND, a non-zeroed path, no error
    // text, or no route even without the ring (then the ring proved nothing).
    int testNoRoute(CHandles &h)
    {
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const Planned base = plan(h, kLumbridge, kVarrockSquare, &none);
        const std::vector<WwArea> ring = ringAround(kVarrockSquare);
        const WwPlanOptions opts = avoiding(ring, kNoTeleports);
        const Planned p = plan(h, kLumbridge, kVarrockSquare, &opts);
        const bool isPass = base.status == WW_OK && p.status == WW_ERR_NOT_FOUND && p.isPathZeroed
            && !p.error.empty();
        return report(isPass, "no route: Varrock square ringed: without ring status="
                                  + std::to_string(base.status) + " (expect 0) with ring status="
                                  + std::to_string(p.status) + " (expect 2) zeroed="
                                  + std::to_string(p.isPathZeroed) + " \"" + p.error + "\"");
    }

    // G: a box holding the start, or the goal, is lifted. Failure: any path
    // other than the unboxed one.
    int testEndpointsExempt(CHandles &h)
    {
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const Planned base = plan(h, kLumbridge, kVarrockSquare, &none);
        const WwArea onStart[] = { boxAround(kLumbridge, 3) };
        const WwArea onGoal[] = { boxAround(kVarrockSquare, 3) };
        const WwPlanOptions startOpts = avoiding(onStart, kNoTeleports);
        const WwPlanOptions goalOpts = avoiding(onGoal, kNoTeleports);
        const Planned fromBox = plan(h, kLumbridge, kVarrockSquare, &startOpts);
        const Planned toBox = plan(h, kLumbridge, kVarrockSquare, &goalOpts);
        const bool isPass = base.status == WW_OK && isSamePath(base, fromBox) && isSamePath(base, toBox);
        return report(isPass, "endpoints exempt: box on start same=" + std::to_string(isSamePath(base, fromBox))
                                  + " box on goal same=" + std::to_string(isSamePath(base, toBox))
                                  + " (expect 1 1)");
    }

    // One malformed-options refusal. Failure: anything but WW_ERR_INVALID
    // with a zeroed path and an error.
    int expectRefused(CHandles &h, const char *label, const WwPlanOptions &o)
    {
        const Planned p = plan(h, kLumbridge, kVarrockSquare, &o);
        const bool isPass = p.status == WW_ERR_INVALID && p.isPathZeroed && !p.error.empty();
        return report(isPass, std::string("refused: ") + label + " status=" + std::to_string(p.status)
                                  + " (expect 1) \"" + p.error + "\"");
    }

    // F: the V1 size reads no avoid field; malformed V2 options are refused.
    int testOptionsAbi(CHandles &h)
    {
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const Planned base = plan(h, kLumbridge, kVarrockSquare, &none);
        const std::vector<WwArea> ring = ringAround(kVarrockSquare);
        WwPlanOptions v1 = avoiding(ring, kNoTeleports);
        v1.structSize = WW_PLAN_OPTIONS_SIZE_V1;  // an old caller: the ring past its struct is not its
        const Planned old = plan(h, kLumbridge, kVarrockSquare, &v1);
        int failures = report(isSamePath(base, old) && base.status == WW_OK,
                              "V1 structSize ignores the avoid fields: same path="
                                  + std::to_string(isSamePath(base, old)) + " (expect 1)");
        WwPlanOptions o = avoiding(ring, kNoTeleports);
        o.structSize = 40;
        failures += expectRefused(h, "structSize 40", o);
        o = avoiding({}, kNoTeleports);
        o.avoidAreaCount = 1;
        failures += expectRefused(h, "NULL avoidAreas with a count", o);
        const WwArea badPlane[] = { WwArea{ 4, 0, 0, 1, 1 } };
        failures += expectRefused(h, "plane 4", avoiding(badPlane, kNoTeleports));
        const WwArea inverted[] = { WwArea{ 0, 10, 0, 9, 1 } };
        failures += expectRefused(h, "minX > maxX", avoiding(inverted, kNoTeleports));
        const std::vector<WwArea> tooMany(WW_MAX_AVOID_AREAS + 1, WwArea{ 0, 0, 0, 0, 0 });
        failures += expectRefused(h, "WW_MAX_AVOID_AREAS + 1 areas", avoiding(tooMany, kNoTeleports));
        return failures;
    }

    // Whether `p`'s links are exactly its Transition steps, in order, each
    // landing where ww_transition_describe says and named only when
    // runtime-loaded.
    bool areLinksConsistent(CHandles &h, const Planned &p, std::string &outWhy)
    {
        std::size_t next = 0;
        for (std::size_t i = 0; i < p.steps.size(); ++i)
        {
            if (p.steps[i].kind != WW_STEP_KIND_TRANSITION)
            {
                continue;
            }
            WwTransitionInfo info{};
            const bool isDescribed = ww_transition_describe(h.artifact, p.steps[i].transitionIndex, &info) == WW_OK;
            if (next >= p.links.size() || !isDescribed)
            {
                outWhy = "missing link for step " + std::to_string(i);
                return false;
            }
            const WwRouteLink &l = p.links[next++];
            const bool isNamed = l.name[0] != '\0';
            const bool isMatch = l.stepIndex == i && l.transitionIndex == p.steps[i].transitionIndex
                && l.kind == info.kind && l.origin == info.origin
                && std::memcmp(&l.toTile, &info.destTile, sizeof(WwTile)) == 0
                && l.fromTile.x == p.steps[i].targetX && l.fromTile.y == p.steps[i].targetY
                && l.fromTile.plane == static_cast<std::int32_t>(p.steps[i].plane)
                && isNamed == (info.isRuntimeLoaded != 0);
            if (!isMatch)
            {
                outWhy = "link " + std::to_string(next - 1) + " does not match step " + std::to_string(i);
                return false;
            }
        }
        outWhy = next == p.links.size() ? "" : "extra links";
        return p.linkStatus == WW_OK && next == p.links.size();
    }

    // D: links on a baked-stairs route and a lodestone route. Failure: a
    // link list that is not the Transition steps; a stairs link with a name;
    // no "Burthorpe" lodestone cast from the start on the lodestone route.
    int testRouteLinks(CHandles &h, bool hasTeleports)
    {
        const WwPlanOptions walk = avoiding({}, kNoTeleports);
        const Planned stairs = plan(h, kLumbridge, kLumbridgeBank, &walk);
        std::string why;
        int failures = report(stairs.status == WW_OK && !stairs.links.empty() && areLinksConsistent(h, stairs, why),
                              "links: castle bank route links=" + std::to_string(stairs.links.size())
                                  + " (expect > 0, all baked, unnamed) " + why);
        if (!hasTeleports)
        {
            std::printf("  avoid: SKIP links: lodestone route (no teleport dir)\n");
            return failures;
        }
        const WwPlanOptions lodes = avoiding({}, kLodestonesOnly);
        const Planned trip = plan(h, kLumbridge, kBurthorpe, &lodes);
        const auto isBurthorpe = [](const WwRouteLink &l)
        {
            return l.kind == WW_TRANSITION_KIND_LODESTONE && l.origin == WW_TRANSITION_ORIGIN_GLOBAL
                && std::strcmp(l.name, "Burthorpe") == 0 && l.fromTile.x == kLumbridge.x
                && l.fromTile.y == kLumbridge.y && l.fromTile.plane == kLumbridge.plane;
        };
        const bool hasBurthorpe = std::any_of(trip.links.begin(), trip.links.end(), isBurthorpe);
        failures += report(trip.status == WW_OK && hasBurthorpe && areLinksConsistent(h, trip, why),
                           "links: Lumbridge->Burthorpe first link \""
                               + std::string(trip.links.empty() ? "" : trip.links.front().name)
                               + "\" kind=" + std::to_string(trip.links.empty() ? -1 : trip.links.front().kind)
                               + " (expect a Burthorpe lodestone cast at the start) " + why);
        return failures;
    }

    // E: a box over the Burthorpe lodestone's landing, the goal outside it.
    // Failure: the route still lands in the box, any entry into it, or a
    // baseline that never landed there (the box would prove nothing).
    int testTeleportLandingAvoided(CHandles &h, bool hasTeleports)
    {
        if (!hasTeleports)
        {
            std::printf("  avoid: SKIP teleport landing (no teleport dir)\n");
            return 0;
        }
        const WwTile goal{ kBurthorpe.x + 14, kBurthorpe.y - 12, 0 };
        const WwPlanOptions lodes = avoiding({}, kLodestonesOnly);
        const Planned base = plan(h, kLumbridge, goal, &lodes);
        const auto landing = std::find_if(base.links.begin(), base.links.end(), [](const WwRouteLink &l)
                                          { return l.kind == WW_TRANSITION_KIND_LODESTONE; });
        if (base.status != WW_OK || landing == base.links.end())
        {
            return report(false, "teleport landing: no lodestone in the baseline to " + tileText(goal)
                                     + " (status " + std::to_string(base.status) + ")");
        }
        const WwArea box[] = { boxAround(landing->toTile, 3) };
        const WwPlanOptions opts = avoiding(box, kLodestonesOnly);
        const Planned p = plan(h, kLumbridge, goal, &opts);
        std::string why;
        const int entries = p.status == WW_OK ? countEntries(h, p, kLumbridge, box, why) : 0;
        const bool isPass = (p.status == WW_OK || p.status == WW_ERR_NOT_FOUND) && entries == 0
            && !isIn(box[0], goal);
        const std::string used = p.links.empty() ? std::string("none") : std::string(p.links.front().name);
        return report(isPass, "teleport landing: \"" + std::string(landing->name) + "\" lands "
                                  + tileText(landing->toTile) + ", boxed: status=" + std::to_string(p.status)
                                  + " entries=" + std::to_string(entries) + " (expect 0) first link now \""
                                  + used + "\" " + why);
    }

    // ww_path_links' own refusals. Failure: anything but the documented code.
    int testLinksAbi(CHandles &h)
    {
        WwRouteLink sentinel{};
        WwRouteLink *links = &sentinel;  // must come back NULL
        std::size_t count = 7;
        WwPath empty{};
        const ww_result emptyStatus = ww_path_links(h.artifact, &empty, &links, &count);
        int failures = report(emptyStatus == WW_OK && links == nullptr && count == 0,
                              "links: empty path -> WW_OK, NULL, 0");
        WwStep stale{ WW_STEP_KIND_TRANSITION, 0, 0, 0, 0, UINT32_MAX - 1u };
        WwPath bad{ &stale, 1, 0.0f, 0 };
        const ww_result staleStatus = ww_path_links(h.artifact, &bad, &links, &count);
        failures += report(staleStatus == WW_ERR_NOT_FOUND && links == nullptr && count == 0,
                           "links: out-of-range index -> WW_ERR_NOT_FOUND (" + std::to_string(staleStatus) + ")");
        WwPath noSteps{ nullptr, 2, 0.0f, 0 };
        failures += report(ww_path_links(h.artifact, &noSteps, &links, &count) == WW_ERR_INVALID,
                           "links: NULL steps with a count -> WW_ERR_INVALID");
        failures += report(ww_path_links(nullptr, &empty, &links, &count) == WW_ERR_INVALID,
                           "links: NULL artifact -> WW_ERR_INVALID");
        return failures;
    }

    // Where a route from `start` ends: its last walk target, or the landing of
    // the transition it finishes with.
    WwTile endOf(CHandles &h, const Planned &p, const WwTile &start)
    {
        if (p.steps.empty())
        {
            return start;
        }
        WwTransitionInfo info{};
        const WwStep &last = p.steps.back();
        const bool isLanding = last.kind == WW_STEP_KIND_TRANSITION
            && ww_transition_describe(h.artifact, last.transitionIndex, &info) == WW_OK;
        return isLanding ? info.destTile : tileOf(last);
    }

    WwArea onlyTile(const WwTile &t)
    {
        return WwArea{ t.plane, t.x, t.y, t.x, t.y };
    }

    // One goal the planner moves to a stand tile beside it, with that tile
    // avoided. Failure: a baseline that does not end beside the goal (nothing
    // was moved), no route, any entry into the area, or an end more than 3
    // tiles from the goal.
    int expectOtherSide(CHandles &h, const char *label, const WwTile &start, const WwTile &goal,
                        std::uint32_t disabledMoves)
    {
        const WwPlanOptions none = avoiding({}, disabledMoves);
        const Planned base = plan(h, start, goal, &none);
        const WwTile stand = endOf(h, base, start);
        const bool isMoved = base.status == WW_OK && !isIn(onlyTile(goal), stand);
        const WwArea box[] = { onlyTile(stand) };
        const WwPlanOptions opts = avoiding(box, disabledMoves);
        const Planned p = plan(h, start, goal, &opts);
        const WwTile end = endOf(h, p, start);
        std::string why;
        const int entries = p.status == WW_OK ? countEntries(h, p, start, box, why) : 0;
        const bool isNear = std::max(std::abs(end.x - goal.x), std::abs(end.y - goal.y)) <= 3;
        const bool isPass = isMoved && p.status == WW_OK && entries == 0 && !isIn(box[0], end) && isNear;
        return report(isPass, std::string("stand tile avoided: ") + label + " goal " + tileText(goal)
                                  + " ends on " + tileText(stand) + ", with that tile avoided on "
                                  + tileText(end) + ": status=" + std::to_string(p.status)
                                  + " (expect 0) entries=" + std::to_string(entries) + " (expect 0) " + why);
    }

    // Every tile a route to the Lumbridge lodestone could end on is avoided,
    // the lodestone's own tile is not. Failure: anything but a clear no route.
    // Then one area over all of it, the goal's tile included: the caller put
    // the goal inside, so it is lifted. Failure: any path but the unboxed one.
    int testAllSidesAvoided(CHandles &h, const WwTile &goal)
    {
        const WwArea ring[] = {
            WwArea{ 0, goal.x - 3, goal.y + 1, goal.x + 3, goal.y + 3 },
            WwArea{ 0, goal.x - 3, goal.y - 3, goal.x + 3, goal.y - 1 },
            WwArea{ 0, goal.x - 3, goal.y, goal.x - 1, goal.y },
            WwArea{ 0, goal.x + 1, goal.y, goal.x + 3, goal.y },
        };
        const WwPlanOptions ringed = avoiding(ring, kNoTeleports);
        const Planned p = plan(h, kLumbridge, goal, &ringed);
        int failures = report(p.status == WW_ERR_NOT_FOUND && p.isPathZeroed && !p.error.empty(),
                              "stand tile avoided: every side of " + tileText(goal) + ": status="
                                  + std::to_string(p.status) + " (expect 2) \"" + p.error + "\"");
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const WwArea over[] = { boxAround(goal, 3) };
        const WwPlanOptions inside = avoiding(over, kNoTeleports);
        const Planned base = plan(h, kLumbridge, goal, &none);
        const Planned lifted = plan(h, kLumbridge, goal, &inside);
        failures += report(base.status == WW_OK && isSamePath(base, lifted),
                           "stand tile avoided: the goal itself inside the area: same path="
                               + std::to_string(isSamePath(base, lifted)) + " (expect 1)");
        return failures;
    }

    // The Wilderness rule goes by the stand tile, not the goal asked for, and
    // the avoid areas must not disturb it. (3136,9925) is solid rock just
    // outside the Wilderness whose stand tile is inside it: refused, were the
    // rule to go by the goal. (2976,3521) is the ditch, inside, with its stand
    // tile outside. Failure: no route, an end on the other side of the line,
    // or a path an area nowhere near it changes.
    int testWildernessBesideAvoid(CHandles &h)
    {
        const WwArea faraway[] = { boxAround(kLumbridge, 2) };
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const WwPlanOptions opts = avoiding(faraway, kNoTeleports);
        const WwTile rock{ 3136, 9925, 0 };
        const WwTile ditch{ 2976, 3521, 0 };
        int failures = 0;
        for (const WwTile &goal : { rock, ditch })
        {
            const Planned base = plan(h, kVarrockSquare, goal, &none);
            const Planned p = plan(h, kVarrockSquare, goal, &opts);
            const WwTile end = endOf(h, base, kVarrockSquare);
            const bool isExpectedSide = goal.x == rock.x ? end.x <= 3135 : end.y <= 3520;
            failures += report(base.status == WW_OK && isExpectedSide && isSamePath(base, p),
                               "Wilderness: goal " + tileText(goal) + " ends on " + tileText(end)
                                   + " status=" + std::to_string(base.status)
                                   + " (expect 0), same path with a far area="
                                   + std::to_string(isSamePath(base, p)) + " (expect 1)");
        }
        return failures;
    }

    // H: a goal or a start the planner moves to a tile beside it. The area
    // over that tile is the caller's and still holds: only an area over the
    // goal or start the caller gave is lifted.
    int testStandTiles(CHandles &h, bool hasTeleports)
    {
        const WwTile lodestone{ 3233, 3222, 0 };       // solid, open on every side
        const WwTile banker{ 2614, 3330, 0 };          // stands in a sealed pocket behind the booths
        const WwTile ardougne{ 2662, 3305, 0 };
        const WwTile seers{ 2725, 3485, 0 };
        const WwTile counter{ 2722, 3494, 0 };         // the tiles across it are in a closed room
        const WwTile unbaked{ 100, 100, 0 };           // no map there: only a teleport leaves it
        int failures = expectOtherSide(h, "blocked", kLumbridge, lodestone, kNoTeleports);
        failures += expectOtherSide(h, "sealed pocket", ardougne, banker, kNoTeleports);
        failures += expectOtherSide(h, "counter", seers, counter, kNoTeleports);
        if (hasTeleports)
        {
            failures += expectOtherSide(h, "teleport out", unbaked, lodestone, 0u);
        }
        failures += testAllSidesAvoided(h, lodestone);

        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const Planned base = plan(h, lodestone, kVarrockSquare, &none);
        const WwTile first = base.steps.empty() ? lodestone : tileOf(base.steps.front());
        const WwArea box[] = { onlyTile(first) };
        const WwPlanOptions opts = avoiding(box, kNoTeleports);
        const Planned p = plan(h, lodestone, kVarrockSquare, &opts);
        std::string why;
        const int entries = countEntries(h, p, lodestone, box, why);
        failures += report(base.status == WW_OK && p.status == WW_OK && entries == 0,
                           "stand tile avoided: start on " + tileText(lodestone) + " steps off onto "
                               + tileText(first) + ", with that tile avoided: status="
                               + std::to_string(p.status) + " (expect 0) entries="
                               + std::to_string(entries) + " (expect 0) " + why);
        return failures + testWildernessBesideAvoid(h);
    }

    // The four areas that cover every tile within `radius` of `centre` but the
    // tile itself.
    std::vector<WwArea> ringAround(const WwTile &centre, std::int32_t radius)
    {
        const WwTile &c = centre;
        return {
            WwArea{ c.plane, c.x - radius, c.y + 1, c.x + radius, c.y + radius },
            WwArea{ c.plane, c.x - radius, c.y - radius, c.x + radius, c.y - 1 },
            WwArea{ c.plane, c.x - radius, c.y, c.x - 1, c.y },
            WwArea{ c.plane, c.x + 1, c.y, c.x + radius, c.y },
        };
    }

    // One route rowed with `areas` avoided. Failure: an unboxed route that
    // misses the areas (they would prove nothing), no route, any entry into
    // an area, a step off the water, or an end more than `reach` tiles from
    // the goal.
    int expectRowedClear(CHandles &h, const std::string &label, const WwTile &start,
                         const WwTile &goal, std::span<const WwArea> areas, std::int32_t reach)
    {
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const WwPlanOptions opts = avoiding(areas, kNoTeleports);
        const Planned base = plan(h, start, goal, &none);
        const Planned p = plan(h, start, goal, &opts);
        std::string why;
        const int baseEntries = countEntries(h, base, start, areas, why);
        why.clear();
        const int entries = countEntries(h, p, start, areas, why);
        const bool isAfloat = std::all_of(p.steps.begin(), p.steps.end(), [](const WwStep &s)
                                          { return ww::runtime::boat_water::isWater(s.targetX, s.targetY, s.plane); });
        const WwTile end = endOf(h, p, start);
        const bool isNear = std::max(std::abs(end.x - goal.x), std::abs(end.y - goal.y)) <= reach;
        const bool isPass = base.status == WW_OK && baseEntries > 0 && p.status == WW_OK
            && !p.steps.empty() && entries == 0 && isAfloat && isNear;
        const WwTile first = p.steps.empty() ? start : tileOf(p.steps.front());
        return report(isPass, "rowing: " + label + ": unboxed entries=" + std::to_string(baseEntries)
                                  + " (expect > 0), boxed status=" + std::to_string(p.status)
                                  + " (expect 0) entries=" + std::to_string(entries)
                                  + " (expect 0) afloat=" + std::to_string(isAfloat) + " first "
                                  + tileText(first) + " ends " + tileText(end) + " " + why);
    }

    // A route the areas leave no water for. Failure: no unboxed route, or
    // anything but a clear no route with them.
    int expectNotRowed(CHandles &h, const std::string &label, const WwTile &start,
                       const WwTile &goal, std::span<const WwArea> areas)
    {
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const WwPlanOptions opts = avoiding(areas, kNoTeleports);
        const Planned base = plan(h, start, goal, &none);
        const Planned p = plan(h, start, goal, &opts);
        return report(base.status == WW_OK && p.status == WW_ERR_NOT_FOUND && p.isPathZeroed
                          && !p.error.empty(),
                      "rowing: " + label + ": unboxed status=" + std::to_string(base.status)
                          + " (expect 0), boxed status=" + std::to_string(p.status)
                          + " (expect 2) ends " + tileText(endOf(h, p, start)));
    }

    // An area that holds the start or the goal is lifted, and one nowhere near
    // the lake changes nothing. Failure: any path but the unboxed one.
    int expectSameRowed(CHandles &h, const std::string &label, const WwTile &start,
                        const WwTile &goal, const WwArea &area)
    {
        const WwArea areas[] = { area };
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const WwPlanOptions opts = avoiding(areas, kNoTeleports);
        const Planned base = plan(h, start, goal, &none);
        const Planned p = plan(h, start, goal, &opts);
        return report(base.status == WW_OK && isSamePath(base, p),
                      "rowing: " + label + ": same path=" + std::to_string(isSamePath(base, p))
                          + " (expect 1)");
    }

    // The tile a player ashore boards on, and the one a boat bound for a goal
    // ashore ends on: neither lies in an area, nor is cut off by one.
    int testBoardAndShore(CHandles &h, const WwTile &afloat)
    {
        const WwTile shed{ 1119, 1833, 1 };    // where the boat is rented, 17 tiles from the lake
        const WwTile spot{ 1007, 1892, 1 };    // afloat, out on the lake
        const WwTile inCity{ 1083, 1768, 1 };  // ashore, the shore 3 tiles off
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const Planned boarding = plan(h, shed, spot, &none);
        const WwTile board = boarding.steps.empty() ? shed : tileOf(boarding.steps.front());
        const WwTile shore = endOf(h, plan(h, afloat, inCity, &none), afloat);
        const WwArea overBoard[] = { onlyTile(board) };
        const WwArea overShore[] = { onlyTile(shore) };
        int failures = expectRowedClear(h, "nearest boarding tile avoided", shed, spot, overBoard, 0);
        failures += expectRowedClear(h, "nearest shore tile avoided", afloat, inCity, overShore, 32);
        failures += expectNotRowed(h, "every boarding tile avoided", shed, spot, ringAround(shed, 20));
        failures += expectNotRowed(h, "every shore tile avoided", afloat, inCity, ringAround(inCity, 32));

        // One area along x = 1101 shuts off the water nearest the shed, which
        // is in no area itself, and so does a ring round the shore tile.
        const WwArea offshore[] = { WwArea{ 1, 1101, 1837, 1101, 1847 } };
        failures += expectRowedClear(h, "nearest boarding tile cut off", shed, spot, offshore, 0);
        failures += expectRowedClear(h, "nearest shore tile cut off", afloat, inCity,
                                     ringAround(shore, 1), 32);
        return failures;
    }

    // A free-to-play account's trip that is no route without areas, because
    // the shore tile nearest the goal is off free-to-play land. An area may
    // take a route away or bend it, never add one. Failure: a member without a
    // route (the trip would prove nothing), or anything but a clear no route
    // for the free-to-play account, with the areas or without.
    int expectStillRefusedToFree(CHandles &h, const std::string &label, const WwTile &start,
                                 const WwTile &goal, const WwArea &area)
    {
        constexpr std::uint32_t kFree = kNoTeleports | WW_RESTRICT_FREE_TO_PLAY;
        const WwArea areas[] = { area };
        const WwPlanOptions member = avoiding(areas, kNoTeleports);
        const WwPlanOptions none = avoiding({}, kFree);
        const WwPlanOptions opts = avoiding(areas, kFree);
        const Planned rowed = plan(h, start, goal, &member);
        const Planned base = plan(h, start, goal, &none);
        const Planned p = plan(h, start, goal, &opts);
        const bool isPass = rowed.status == WW_OK && base.status == WW_ERR_NOT_FOUND
            && p.status == WW_ERR_NOT_FOUND && p.isPathZeroed && !p.error.empty();
        return report(isPass, "rowing: free-to-play, " + label + ": member status="
                                  + std::to_string(rowed.status) + " (expect 0), unboxed status="
                                  + std::to_string(base.status) + " (expect 2), boxed status="
                                  + std::to_string(p.status) + " (expect 2) ends "
                                  + tileText(endOf(h, p, start)));
    }

    int testRowingFreeToPlay(CHandles &h)
    {
        const WwTile afloat{ 1081, 1827, 1 };
        const WwTile ashore{ 1068, 1775, 1 };
        const WwPlanOptions none = avoiding({}, kNoTeleports);
        const WwTile shore = endOf(h, plan(h, afloat, ashore, &none), afloat);
        int failures = expectStillRefusedToFree(h, "area far away", afloat, ashore,
                                                boxAround(kLumbridge, 2));
        failures += expectStillRefusedToFree(h, "nearest shore tile avoided", afloat, ashore,
                                             onlyTile(shore));
        return failures;
    }

    // I: routes rowed over the lake keep out of the avoid areas as walks do.
    // One they stop is no route: the walking planner, which knows no lake,
    // would end it on the shore.
    int testRowing(CHandles &h)
    {
        const WwTile west{ 1023, 1882, 1 };
        const WwTile east{ 1039, 1882, 1 };
        const WwTile between{ 1031, 1882, 1 };
        const WwArea tile[] = { onlyTile(between) };
        const WwArea block[] = { boxAround(between, 3) };
        const WwArea strip[] = { WwArea{ 1, between.x, 1600, between.x, 2000 } };
        int failures = expectRowedClear(h, "one tile in the way", west, east, tile, 0);
        failures += expectRowedClear(h, "seven by seven in the way", west, east, block, 0);
        failures += expectNotRowed(h, "a strip across the lake", west, east, strip);
        failures += expectSameRowed(h, "area over the start", west, east, boxAround(west, 2));
        failures += expectSameRowed(h, "area over the goal", west, east, boxAround(east, 2));
        failures += expectSameRowed(h, "area far away", west, east, boxAround(kLumbridge, 2));
        failures += testBoardAndShore(h, west);

        // Two tiles off a shore the player can walk along, and boxed in.
        const WwTile ashore{ 1068, 1777, 1 };
        const WwTile offShore{ 1068, 1773, 1 };
        failures += expectNotRowed(h, "goal afloat boxed in beside land", ashore, offShore,
                                   ringAround(offShore, 1));
        return failures + testRowingFreeToPlay(h);
    }
}

int runAvoidTests(const char *wwaPath, const char *teleportDir)
{
    CHandles h(wwaPath, teleportDir);
    if (h.pool == nullptr)
    {
        std::printf("  avoid: could not open %s: %s\n", wwaPath, ww_last_error());
        return 1;
    }
    const bool hasTeleports = teleportDir != nullptr;
    int failures = testDetour(h);
    failures += testBoxedCrossings(h);
    failures += testNoRoute(h);
    failures += testEndpointsExempt(h);
    failures += testOptionsAbi(h);
    failures += testRouteLinks(h, hasTeleports);
    failures += testTeleportLandingAvoided(h, hasTeleports);
    failures += testLinksAbi(h);
    failures += testStandTiles(h, hasTeleports);
    failures += testRowing(h);
    std::printf("avoid: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
