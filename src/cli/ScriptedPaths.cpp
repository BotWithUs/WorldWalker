#include "cli/ScriptedPaths.h"

#include "data/Transitions.h"
#include "format/Artifact.h"
#include "format/ArtifactReader.h"
#include "format/MoveCategory.h"
#include "runtime/AreaSearch.h"
#include "runtime/CapabilitySnapshot.h"
#include "runtime/PathAssembler.h"
#include "runtime/TileScan.h"
#include "runtime/TileSearch.h"
#include "runtime/WorldView.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <span>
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
//   elemental_altars - the Fire ruins lead to a tile beside the altar, and the
//                      exit portals of the Fire, Air, Water and Earth altars
//                      sit on their real tiles and lead back out, for members
//                      and free players alike (named routes; a missing row is
//                      a FAIL, not a skip).
//   altar_entrances  - the Air, Water and Cosmic ruins let in a player who
//                      holds the talisman or any one of its replacements, and
//                      nobody else, and Cosmic only after Lost City; the
//                      portal inside leads back to Varrock
//                      (named routes; a missing row is a FAIL, not a skip).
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

    // One elemental altar island: its exit portal and that loc's tile, a stand
    // tile beside the altar, and a tile outside its ruins. Plane 0 throughout.
    struct AltarIsland
    {
        const char  *name;
        std::int32_t portal;
        TilePoint    portalTile;
        TilePoint    besideAltar;
        TilePoint    outside;
    };

    constexpr std::int32_t kFireRuins = 2456;
    constexpr AltarIsland kFireAltar =
        {"Fire", 2469, {2605, 4829}, {2593, 4827}, {3314, 3250}};
    constexpr AltarIsland kAltarIslands[] = {
        kFireAltar,
        {"Air", 2465, {2848, 4822}, {2849, 4830}, {3128, 3407}},
        {"Water", 2467, {3499, 4833}, {3488, 4831}, {3165, 3181}},
        {"Earth", 2468, {2658, 4825}, {2658, 4839}, {3304, 3475}},
    };

    // True when the map square holding `tile` has any standable ground.
    bool hasGround(ww::runtime::WorldView &view, const TilePoint &tile)
    {
        constexpr std::int32_t kSquareTiles = 64;
        const std::int32_t baseX = tile.x - tile.x % kSquareTiles;
        const std::int32_t baseY = tile.y - tile.y % kSquareTiles;
        for (std::int32_t y = baseY; y < baseY + kSquareTiles; ++y)
        {
            for (std::int32_t x = baseX; x < baseX + kSquareTiles; ++x)
            {
                if (view.isStandable(x, y, 0))
                {
                    return true;
                }
            }
        }
        return false;
    }

    // True when `objectId` has a baked row and every one starts at `tile`.
    bool startsOnlyAt(const ww::format::ArtifactReader &reader, std::int32_t objectId,
                      const TilePoint &tile)
    {
        const auto baked = reader.transitions().first(reader.bakedTransitions());
        bool hasRow = false;
        for (const ww::format::TransitionRecord &tx : baked)
        {
            if (tx.objectId != objectId)
            {
                continue;
            }
            if (tx.originX != tile.x || tx.originY != tile.y || tx.originPlane != 0)
            {
                return false;
            }
            hasRow = true;
        }
        return hasRow;
    }

    // True when the plan between two plane-0 tiles takes `objectId`, both for a
    // member and for a free-to-play account.
    bool everyoneTakes(const ww::format::ArtifactReader &reader,
                       ww::runtime::PathAssembler &assembler, const TilePoint &from,
                       const TilePoint &to, std::int32_t objectId)
    {
        ww::runtime::CapabilitySnapshot member;
        ww::runtime::CapabilitySnapshot freePlayer;
        freePlayer.disableMoves(ww::format::kRestrictFreeToPlay, reader.moveCategories(),
                                reader.membersOnly());
        return takes(routeObjects(reader, assembler, member, from.x, from.y, to.x, to.y), objectId)
            && takes(routeObjects(reader, assembler, freePlayer, from.x, from.y, to.x, to.y),
                     objectId);
    }

    // Category 9 - named routes: the elemental altar islands. When the game
    // rebuilds an island, a dataset row left on the old layout is dropped by
    // the bake or starts tiles away from its portal. So a missing or misplaced
    // row FAILS here; the case skips only on a map without any of the islands.
    CaseResult elementalAltars(const ww::format::ArtifactReader &reader,
                               ww::runtime::WorldView &view,
                               ww::runtime::PathAssembler &assembler)
    {
        const bool hasIslands = std::any_of(std::begin(kAltarIslands), std::end(kAltarIslands),
            [&view](const AltarIsland &island) { return hasGround(view, island.portalTile); });
        if (!hasIslands)
        {
            return {"elemental_altars", Outcome::Skip, "the map has no altar islands"};
        }
        int faults = 0;
        for (const AltarIsland &island : kAltarIslands)
        {
            if (!startsOnlyAt(reader, island.portal, island.portalTile))
            {
                std::printf("scripted:   %s altar: portal %d has no row at its tile (%d,%d)\n",
                            island.name, island.portal, island.portalTile.x, island.portalTile.y);
                ++faults;
            }
            if (!everyoneTakes(reader, assembler, island.besideAltar, island.outside, island.portal))
            {
                std::printf("scripted:   %s altar: no route out through portal %d\n",
                            island.name, island.portal);
                ++faults;
            }
        }
        if (!everyoneTakes(reader, assembler, kFireAltar.outside, kFireAltar.besideAltar,
                           kFireRuins))
        {
            std::printf("scripted:   Fire altar: no route in through ruins %d\n", kFireRuins);
            ++faults;
        }
        if (faults != 0)
        {
            return {"elemental_altars", Outcome::Fail, "an altar row is missing or misplaced"};
        }
        return {"elemental_altars", Outcome::Pass, nullptr};
    }

    // What an altar's ruins ask for: an item held, an item worn, a varbit set
    // (0 for none). `isMembers` marks one that fails on a free world.
    struct AltarKey
    {
        const char  *name;
        std::int32_t item;
        std::int32_t wornItem;
        std::int32_t varbit;
        bool         isMembers;
    };

    // One altar with a gated way in: its ruins and portal, their loc tiles, a
    // stand tile beside the altar, and the three keys that are its own.
    struct AltarWay
    {
        const char  *name;
        std::int32_t ruins;
        TilePoint    ruinsTile;
        std::int32_t portal;
        TilePoint    besideAltar;
        bool         isFreeToPlay;
        std::int32_t talisman;
        std::int32_t tiara;
        std::int32_t staff;
        std::int32_t hoodVarbit;    // the wicked hood ate this talisman; 0 = always counts
        std::int32_t questVarp;     // the quest that opens the way to the ruins; 0 = none
        std::int32_t questDone;     // its value once the quest is complete
    };

    constexpr TilePoint kVarrock{3213, 3424};
    constexpr std::int32_t kWickedHood = 22332;
    constexpr AltarWay kAltarWays[] = {
        {"Air", 2452, {3126, 3404}, 2465, {2849, 4830}, true, 1438, 5527, 13630, 0, 0, 0},
        {"Water", 2454, {3182, 3157}, 2467, {3488, 4831}, true, 1444, 5531, 13632, 15015, 0, 0},
        {"Cosmic", 2458, {2407, 4376}, 2471, {2142, 4836}, false, 1454, 5539, 13636, 15019,
         2551, 6},
    };

    ww::runtime::CapabilitySnapshot holding(const AltarKey &key)
    {
        ww::runtime::CapabilitySnapshot caps;
        if (key.item != 0)
        {
            caps.setItemCount(key.item, 1);
        }
        if (key.wornItem != 0)
        {
            caps.setItemCount(key.wornItem, 1);
            caps.setItemWorn(key.wornItem, true);
        }
        if (key.varbit != 0)
        {
            caps.setVarbit(key.varbit, 1);
        }
        return caps;
    }

    // Everything that opens `way`: its own three keys, the hood, and the
    // omni and ethereal ones every altar takes. The ethereal heads act as the
    // hood, so they need its unlock too.
    std::vector<AltarKey> keysOf(const AltarWay &way)
    {
        return {
            {"talisman", way.talisman, 0, 0, false},
            {"tiara", way.tiara, 0, 0, false},
            {"talisman staff", way.staff, 0, 0, false},
            {"wicked hood", kWickedHood, 0, way.hoodVarbit, false},
            {"omni-talisman", 13649, 0, 0, true},
            {"omni-tiara", 13655, 0, 0, false},
            {"omni-talisman staff", 13642, 0, 0, false},
            {"law ethereal head", 0, 32342, way.hoodVarbit, false},
            {"blood ethereal head", 0, 32347, way.hoodVarbit, false},
            {"death ethereal head", 0, 32352, way.hoodVarbit, false},
            {"infinity ethereal head", 0, 32357, way.hoodVarbit, false},
        };
    }

    // What must not open `way`: nothing at all, the elemental talisman (the
    // ruins' Enter option ignores it), an ethereal head in the pack, another
    // altar's talisman, and a hood, or an ethereal head standing in for it,
    // that has not eaten this altar's.
    std::vector<AltarKey> refusedAt(const AltarWay &way)
    {
        std::vector<AltarKey> refused = {
            {"nothing", 0, 0, 0, false},
            {"elemental talisman", 5516, 0, 0, false},
            {"ethereal head in the pack", 32357, 0, way.hoodVarbit, false},
            {"earth talisman", 1440, 0, 0, false},
        };
        if (way.hoodVarbit != 0)
        {
            refused.push_back({"empty wicked hood", kWickedHood, 0, 0, false});
            refused.push_back({"law ethereal head, empty hood", 0, 32342, 0, false});
            refused.push_back({"blood ethereal head, empty hood", 0, 32347, 0, false});
            refused.push_back({"death ethereal head, empty hood", 0, 32352, 0, false});
            refused.push_back({"infinity ethereal head, empty hood", 0, 32357, 0, false});
        }
        return refused;
    }

    // Count, and print, the ways in and out of `way` that go wrong.
    int countWayFaults(const ww::format::ArtifactReader &reader,
                       ww::runtime::PathAssembler &assembler, const AltarWay &way)
    {
        int faults = 0;
        const auto expect = [&](bool isRight, const char *what, const char *with)
        {
            if (!isRight)
            {
                std::printf("scripted:   %s altar: %s (%s)\n", way.name, what, with);
                ++faults;
            }
        };
        const auto enter = [&](const AltarKey &key, bool isFree, std::int32_t questValue)
        {
            ww::runtime::CapabilitySnapshot caps = holding(key);
            if (way.questVarp != 0)
            {
                caps.setVarp(way.questVarp, questValue);
            }
            if (isFree)
            {
                caps.disableMoves(ww::format::kRestrictFreeToPlay, reader.moveCategories(),
                                  reader.membersOnly());
            }
            return routeObjects(reader, assembler, caps, kVarrock.x, kVarrock.y,
                                way.besideAltar.x, way.besideAltar.y);
        };
        expect(startsOnlyAt(reader, way.ruins, way.ruinsTile), "no row at the ruins' tile", "map");
        for (const AltarKey &key : keysOf(way))
        {
            expect(takes(enter(key, false, way.questDone), way.ruins), "no route in", key.name);
            const bool isOpenToFree = way.isFreeToPlay && !key.isMembers;
            expect(takes(enter(key, true, way.questDone), way.ruins) == isOpenToFree,
                   isOpenToFree ? "no free-to-play route in" : "free-to-play route in", key.name);
            if (way.questVarp != 0)
            {
                expect(enter(key, false, way.questDone - 1).empty(), "let in before the quest",
                       key.name);
            }
        }
        for (const AltarKey &key : refusedAt(way))
        {
            expect(enter(key, false, way.questDone).empty(), "let in", key.name);
        }
        ww::runtime::CapabilitySnapshot none;
        expect(takes(routeObjects(reader, assembler, none, way.besideAltar.x, way.besideAltar.y,
                                  kVarrock.x, kVarrock.y), way.portal), "no route out", "nothing");
        return faults;
    }

    // Category 10 - named routes: into the Air, Water and Cosmic altars from
    // Varrock and back. The ruins' rows once named no loc (or a tree), so the
    // bake dropped them; a missing row therefore FAILS here. Skips only on a
    // map without any of the three islands.
    CaseResult altarEntrances(const ww::format::ArtifactReader &reader,
                              ww::runtime::WorldView &view,
                              ww::runtime::PathAssembler &assembler)
    {
        const bool hasIslands = std::any_of(std::begin(kAltarWays), std::end(kAltarWays),
            [&view](const AltarWay &way) { return hasGround(view, way.besideAltar); });
        if (!hasIslands)
        {
            return {"altar_entrances", Outcome::Skip, "the map has no altar islands"};
        }
        int faults = 0;
        for (const AltarWay &way : kAltarWays)
        {
            faults += countWayFaults(reader, assembler, way);
        }
        if (faults != 0)
        {
            return {"altar_entrances", Outcome::Fail, "an altar's ruins admit the wrong players"};
        }
        return {"altar_entrances", Outcome::Pass, nullptr};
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
            elementalAltars(reader, view, assembler),
            altarEntrances(reader, view, assembler),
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
