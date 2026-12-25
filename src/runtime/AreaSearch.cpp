#include "runtime/AreaSearch.h"

#include "format/Artifact.h"
#include "runtime/TeleportPolicy.h"
#include "runtime/TileScan.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace ww::runtime
{
    namespace
    {
        // Orders the open vector as a binary min-heap on f-score: the std heap
        // functions surface the *greatest* element under the comparator, so
        // "greater priority" here means "worse", keeping the cheapest on top.
        struct ByPriority
        {
            bool operator()(const OpenEntry &a, const OpenEntry &b) const
            {
                return a.priority > b.priority;
            }
        };
    }

    AreaSearch::AreaSearch(const format::ArtifactReader &reader)
        : artifact(&reader),
          areaCount(static_cast<uint32_t>(reader.areaNodes().size())),
          heuristic(reader)
    {
        buildAdjacency();
        // Contents of the AoS scratch are gated by per-entry epochStamp, so
        // the initial values of the other fields are irrelevant — only the
        // epoch stamp itself must start at zero so the first query
        // (epoch == 1) sees every entry as stale. Zero-init the whole row
        // for cleanliness. One entry per area, per same-area edge, and one
        // for the goal.
        scratch.assign(static_cast<std::size_t>(goalNode) + 1u, AreaScratch{});
    }

    // Counting sort of the fromArea-sorted edge list into CSR offsets: edges are
    // grouped by ascending fromArea, so a prefix sum of per-area counts yields
    // each area's contiguous edge slice in the global edge array.
    void AreaSearch::buildAdjacency()
    {
        edgeOffset.assign(static_cast<std::size_t>(areaCount) + 1u, 0u);
        const std::span<const format::AreaEdgeRecord> edges = artifact->areaEdges();
        for (const format::AreaEdgeRecord &edge : edges)
        {
            if (isValidArea(edge.fromArea))
            {
                ++edgeOffset[static_cast<uint32_t>(edge.fromArea) + 1u];
            }
        }
        for (uint32_t a = 0; a < areaCount; ++a)
        {
            edgeOffset[a + 1u] += edgeOffset[a];
        }
        intraSlot.assign(edges.size(), -1);
        hasIntraEdge.assign(areaCount, 0u);
        for (std::size_t i = 0; i < edges.size(); ++i)
        {
            if (isRide(edges[i]))
            {
                intraSlot[i] = static_cast<int32_t>(intraEdge.size());
                intraEdge.push_back(static_cast<uint32_t>(i));
                hasIntraEdge[static_cast<uint32_t>(edges[i].fromArea)] = 1u;
            }
        }
        goalNode = areaCount + static_cast<uint32_t>(intraEdge.size());
    }

    // A same-area edge can only win a search that prices walks as straight lines
    // when it is cheaper than the straight line between its own ends. A gate
    // (one tile across, cost 3) never is, so it gets no node here: hundreds of
    // them in the mainland's area would each re-relax every edge that leaves it.
    bool AreaSearch::isRide(const format::AreaEdgeRecord &edge) const
    {
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        if (edge.fromArea != edge.toArea || !isValidArea(edge.fromArea)
            || edge.transitionIndex >= transitions.size())
        {
            return false;
        }
        const format::TransitionRecord &tx = transitions[edge.transitionIndex];
        return edge.cost < octileDistance(tx.destX - tx.originX, tx.destY - tx.originY);
    }

    bool AreaSearch::hasIntraAreaEdges(int32_t area) const
    {
        return isValidArea(area) && hasIntraEdge[static_cast<uint32_t>(area)] != 0u;
    }

    uint32_t AreaSearch::areaOfNode(uint32_t node) const
    {
        if (node < areaCount)
        {
            return node;
        }
        const std::span<const format::AreaEdgeRecord> edges = artifact->areaEdges();
        return static_cast<uint32_t>(edges[intraEdge[node - areaCount]].fromArea);
    }

    void AreaSearch::offer(uint32_t v, float cost, int32_t fromNode, int32_t via, float estimate)
    {
        if (cost >= bestCostOf(v))
        {
            return;
        }
        AreaScratch &dst = scratch[v];
        dst.bestCost = cost;
        dst.cameFromArea = fromNode;
        dst.cameFromEdge = via;
        dst.settled = 0u;
        dst.epochStamp = epoch;
        openHeap.push_back({cost + estimate, static_cast<int32_t>(v)});
        std::push_heap(openHeap.begin(), openHeap.end(), ByPriority{});
    }

    void AreaSearch::relaxWalkAware(uint32_t u, std::span<const format::AreaEdgeRecord> edges,
                                    const AltHeuristic &h, bool isFiltering)
    {
        const uint32_t uArea = areaOfNode(u);
        const bool isInGoalArea = static_cast<int32_t>(uArea) == currentGoalArea;
        const float uCost = scratch[u].bestCost;
        int32_t entryX = 0;
        int32_t entryY = 0;
        entryTileOf(u, entryX, entryY);
        for (uint32_t i = edgeOffset[uArea]; i < edgeOffset[uArea + 1u]; ++i)
        {
            const format::AreaEdgeRecord &edge = edges[i];
            const int32_t slot = intraSlot[i];
            // Inside goalArea the route has arrived; it goes on only to ride
            // across the area, never out of it and back in.
            if (!isValidArea(edge.toArea) || (isInGoalArea && slot < 0)
                || (isFiltering && !isTransitionAdmitted(edge.transitionIndex)))
            {
                continue;
            }
            const float nd = uCost + edge.cost + approachCost(entryX, entryY, edge);
            const uint32_t v = slot < 0 ? static_cast<uint32_t>(edge.toArea)
                                        : areaCount + static_cast<uint32_t>(slot);
            const float estimate = h.estimate(static_cast<uint32_t>(edge.toArea));
            offer(v, nd, static_cast<int32_t>(u), static_cast<int32_t>(i), estimate);
            if (edge.toArea == currentGoalArea)
            {
                offer(goalNode, nd + walkToGoal(edge.transitionIndex), static_cast<int32_t>(u),
                      static_cast<int32_t>(i), 0.0f);
            }
        }
    }

    void AreaSearch::resetScratch()
    {
        // Bump the epoch so every stale entry in scratch reads as unset
        // (via bestCostOf / isSettled). On wraparound (UINT32_MAX -> 0) the
        // stamps would collide with a fresh epoch == 0, so zero the stamps
        // and restart at epoch == 1. Wraparound never happens in practice
        // (4 billion queries on one AreaSearch) but the branch is one
        // compare and keeps correctness independent of usage.
        ++epoch;
        if (epoch == 0u)
        {
            for (AreaScratch &s : scratch)
            {
                s.epochStamp = 0u;
            }
            epoch = 1u;
        }
        openHeap.clear();
    }

    void AreaSearch::relaxOpen(int32_t u, std::span<const format::AreaEdgeRecord> edges,
                                const AltHeuristic &h)
    {
        const uint32_t ua = static_cast<uint32_t>(u);
        // u was just popped from the heap, so its bestCost is by construction
        // current — read scratch[ua].bestCost directly without the bestCostOf
        // gate. Stale-vs-current is only ambiguous for unvisited neighbours.
        const float uCost = scratch[ua].bestCost;
        int32_t entryX = 0;
        int32_t entryY = 0;
        entryTileOf(ua, entryX, entryY);
        for (uint32_t i = edgeOffset[ua]; i < edgeOffset[ua + 1u]; ++i)
        {
            const int32_t v = edges[i].toArea;
            if (!isValidArea(v) || v == u)
            {
                continue;
            }
            const float nd = uCost + edges[i].cost + approachCost(entryX, entryY, edges[i]);
            const uint32_t vu = static_cast<uint32_t>(v);
            if (nd >= bestCostOf(vu))
            {
                continue;
            }
            AreaScratch &dst = scratch[vu];
            dst.bestCost = nd;
            dst.cameFromArea = u;
            dst.cameFromEdge = static_cast<int32_t>(i);
            dst.settled = 0u;
            dst.epochStamp = epoch;
            openHeap.push_back({nd + h.estimate(vu), v});
            std::push_heap(openHeap.begin(), openHeap.end(), ByPriority{});
        }
    }

    void AreaSearch::relaxFiltered(int32_t u, std::span<const format::AreaEdgeRecord> edges,
                                    const AltHeuristic &h)
    {
        const uint32_t ua = static_cast<uint32_t>(u);
        const float uCost = scratch[ua].bestCost;
        int32_t entryX = 0;
        int32_t entryY = 0;
        entryTileOf(ua, entryX, entryY);
        for (uint32_t i = edgeOffset[ua]; i < edgeOffset[ua + 1u]; ++i)
        {
            const int32_t v = edges[i].toArea;
            if (!isValidArea(v) || v == u)
            {
                continue;
            }
            if (!isTransitionAdmitted(edges[i].transitionIndex))
            {
                continue;
            }
            const float nd = uCost + edges[i].cost + approachCost(entryX, entryY, edges[i]);
            const uint32_t vu = static_cast<uint32_t>(v);
            if (nd >= bestCostOf(vu))
            {
                continue;
            }
            AreaScratch &dst = scratch[vu];
            dst.bestCost = nd;
            dst.cameFromArea = u;
            dst.cameFromEdge = static_cast<int32_t>(i);
            dst.settled = 0u;
            dst.epochStamp = epoch;
            openHeap.push_back({nd + h.estimate(vu), v});
            std::push_heap(openHeap.begin(), openHeap.end(), ByPriority{});
        }
    }

    // Look up the edge's TransitionRecord and require every RequirementRecord in
    // its run to be satisfied. A null snapshot accepts all edges; a malformed
    // record range or bad transitionIndex is treated as failure so the search
    // never relaxes an edge whose gate cannot be evaluated.
    bool AreaSearch::meetsTransitionRequirements(uint32_t transitionIndex) const
    {
        if (currentSnapshot == nullptr)
        {
            return true;
        }
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        if (transitionIndex >= transitions.size())
        {
            return false;
        }
        if (currentSnapshot->isTransitionExcluded(transitionIndex))
        {
            return false;
        }
        const format::TransitionRecord &tx = transitions[transitionIndex];
        if (tx.requirementCount == 0u)
        {
            return true;
        }
        const std::span<const format::RequirementRecord> reqs = artifact->requirements();
        const uint64_t end = static_cast<uint64_t>(tx.requirementStart) + tx.requirementCount;
        if (end > reqs.size())
        {
            return false;
        }
        return meetsRequirements(currentSnapshot,
                                 reqs.subspan(tx.requirementStart, tx.requirementCount),
                                 static_cast<data::TransitionKind>(tx.kind));
    }

    bool AreaSearch::isTransitionAdmitted(uint32_t transitionIndex) const
    {
        if (!meetsTransitionRequirements(transitionIndex))
        {
            return false;
        }
        if (!isCurrentWildernessAvoided && currentAvoidBoxes.empty())
        {
            return true;
        }
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        if (transitionIndex >= transitions.size())
        {
            return false;
        }
        const format::TransitionRecord &tx = transitions[transitionIndex];
        return !(isCurrentWildernessAvoided && touchesWilderness(*artifact, tx))
            && !touchesBoxes(currentAvoidBoxes, tx);
    }

    // Push every valid FrontierSeed onto the open heap as an alternative entry
    // to startArea: arrive in destArea at seed.cost (with cameFromArea sentinel
    // -2 marking "via teleport" and cameFromEdge holding the seed's transition
    // index so reconstruct can recover the leading teleport). A seed costing at
    // least as much as the current bestCost is ignored — walking already wins,
    // or another seed already dominates this destination.
    //
    // Defensive re-validation: the caller (PathAssembler::buildGlobalTeleportSeeds)
    // already filters for kTransitionFlagGlobalOrigin and capability requirements,
    // but we re-check both here so a future caller that hand-rolls seeds cannot
    // bypass the gate. The cost of a per-seed bounds + flag + requirement check
    // is negligible against the search itself, and it eliminates a class of
    // "seeded unauthorized teleport" bugs at the boundary.
    void AreaSearch::seedFrontier(std::span<const FrontierSeed> seeds,
                                  const AltHeuristic &h)
    {
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        for (const FrontierSeed &seed : seeds)
        {
            if (!isValidArea(seed.destArea))
            {
                continue;
            }
            if (seed.transitionIndex >= transitions.size())
            {
                continue;
            }
            const format::TransitionRecord &tx = transitions[seed.transitionIndex];
            if ((tx.flags & format::kTransitionFlagGlobalOrigin) == 0u)
            {
                continue;
            }
            if (!isTransitionAdmitted(seed.transitionIndex))
            {
                continue;
            }
            // A landing in the goal area still has the walk to the goal ahead:
            // walk-aware, that is the goal node's offer; anywhere else the
            // next edge's approach charges the walk.
            const uint32_t a = static_cast<uint32_t>(seed.destArea);
            const auto via = static_cast<int32_t>(seed.transitionIndex);
            offer(a, seed.cost, -2, via, h.estimate(a));
            if (currentEndpoints != nullptr && seed.destArea == currentGoalArea)
            {
                offer(goalNode, seed.cost + walkToGoal(seed.transitionIndex), -2, via, 0.0f);
            }
        }
    }

    void AreaSearch::entryTileOf(uint32_t u, int32_t &outX, int32_t &outY) const
    {
        if (currentEndpoints == nullptr)
        {
            return;
        }
        outX = currentEndpoints->startX;
        outY = currentEndpoints->startY;
        const AreaScratch &s = scratch[u];
        if (s.cameFromArea == -1 || s.cameFromEdge < 0)
        {
            return;
        }
        // A seeded arrival records its teleport's transition index; an edge
        // arrival records the edge, whose transition says where it landed.
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        const std::span<const format::AreaEdgeRecord> edges = artifact->areaEdges();
        uint32_t transitionIndex = static_cast<uint32_t>(s.cameFromEdge);
        if (s.cameFromArea != -2)
        {
            if (transitionIndex >= edges.size())
            {
                return;
            }
            transitionIndex = edges[transitionIndex].transitionIndex;
        }
        if (transitionIndex < transitions.size())
        {
            outX = transitions[transitionIndex].destX;
            outY = transitions[transitionIndex].destY;
        }
    }

    float AreaSearch::approachCost(int32_t entryX, int32_t entryY,
                                   const format::AreaEdgeRecord &edge) const
    {
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        if (currentEndpoints == nullptr || edge.transitionIndex >= transitions.size())
        {
            return 0.0f;
        }
        const format::TransitionRecord &tx = transitions[edge.transitionIndex];
        if ((tx.flags & format::kTransitionFlagGlobalOrigin) != 0u)
        {
            return 0.0f;
        }
        return octileDistance(tx.originX - entryX, tx.originY - entryY);
    }

    float AreaSearch::walkToGoal(uint32_t transitionIndex) const
    {
        const std::span<const format::TransitionRecord> transitions = artifact->transitions();
        if (currentEndpoints == nullptr || transitionIndex >= transitions.size())
        {
            return 0.0f;
        }
        const format::TransitionRecord &tx = transitions[transitionIndex];
        return octileDistance(tx.destX - currentEndpoints->goalX,
                              tx.destY - currentEndpoints->goalY);
    }

    // Trace the predecessor chain from goal back to either startArea (normal
    // walk-out path) or a frontier-seeded destination (cameFromArea sentinel
    // -2; the chain terminates there and outPath.leadingTransition captures the
    // seed's transition index). The reversed steps front the route's entry area
    // — startArea or the teleport's destArea — so PathAssembler can drive its
    // cursor from a single uniform front-to-back iteration.
    void AreaSearch::reconstruct(int32_t startArea, int32_t goalArea, AreaPath &outPath) const
    {
        outPath.cost = scratch[static_cast<uint32_t>(goalArea)].bestCost;
        int32_t area = goalArea;
        while (area != startArea)
        {
            const AreaScratch &s = scratch[static_cast<uint32_t>(area)];
            const int32_t prev = s.cameFromArea;
            if (prev == -2)
            {
                outPath.leadingTransition = s.cameFromEdge;
                outPath.steps.push_back({area, -1});
                std::reverse(outPath.steps.begin(), outPath.steps.end());
                return;
            }
            outPath.steps.push_back({area, s.cameFromEdge});
            area = prev;
        }
        outPath.steps.push_back({startArea, -1});
        std::reverse(outPath.steps.begin(), outPath.steps.end());
    }

    // As reconstruct, from the goal node. Its predecessor is the node the
    // last edge left (or -1: the start is in goalArea and the route walks,
    // or -2: a seeded teleport lands in goalArea), and a same-area edge's node
    // reports its area, so a ride shows as two steps in one area.
    void AreaSearch::reconstructGoal(int32_t startArea, AreaPath &outPath) const
    {
        const AreaScratch &goal = scratch[goalNode];
        outPath.cost = goal.bestCost;
        if (goal.cameFromArea == -1)
        {
            outPath.steps.push_back({startArea, -1});
            return;
        }
        if (goal.cameFromArea == -2)
        {
            outPath.leadingTransition = goal.cameFromEdge;
            outPath.steps.push_back({currentGoalArea, -1});
            return;
        }
        outPath.steps.push_back({currentGoalArea, goal.cameFromEdge});
        int32_t node = goal.cameFromArea;
        while (node != startArea)
        {
            const AreaScratch &s = scratch[static_cast<uint32_t>(node)];
            const auto area = static_cast<int32_t>(areaOfNode(static_cast<uint32_t>(node)));
            if (s.cameFromArea == -2)
            {
                outPath.leadingTransition = s.cameFromEdge;
                outPath.steps.push_back({area, -1});
                std::reverse(outPath.steps.begin(), outPath.steps.end());
                return;
            }
            outPath.steps.push_back({area, s.cameFromEdge});
            node = s.cameFromArea;
        }
        outPath.steps.push_back({startArea, -1});
        std::reverse(outPath.steps.begin(), outPath.steps.end());
    }

    bool AreaSearch::runWalkAware(int32_t startArea,
                                  std::span<const format::AreaEdgeRecord> edges,
                                  AreaPath &outPath)
    {
        if (startArea == currentGoalArea)
        {
            offer(goalNode, octileDistance(currentEndpoints->startX - currentEndpoints->goalX,
                                           currentEndpoints->startY - currentEndpoints->goalY),
                  -1, -1, 0.0f);
        }
        const bool isFiltering = currentSnapshot != nullptr || isCurrentWildernessAvoided
            || !currentAvoidBoxes.empty();
        while (!openHeap.empty())
        {
            std::pop_heap(openHeap.begin(), openHeap.end(), ByPriority{});
            const auto u = static_cast<uint32_t>(openHeap.back().area);
            openHeap.pop_back();
            if (isSettled(u))
            {
                continue;
            }
            scratch[u].settled = 1u;
            if (u == goalNode)
            {
                reconstructGoal(startArea, outPath);
                return true;
            }
            relaxWalkAware(u, edges, heuristic, isFiltering);
        }
        return false;
    }

    bool AreaSearch::findPath(int32_t startArea, int32_t goalArea, AreaPath &outPath)
    {
        return findPath(startArea, goalArea, nullptr, {}, outPath);
    }

    bool AreaSearch::findPath(int32_t startArea, int32_t goalArea,
                              const CapabilitySnapshot *capabilities, AreaPath &outPath)
    {
        return findPath(startArea, goalArea, capabilities, {}, outPath);
    }

    bool AreaSearch::findPath(int32_t startArea, int32_t goalArea,
                              const CapabilitySnapshot *capabilities,
                              std::span<const FrontierSeed> seeds, AreaPath &outPath)
    {
        return findPath(startArea, goalArea, capabilities, seeds, nullptr, false, {}, outPath);
    }

    bool AreaSearch::findPath(int32_t startArea, int32_t goalArea,
                              const CapabilitySnapshot *capabilities,
                              std::span<const FrontierSeed> seeds,
                              const SearchEndpoints *endpoints, bool isWildernessAvoided,
                              std::span<const format::WildernessRegion> avoidBoxes,
                              AreaPath &outPath)
    {
        outPath.steps.clear();
        outPath.cost = 0.0f;
        outPath.leadingTransition = -1;
        currentSnapshot = capabilities;
        currentEndpoints = endpoints;
        currentGoalArea = goalArea;
        isCurrentWildernessAvoided = isWildernessAvoided;
        currentAvoidBoxes = avoidBoxes;
        if (!isValidArea(startArea) || !isValidArea(goalArea))
        {
            return false;
        }
        const bool isWalkAware = endpoints != nullptr;
        if (startArea == goalArea && !(isWalkAware && hasIntraAreaEdges(startArea)))
        {
            outPath.steps.push_back({startArea, -1});
            return true;
        }

        const std::span<const format::AreaEdgeRecord> edges = artifact->areaEdges();
        heuristic.prepare(static_cast<uint32_t>(goalArea));
        resetScratch();

        const uint32_t startU = static_cast<uint32_t>(startArea);
        AreaScratch &startSlot = scratch[startU];
        startSlot.bestCost = 0.0f;
        startSlot.cameFromArea = -1;
        startSlot.cameFromEdge = -1;
        startSlot.settled = 0u;
        startSlot.epochStamp = epoch;
        openHeap.push_back({heuristic.estimate(startU), startArea});
        seedFrontier(seeds, heuristic);
        if (isWalkAware)
        {
            return runWalkAware(startArea, edges, outPath);
        }
        // Specialise the inner loop on the null-snapshot case so an
        // unfiltered query (bench, same-area baseline) skips the per-edge
        // requirement check entirely. relax{Open,Filtered} are otherwise
        // byte-for-byte identical, so tie-breaking is preserved.
        const bool unfiltered = currentSnapshot == nullptr && !isCurrentWildernessAvoided
            && currentAvoidBoxes.empty();
        while (!openHeap.empty())
        {
            std::pop_heap(openHeap.begin(), openHeap.end(), ByPriority{});
            const int32_t u = openHeap.back().area;
            openHeap.pop_back();
            const uint32_t uu = static_cast<uint32_t>(u);
            if (isSettled(uu))
            {
                continue;
            }
            AreaScratch &uSlot = scratch[uu];
            uSlot.settled = 1u;
            uSlot.epochStamp = epoch;
            if (u == goalArea)
            {
                reconstruct(startArea, goalArea, outPath);
                return true;
            }
            if (unfiltered)
            {
                relaxOpen(u, edges, heuristic);
            }
            else
            {
                relaxFiltered(u, edges, heuristic);
            }
        }
        return false;
    }
}
