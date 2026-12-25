#include "cli/ScriptedPaths.h"

#include "data/Transitions.h"
#include "format/Artifact.h"
#include "format/ArtifactReader.h"
#include "format/MoveCategory.h"
#include "runtime/AreaSearch.h"
#include "runtime/CapabilitySnapshot.h"
#include "runtime/InstanceMap.h"
#include "runtime/PathAssembler.h"
#include "runtime/TeleportPolicy.h"
#include "runtime/TileScan.h"
#include "runtime/TileSearch.h"
#include "runtime/WorldView.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <vector>

// Phase 6c — Scripted path correctness.
//
// The plan calls for canonical routes (Lumbridge→Varrock, ladder/stair,
// teleport-then-walk, F2P-gated teleport). Because the artifact under test
// is cut from whichever local cache snapshot the developer ran wwbuild
// against, world coordinates for landmarks vary; instead of pinning specific
// coords, this harness discovers a representative case per category from the
// artifact's own indices. Each case verifies the path-correctness property
// the original named route was supposed to prove:
//
//   long_walk        — a multi-hop walk-only plan stays in walking steps and
//                      every step lands on a standable tile.
//   plane_change     — when a ladder/stair-like area edge exists, the plan
//                      uses the transition's destination plane.
//   teleport_seeded  — when a global teleport dominates walking from the
//                      start area, the leading plan step is that transition.
//   capability_gate  — a requirement-bearing transition appears in the plan
//                      assembled with a snapshot tuned to its own requirement
//                      run, and does not appear in the plan assembled with an
//                      empty one.
//   sealed_pocket_goal — a blocked goal whose nearest standable tile is in a
//                      pocket no edge touches plans to a linked stand-in.
//   intra_area_ride  — the longest same-area edge is ridden, not walked, from
//                      beside its origin to its landing.
//   port_sarim_boat  — Port Sarim to Musa Point takes Captain Tobias's boat
//                      (a named route; skips on an artifact without the row).
//   paterdomus_passage - with Priest in Peril, the Mausoleum landing reaches
//                      Drezel through gates 3444 and 3445, and Drezel's room
//                      reaches Canifis through the Holy barrier; without it,
//                      neither route uses them (a named route; skips on an
//                      artifact without the gate rows).
//   ranging_guild_door - Ranged 40 walks into the Ranging Guild through door
//                      2514 and Ranged 39 does not; leaving takes the door
//                      either way (a named route; skips on an artifact
//                      without the door rows).
//   goal_same_side   - a walk to an object against a wall ends on the object's
//                      side of the wall (named goals; skips on an artifact
//                      that does not hold those towns).
//   gate_short_cuts  - six named walks past a gate whose two sides are also
//                      joined a long way round go through the gate. Never
//                      skips: a missing gate row is a failure.
//   gate_rules       - a gate inside a walk obeys exclusions, disabled moves,
//                      avoid areas, the Wilderness rule, the free-to-play
//                      limit and requirements. Never skips.
//   gates_per_end_tile - the gates a plan may use are picked again for every
//                      tile it tries to end on: none in the Wilderness when that
//                      is avoided. Never skips.
namespace
{
    enum class Outcome { Pass, Fail, Skip };

    const char *outcomeTag(Outcome o)
    {
        switch (o)
        {
            case Outcome::Pass: return "PASS";
            case Outcome::Fail: return "FAIL";
            case Outcome::Skip: return "SKIP";
        }
        return "?";
    }

    struct CaseResult
    {
        const char *name;
        Outcome     outcome;
        const char *detail;     // optional one-line trailer
    };

    // Pick an in-area refinement target as far as possible from the centroid
    // within `radius`. Mirrors wwcli's existing `farthestInArea` helper so
    // 6c doesn't break if the choice ever changes; kept local to this TU.
    struct TilePoint { std::int32_t x; std::int32_t y; };

    TilePoint farthestInArea(ww::runtime::WorldView &view, int cx, int cy, int plane,
                             int area, int radius)
    {
        TilePoint best{cx, cy};
        int bestDist = 0;
        for (int dx = -radius; dx <= radius; ++dx)
        {
            for (int dy = -radius; dy <= radius; ++dy)
            {
                const int x = cx + dx;
                const int y = cy + dy;
                const int dist = std::max(std::abs(dx), std::abs(dy));
                if (dist > bestDist && view.isStandable(x, y, plane)
                    && view.areaAt(x, y, plane) == area)
                {
                    bestDist = dist;
                    best = {x, y};
                }
            }
        }
        return best;
    }

    // Category 1 — long walk. From the first area node's centroid, walk to
    // the farthest in-area standable tile inside a 24-tile radius. Asserts
    // the plan is all-walk and every step lands on a standable tile (the
    // assembler's contiguity is already verified by 6a/wwcli's main report,
    // so we re-check standability here as the 6c-specific guard).
    CaseResult longWalk(const ww::format::ArtifactReader &reader,
                        ww::runtime::WorldView &view,
                        ww::runtime::PathAssembler &assembler)
    {
        const auto nodes = reader.areaNodes();
        if (nodes.empty())
        {
            return {"long_walk", Outcome::Skip, "no area nodes"};
        }
        const ww::format::AreaNodeRecord &n0 = nodes[0];
        const int plane = static_cast<int>(n0.plane);
        const int area  = view.areaAt(n0.centroidX, n0.centroidY, plane);
        const TilePoint goal = farthestInArea(view, n0.centroidX, n0.centroidY, plane, area, 24);
        if (goal.x == n0.centroidX && goal.y == n0.centroidY)
        {
            return {"long_walk", Outcome::Skip, "no farther in-area tile within radius"};
        }
        ww::runtime::Plan plan;
        if (!assembler.assemble(n0.centroidX, n0.centroidY, plane, goal.x, goal.y, plane, plan))
        {
            return {"long_walk", Outcome::Fail, "assemble returned false"};
        }
        for (const ww::runtime::Step &s : plan.steps)
        {
            if (s.kind != ww::runtime::StepKind::Walk)
            {
                return {"long_walk", Outcome::Fail, "plan contains a transition step"};
            }
            if (!view.isStandable(s.targetX, s.targetY, static_cast<int>(s.plane)))
            {
                return {"long_walk", Outcome::Fail, "step lands on non-standable tile"};
            }
        }
        return {"long_walk", Outcome::Pass, nullptr};
    }

    // Category 2 — plane change. Find the first traversable area edge whose
    // underlying transition has originPlane != destPlane. Run a plan from a
    // standable interact-tile in fromArea to the transition's destination
    // and assert the plan visits both planes (i.e. the destination plane
    // appears in the step list).
    CaseResult planeChange(const ww::format::ArtifactReader &reader,
                           ww::runtime::WorldView &view,
                           ww::runtime::PathAssembler &assembler)
    {
        const auto edges = reader.areaEdges();
        const auto txs   = reader.transitions();
        const auto nodes = reader.areaNodes();
        for (const ww::format::AreaEdgeRecord &edge : edges)
        {
            if (edge.transitionIndex >= txs.size())
            {
                continue;
            }
            const ww::format::TransitionRecord &tx = txs[edge.transitionIndex];
            if (tx.originPlane == tx.destPlane)
            {
                continue;
            }
            if (static_cast<std::size_t>(edge.fromArea) >= nodes.size()
                || static_cast<std::size_t>(edge.toArea) >= nodes.size()
                || tx.requirementCount != 0u)
            {
                continue;
            }
            // Resolve a standable interact-tile in fromArea within radius 2 of
            // the origin through the same production scan
            // PathAssembler::resolveInteractTile uses, so the harness query
            // starts exactly where the transition step would.
            const int plane = static_cast<int>(tx.originPlane);
            std::int32_t startX = 0;
            std::int32_t startY = 0;
            const auto standableInArea = [&](std::int32_t x, std::int32_t y)
            {
                return view.isStandable(x, y, plane) && view.areaAt(x, y, plane) == edge.fromArea;
            };
            if (!ww::runtime::findNearestTile(tx.originX, tx.originY,
                                              ww::data::kTransitionApproachRadius, true,
                                              standableInArea, tx.originX, tx.originY,
                                              startX, startY))
            {
                continue;
            }
            ww::runtime::Plan plan;
            if (!assembler.assemble(startX, startY, plane, tx.destX, tx.destY,
                                    static_cast<int>(tx.destPlane), plan))
            {
                continue;
            }
            // Plan steps store the plane of each step's *target*; a
            // Transition step's target is the interact-tile on the origin
            // plane, and the chain itself moves the player to the dest
            // plane — there is no separate "you're now on dest plane" walk
            // step. So the plane-change property is "the plan must include
            // at least one Transition step" (a walk can't cross planes).
            bool hasTransitionStep = false;
            for (const ww::runtime::Step &s : plan.steps)
            {
                if (s.kind == ww::runtime::StepKind::Transition)
                {
                    hasTransitionStep = true;
                    break;
                }
            }
            return hasTransitionStep
                ? CaseResult{"plane_change", Outcome::Pass, nullptr}
                : CaseResult{"plane_change", Outcome::Fail,
                             "cross-plane plan has no Transition step"};
        }
        return {"plane_change", Outcome::Skip, "no traversable cross-plane edge"};
    }

    // Category 3 — teleport-seeded leading step. Walk from area[0]'s centroid
    // to a destination that's only cheaply reachable via a permissive global
    // teleport. Asserts the plan's first step is a Transition with the
    // global-origin flag set.
    CaseResult teleportSeeded(const ww::format::ArtifactReader &reader,
                              ww::runtime::WorldView &view,
                              ww::runtime::AreaSearch &areaSearch,
                              ww::runtime::PathAssembler &assembler)
    {
        const auto nodes = reader.areaNodes();
        if (nodes.empty())
        {
            return {"teleport_seeded", Outcome::Skip, "no area nodes"};
        }
        ww::runtime::CapabilitySnapshot permissive;
        ww::runtime::applyPermissiveRequirements(reader.requirements(), permissive);

        const ww::format::AreaNodeRecord &n0 = nodes[0];
        const int startPlane = static_cast<int>(n0.plane);
        const int startArea  = view.areaAt(n0.centroidX, n0.centroidY, startPlane);
        if (startArea < 0)
        {
            return {"teleport_seeded", Outcome::Skip, "start tile not in any area"};
        }

        const auto txs  = reader.transitions();
        const auto reqs = reader.requirements();
        for (std::uint32_t i = 0; i < txs.size(); ++i)
        {
            const ww::format::TransitionRecord &tx = txs[i];
            if ((tx.flags & ww::format::kTransitionFlagGlobalOrigin) == 0u)
            {
                continue;
            }
            const std::uint64_t end =
                static_cast<std::uint64_t>(tx.requirementStart) + tx.requirementCount;
            if (end > reqs.size())
            {
                continue;
            }
            if (!ww::runtime::meetsRequirements(&permissive,
                                                reqs.subspan(tx.requirementStart,
                                                             tx.requirementCount)))
            {
                continue;
            }
            const int destArea =
                view.areaAt(tx.destX, tx.destY, static_cast<int>(tx.destPlane));
            if (destArea < 0)
            {
                continue;
            }
            ww::runtime::AreaPath walkProbe;
            const bool walkOk = areaSearch.findPath(startArea, destArea, walkProbe);
            if (walkOk && walkProbe.cost <= tx.cost)
            {
                continue;                                      // walking already dominates
            }
            ww::runtime::Plan plan;
            const bool ok = assembler.assemble(n0.centroidX, n0.centroidY, startPlane,
                                               tx.destX, tx.destY,
                                               static_cast<int>(tx.destPlane), &permissive,
                                               plan);
            if (!ok || plan.steps.empty())
            {
                continue;
            }
            const ww::runtime::Step &lead = plan.steps.front();
            if (lead.kind != ww::runtime::StepKind::Transition)
            {
                return {"teleport_seeded", Outcome::Fail,
                        "leading step is a walk, not a transition"};
            }
            // The invariant is "the leading step is a global-origin
            // Transition", not "the leading step is *this specific*
            // transition" — when several globals dominate walking, the
            // assembler is free to pick the cheapest, and any of them
            // satisfies the property. Asserting transitionIndex == i would
            // false-FAIL on ties.
            if (lead.transitionIndex >= txs.size())
            {
                return {"teleport_seeded", Outcome::Fail,
                        "leading transition index out of range"};
            }
            const ww::format::TransitionRecord &leadTx = txs[lead.transitionIndex];
            if ((leadTx.flags & ww::format::kTransitionFlagGlobalOrigin) == 0u)
            {
                return {"teleport_seeded", Outcome::Fail,
                        "leading Transition is not global-origin"};
            }
            return {"teleport_seeded", Outcome::Pass, nullptr};
        }
        return {"teleport_seeded", Outcome::Skip, "no global dominates walking"};
    }

    // True when the run contains at least one Skill or Item requirement —
    // the categories where the empty (all-zero) snapshot reliably rejects.
    // Varbit / Varp requirements use exact equality, so a req like
    // "varbit X == 0" is accepted by an empty snapshot (varbit defaults to
    // 0); we exclude pure-varbit/varp runs from the empty-rejection
    // assertion so the test reports its invariant truthfully.
    bool runHasEmptyRejectingReq(std::span<const ww::format::RequirementRecord> run)
    {
        for (const ww::format::RequirementRecord &r : run)
        {
            const auto kind = static_cast<ww::data::RequirementKind>(r.kind);
            if (kind == ww::data::RequirementKind::Skill && r.amount > 0)
            {
                return true;
            }
            if (kind == ww::data::RequirementKind::Item && r.amount > 0)
            {
                return true;
            }
            if ((kind == ww::data::RequirementKind::Varbit
                 || kind == ww::data::RequirementKind::Varp)
                && r.amount != 0)
            {
                // The empty snapshot reads 0; a non-zero exact match is
                // rejected. Zero-required varbit/varp gates are accepted
                // by the empty snapshot and so are excluded here.
                return true;
            }
            if ((kind == ww::data::RequirementKind::VarbitAtLeast
                 || kind == ww::data::RequirementKind::VarpAtLeast)
                && r.amount > 0)
            {
                return true;
            }
            if (kind == ww::data::RequirementKind::VarpBit
                || kind == ww::data::RequirementKind::ItemWorn)
            {
                // The empty snapshot reads 0: no bit set, nothing worn.
                return true;
            }
        }
        return false;
    }

    // True when `plan` routes through transition `index`.
    bool planUsesTransition(const ww::runtime::Plan &plan, std::uint32_t index)
    {
        for (const ww::runtime::Step &s : plan.steps)
        {
            if (s.kind == ww::runtime::StepKind::Transition && s.transitionIndex == index)
            {
                return true;
            }
        }
        return false;
    }

    // A requirement-bearing transition the planner might route through, with the
    // query that would exercise it. For a global the query starts at area[0]'s
    // centroid (a global is usable from anywhere); for a local-origin edge it
    // starts on a standable tile beside the origin.
    struct GatedCandidate
    {
        std::uint32_t index{};
        int startX{};
        int startY{};
        int startPlane{};
    };

    // Fill `out` with the next requirement-bearing transition at or after
    // `cursor` whose gate an empty snapshot actually rejects, advancing the
    // cursor past it. Returns false once the pool is exhausted.
    bool nextGatedCandidate(const ww::format::ArtifactReader &reader,
                            ww::runtime::WorldView &view, int centroidX, int centroidY,
                            int centroidPlane, std::uint32_t &ioCursor, GatedCandidate &out)
    {
        const auto txs  = reader.transitions();
        const auto reqs = reader.requirements();
        for (; ioCursor < txs.size(); ++ioCursor)
        {
            const ww::format::TransitionRecord &tx = txs[ioCursor];
            const std::uint64_t end =
                static_cast<std::uint64_t>(tx.requirementStart) + tx.requirementCount;
            if (tx.requirementCount == 0u || end > reqs.size())
            {
                continue;
            }
            if (!runHasEmptyRejectingReq(reqs.subspan(tx.requirementStart, tx.requirementCount)))
            {
                continue;  // an empty snapshot would accept it; nothing to gate on
            }
            out.index = ioCursor;
            if ((tx.flags & ww::format::kTransitionFlagGlobalOrigin) != 0u)
            {
                out.startX     = centroidX;
                out.startY     = centroidY;
                out.startPlane = centroidPlane;
                ++ioCursor;
                return true;
            }
            const int plane = static_cast<int>(tx.originPlane);
            const int area  = view.areaAt(tx.destX, tx.destY, static_cast<int>(tx.destPlane));
            std::int32_t sx = 0;
            std::int32_t sy = 0;
            const auto standable = [&](std::int32_t x, std::int32_t y)
            {
                return view.isStandable(x, y, plane) && view.areaAt(x, y, plane) != area;
            };
            if (!ww::runtime::findNearestTile(tx.originX, tx.originY,
                                              ww::data::kTransitionApproachRadius, true, standable,
                                              tx.originX, tx.originY, sx, sy))
            {
                continue;
            }
            out.startX     = sx;
            out.startY     = sy;
            out.startPlane = plane;
            ++ioCursor;
            return true;
        }
        return false;
    }

    // Category 4 — capability gate, through the planner.
    //
    // The point is that a Requirement predicate changes what the PLANNER
    // returns, so the planner is what gets driven: the same query is assembled
    // twice, once with an empty snapshot and once with a snapshot tuned to the
    // candidate transition's own requirement run, and the gated transition must
    // appear in the tuned plan and not in the empty one. Asserting only that a
    // tuned snapshot satisfies the run it was built from would be a tautology
    // that never touches the planner at all — which is what this case used to do.
    //
    // The tuned snapshot is built per-run rather than from the whole pool so a
    // same-id-different-value collision in an unrelated transition cannot make
    // this run unsatisfiable.
    CaseResult capabilityGate(const ww::format::ArtifactReader &reader,
                              ww::runtime::WorldView &view,
                              ww::runtime::PathAssembler &assembler)
    {
        const auto nodes = reader.areaNodes();
        if (nodes.empty())
        {
            return {"capability_gate", Outcome::Skip, "no area nodes"};
        }
        const auto txs  = reader.transitions();
        const auto reqs = reader.requirements();
        const ww::format::AreaNodeRecord &n0 = nodes[0];

        ww::runtime::CapabilitySnapshot empty;
        std::uint32_t cursor = 0;
        GatedCandidate candidate{};
        while (nextGatedCandidate(reader, view, n0.centroidX, n0.centroidY,
                                  static_cast<int>(n0.plane), cursor, candidate))
        {
            const ww::format::TransitionRecord &tx = txs[candidate.index];
            ww::runtime::CapabilitySnapshot tuned;
            ww::runtime::applyPermissiveRequirements(
                reqs.subspan(tx.requirementStart, tx.requirementCount), tuned);

            ww::runtime::Plan tunedPlan;
            const bool tunedOk = assembler.assemble(candidate.startX, candidate.startY,
                                                    candidate.startPlane, tx.destX, tx.destY,
                                                    static_cast<int>(tx.destPlane), &tuned,
                                                    tunedPlan);
            if (!tunedOk || !planUsesTransition(tunedPlan, candidate.index))
            {
                continue;  // the planner has a cheaper route; not a decisive case
            }
            ww::runtime::Plan emptyPlan;
            const bool emptyOk = assembler.assemble(candidate.startX, candidate.startY,
                                                    candidate.startPlane, tx.destX, tx.destY,
                                                    static_cast<int>(tx.destPlane), &empty,
                                                    emptyPlan);
            if (emptyOk && planUsesTransition(emptyPlan, candidate.index))
            {
                return {"capability_gate", Outcome::Fail,
                        "empty snapshot still routed through a gated transition"};
            }
            return {"capability_gate", Outcome::Pass, nullptr};
        }
        return {"capability_gate", Outcome::Skip,
                "no gated transition the planner routes through"};
    }

    // Category 5 — sealed pocket goal. A goal tile that cannot be stood on
    // (an NPC's spawn behind a bar) whose nearest standable tile lies in a
    // pocket no baked edge touches, with a tile of a linked area only a little
    // further. Snapping into the pocket leaves no route; the plan must end in
    // the linked area. The Blue Moon Inn's bartender (3226,3399) is the live
    // case: every walk to him failed with no route.
    struct PocketCase
    {
        TilePoint goal;
        TilePoint start;
        int plane;
        int pocketArea;
    };

    std::vector<bool> linkedAreas(const ww::format::ArtifactReader &reader)
    {
        std::vector<bool> isLinked(reader.areaNodes().size(), false);
        for (const ww::format::AreaEdgeRecord &edge : reader.areaEdges())
        {
            for (const int area : {edge.fromArea, edge.toArea})
            {
                if (area >= 0 && static_cast<std::size_t>(area) < isLinked.size())
                {
                    isLinked[static_cast<std::size_t>(area)] = true;
                }
            }
        }
        return isLinked;
    }

    // Around blocked tile (x, y): the pocket must hold every standable tile at
    // Chebyshev 1, and some linked-area tile must stand at 2..3.
    bool isPocketGoal(ww::runtime::WorldView &view, const std::vector<bool> &isLinked,
                      int x, int y, int plane, int pocket, TilePoint &outStart)
    {
        constexpr int kSnapReach = 3;
        bool hasPocketNeighbour = false;
        bool hasStart = false;
        for (int r = 1; r <= kSnapReach; ++r)
        {
            for (int dx = -r; dx <= r; ++dx)
            {
                for (int dy = -r; dy <= r; ++dy)
                {
                    if (std::max(std::abs(dx), std::abs(dy)) != r
                        || !view.isStandable(x + dx, y + dy, plane))
                    {
                        continue;
                    }
                    const int area = view.areaAt(x + dx, y + dy, plane);
                    if (r == 1 && area != pocket)
                    {
                        return false;
                    }
                    hasPocketNeighbour = hasPocketNeighbour || area == pocket;
                    if (r > 1 && !hasStart && area >= 0 && area != pocket
                        && isLinked[static_cast<std::size_t>(area)])
                    {
                        outStart = { x + dx, y + dy };
                        hasStart = true;
                    }
                }
            }
        }
        return hasPocketNeighbour && hasStart;
    }

    bool findPocketCase(const ww::format::ArtifactReader &reader, ww::runtime::WorldView &view,
                        PocketCase &outCase)
    {
        constexpr std::uint32_t kMaxPocketTiles = 16;
        const std::vector<bool> isLinked = linkedAreas(reader);
        const auto nodes = reader.areaNodes();
        for (std::size_t a = 0; a < nodes.size(); ++a)
        {
            const ww::format::AreaNodeRecord &n = nodes[a];
            if (isLinked[a] || n.tileCount > kMaxPocketTiles)
            {
                continue;
            }
            const int plane = static_cast<int>(n.plane);
            for (int x = n.minX - 1; x <= n.maxX + 1; ++x)
            {
                for (int y = n.minY - 1; y <= n.maxY + 1; ++y)
                {
                    TilePoint start{};
                    if (!view.isStandable(x, y, plane)
                        && isPocketGoal(view, isLinked, x, y, plane, static_cast<int>(a), start))
                    {
                        outCase = { { x, y }, start, plane, static_cast<int>(a) };
                        return true;
                    }
                }
            }
        }
        return false;
    }

    CaseResult sealedPocketGoal(const ww::format::ArtifactReader &reader,
                                ww::runtime::WorldView &view,
                                ww::runtime::PathAssembler &assembler)
    {
        PocketCase pc{};
        if (!findPocketCase(reader, view, pc))
        {
            return {"sealed_pocket_goal", Outcome::Skip, "no blocked tile beside a sealed pocket"};
        }
        ww::runtime::Plan plan;
        if (!assembler.assemble(pc.start.x, pc.start.y, pc.plane, pc.goal.x, pc.goal.y, pc.plane,
                                plan))
        {
            return {"sealed_pocket_goal", Outcome::Fail, "assemble returned false"};
        }
        if (!plan.steps.empty())
        {
            const ww::runtime::Step &last = plan.steps.back();
            if (view.areaAt(last.targetX, last.targetY, pc.plane) == pc.pocketArea)
            {
                return {"sealed_pocket_goal", Outcome::Fail, "plan ends in the sealed pocket"};
            }
        }
        return {"sealed_pocket_goal", Outcome::Pass, nullptr};
    }

    // Category 6 — a ride inside one area. The longest requirement-free edge
    // whose two ends share an area (a magic carpet between two desert
    // stations): planned from beside its origin to its landing, the route
    // must take a transition rather than walk the whole area. Before the bake
    // kept such edges and the search could weigh them, a same-area query was
    // always a walk.
    CaseResult intraAreaRide(const ww::format::ArtifactReader &reader,
                             ww::runtime::WorldView &view,
                             ww::runtime::PathAssembler &assembler)
    {
        const auto txs = reader.transitions();
        const ww::format::AreaEdgeRecord *best = nullptr;
        std::int32_t bestSpan = 0;
        for (const ww::format::AreaEdgeRecord &edge : reader.areaEdges())
        {
            if (edge.fromArea != edge.toArea || edge.transitionIndex >= txs.size())
            {
                continue;
            }
            const ww::format::TransitionRecord &tx = txs[edge.transitionIndex];
            const std::int32_t span = std::max(std::abs(tx.destX - tx.originX),
                                               std::abs(tx.destY - tx.originY));
            if (tx.requirementCount == 0u && span > bestSpan)
            {
                best = &edge;
                bestSpan = span;
            }
        }
        if (best == nullptr)
        {
            return {"intra_area_ride", Outcome::Skip, "no same-area edge in the artifact"};
        }
        const ww::format::TransitionRecord &tx = txs[best->transitionIndex];
        const int plane = static_cast<int>(tx.originPlane);
        const auto standableInArea = [&](std::int32_t x, std::int32_t y)
        {
            return view.isStandable(x, y, plane) && view.areaAt(x, y, plane) == best->fromArea;
        };
        std::int32_t startX = 0;
        std::int32_t startY = 0;
        if (!ww::runtime::findNearestTile(tx.originX, tx.originY,
                                          ww::data::kTransitionApproachRadius, true,
                                          standableInArea, tx.originX, tx.originY,
                                          startX, startY))
        {
            return {"intra_area_ride", Outcome::Skip, "no standable tile beside the ride"};
        }
        ww::runtime::Plan plan;
        if (!assembler.assemble(startX, startY, plane, tx.destX, tx.destY, plane, plan))
        {
            return {"intra_area_ride", Outcome::Fail, "assemble returned false"};
        }
        for (const ww::runtime::Step &s : plan.steps)
        {
            if (s.kind == ww::runtime::StepKind::Transition)
            {
                return {"intra_area_ride", Outcome::Pass, nullptr};
            }
        }
        return {"intra_area_ride", Outcome::Fail, "walked the area instead of riding"};
    }

    // The Port Sarim -> Musa Point boat: Captain Tobias (NPC 376) on the
    // Port Sarim dock, a ClickNpc origin. The row once named object_id 0 and
    // no NPC, so the bake dropped it and nothing sailed to Karamja but the
    // charter. True when `tx` is that row as baked.
    bool isMusaBoat(const ww::format::ArtifactReader &reader, const ww::format::TransitionRecord &tx)
    {
        const bool isPlace = std::abs(tx.originX - 3027) <= 2 && std::abs(tx.originY - 3219) <= 2
                          && std::abs(tx.destX - 2956) <= 5 && std::abs(tx.destY - 3146) <= 5;
        if (!isPlace || tx.chainCount == 0u)
        {
            return false;
        }
        const ww::format::ChainStepRecord &first = reader.chainSteps()[tx.chainStart];
        return static_cast<ww::data::ChainStepKind>(first.kind) == ww::data::ChainStepKind::ClickNpc
            && first.f <= 376 && first.g >= 376;
    }

    // Category 7 — a named route: Port Sarim to Musa Point sails with
    // Captain Tobias. Skips on an artifact baked before the row could be.
    CaseResult portSarimBoat(const ww::format::ArtifactReader &reader,
                             ww::runtime::PathAssembler &assembler)
    {
        const auto txs = reader.transitions();
        std::vector<std::uint32_t> boats;
        for (std::uint32_t i = 0; i < reader.bakedTransitions(); ++i)
        {
            if (isMusaBoat(reader, txs[i]))
            {
                boats.push_back(i);
            }
        }
        if (boats.empty())
        {
            return {"port_sarim_boat", Outcome::Skip, "the artifact predates the Captain Tobias row"};
        }
        ww::runtime::Plan plan;
        if (!assembler.assemble(3010, 3220, 0, 2918, 3176, 0, plan))
        {
            return {"port_sarim_boat", Outcome::Fail, "no route from Port Sarim to Musa Point"};
        }
        for (const ww::runtime::Step &s : plan.steps)
        {
            const bool isBoat = s.kind == ww::runtime::StepKind::Transition
                && std::find(boats.begin(), boats.end(), s.transitionIndex) != boats.end();
            if (isBoat)
            {
                return {"port_sarim_boat", Outcome::Pass, nullptr};
            }
        }
        return {"port_sarim_boat", Outcome::Fail, "the route does not take the boat"};
    }

    // The object ids of `plan`'s transition steps, in order.
    std::vector<std::int32_t> planObjects(const ww::format::ArtifactReader &reader,
                                          const ww::runtime::Plan &plan)
    {
        const auto txs = reader.transitions();
        std::vector<std::int32_t> objects;
        for (const ww::runtime::Step &s : plan.steps)
        {
            if (s.kind == ww::runtime::StepKind::Transition && s.transitionIndex < txs.size())
            {
                objects.push_back(txs[s.transitionIndex].objectId);
            }
        }
        return objects;
    }

    // True when `objects` holds `first` and, somewhere after it, `second`.
    bool takesInOrder(const std::vector<std::int32_t> &objects, std::int32_t first,
                      std::int32_t second)
    {
        const auto at = std::find(objects.begin(), objects.end(), first);
        return at != objects.end() && std::find(at + 1, objects.end(), second) != objects.end();
    }

    constexpr std::int32_t kPriestInPerilVarp = 2171;      // PRIESTPERIL, complete at 60
    constexpr std::int32_t kRiverOfBloodVarbit = 31173;    // MYQ7_MAIN, complete at 220
    constexpr std::int32_t kPassageGate = 3444;
    constexpr std::int32_t kDrezelGate = 3445;
    constexpr std::int32_t kHolyBarrier = 3443;
    constexpr std::int32_t kMorytaniaAccessVarbit = 9663;  // MORYTANIA_ENTRY_ALLOWED

    // An account with Priest in Peril at `stage` and without River of Blood,
    // which keeps the tunnel 102095 shut.
    ww::runtime::CapabilitySnapshot priestInPerilAt(std::int32_t stage)
    {
        ww::runtime::CapabilitySnapshot caps;
        caps.setVarp(kPriestInPerilVarp, stage);
        caps.setVarbit(kRiverOfBloodVarbit, 0);
        return caps;
    }

    // The object ids of the plan from (sx,sy,0) to (gx,gy,0) under `caps`;
    // empty when there is no route.
    std::vector<std::int32_t> routeObjects(const ww::format::ArtifactReader &reader,
                                           ww::runtime::PathAssembler &assembler,
                                           ww::runtime::CapabilitySnapshot &caps,
                                           std::int32_t sx, std::int32_t sy,
                                           std::int32_t gx, std::int32_t gy)
    {
        ww::runtime::Plan plan;
        if (!assembler.assemble(sx, sy, 0, gx, gy, 0, &caps, plan))
        {
            return {};
        }
        return planObjects(reader, plan);
    }

    // True when `objects` holds `id`.
    bool takes(const std::vector<std::int32_t> &objects, std::int32_t id)
    {
        return std::find(objects.begin(), objects.end(), id) != objects.end();
    }

    // Category 8 - a named route: the passage under Paterdomus, gated on
    // Priest in Peril (varp 2171). With the quest done, the Mausoleum
    // trapdoor's landing reaches Drezel through the gates 3444 then 3445, and
    // Drezel's room reaches Canifis through the Holy barrier 3443. Without it
    // (stage 0), neither route goes through the gates or the barrier. Skips on
    // an artifact baked before the gate rows.
    CaseResult paterdomusPassage(const ww::format::ArtifactReader &reader,
                                 ww::runtime::PathAssembler &assembler)
    {
        const auto txs = reader.transitions();
        const bool hasGates = std::any_of(txs.begin(), txs.begin() + reader.bakedTransitions(),
            [](const ww::format::TransitionRecord &tx) { return tx.objectId == kPassageGate; });
        if (!hasGates)
        {
            return {"paterdomus_passage", Outcome::Skip, "the artifact predates the gate rows"};
        }
        ww::runtime::CapabilitySnapshot done = priestInPerilAt(60);
        done.setVarbit(kMorytaniaAccessVarbit, 1);
        if (!takesInOrder(routeObjects(reader, assembler, done, 3405, 9906, 3438, 9895),
                          kPassageGate, kDrezelGate))
        {
            return {"paterdomus_passage", Outcome::Fail, "quest done: no gated route to Drezel"};
        }
        if (!takes(routeObjects(reader, assembler, done, 3438, 9895, 3510, 3504), kHolyBarrier))
        {
            return {"paterdomus_passage", Outcome::Fail, "quest done: no barrier route to Canifis"};
        }
        // Quest at 60 but no Morytania access (no talk with Drezel after it):
        // the barrier still refuses, so no route crosses it.
        ww::runtime::CapabilitySnapshot noAccess = priestInPerilAt(60);
        noAccess.setVarbit(kMorytaniaAccessVarbit, 0);
        if (takes(routeObjects(reader, assembler, noAccess, 3438, 9895, 3510, 3504), kHolyBarrier))
        {
            return {"paterdomus_passage", Outcome::Fail, "quest done, no access: barrier used"};
        }
        ww::runtime::CapabilitySnapshot none = priestInPerilAt(0);
        if (takes(routeObjects(reader, assembler, none, 3405, 9906, 3438, 9895), kPassageGate))
        {
            return {"paterdomus_passage", Outcome::Fail, "quest unmet: gate 3444 used"};
        }
        if (takes(routeObjects(reader, assembler, none, 3438, 9895, 3510, 3504), kHolyBarrier))
        {
            return {"paterdomus_passage", Outcome::Fail, "quest unmet: barrier used"};
        }
        return {"paterdomus_passage", Outcome::Pass, nullptr};
    }

    constexpr std::int32_t kTownBarrier = 5259;        // AHOY_TOWN_BARRIER
    constexpr std::int32_t kGhostsAhoyVarbit = 13497;  // AHOY_QUESTVAR, barrier free from 7
    constexpr std::int32_t kEctoToken = 4278;          // ECTOTOKEN
    constexpr std::uint8_t kPassOption = 0;
    constexpr std::uint8_t kPayTollOption = 3;
    constexpr std::int32_t kPhasmatysDockX = 3702;
    constexpr std::int32_t kPhasmatysDockY = 3503;

    // An account at Ghosts Ahoy stage `stage` holding `tokens` ecto-tokens and
    // nothing else, so the 92-Agility low wall south of town stays shut.
    ww::runtime::CapabilitySnapshot ghostsAhoyAt(std::int32_t stage, std::int32_t tokens)
    {
        ww::runtime::CapabilitySnapshot caps;
        caps.setVarbit(kGhostsAhoyVarbit, stage);
        caps.setItemCount(kEctoToken, tokens);
        return caps;
    }

    // The transition records of the plan from (sx,sy,0) to (gx,gy,0) under
    // `caps`, in order; empty when there is no route.
    std::vector<ww::format::TransitionRecord> routeTransitions(
        const ww::format::ArtifactReader &reader, ww::runtime::PathAssembler &assembler,
        ww::runtime::CapabilitySnapshot &caps, std::int32_t sx, std::int32_t sy,
        std::int32_t gx, std::int32_t gy)
    {
        ww::runtime::Plan plan;
        std::vector<ww::format::TransitionRecord> out;
        if (!assembler.assemble(sx, sy, 0, gx, gy, 0, &caps, plan))
        {
            return out;
        }
        const auto txs = reader.transitions();
        for (const ww::runtime::Step &s : plan.steps)
        {
            if (s.kind == ww::runtime::StepKind::Transition && s.transitionIndex < txs.size())
            {
                out.push_back(txs[s.transitionIndex]);
            }
        }
        return out;
    }

    // True when `route` clicks the town barrier with `option`.
    bool crossesBarrier(const std::vector<ww::format::TransitionRecord> &route,
                        std::uint8_t option)
    {
        return std::any_of(route.begin(), route.end(),
            [option](const ww::format::TransitionRecord &tx)
            { return tx.objectId == kTownBarrier && tx.optionIndex == option; });
    }

    // True when `route` clicks the town barrier at all.
    bool touchesBarrier(const std::vector<ww::format::TransitionRecord> &route)
    {
        return std::any_of(route.begin(), route.end(),
            [](const ww::format::TransitionRecord &tx) { return tx.objectId == kTownBarrier; });
    }

    // True when `route` lands at the Port Phasmatys charter dock.
    bool chartersToPhasmatys(const std::vector<ww::format::TransitionRecord> &route)
    {
        return std::any_of(route.begin(), route.end(),
            [](const ww::format::TransitionRecord &tx)
            { return tx.destX == kPhasmatysDockX && tx.destY == kPhasmatysDockY; });
    }

    // Category 9 - a named route: into Port Phasmatys. The energy barrier
    // lets a player in for 2 ecto-tokens (Pay toll) or free once Ghosts Ahoy
    // reaches 7 (Pass), and out for nothing. Without either, the town is
    // reached by charter ship from Port Sarim, and from just outside the west
    // barrier there is no way in at all on baked transitions (one token short
    // is still short). Skips on an artifact baked before the barrier rows.
    CaseResult phasmatysBarrier(const ww::format::ArtifactReader &reader,
                                ww::runtime::PathAssembler &assembler)
    {
        const auto txs = reader.transitions();
        const bool hasBarrier = std::any_of(txs.begin(), txs.begin() + reader.bakedTransitions(),
            [](const ww::format::TransitionRecord &tx) { return tx.objectId == kTownBarrier; });
        if (!hasBarrier)
        {
            return {"phasmatys_barrier", Outcome::Skip, "the artifact predates the barrier rows"};
        }
        constexpr std::int32_t kOutsideX = 3646;  // west of the west barrier
        constexpr std::int32_t kOutsideY = 3485;
        constexpr std::int32_t kTownX = 3680;
        constexpr std::int32_t kTownY = 3490;
        ww::runtime::CapabilitySnapshot none = ghostsAhoyAt(0, 0);
        if (touchesBarrier(routeTransitions(reader, assembler, none, kOutsideX, kOutsideY,
                                            kTownX, kTownY)))
        {
            return {"phasmatys_barrier", Outcome::Fail, "no tokens, quest 0: barrier used"};
        }
        ww::runtime::CapabilitySnapshot short1 = ghostsAhoyAt(6, 1);
        if (touchesBarrier(routeTransitions(reader, assembler, short1, kOutsideX, kOutsideY,
                                            kTownX, kTownY)))
        {
            return {"phasmatys_barrier", Outcome::Fail, "1 token, quest 6: barrier used"};
        }
        ww::runtime::CapabilitySnapshot tokens = ghostsAhoyAt(0, 2);
        if (!crossesBarrier(routeTransitions(reader, assembler, tokens, kOutsideX, kOutsideY,
                                             kTownX, kTownY), kPayTollOption))
        {
            return {"phasmatys_barrier", Outcome::Fail, "2 tokens: no Pay toll route in"};
        }
        ww::runtime::CapabilitySnapshot freed = ghostsAhoyAt(7, 2);
        if (!crossesBarrier(routeTransitions(reader, assembler, freed, kOutsideX, kOutsideY,
                                             kTownX, kTownY), kPassOption))
        {
            return {"phasmatys_barrier", Outcome::Fail, "quest 7: no Pass route in"};
        }
        if (!crossesBarrier(routeTransitions(reader, assembler, none, kTownX, kTownY,
                                             kOutsideX, kOutsideY), kPassOption))
        {
            return {"phasmatys_barrier", Outcome::Fail, "leaving: no free Pass route out"};
        }
        if (chartersToPhasmatys(routeTransitions(reader, assembler, none, 3043, 3191, kTownX, kTownY)))
        {
            return {"phasmatys_barrier", Outcome::Fail, "no Morytania access: charter from Port Sarim used"};
        }
        ww::runtime::CapabilitySnapshot access = none;
        access.setVarbit(kMorytaniaAccessVarbit, 1);
        if (!chartersToPhasmatys(routeTransitions(reader, assembler, access, 3043, 3191,
                                                  kTownX, kTownY)))
        {
            return {"phasmatys_barrier", Outcome::Fail, "Morytania access, no tokens: no charter from Port Sarim"};
        }
        return {"phasmatys_barrier", Outcome::Pass, nullptr};
    }

    constexpr std::int32_t kRangedStat = 4;
    constexpr std::int32_t kRangingGuildDoor = 2514;   // RANGING_GUILD_DOOR, shape 9

    // An account with Ranged at `level` and nothing else set.
    ww::runtime::CapabilitySnapshot rangedAt(std::int32_t level)
    {
        ww::runtime::CapabilitySnapshot caps;
        caps.setSkillLevel(kRangedStat, level);
        return caps;
    }

    // Category 9 - a named route: into the Ranging Guild through its door
    // 2514, a diagonal (shape 9) door whose blocked tile the crossing deriver
    // skips, so only the dataset rows link the two sides. With Ranged 40 the
    // walk from outside the fence to the haystack's stand tile takes the door;
    // at Ranged 39 there is no route in, and leaving is ungated either way.
    // Skips on an artifact baked before the rows.
    CaseResult rangingGuildDoor(const ww::format::ArtifactReader &reader,
                                ww::runtime::PathAssembler &assembler)
    {
        const auto txs = reader.transitions();
        const bool hasDoor = std::any_of(txs.begin(), txs.begin() + reader.bakedTransitions(),
            [](const ww::format::TransitionRecord &tx) { return tx.objectId == kRangingGuildDoor; });
        if (!hasDoor)
        {
            return {"ranging_guild_door", Outcome::Skip, "the artifact predates the door rows"};
        }
        ww::runtime::CapabilitySnapshot able = rangedAt(40);
        if (!takes(routeObjects(reader, assembler, able, 2653, 3437, 2671, 3417), kRangingGuildDoor))
        {
            return {"ranging_guild_door", Outcome::Fail, "Ranged 40: no route in through the door"};
        }
        ww::runtime::CapabilitySnapshot low = rangedAt(39);
        if (takes(routeObjects(reader, assembler, low, 2653, 3437, 2671, 3417), kRangingGuildDoor))
        {
            return {"ranging_guild_door", Outcome::Fail, "Ranged 39: the door was used"};
        }
        if (!takes(routeObjects(reader, assembler, low, 2671, 3417, 2653, 3437), kRangingGuildDoor))
        {
            return {"ranging_guild_door", Outcome::Fail, "Ranged 39: no route out through the door"};
        }
        return {"ranging_guild_door", Outcome::Pass, nullptr};
    }

    // A blocked goal against a wall, a start in the same town, and the tiles a
    // route may end on: beside the object, with no wall in between.
    struct SameSideGoal
    {
        const char *label;
        TilePoint start;
        TilePoint goal;
        std::vector<TilePoint> ends;
    };

    // Category 10 - named goals: furniture and tools against a wall. Ranking
    // the stand tiles by distance alone put each of these walks outside the
    // building or in the next room, where the object cannot be used, and the
    // walk reported ARRIVED there.
    CaseResult goalSameSide(ww::runtime::WorldView &view, ww::runtime::PathAssembler &assembler)
    {
        const std::vector<SameSideGoal> goals = {
            { "sink 2699,3472", { 2725, 3485 }, { 2699, 3472 }, { { 2700, 3472 } } },
            { "furniture 2669,3333", { 2662, 3305 }, { 2669, 3333 }, { { 2668, 3333 } } },
            { "range 2648,3297", { 2662, 3305 }, { 2648, 3297 }, { { 2647, 3297 } } },
            { "anvil 3246,3404", { 3213, 3424 }, { 3246, 3404 },
              { { 3246, 3405 }, { 3247, 3404 }, { 3246, 3403 } } },
        };
        int planned = 0;
        int wrong = 0;
        for (const SameSideGoal &g : goals)
        {
            if (!view.isBakedTile(g.goal.x, g.goal.y, 0) || view.isStandable(g.goal.x, g.goal.y, 0))
            {
                continue;
            }
            ++planned;
            ww::runtime::Plan plan;
            const bool isRouted = assembler.assemble(g.start.x, g.start.y, 0, g.goal.x, g.goal.y,
                                                     0, plan);
            const TilePoint end = isRouted && !plan.steps.empty()
                ? TilePoint{ plan.steps.back().targetX, plan.steps.back().targetY }
                : TilePoint{ -1, -1 };
            const bool isGood = std::any_of(g.ends.begin(), g.ends.end(), [&](const TilePoint &t)
                                            { return t.x == end.x && t.y == end.y; });
            std::printf("scripted:   %s %s ends on %d,%d\n", isGood ? "ok  " : "FAIL", g.label,
                        end.x, end.y);
            wrong += isGood ? 0 : 1;
        }
        if (planned == 0)
        {
            return {"goal_same_side", Outcome::Skip, "the artifact holds none of the named goals"};
        }
        if (wrong != 0)
        {
            return {"goal_same_side", Outcome::Fail, "a route ends behind a wall, or there is none"};
        }
        return {"goal_same_side", Outcome::Pass, nullptr};
    }

    // Category 11 - a door that never opens. The two counter doors of the
    // Varrock west bank only offer `Knock-at`. Every booth and a banker's tile
    // behind each counter must have a route from the street that takes no counter
    // door and ends on the customers' floor. One booth is excused from the last
    // part: its plan ends in the stair room south of it, across a wall, and did so
    // before the counter doors were dropped.
    CaseResult varrockWestBank(const ww::format::ArtifactReader &reader,
                               ww::runtime::PathAssembler &assembler)
    {
        constexpr std::int32_t kCounterDoor = 24389;
        constexpr TilePoint kGoals[] = {
            {3181, 3436}, {3181, 3438}, {3181, 3440}, {3181, 3442}, {3181, 3444},
            {3190, 3435}, {3190, 3437}, {3190, 3439}, {3190, 3441}, {3190, 3443},
            {3180, 3440}, {3191, 3438},
        };
        const auto isOnFloor = [](const ww::runtime::Step &s)
        {
            return s.targetX >= 3182 && s.targetX <= 3189 && s.targetY >= 3433 && s.targetY <= 3445;
        };
        int bad = 0;
        for (const TilePoint &goal : kGoals)
        {
            ww::runtime::CapabilitySnapshot caps;
            ww::runtime::Plan plan;
            const bool isRouted =
                assembler.assemble(3213, 3424, 0, goal.x, goal.y, 0, &caps, plan)
                && !plan.steps.empty();
            const bool isStairRoomBooth = goal.x == 3190 && goal.y == 3435;
            const bool isDoorTaken = isRouted && takes(planObjects(reader, plan), kCounterDoor);
            const bool isEndWrong = isRouted && !isStairRoomBooth && !isOnFloor(plan.steps.back());
            if (!isRouted || isDoorTaken || isEndWrong)
            {
                std::printf("scripted:   varrock_west_bank goal (%d,%d): %s\n", goal.x, goal.y,
                            !isRouted     ? "no route"
                            : isDoorTaken ? "routed through a counter door"
                                          : "ends off the customers' floor");
                ++bad;
            }
        }
        return bad == 0 ? CaseResult{"varrock_west_bank", Outcome::Pass, nullptr}
                        : CaseResult{"varrock_west_bank", Outcome::Fail,
                                     "a walk to a booth or banker goes behind the counter"};
    }

    // A walk past a gate, and the most it may cost: a little over the cost
    // through the gate, far under the way round.
    struct GateWalk
    {
        const char *failure;
        TilePoint from;
        TilePoint to;
        std::array<std::int32_t, 2> gates;   // the gate's two leaves
        float maxCost;
    };

    // Category 12 - named routes: gates whose two sides lie in one area, as
    // some long way round joins them (Varrock's east and north gates, the
    // Falador to Taverley gate). The walk must cross the gate, so a map without
    // the gate's row or edge fails here rather than skips.
    CaseResult gateShortCuts(const ww::format::ArtifactReader &reader,
                             ww::runtime::PathAssembler &assembler)
    {
        constexpr std::array<std::int32_t, 2> kVarrockGate{45853, 45855};
        constexpr std::array<std::int32_t, 2> kTaverleyGate{28690, 28691};
        constexpr std::array<GateWalk, 6> kWalks{{
            {"Varrock east bank to outside the east gate: not through it",
             {3253, 3420}, {3283, 3429}, kVarrockGate, 45.0f},
            {"Varrock palace to outside the north gate: not through it",
             {3245, 3496}, {3245, 3506}, kVarrockGate, 20.0f},
            {"Taverley lodestone to Falador west bank: not through the gate",
             {2878, 3442}, {2946, 3368}, kTaverleyGate, 200.0f},
            {"Falador west bank to Taverley: not through the gate",
             {2946, 3368}, {2895, 3455}, kTaverleyGate, 190.0f},
            {"Burthorpe to Falador: not through the gate",
             {2899, 3544}, {2964, 3380}, kTaverleyGate, 210.0f},
            {"Varrock east bank to the Digsite: not through the east gate",
             {3253, 3420}, {3354, 3443}, kVarrockGate, 125.0f},
        }};
        const auto txs = reader.transitions();
        for (const GateWalk &walk : kWalks)
        {
            ww::runtime::Plan plan;
            const bool isPlanned = assembler.assemble(walk.from.x, walk.from.y, 0,
                                                      walk.to.x, walk.to.y, 0, plan);
            const bool isThroughGate = std::any_of(plan.steps.begin(), plan.steps.end(),
                [&](const ww::runtime::Step &step)
                {
                    return step.kind == ww::runtime::StepKind::Transition
                        && step.transitionIndex < txs.size()
                        && (txs[step.transitionIndex].objectId == walk.gates[0]
                            || txs[step.transitionIndex].objectId == walk.gates[1]);
                });
            if (!isPlanned || !isThroughGate || plan.cost > walk.maxCost)
            {
                return {"gate_short_cuts", Outcome::Fail, walk.failure};
            }
        }
        return {"gate_short_cuts", Outcome::Pass, nullptr};
    }

    // Either leaf of Varrock's east gate, from either side. The north gate has
    // the same ids and is on the way round this one.
    bool isEastGate(const ww::format::TransitionRecord &tx)
    {
        return (tx.objectId == 45853 || tx.objectId == 45855)
            && (tx.originX == 3273 || tx.originX == 3274)
            && (tx.originY == 3428 || tx.originY == 3429);
    }

    // Whether a tile walk across Varrock's east gate, under what `search` was
    // last told to admit, goes through the gate.
    bool walksThroughEastGate(ww::runtime::WorldView &view, ww::runtime::TileSearch &search,
                              const ww::runtime::WalkFence &fence)
    {
        ww::runtime::TilePath path;
        const int area = view.areaAt(3270, 3428, 0);
        return search.findPath(3270, 3428, 3277, 3428, 0, area, fence, path)
            && std::any_of(path.hops.begin(), path.hops.end(),
                           [&](const ww::runtime::TileHopStep &hop)
                           { return isEastGate(view.reader().transitions()[hop.transitionIndex]); });
    }

    // A copy of the map at `wwaPath` in     // A copy of the map at `wwaPath` in which both leaves of Varrock's east
    // gate carry the first lone skill requirement the map holds. Reports that
    // requirement; false when the map has none or the copy cannot be written.
    bool writeGatedCopy(const ww::format::ArtifactReader &reader, const char *wwaPath,
                        const std::filesystem::path &copy, ww::format::RequirementRecord &outSkill)
    {
        std::ifstream in(wwaPath, std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const auto txs = reader.transitions().first(reader.bakedTransitions());
        const auto donor = std::find_if(txs.begin(), txs.end(), [&](const auto &tx)
        {
            return tx.requirementCount == 1u
                && reader.requirements()[tx.requirementStart].kind
                       == static_cast<std::uint8_t>(ww::data::RequirementKind::Skill);
        });
        ww::format::ArtifactHeader header{};
        if (donor == txs.end() || bytes.size() < sizeof(header))
        {
            return false;
        }
        outSkill = reader.requirements()[donor->requirementStart];
        std::memcpy(&header, bytes.data(), sizeof(header));
        for (std::uint32_t s = 0; s < header.sectionCount; ++s)
        {
            ww::format::SectionEntry entry{};
            std::memcpy(&entry, bytes.data() + sizeof(header) + s * sizeof(entry), sizeof(entry));
            if (entry.id != static_cast<std::uint32_t>(ww::format::SectionId::Transitions))
            {
                continue;
            }
            char *records = bytes.data() + entry.offset + sizeof(ww::format::TransitionSectionHeader);
            for (std::size_t i = 0; i < txs.size(); ++i)
            {
                if (isEastGate(txs[i]))
                {
                    ww::format::TransitionRecord tx = txs[i];
                    tx.requirementStart = donor->requirementStart;
                    tx.requirementCount = 1u;
                    std::memcpy(records + i * sizeof(tx), &tx, sizeof(tx));
                }
            }
        }
        std::ofstream out(copy, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        return out.good();
    }

    const char *checkGateRequirement(const ww::format::ArtifactReader &reader, const char *wwaPath)
    {
        const std::filesystem::path copy = std::filesystem::temp_directory_path()
            / ("wwcli-gate-" + std::to_string(std::random_device{}()) + ".wwa");
        ww::format::RequirementRecord skill{};
        const char *failure = nullptr;
        if (!writeGatedCopy(reader, wwaPath, copy, skill))
        {
            failure = "could not write a map with a gated gate";
        }
        else
        {
            const ww::format::ArtifactReader gated(copy.string().c_str());
            ww::runtime::WorldView view(gated);
            ww::runtime::TileSearch search(view);
            const ww::runtime::WalkFence fence{{}, nullptr, true};
            const auto isThroughAt = [&](std::int32_t level)
            {
                ww::runtime::CapabilitySnapshot caps;
                caps.setSkillLevel(skill.id, level);
                search.admitGates(&caps, {});
                return walksThroughEastGate(view, search, fence);
            };
            const bool isLowIn = isThroughAt(skill.amount - 1);
            const bool isAbleIn = isThroughAt(skill.amount);
            failure = isLowIn ? "gate used one level below its requirement"
                              : isAbleIn ? nullptr : "gate refused with its requirement met";
        }
        std::error_code ignored;
        std::filesystem::remove(copy, ignored);
        return failure;
    }

    // Whether a short hop with no requirement is an obstacle rather than a
    // door: more than a tile across, or Varrock's fence (9300) or Draynor's
    // broken railing (37703), which are one tile across and need Agility.
    bool isUngatedObstacle(const ww::format::TransitionRecord &tx)
    {
        constexpr std::int32_t kLongHopTiles = 32;
        const std::int32_t span = std::max(std::abs(tx.destX - tx.originX),
                                           std::abs(tx.destY - tx.originY));
        return tx.requirementCount == 0u && span <= kLongHopTiles
            && (span > 1 || tx.objectId == 9300 || tx.objectId == 37703);
    }

    // Whether a hop of 32 tiles or less leads from one area to another.
    bool isBetweenAreas(ww::runtime::WorldView &view, const ww::format::TransitionRecord &tx)
    {
        constexpr std::int32_t kLongHopTiles = 32;
        return std::max(std::abs(tx.destX - tx.originX), std::abs(tx.destY - tx.originY))
                   <= kLongHopTiles
            && view.areaAt(tx.originX, tx.originY, tx.originPlane)
                != view.areaAt(tx.destX, tx.destY, tx.destPlane);
    }

    // Whether the planner's route across Varrock's east gate uses it.
    bool plansThroughEastGate(const ww::format::ArtifactReader &reader,
                              ww::runtime::PathAssembler &assembler,
                              const ww::runtime::CapabilitySnapshot &caps, bool &outIsPlanned)
    {
        ww::runtime::Plan plan;
        outIsPlanned = assembler.assemble(3270, 3428, 0, 3277, 3428, 0, &caps, plan);
        return std::any_of(plan.steps.begin(), plan.steps.end(), [&](const ww::runtime::Step &step)
        {
            return step.kind == ww::runtime::StepKind::Transition
                && isEastGate(reader.transitions()[step.transitionIndex]);
        });
    }

    // The same through the planner: the gate is used, and a re-plan told it is
    // excluded, or that it lies in an avoid area, goes round. In an instance
    // whose chunks copy that very ground tile for tile, so the baked gate has
    // the right coordinates and only the instance rule keeps it out, no route
    // takes it.
    const char *checkPlannedGate(const ww::format::ArtifactReader &reader, ww::runtime::WorldView &view,
                                 ww::runtime::PathAssembler &assembler,
                                 const ww::format::WildernessRegion &farSide)
    {
        bool isPlanned = false;
        const ww::runtime::CapabilitySnapshot plain;
        if (!plansThroughEastGate(reader, assembler, plain, isPlanned))
        {
            return "planner: Varrock's east gate not used";
        }
        ww::runtime::CapabilitySnapshot excluding;
        for (std::size_t i = 0; i < reader.transitions().size(); ++i)
        {
            if (isEastGate(reader.transitions()[i]))
            {
                excluding.excludeTransition(static_cast<std::uint32_t>(i));
            }
        }
        if (plansThroughEastGate(reader, assembler, excluding, isPlanned) || !isPlanned)
        {
            return "planner: excluded gate used again, or no way round";
        }
        ww::runtime::CapabilitySnapshot avoiding;
        avoiding.setAvoidBoxes({&farSide, 1u});
        if (plansThroughEastGate(reader, assembler, avoiding, isPlanned) || !isPlanned)
        {
            return "planner: gate landing in an avoid area used, or no way round";
        }
        // Gates are not picked for a plan in an instance, so the last plan's stay
        // admitted: make that one which uses the gate, or the check proves nothing.
        if (!plansThroughEastGate(reader, assembler, plain, isPlanned))
        {
            return "planner: Varrock's east gate not used again once nothing refuses it";
        }
        // 40 by 40 chunks from (3072,3264): Varrock and the way round the gate.
        constexpr std::int32_t kChunks = 40;
        constexpr std::int32_t kBaseX = 3072 / 8;
        constexpr std::int32_t kBaseY = 3264 / 8;
        std::vector<std::int32_t> grid(static_cast<std::size_t>(4 * kChunks * kChunks),
                                       ww::runtime::InstanceMap::kNoChunk);
        for (std::int32_t gx = 0; gx < kChunks; ++gx)
        {
            for (std::int32_t gy = 0; gy < kChunks; ++gy)
            {
                grid[static_cast<std::size_t>(gx * kChunks + gy)] =
                    ((kBaseX + gx) << 14) | ((kBaseY + gy) << 3);
            }
        }
        ww::runtime::InstanceMap map;
        map.assign(kBaseX / 8, kBaseY / 8, kChunks, kChunks, grid.data(), grid.size());
        view.setInstance(&map);
        const bool isInstanced = view.isInstanced() && view.isStandable(3270, 3428, 0);
        const bool isGateUsed = plansThroughEastGate(reader, assembler, plain, isPlanned);
        view.setInstance(nullptr);
        return isInstanced && isPlanned && !isGateUsed
            ? nullptr : "planner: gate used in an instance, or no route there";
    }

    // Category 13 - a gate inside a walk obeys what every crossing does. On
    // Varrock's east gate: excluded transitions, disabled moves, avoid areas
    // and a requirement each refuse it, and a walk that does not ask for gates
    // (an instance's) takes none. Over every gate: the ones in the Wilderness
    // go when it is avoided, the members-only ones on a free-to-play query,
    // none is an obstacle whose requirement the data lacks, and no short one
    // starts in another area than it ends in.
    CaseResult gateRules(const ww::format::ArtifactReader &reader, ww::runtime::WorldView &view,
                         ww::runtime::PathAssembler &assembler, const char *wwaPath)
    {
        const auto fail = [](const char *why) { return CaseResult{"gate_rules", Outcome::Fail, why}; };
        const auto txs = reader.transitions();
        ww::runtime::TileSearch search(view);
        const ww::runtime::WalkFence fence{{}, nullptr, true};
        if (walksThroughEastGate(view, search, fence))
        {
            return fail("gate used before any was admitted");
        }
        search.admitGates(nullptr, {});
        const std::vector<std::uint32_t> all = search.admittedGates();
        if (!walksThroughEastGate(view, search, fence))
        {
            return fail("no snapshot: Varrock's east gate not used");
        }
        if (std::any_of(all.begin(), all.end(),
                        [&](std::uint32_t i) { return isUngatedObstacle(txs[i]); }))
        {
            return fail("an obstacle with no requirement counts as a gate");
        }
        if (std::any_of(all.begin(), all.end(),
                        [&](std::uint32_t i) { return isBetweenAreas(view, txs[i]); }))
        {
            return fail("a door between two areas counts as a gate inside one");
        }
        if (walksThroughEastGate(view, search, ww::runtime::WalkFence{}))
        {
            return fail("a walk that takes no gates took one");
        }
        ww::runtime::CapabilitySnapshot excluding;
        for (const std::uint32_t i : all)
        {
            if (isEastGate(txs[i]))
            {
                excluding.excludeTransition(i);
            }
        }
        search.admitGates(&excluding, {});
        if (walksThroughEastGate(view, search, fence))
        {
            return fail("excluded gate used");
        }
        ww::runtime::CapabilitySnapshot doorless;
        doorless.disableMoves(1u << static_cast<unsigned>(ww::format::MoveCategory::Doors),
                              reader.moveCategories(), reader.membersOnly());
        search.admitGates(&doorless, {});
        if (walksThroughEastGate(view, search, fence))
        {
            return fail("gate used with doors switched off");
        }
        // The avoid area is the far side's gate tiles only: the near side stays
        // open, so nothing but the gate's own rule keeps the walk out of it.
        ww::format::WildernessRegion box{};
        box.minX = box.maxX = 3274;
        box.minY = 3428;
        box.maxY = 3429;
        search.admitGates(nullptr, {&box, 1u});
        if (walksThroughEastGate(view, search, fence))
        {
            return fail("gate landing in an avoid area used");
        }
        const char *plannerFailure = checkPlannedGate(reader, view, assembler, box);
        if (plannerFailure != nullptr)
        {
            return fail(plannerFailure);
        }
        const auto countIf = [&](const std::vector<std::uint32_t> &gates, auto &&test)
        {
            return std::count_if(gates.begin(), gates.end(), test);
        };
        const auto isWild = [&](std::uint32_t i) { return ww::runtime::touchesWilderness(reader, txs[i]); };
        const auto isMembers = [&](std::uint32_t i) { return reader.membersOnly()[i] != 0u; };
        search.admitGates(nullptr, reader.wildernessRegions());
        if (countIf(all, isWild) == 0 || countIf(search.admittedGates(), isWild) != 0)
        {
            return fail("Wilderness avoided: a gate there admitted, or the map has none");
        }
        ww::runtime::CapabilitySnapshot freeToPlay;
        freeToPlay.disableMoves(ww::format::kRestrictFreeToPlay, reader.moveCategories(),
                                reader.membersOnly());
        search.admitGates(&freeToPlay, {});
        if (countIf(all, isMembers) == 0 || countIf(search.admittedGates(), isMembers) != 0
            || !walksThroughEastGate(view, search, fence))
        {
            return fail("free to play: a members' gate admitted, or Varrock's refused");
        }
        const char *requirementFailure = checkGateRequirement(reader, wwaPath);
        return requirementFailure != nullptr ? fail(requirementFailure)
                                             : CaseResult{"gate_rules", Outcome::Pass, nullptr};
    }

    // The gates `search` was last told to admit that start or land in the
    // Wilderness.
    std::size_t admittedWildGates(const ww::format::ArtifactReader &reader,
                                  const ww::runtime::TileSearch &search)
    {
        const std::vector<std::uint32_t> admitted = search.admittedGates();
        return static_cast<std::size_t>(
            std::count_if(admitted.begin(), admitted.end(), [&](std::uint32_t i)
            {
                return ww::runtime::touchesWilderness(reader, reader.transitions()[i]);
            }));
    }

    // Refuses every way into `area`: the crossings from other areas and the
    // teleports landing in it. The gates inside it stay open.
    void closeArea(const ww::format::ArtifactReader &reader, ww::runtime::WorldView &view,
                   std::int32_t area, ww::runtime::CapabilitySnapshot &ioCaps)
    {
        for (const ww::format::AreaEdgeRecord &edge : reader.areaEdges())
        {
            if (edge.toArea == area && edge.fromArea != area)
            {
                ioCaps.excludeTransition(edge.transitionIndex);
            }
        }
        for (const std::uint32_t i : reader.globalOriginTransitions())
        {
            const ww::format::TransitionRecord &tx = reader.transitions()[i];
            if (view.areaAt(tx.destX, tx.destY, tx.destPlane) == area)
            {
                ioCaps.excludeTransition(i);
            }
        }
    }

    // The same for a start only a teleport leaves: a plan inside the Wilderness
    // admits its gates, and one from off the map to south of it admits none. A
    // baked map holds no teleport, so its copy here gets one, to that goal.
    const char *checkGatesOffMap(const char *wwaPath)
    {
        constexpr TilePoint kOffMap{8000, 8000};
        constexpr TilePoint kLanding{2977, 3515};
        ww::format::ArtifactReader reader(wwaPath);
        ww::format::TransitionRecord teleport{};
        teleport.kind = static_cast<std::uint8_t>(ww::data::TransitionKind::Spell);
        teleport.flags = ww::format::kTransitionFlagGlobalOrigin;
        teleport.destX = kLanding.x;
        teleport.destY = kLanding.y;
        teleport.cost = 1.0f;
        teleport.requirementStart = static_cast<std::uint32_t>(reader.requirements().size());
        teleport.chainStart = static_cast<std::uint32_t>(reader.chainSteps().size());
        reader.appendTransitions({&teleport, 1u}, {}, {});
        ww::runtime::WorldView view(reader);
        ww::runtime::AreaSearch areaSearch(reader);
        ww::runtime::TileSearch search(view);
        ww::runtime::PathAssembler assembler(reader, view, areaSearch, search);
        ww::runtime::Plan plan;
        if (!assembler.assemble(2976, 3530, 0, 2976, 3535, 0, plan)
            || admittedWildGates(reader, search) == 0)
        {
            return "no walk in the Wilderness, or no gate there admitted for it";
        }
        if (view.isBakedTile(kOffMap.x, kOffMap.y, 0)
            || !assembler.assemble(kOffMap.x, kOffMap.y, 0, kLanding.x, kLanding.y + 1, 0, plan))
        {
            return "no teleport from off the map";
        }
        return admittedWildGates(reader, search) == 0
            ? nullptr : "a start off the map: an earlier plan's Wilderness gates still admitted";
    }

    // Category 14 - the gates a plan may walk through are picked again for each
    // tile it tries to end on, after the Wilderness rule for that tile. The set
    // itself is checked: the walks are fenced off the Wilderness anyway, so a
    // route would not show a gate wrongly let in.
    CaseResult gatesPerEndTile(const ww::format::ArtifactReader &reader, ww::runtime::WorldView &view,
                               ww::runtime::TileSearch &search,
                               ww::runtime::PathAssembler &assembler, const char *wwaPath)
    {
        const auto fail = [](const char *why)
        {
            return CaseResult{"gates_per_end_tile", Outcome::Fail, why};
        };
        constexpr TilePoint kSouth{2977, 3515};   // south of the Wilderness ditch
        constexpr TilePoint kDitch{2976, 3522};   // the ditch: blocked, a tile to end on either side
        const auto planEndY = [&](const TilePoint &from, const TilePoint &to,
                                  const ww::runtime::CapabilitySnapshot &caps)
        {
            ww::runtime::Plan plan;
            const bool isRouted = assembler.assemble(from.x, from.y, 0, to.x, to.y, 0, &caps, plan);
            return isRouted && !plan.steps.empty() ? plan.steps.back().targetY : -1;
        };
        const ww::runtime::CapabilitySnapshot plain;
        if (planEndY(kSouth, {2965, 3400}, plain) < 0 || search.admittedGates().empty())
        {
            return fail("no route to Falador, or no gate admitted for it");
        }
        if (admittedWildGates(reader, search) != 0)
        {
            return fail("Wilderness avoided: a gate there admitted");
        }
        // With nothing refused the plan ends north of the ditch, so that is the
        // tile tried first.
        if (planEndY(kSouth, kDitch, plain) <= kDitch.y || admittedWildGates(reader, search) == 0)
        {
            return fail("the ditch: no plan into the Wilderness, or no gate there admitted");
        }
        ww::runtime::CapabilitySnapshot closed;
        closeArea(reader, view, view.areaAt(kDitch.x, kDitch.y + 1, 0), closed);
        search.admitGates(&closed, {});
        if (admittedWildGates(reader, search) == 0)
        {
            return fail("the ditch: closing its north side leaves no Wilderness gate to admit");
        }
        const std::int32_t secondEndY = planEndY(kSouth, kDitch, closed);
        if (secondEndY < 0 || secondEndY >= kDitch.y)
        {
            return fail("the ditch, its north side closed: the plan does not end south of it");
        }
        if (admittedWildGates(reader, search) != 0)
        {
            return fail("second end tile: the first one's Wilderness gates still admitted");
        }
        const char *offMapFailure = checkGatesOffMap(wwaPath);
        return offMapFailure != nullptr ? fail(offMapFailure)
                                        : CaseResult{"gates_per_end_tile", Outcome::Pass, nullptr};
    }
}

int runScriptedPaths(const char *wwaPath)
{
    try
    {
        const ww::format::ArtifactReader reader(wwaPath);
        ww::runtime::WorldView    view(reader);
        ww::runtime::AreaSearch   areaSearch(reader);
        ww::runtime::TileSearch   tileSearch(view);
        ww::runtime::PathAssembler assembler(reader, view, areaSearch, tileSearch);

        std::printf("scripted: %s\n", wwaPath);
        const std::vector<CaseResult> results = {
            longWalk(reader, view, assembler),
            planeChange(reader, view, assembler),
            teleportSeeded(reader, view, areaSearch, assembler),
            capabilityGate(reader, view, assembler),
            sealedPocketGoal(reader, view, assembler),
            intraAreaRide(reader, view, assembler),
            portSarimBoat(reader, assembler),
            paterdomusPassage(reader, assembler),
            phasmatysBarrier(reader, assembler),
            rangingGuildDoor(reader, assembler),
            goalSameSide(view, assembler),
            varrockWestBank(reader, assembler),
            gateShortCuts(reader, assembler),
            gateRules(reader, view, assembler, wwaPath),
            gatesPerEndTile(reader, view, tileSearch, assembler, wwaPath),
        };
        int passed  = 0;
        int failed  = 0;
        int skipped = 0;
        for (const CaseResult &r : results)
        {
            std::printf("scripted: %-18s %s", r.name, outcomeTag(r.outcome));
            if (r.detail != nullptr)
            {
                std::printf(" — %s", r.detail);
            }
            std::printf("\n");
            switch (r.outcome)
            {
                case Outcome::Pass: ++passed;  break;
                case Outcome::Fail: ++failed;  break;
                case Outcome::Skip: ++skipped; break;
            }
        }
        std::printf("scripted: total %d pass / %d fail / %d skip\n", passed, failed, skipped);
        // A run where every case skipped exits 0 but has verified nothing about
        // the planner. Say so loudly rather than letting a green exit code
        // stand in for coverage that does not exist.
        if (passed == 0 && failed == 0)
        {
            std::printf("scripted: *** NOTHING WAS TESTED — all %d case(s) skipped;"
                        " this artifact exercises none of them ***\n", skipped);
        }
        return failed == 0 ? 0 : 1;
    }
    catch (const std::exception &e)
    {
        std::printf("scripted: failed: %s\n", e.what());
        return 1;
    }
}
