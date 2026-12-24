#ifndef WORLDWALKER_EXEC_EXECUTOR_H
#define WORLDWALKER_EXEC_EXECUTOR_H

#include "exec/Callbacks.h"
#include "format/ArtifactReader.h"
#include "runtime/CapabilitySnapshot.h"
#include "runtime/ContextPool.h"
#include "runtime/PathAssembler.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <span>
#include <vector>

namespace ww::format
{
    struct ChainStepRecord;
    struct TransitionRecord;
}

namespace ww::runtime
{
    struct Step;
    struct SearchContext;
    class WorldView;
}

namespace ww::exec
{
    // Append to `ioExcluded` the index of every local-origin transition in
    // `transitions` on the same loc as `missing`: same loc id at the same origin
    // tile. `missing` itself is included when it is local; a global-origin
    // `missing` has no loc and matches nothing. The executor's dead-origin
    // exclusion and WW_PLAN_EXCLUDE_LOC_SIBLINGS share this one definition of
    // "the loc's rows".
    void appendTransitionsOfLoc(std::span<const format::TransitionRecord> transitions,
                                const format::TransitionRecord &missing,
                                std::vector<uint32_t> &ioExcluded);

    // Append to `ioExcluded` the index of every charter-ship transition in
    // `transitions` that lands where `refused` lands (same destination tile and
    // plane). A port the account has not unlocked refuses the voyage from every
    // dock alike: live 2026-11-16 a refused Port Sarim -> Port Phasmatys
    // charter was excluded on its own and the re-plan sailed from Catherby to
    // the same port, walk after walk. `chain` is the artifact's whole
    // chain-step pool; `refused` itself is included when it is a charter.
    void appendChartersToDestination(std::span<const format::TransitionRecord> transitions,
                                     std::span<const format::ChainStepRecord> chain,
                                     const format::TransitionRecord &refused,
                                     std::vector<uint32_t> &ioExcluded);

    // Drives one walk to completion (ADR 0008, 0010). Constructed with the
    // borrowed artifact, the borrowed search-context pool, and the host's
    // callback vtable; run(goal) owns the calling thread until arrival,
    // failure, or cancellation.
    //
    // The executor reads the player's position, short-circuits arrival when
    // already inside the acceptance set, borrows a SearchContext from the pool,
    // plans with a freshly-snapshotted capability view, and iterates the
    // resulting Walk and Transition steps. After each step it re-evaluates the
    // teleport-allowed predicate at the live position and re-plans when the
    // player has just crossed into a teleport-allowed zone — the load-bearing
    // "walk out of wilderness, then teleport" path (ADR 0009). Combat counts
    // too: in combat no teleport is planned, and the flip back out of combat
    // re-plans the same way (runtime::kInCombatVarbitId). Walk failures
    // (stuck / stall) consume one re-plan from a bounded budget and retry from
    // the live position; the budget runs out before infinite-loop pathologies
    // do.
    //
    // Walk hop: the planner's Walk steps are fine-grained, and the executor
    // clicks ahead over a leg of them (chooseHop): the furthest point of the
    // following Walks within a leg drawn per hop, in a straight line from the
    // player, so a minimap click reaches it; never past a Transition, and only
    // the next step near the Wilderness fence the game's own pathfinder does
    // not know about.
    // The steps passed over are not executed; the cursor moves straight to
    // the one clicked, so every event and re-plan names that step. Then
    // walkTo(target), and poll readPosition with sleepTicks between samples
    // (every tick once the handoff is near, so it is caught on time);
    // arrival = within the hop's radius of its target. When another Walk
    // follows, that radius is a lead drawn per hop (never under a tick of
    // travel at the observed pace), so the next click fires while the player
    // is still moving, at an uneven point; now and then a hop comes to a full
    // stop and a short idle instead. kArrivalChebyshev (or the exact tile)
    // when the next action needs one: a Transition's approach, the goal, the
    // first teleport-allowed target walking out of a no-teleport zone. A
    // stall counter (the player's tile unchanged for N ticks; the first trip
    // only re-clicks, since the game drops a click made mid forced-move) and a
    // wall-clock deadline scaled by the hop's length together detect "stuck"
    // and surface as Failed; shouldCancel
    // polled before every sleep aborts with Cancelled. The final live
    // position is written out so run() can drive re-plan / teleport-allowed
    // checks without re-reading.
    //
    // Transition step: look up the TransitionRecord by step.transitionIndex.
    // For local-origin (the common case) fire interact(objectId, originTile,
    // optionIndex); for global-origin emit TeleportInitiated and skip the
    // interact. A loc the host cannot find is skipped for a same-floor
    // crossing (an open door) and fails the transition otherwise. Then
    // iterate the embedded chain (whose first menu, when the loc's click opens
    // one, is given a second click if it stays shut: awaitFirstMenu) — for
    // each Click, poll
    // isInterfaceOpen(targetInterface) with sleepTicks between polls until it
    // opens (or the budget elapses → Failed) then runChainStep(interface,
    // component, option); for each Wait, sleepTicks(ticks). After a short
    // post-chain settle the live position is read out (the engine commits the
    // destination during the settle). Transition Failed is terminal — re-plan
    // does not retry it -- unless the walk-in after a click from range was
    // displaced or stalled (StepReport::isDisplaced, isWalkInStalled), which
    // re-plans on the stuck budget as a hop does, and with two exceptions
    // that re-plan around the transition: a local transition whose loc
    // the host cannot find is excluded (with every row on that loc) for the
    // rest of the run, and the run re-plans around it on the reroute budget,
    // so a stale row costs a detour instead of the whole walk and the plan is
    // not rebuilt onto the same dead edge. A global teleport whose chain fails
    // with the player unmoved (an item whose dialog never opened) is excluded
    // and re-planned around the same way. After an issued local transition
    // the executor waits for the player to land (awaitLanding) and then judges
    // the landing (hasMissedLanding): by distance to the destination, and for
    // a local transition also by which area of the baked grid the player
    // stands in, since a refused stile two tiles wide leaves the player within
    // any distance slack. One that missed, like a failed agility jump into a
    // pit or a gate that turns the player away, is excluded and re-planned
    // around on a reroute budget of its own rather than the stuck-recovery
    // budget (a local one that stopped short by a tile or two is retried once
    // instead when the way round costs many times the way through it); so is
    // a global teleport whose chain left the player short of its destination,
    // which stays excluded even when nothing else reaches the goal. A
    // same-floor crossing whose loc was missing is walked on through as an
    // open door; when the walk after it stalls with the player still on
    // the near side, nothing was open (a gate that needs an item, a loc the
    // host cannot see from the row's origin), and the crossing is handled as
    // a missing loc: excluded with its loc's rows and re-planned around. An
    // open door that is the plan's last step has no walk after it, so one onto
    // its far tile is added; stalled there, the door is clicked once more
    // (it may have shut) before it counts as missing.
    //
    // The pool borrow is held across the loop so re-plans reuse the same
    // SearchContext without re-entering the blocking acquire path.
    //
    // `disabledMoves` (WW_MOVE_* bits) keeps every plan of the run off those
    // movement categories, and `excludedTransitions` (indices the caller has
    // already validated against the artifact) off those transitions. The
    // caller's exclusions are held apart from RunState::excludedTransitions,
    // the run's own reroute accumulator, which a refused detour truncates back,
    // so nothing in a run can put a caller's exclusion back.
    //
    // `avoidBoxes` (the caller's avoid areas, ww_executor_run_opts) go into
    // every plan's snapshot, so every plan walks off them and refuses every
    // transition that starts or lands in one (PathAssembler::decideAvoidBoxes,
    // which lifts a box holding the plan's start or goal). The clicks keep off
    // them as they keep off the Wilderness: a box not holding the player or
    // the goal is part of the fence the hop rules below work against.
    //
    // Stride, handoff radius and idle are drawn from a generator the Executor
    // owns and seeds at every run() entry: from std::random_device, or from
    // `fixedSeed` when one is given, so a test replays the same walk exactly.
    // The planner stays deterministic; all of the randomness lives here.
    //
    // Non-copyable, non-movable (it holds references to the borrowed artifact,
    // pool, and callbacks — relocation would dangle them).
    class Executor
    {
    public:
        Executor(const format::ArtifactReader &reader,
                 runtime::ContextPool &pool,
                 const Callbacks &callbacks,
                 std::optional<uint32_t> fixedSeed = std::nullopt,
                 uint32_t disabledMoves = 0,
                 std::vector<uint32_t> excludedTransitions = {},
                 std::vector<format::WildernessRegion> avoidBoxes = {});

        // Wall-clock budget of a walk hop covering `pathTiles` path tiles:
        // a fixed base plus a per-tile allowance, so a long click is not
        // judged stuck while the player is still honestly walking it.
        static int64_t stuckDeadlineMs(int32_t pathTiles);

        Executor(const Executor &) = delete;
        Executor &operator=(const Executor &) = delete;
        Executor(Executor &&) = delete;
        Executor &operator=(Executor &&) = delete;

        // Block the caller until the run terminates.
        WwStatus run(WwGoal goal);

        // The ceiling on walk legs at this moment (drawLeg): lowered after a
        // stuck hop, raised by arrived ones. Read by the executor tests.
        int32_t legCeiling() const
        {
            return legCeilingTiles;
        }

    private:
        // A same-floor crossing skipped as an open door: its transition and
        // where the player stood when it was skipped.
        struct SkippedCrossing
        {
            uint32_t transitionIndex{0};
            WwTile   from{};
        };

        // A Transition clicked from range rather than from its approach tile
        // (planRangeClick): its step, the approach tile its walk would have
        // ended on, and the planned path tiles to that tile from the Walk
        // target the hop before the click stops at.
        struct RangeClick
        {
            std::size_t step{0};
            WwTile      approach{};
            int32_t     pathTiles{0};
        };

        // Whether a click from range took (awaitApproach): the player went to
        // the transition, stood still short of it (the click was dropped or
        // led nowhere), or the run was cancelled.
        enum class RangeStart : uint8_t
        {
            Started,
            NotStarted,
            Cancelled,
        };

        // What one run knows between steps: the last sampled position, how
        // much of the re-plan budget is spent, and whether global teleports
        // were allowed when last checked, by tile and by combat state (so a
        // false→true flip after a step can be detected).
        struct RunState
        {
            WwTile  position{};
            int32_t replansUsed{0};
            int32_t reroutesUsed{0};
            bool    isTeleAllowedAtLastPlan{false};
            // Transitions ruled out for the rest of this run: one whose loc was
            // missing or that landed off course, with every other transition
            // from that loc and origin. Every (re-)plan excludes them.
            std::vector<uint32_t> excludedTransitions;
            // Transitions whose off-course miss was already retried instead of
            // taking an absurd detour (isDetourAbsurd); a second miss of one
            // takes the detour.
            std::vector<uint32_t> detourRefusals;
            // The same-floor crossing the previous step skipped because its
            // loc was missing, and the tile it was skipped from; only the step
            // right after the skip consults it (see isStalledBehindSkip()).
            std::optional<SkippedCrossing> skippedCrossing;
            // The Transition the hop under way stops short of to click it from
            // range; the step after that hop is this Transition. Cleared by
            // every re-plan, whose plan has steps of its own.
            std::optional<RangeClick> rangeClick;
            // Part-way hops in a row that arrived with the player not moved
            // (isHopMoving); cleared by any hop that moved them and by every
            // re-plan.
            int32_t stillPartWayHops{0};
            // The last door returnToLastDoor() sent the run back to; one more
            // stall behind it is a crossing that is not open.
            std::optional<uint32_t> retriedLastDoor;
            // A drained plan that left the player short of the goal was already
            // re-planned (replanShortOfGoal); the next one fails the run.
            bool hasReplannedShort{false};
        };

        // What a step learned beyond its status: a Transition that did not put
        // the player across it (isOffCourse, see hasMissedLanding()), one that
        // failed because the host could not find its loc (isLocMissing), a
        // global teleport whose chain failed with the player still where it
        // was clicked from (isChainRefused: its dialog never opened), or a
        // same-floor crossing walked on through because its loc was missing
        // (isCrossingSkipped).
        struct StepReport
        {
            bool isOffCourse{false};
            bool isLocMissing{false};
            bool isChainRefused{false};
            bool isCrossingSkipped{false};
            // A Walk's re-click (stall, dialog resume) would have gone past the
            // leg ceiling from where the player now stands, so none was made.
            bool isDisplaced{false};
            // The walk-in after a click from range that did not take stalled
            // (clickFromRange): a walk click that went nowhere, as a refused
            // minimap click does, not a failure of the crossing itself.
            bool isWalkInStalled{false};
        };

        // Outcome of one in-loop re-plan: the plan was rebuilt and the step
        // cursor must restart at 0, the planner declared the goal already
        // reached, or the planner found no route.
        enum class ReplanOutcome
        {
            Restarted,
            Arrived,
            Failed,
        };

        // Chebyshev arrival test against goal on the same plane.
        static bool isInsideGoal(const WwTile &tile, const WwGoal &goal);

        // Pull a fresh capability snapshot from the host and ask the planner
        // for a Plan from `start` to `goal` on the borrowed context. Returns
        // false when the planner cannot reach the goal (outPlan left empty by
        // the assembler); an empty-on-true plan means "already at goal at the
        // area level". The snapshot is cleared then rebuilt on every call so
        // mid-walk skill / item / varbit changes take effect at the next
        // re-plan, but its (and outPlan's) backing storage is reused across
        // calls via the Executor's members.
        bool planFrom(const WwTile &start, const WwGoal &goal,
                      std::span<const uint32_t> excludedTransitions,
                      runtime::SearchContext &context, runtime::Plan &outPlan);

        // Read the live value of every varbit in planVarbitIds and every item
        // id any transition requirement references, through the batched host
        // callbacks, into `snapshot`. readCapability cannot surface these — the host does not
        // know which ids matter — and without them every requirement-gated
        // teleport reads as locked and the planner only ever walks.
        void refreshRequirementValues();

        // Emit ReplanStarted, re-invoke the planner from io.position, and
        // refresh the teleport-allowed anchor. The caller has already spent
        // the budget the re-plan belongs to (stuck recovery and the teleport
        // flip share replansUsed; an off-course landing spends reroutesUsed).
        // The caller restarts its step cursor on Restarted; Arrived has
        // already emitted the Arrived event.
        ReplanOutcome replan(const WwGoal &goal, runtime::SearchContext &context,
                             int32_t stepIndex, RunState &io);

        // Whether the plan just made from `at` could seed global teleports:
        // the tile allows them and `snapshot` (the one that plan read) says
        // the player is out of combat.
        bool isTeleAllowedForPlan(const WwTile &at) const;

        // Whether a global teleport could be cast from `at` right now. Reads
        // the combat varbit live, and only when the tile allows teleports at
        // all, since otherwise the answer is no either way.
        bool isTeleAllowedLive(const WwTile &at) const;

        // How a local-origin transition's interact went: the action was
        // issued, the loc was absent on a same-floor crossing (a door already
        // open, walk on through), or it was absent on anything else.
        enum class LocInteract
        {
            Issued,
            SkippedOpenCrossing,
            Missing,
        };

        // Fire interact for tx's loc from its origin tile. The host answers
        // zero when no such loc sits near the origin. That is the normal case
        // for a door that is already open, but for a cave mouth, ladder or
        // long ride there is no other way across: walking on stalls, re-plans
        // onto the same edge and loops until the budget runs out. So only a
        // same-floor crossing may be skipped; anything else is retried a few
        // ticks (a loc can drop out of one scene snapshot) and then reported
        // Missing, which fails the transition.
        LocInteract interactWithLoc(const format::TransitionRecord &tx) const;

        // Whether `tile` can be where a player stands. A host with no player to
        // read (a world hop, a logout) answers (0,0) or a negative tile. A tile
        // the artifact did not bake is a player's all the same.
        static bool isPlayerTile(const WwTile &tile);

        // The live position into `ioTile`. With no player to read, waits a tick
        // and reads again, up to kNoPlayerMaxTicks; every read of the position
        // goes through here, so nothing is planned, cast or judged from a tile
        // nobody stands on. False, with `ioTile` left as the last tile known,
        // when none came back (isPlayerLost) or the run was cancelled meanwhile
        // (isCancelledWaiting); no plan is made after either and the run ends.
        bool readPlayer(WwTile &ioTile);

        // Whether readPlayer() gave up in this run.
        bool hasNoPlayer() const
        {
            return isPlayerLost || isCancelledWaiting;
        }

        // Emit the terminal Failed event carrying the step (and transition, or
        // -1) it failed on, and return Failed. A lost player emits PlayerLost
        // first; a run cancelled while waiting for one returns Cancelled.
        WwStatus failRun(int32_t stepIndex, int32_t transitionIndex) const;

        // Map a re-plan outcome onto the step loop: true when the plan was
        // rebuilt and the cursor restarts at 0; false when the run is over,
        // with its terminal status (Arrived, or Failed with the event emitted)
        // in outStatus.
        bool isRestart(ReplanOutcome outcome, int32_t stepIndex, WwStatus &outStatus) const;

        // Append to ioExcluded every local transition that starts at `missing`'s
        // loc and origin tile. One loc can carry several rows (a map with a
        // destination per row), and none of them works once the loc is gone.
        void excludeTransitionsOfLoc(const format::TransitionRecord &missing,
                                     std::vector<uint32_t> &ioExcluded) const;

        // Append to ioExcluded what a reroute around `transitionIndex` rules
        // out: a global transition has no loc, so only its own row; a local
        // one takes every row on its loc (excludeTransitionsOfLoc); a charter
        // also takes every charter to the same port
        // (appendChartersToDestination).
        void excludeForReroute(uint32_t transitionIndex,
                               std::vector<uint32_t> &ioExcluded) const;

        // The transition at `transitionIndex` cannot be taken from here: its
        // loc is missing, or it is a global teleport whose chain failed before
        // the player moved (an item whose dialog never opened). Exclude it,
        // with every row sharing its loc, for the rest of the run and re-plan
        // from the live position, spending one reroute. True when a new plan
        // exists and the cursor restarts at 0; false when the run is over,
        // with Arrived or Failed (on that transition, event emitted) in
        // outStatus.
        bool rerouteAroundDeadTransition(uint32_t transitionIndex, const WwGoal &goal,
                                         runtime::SearchContext &context, int32_t stepIndex,
                                         RunState &io, WwStatus &outStatus);

        // The transition at `transitionIndex` landed the player away from its
        // destination (a map whose destination was never picked, a refused
        // teleport, a failed agility jump). Spend one reroute, exclude it (and
        // its loc's other rows, when it has a loc) and re-plan from the live
        // position, so a transport that never lands is not chosen again. When
        // nothing else reaches the goal, a local transition's exclusion is
        // dropped and it is planned again: a failable shortcut to an island is
        // still worth a retry, and the reroute budget still bounds it. So is
        // it, once per transition, when the player stopped within the landing
        // slack (judged by area) and the only other way costs many times the
        // way through it (isDetourAbsurd): a door misjudged beside the goal is
        // not worth a lodestone and a long walk, but a second miss is no
        // misjudgement and takes the detour. A global
        // teleport's is kept and the run fails on it: the game refused it on
        // state the walker cannot see, and asks again get the same answer.
        // Returns as rerouteAroundDeadTransition does.
        bool rerouteAroundOffCourse(uint32_t transitionIndex, const WwGoal &goal,
                                    runtime::SearchContext &context, int32_t stepIndex,
                                    RunState &io, WwStatus &outStatus);

        // The cost of a plan from `start` to `goal` under `excludedTransitions`,
        // planned into costProbe so the run's plan is untouched; nullopt when
        // the planner finds no route.
        std::optional<float> planCostFrom(const WwTile &start, const WwGoal &goal,
                                          std::span<const uint32_t> excludedTransitions,
                                          runtime::SearchContext &context);

        // Whether a route costing `detourCost` around a transition is out of
        // all proportion to the `throughCost` route through it: several times
        // it and more than a short walk beyond it.
        static bool isDetourAbsurd(float throughCost, float detourCost);

        // Drive plan.steps[i]: a Walk hop of `hopTiles` path tiles with the
        // handoff its successor demands, or a Transition. Writes the final
        // live position and what the step learned (see StepReport). `view` is
        // the run's context view, which a Transition's landing is judged
        // against.
        // `rangeClick`, when not null, is the Transition step i clicked from
        // range (see executeTransitionStep). `stopAt`, when set, is the tile a
        // Walk step i is clicked to instead of its target (Hop::stopAt);
        // `isPartWay` says it is there because the leg ran out, so the rest
        // of step i follows as a Walk.
        WwStatus executeStep(std::size_t i, int32_t hopTiles, const WwGoal &goal,
                             const RangeClick *rangeClick, std::optional<WwTile> stopAt,
                             bool isPartWay, runtime::WorldView &view, WwTile &outPosition,
                             StepReport &outReport);

        // One walk click: the index of the Walk step it targets, and the path
        // tiles from the player to that target through every step it passes
        // over (the Chebyshev hop between consecutive targets stands in for a
        // step's length, which the plan does not carry). `stopAt`, when set,
        // is a tile short of that target on the line to it the click goes to
        // instead (a click from range made between two targets, or a leg that
        // ends between them). `leg` is the reach drawn for the hop (drawLeg):
        // the click is within it of the player in a straight line. `isOffPlan`
        // says the player stands more than a leg from the step itself.
        struct Hop
        {
            std::size_t           last{0};
            int32_t               pathTiles{0};
            std::optional<WwTile> stopAt{};
            int32_t               leg{0};
            bool                  isOffPlan{false};
        };

        // The hop to click from `from` when plan.steps[first] is a Walk: the
        // furthest point of the consecutive Walks from `first` within the leg
        // drawn for it (drawLeg) of `from`, and within that leg plus
        // kLegWindTiles of path. It ends part-way along a step where the leg
        // runs out (partWayAlong), stops at a Transition (its approach walk is
        // always clicked itself), and, walking out of a tile that allows no
        // teleport, at the first target that does (so the post-step re-plan
        // onto a teleport fires where it did when every step was clicked).
        // Only `first` when the player, or any target the hop would pass, is
        // near the Wilderness fence (isHopNearFence). Always `first` or later.
        Hop chooseHop(std::size_t first, const WwTile &from, const WwGoal &goal,
                      runtime::SearchContext &context);

        // What every step of one hop is measured against: the player's tile,
        // the leg drawn for the hop, its path budget, whether the run is
        // fenced, and the boxes it is fenced off (fenceBoxesAt).
        struct LegScope
        {
            WwTile  from;
            int32_t leg{0};
            int32_t budget{0};
            bool    isFenced{false};
            std::vector<format::WildernessRegion> boxes;
        };

        // The hop when the leg runs out at plan.steps[j], `pathTiles` along
        // from `prev` with `stepTiles` more to step j: the step whole when it
        // is nearly reached and inside the ceiling, else a tile part-way to it
        // (partWayAlong), else nothing.
        std::optional<Hop> cutLeg(const LegScope &scope, std::size_t j, const WwTile &prev,
                                  int32_t pathTiles, int32_t stepTiles,
                                  runtime::SearchContext &context) const;

        // How a part-way tile must keep clear of the hop's fence (the
        // Wilderness and the caller's avoid boxes, LegScope::boxes).
        //   None          no rule: the run is not fenced.
        //   Margin        farther than kWildernessMargin from every box
        //                 (isNearFence).
        //   ShortestWalk  no least-step walk from the player to it steps onto
        //                 a box tile, itself included (isShortestWalkClear).
        enum class FenceRule
        {
            None,
            Margin,
            ShortestWalk,
        };

        // The furthest standable tile on the line `start` -> `end`, short of
        // `end` and at most `pathLeft` tiles along it, that lies within `leg`
        // of `from`, keeps clear of the Wilderness fence by `fence` and is
        // beside the line on foot, not across a wall from it (isBesideLine).
        std::optional<WwTile> partWayAlong(const WwTile &start, const WwTile &end,
                                           const WwTile &from, int32_t leg, int32_t pathLeft,
                                           FenceRule fence,
                                           std::span<const format::WildernessRegion> boxes,
                                           runtime::SearchContext &context) const;

        // The furthest tile of a walk from scope.from to `end` (fenced off
        // the Wilderness when the run is), short of `end`, that lies within
        // `leg` of scope.from, at least kLegMinPartTiles from it, and keeps
        // clear of the fence by `fence`. For a step whose straight line
        // crosses ground nobody stands on.
        std::optional<WwTile> partWayOnWalk(const LegScope &scope, const WwTile &end, int32_t leg,
                                            FenceRule fence, runtime::SearchContext &context) const;

        // On a fenced run, for a step near the fence: the tile nearest the
        // step, on any least-step walk to it, at least kLegMinPartTiles from
        // scope.from and within the leg ceiling, that the game cannot walk
        // to through a box on any of its least-step walks
        // (TileSearch::clearestStepTowards). partWayOnWalk looks along one
        // walk only, and where a box's corner can be stood on beside the
        // planned path every tile of that walk can be walked to through it.
        std::optional<WwTile> partWayClearOfBoxes(const LegScope &scope, const WwTile &end,
                                                  runtime::SearchContext &context) const;

        // Whether a click on `at` from `from` keeps clear of `boxes` (the
        // hop's fence) by `fence`.
        bool isClearOfFence(const WwTile &from, const WwTile &at, FenceRule fence,
                            std::span<const format::WildernessRegion> boxes,
                            runtime::SearchContext &context) const;

        // Whether a click on `at` keeps the game's pathfinder out of the
        // Wilderness whichever walk it takes: no least-step walk from `from`
        // to `at` steps onto a box tile, and `at` is in none. The game takes
        // one of those walks, and which one is not known here, so all must
        // be clear. Walls count, so the far side of the Edgeville ditch is on
        // none of them. False when that is not shown within
        // kShortestWalkReach steps (TileSearch::canShortestWalkEnter).
        bool isShortestWalkClear(const WwTile &from, const WwTile &at,
                                 std::span<const format::WildernessRegion> boxes,
                                 runtime::SearchContext &context) const;

        // The hop to plan.steps[first] alone (near the Wilderness fence, on
        // another plane, or when no longer hop fits): off the plan, through
        // reachTowards, only when the step is beyond kLegMaxTiles or on
        // another plane. Otherwise, in turn: the step within the leg, unless
        // near the fence the game could walk to it through a box; a tile
        // part-way to it within the leg; one within the leg ceiling, on the
        // straight line or on a walk to the step (partWayOnWalk), by the
        // margin rule and then, when fenced, the shortest-walk rule; near the
        // fence, a tile on any least-step walk to it that no such walk
        // reaches through a box (partWayClearOfBoxes); and last the step
        // whole within the cap, which may be past the ceiling.
        Hop stepAlone(const LegScope &scope, std::size_t first,
                      runtime::SearchContext &context) const;

        // A hop to plan.steps[first] alone when it is within `leg` of
        // `from`; otherwise (or on another plane) a hop marked isOffPlan, which
        // the run re-plans on rather than clicks.
        Hop reachTowards(std::size_t first, const WwTile &from, int32_t leg) const;

        // A human clicks a door, stairs or portal as soon as it is in reach
        // and lets the game walk the last tiles. When the first step after
        // the plain Walk run from `first` is a local Transition
        // (isRangeClickable), cut `ioHop` short at its earliest tile on the
        // planned path (findRangeStop) whose path to the approach tile is
        // within a range drawn from [kClickRangeMinTiles, kClickRangeMaxTiles]
        // and that stands at least kClickRangeMinTiles from the origin, and
        // return the click. Nothing, and `ioHop` untouched, near the
        // Wilderness fence or when no tile of the hop qualifies. Draws from
        // clickRng only.
        std::optional<RangeClick> planRangeClick(std::size_t first, Hop &ioHop,
                                                 const WwTile &from, const WwGoal &goal,
                                                 runtime::SearchContext &context);

        // The earliest standable tile on the planned path from `from` (itself
        // included: then no walk is made before the click) through
        // plan.steps[first, last] (k the Transition after them; the path
        // between consecutive targets taken as the line between them) a click
        // from range may be made at: the Walk step it lies on the way to as
        // `last`, the tile as `stopAt` when it is not that step's target, and
        // its planned path tiles to the approach step k - 1 as `pathTiles`,
        // within `range` (or, when no tile within it qualifies, the nearest
        // past it within kClickRangeMaxTiles) and on the origin's plane, at
        // least kClickRangeMinTiles from the origin, and with no tile from it
        // to the approach near the Wilderness fence when `isFenced`. A tile
        // between two targets is taken only when it is beside the planned
        // path (isBesideLine): not one the line reaches across a wall the
        // path goes round.
        std::optional<Hop> findRangeStop(std::size_t first, std::size_t k, std::size_t last,
                                         const WwTile &from, int32_t range,
                                         std::span<const format::WildernessRegion> boxes,
                                         runtime::SearchContext &context) const;

        // Whether `at`, `d` steps short of `end` on the straight line from
        // `start` (`len` steps long), is one the game walks to from `start`
        // and on to `end` each within kRangeStopSlackSteps of the line:
        // beside the planned path, not across a wall it goes round. Either
        // end of the line is. The walk from `start` is only looked for
        // within kLegMaxTiles of it: past that, only the walk on to `end`.
        bool isBesideLine(const WwTile &start, const WwTile &end, const WwTile &at, int32_t d,
                          int32_t len, runtime::SearchContext &context) const;

        // Whether `step` is a Transition that may be clicked from range: a
        // local loc or NPC origin on the plane of `from` and at least
        // kClickRangeMinTiles from it (nearer, it is walked up to), and, on a
        // run fenced off the Wilderness, not near the fence.
        bool isRangeClickable(const runtime::Step &step, const WwTile &from,
                              const WwGoal &goal) const;

        // Path tiles of a hop from `from` through plan.steps[first..last].
        int32_t hopPathTiles(const WwTile &from, std::size_t first, std::size_t last) const;

        // The leg of one hop, in tiles: uniform in [kLegMinTiles,
        // kLegMaxTiles], or lower once shortenLegs has lowered the ceiling.
        int32_t drawLeg();

        // Lower the leg ceiling after a walk hop of leg `stalledLeg` ended
        // stuck (a walk click the agent refused looks the same), and keep
        // recoverLegs below that leg for the rest of the run.
        void shortenLegs(int32_t stalledLeg);

        // Raise the leg ceiling after a walk hop arrived, up to the cap the
        // last stall left.
        void recoverLegs();

        // When `isDue`, a click of `target` again from `pos`, made only within
        // the leg ceiling; false when it was due and would have gone past it.
        bool reclickInReach(bool isDue, const WwTile &pos, const WwTile &target);

        // One re-plan from io.position on the re-plan budget. False, with
        // outTerminal set, when the run ends here instead.
        bool replanOnBudget(const WwGoal &goal, runtime::SearchContext &context,
                            int32_t stepIndex, RunState &io, WwStatus &outTerminal);

        // Whether the walk hop that just arrived moved the player, as far as
        // the run cares: false once more than kMaxStillPartWayHops part-way
        // hops in a row arrived without moving them.
        static bool isHopMoving(bool isPartWay, const WwTile &hopFrom, RunState &io);

        // Whether the planner fences this run's walks off the Wilderness: a
        // player outside it walking to a goal outside it (the same rule as
        // PathAssembler::decideWilderness, judged at `from`).
        bool isWildernessFenced(const WwTile &from, const WwGoal &goal) const;

        // The hop's fence judged at `from`: the Wilderness boxes when
        // isWildernessFenced, plus every caller avoid box that holds neither
        // `from` nor the goal (the planner lifts those too). outIsFenced is
        // isWildernessFenced, or true when some avoid box applies.
        std::vector<format::WildernessRegion> fenceBoxesAt(const WwTile &from, const WwGoal &goal,
                                                           bool &outIsFenced) const;

        // Whether `at` lies within kWildernessMargin of any of `boxes` (the
        // hop's fence: Wilderness and avoid boxes) on its plane. A click
        // there hands the route to the game's pathfinder, which may cut
        // through the fenced tiles.
        static bool isNearFence(const WwTile &at, std::span<const format::WildernessRegion> boxes);

        // Whether a click from scope.from to `target` is near the fence on a
        // fenced run: the target near it, or the player. A click from beside
        // a box to a target past the margin can still walk across the box.
        bool isHopNearFence(const LegScope &scope, const WwTile &target) const;

        // How a Walk hop hands over to what comes next: the Chebyshev radius
        // at which it counts as done, the ticks to idle after it, and whether
        // the radius is a lead (handoffRadius raises it to the player's pace).
        struct Handoff
        {
            int32_t radius{0};
            int32_t idleTicks{0};
            bool    isLeading{false};
        };

        // The handoff of the Walk hop ending at step i, clicked from `from`.
        // When another Walk follows, a lead in [kLeadMinTiles, kLeadMaxTiles]
        // (the next click fires while the avatar is still moving, at a point
        // that never repeats), or, one hop in kFullStopPercent, a full stop:
        // arrive within kArrivalChebyshev and idle up to
        // kFullStopMaxIdleTicks. The hop onto the first teleport-allowed target
        // out of a no-teleport `from` arrives within kArrivalChebyshev, so the
        // teleport re-plan fires on it. Otherwise no idle, and 0 for the final
        // walk of a radius-0 goal (the ARRIVED contract demands the exact
        // tile, not its neighbour) and for the walk through a last door
        // (isDoorwayWalk), else kArrivalChebyshev.
        // `isPartWay` (the hop ends short of step i, see executeStep) counts
        // as another Walk following. When another Walk follows and the click
        // after this hop is near the fence (isNextClickNearFence), the hop
        // arrives on `hopEnd` (radius 0, no lead), idling only on a drawn
        // full stop: that click is judged from where the player stands, so
        // the player must be standing there and not still walking.
        Handoff handoffFor(std::size_t i, const WwGoal &goal, const WwTile &from,
                           const WwTile &hopEnd, bool isPartWay);

        // Whether the Walk click after a hop ending on `hopEnd` (part-way
        // along step i, or on it with step i + 1 a Walk) is judged near the
        // fence: the hop's end or that click's step within kWildernessMargin
        // of a box of the fence judged at `hopEnd`.
        bool isNextClickNearFence(std::size_t i, const WwGoal &goal, const WwTile &hopEnd,
                                  bool isPartWay) const;

        // The radius a hop's poll tests against: a leading handoff's lead,
        // raised to one tile past a tick of travel at tilesPerTick, so a
        // player moving that fast is never stepped past it between 1-tick
        // polls; any other handoff's radius as drawn.
        int32_t handoffRadius(const Handoff &handoff) const;

        // Ticks to sleep before the next poll of a hop at `at` heading for
        // `target`: kNearPollTicks once a kPollTicks sleep at a run could
        // carry the player inside `radius`, else kPollTicks.
        static int32_t pollTicksFor(const WwTile &at, const WwTile &target, int32_t radius);

        // Update tilesPerTick from a poll that moved the player from `from`
        // to `to` in `ticks` ticks; a poll without movement, or with a jump
        // farther than a run (Surge, Dive), leaves it as it was.
        void notePace(const WwTile &from, const WwTile &to, int32_t ticks);

        // A hop's stall / deadline bookkeeping: when it (re)started, the
        // ticks the player's tile has not changed, and whether the one
        // re-click has been spent.
        struct WalkWatch
        {
            std::chrono::steady_clock::time_point start;
            int32_t stalledTicks{0};
            bool    hasReclicked{false};
        };

        // What one poll of a hop concluded: still moving, stalled for the
        // first time (click again), or stuck (stalled again, or past the
        // deadline).
        enum class WalkProgress : uint8_t
        {
            Moving,
            Reclick,
            Stuck,
        };

        // Judge one poll that moved the player from `lastPos` to `pos` over
        // `ticks` ticks, updating `io`.
        static WalkProgress judgeProgress(const WwTile &pos, const WwTile &lastPos,
                                          const WwTile &target, int32_t ticks,
                                          int64_t deadlineMs, WalkWatch &io);

        // The plan drained without an in-loop arrival: the assembler's final
        // step targets the acceptance set, but the walk hands back at its
        // arrival radius, which can be a tile short of the goal test. Judge
        // the live position (after one settling tick) rather than assuming
        // the drain implies arrival. A player short of the goal (a transition
        // that landed a tile or two off) is planned for once more, on the
        // stuck-recovery budget. True when the plan was rebuilt and the step
        // cursor restarts at 0; false with outTerminal set otherwise.
        bool replanShortOfGoal(const WwGoal &goal, runtime::SearchContext &context,
                               RunState &io, WwStatus &outTerminal);

        // The tile the plan ends on: its last Walk's target, or where its last
        // Transition lands. The planner adds a closing walk unless that landing
        // already is the goal tile it resolved, so this is always that tile.
        // The plan must not be empty.
        WwTile planEnd() const;

        // A door skipped as open is walked through by the Walk after it. When
        // the door is the plan's last step (i) there is none, so add one onto
        // its far tile. False, and nothing added, when step i is not the last
        // or the player already stands there.
        bool appendDoorwayWalk(std::size_t i, const WwTile &at);

        // Whether step i is the Walk appendDoorwayWalk() added: the last step,
        // onto the landing of the Transition before it. The planner emits no
        // such step. It arrives on its exact tile, since a tile short of it is
        // the near side of the door.
        bool isDoorwayWalk(std::size_t i) const;

        // The appended Walk stalled on the near side: the door shut after it
        // was skipped. Drop that Walk so the door is clicked again. Once per
        // door: false the second time, when it was not open at all.
        bool returnToLastDoor(uint32_t transitionIndex, RunState &io);

        // The goal tile cannot be stood on (a bartender's spawn behind the
        // counter, an object's footprint), so the planner ended the route on
        // the nearest standable tile instead, and the player is on it, whether
        // a walk, a teleport or a climb put them there. The goal test alone
        // can never pass there: the Rusty Anchor's walk to 3050,3257 reached
        // the stand-in 3050,3256 and was judged FAILED. The same holds for a
        // standable goal in a sealed pocket (East Ardougne's banker tile
        // 2614,3330), which the planner moves across the booth.
        bool isAtGoalStandIn(const WwGoal &goal, runtime::WorldView &view,
                             const WwTile &at) const;

        // Drive one Walk hop to its target. Issues walkTo, then alternates
        // shouldCancel / sleepTicks (pollTicksFor) / readPosition until the
        // player is within handoffRadius(handoff), cancellation,
        // a stall trip (the player's tile unchanged, not the distance to the
        // target: a winding hop moves away from its target for a while), or
        // the stuck deadline for `pathTiles` (stuckDeadlineMs). Emits
        // StepAdvanced (carrying `interactionHint`) once at entry, before the
        // walkTo, so the host knows the hint when the click arrives; emits
        // Stuck on either failure path.
        // Writes the final sampled position to outPosition so run() can drive
        // re-plan / teleport-allowed checks without a redundant readPosition.
        // A re-click (stall, dialog resume) is made only within the leg
        // ceiling of where the player now stands; past it the hop fails with
        // no Stuck and outIsDisplaced set, so the run re-plans from there.
        WwStatus walkOneStep(const runtime::Step &step, int32_t stepIndex,
                             const Handoff &handoff, int32_t pathTiles, int32_t interactionHint,
                             WwTile &outPosition, bool &outIsDisplaced);

        // Drive one Transition step's interact + embedded chain. Looks up
        // the TransitionRecord, validates its chain range, fires interact for
        // local-origin records, then runs the chain and finishes with a short
        // settle sleep and a final readPosition into outPosition. Returns
        // Arrived on success, Cancelled if shouldCancel trips, Failed on a bad
        // index or an interface that never opens. Emits StepAdvanced at entry
        // and TeleportInitiated for global-origin records; the terminal Failed
        // event is emitted by run() so the (stepIndex, transitionIndex) pair
        // carries through.
        //
        // With `rangeClick` the player is still short of the approach tile:
        // the loc (or the NPC chain) is clicked from where they stand and the
        // game walks them in (clickFromRange). Everything after is judged
        // from the approach tile, as if the walk had ended there.
        WwStatus executeTransitionStep(const runtime::Step &step, int32_t stepIndex,
                                       const RangeClick *rangeClick, runtime::WorldView &view,
                                       WwTile &outPosition, StepReport &outReport);

        // Click tx from range (issueFromRange). When the click does not take,
        // walk the rest of the way to the approach tile as before, so the
        // caller clicks once more from there. Arrived either way, with
        // `outIsStarted` telling which; Cancelled, or Failed when the
        // fallback walk is stuck or displaced (`outIsDisplaced`, see
        // walkOneStep).
        WwStatus clickFromRange(const format::TransitionRecord &tx, bool isNpcOrigin,
                                const RangeClick &click, WwTile &ioPosition,
                                bool &outIsStarted, bool &outIsDisplaced);

        // Issue tx from range, the loc click or the NPC's whole chain, then
        // wait for it to start (awaitApproach). NotStarted when the host
        // issued nothing (a loc not found or skipped as an open door, a chain
        // that failed).
        RangeStart issueFromRange(const format::TransitionRecord &tx, bool isNpcOrigin,
                                  const RangeClick &click, WwTile &ioPosition);

        // After a click from range, poll a tick at a time until the player is
        // at the transition (isAtRangeTarget) or a dialog is up that was not
        // in `dialogsBefore` (openDialogs at the click) (Started), or
        // stands still short of it for kRangeStillTicks (NotStarted: the click
        // was dropped and the walk before it ran out, or it led nowhere). The
        // budget is a tick a tile of the planned path plus the walk's lead, at
        // a walk, and a slack; still walking at its end is Started, and the
        // landing judgement takes it from there.
        RangeStart awaitApproach(const format::TransitionRecord &tx, const RangeClick &click,
                                 uint32_t dialogsBefore, WwTile &ioPosition);

        // Whether `at` is where a click from range takes the player: within
        // kRangeNearTiles of the origin or the approach tile, off the origin's
        // plane (stairs climbed), or landed (hasLanded from the approach).
        static bool isAtRangeTarget(const format::TransitionRecord &tx, const RangeClick &click,
                                    const WwTile &at);

        // Which chat pages, the option list and the Content Warning modal are
        // open, one bit each (zero when none is).
        uint32_t openDialogs() const;

        // After an issued local transition, poll a tick at a time until the
        // player lands near tx's destination or stands still elsewhere, within
        // a small budget. An agility obstacle keeps moving the player after
        // the click, and a walk clicked during that move is dropped by the
        // game; the next walk must start from where the player came to rest.
        //
        // Any dialog open meanwhile is dealt with (handleOpenDialog): a
        // Content Warning System modal confirmed, an option list answered in a
        // dialog zone, a plain chat page continued. Each gets the click's
        // settle and starts the still count over, since it is what lets the
        // transition go ahead.
        //
        // A same-floor crossing whose player is still short of it after this
        // (isShortOfCrossing) is clicked once more (retryUnmovedCrossing): a
        // door like Draynor Manor's walks the player through itself, and a
        // walk clicked before that starts cancels it.
        //
        // A long local hop (runtime::isLongLocalHop) holds the player still
        // before it moves them; standing still mid-crossing (isMidCrossing)
        // does not end its wait, and its budget grows by a tick per tile.
        void awaitLanding(const format::TransitionRecord &tx, const WwTile &start,
                          WwTile &ioPosition, runtime::WorldView &view);

        // True when `at` is still inside a crossing of tx begun from `start`:
        // short of it (isShortOfCrossing), or, outside an instance, on a tile
        // the baked grid gives no area (the obstacle's own solid footprint).
        static bool isMidCrossing(const format::TransitionRecord &tx, const WwTile &start,
                                  const WwTile &at, runtime::WorldView &view);

        // A loc whose chain starts by waiting for a menu (a spirit tree, a
        // canoe, a fairy ring): wait for that menu, and when it never opens
        // with the player still near `at`, where the click left them, take
        // the click for lost and make it once more. Nothing of the chain has
        // run by then, so nothing was picked and no fare was paid; the map
        // does not mark the rows that charge one, and the ones known to are
        // NPC rows, which never come here. Arrived when the menu is open, or
        // when the chain opens some other way; Failed when it stayed shut.
        WwStatus awaitFirstMenu(const format::TransitionRecord &tx, const WwTile &at);

        // A same-floor crossing that left the player short of it (on `start`
        // or its origin): click it once more, running its chain again after
        // the click as the first try did, and if they are still short,
        // walk to its destination. The walk carries the player through a door
        // the click opened in front of them, or one already open whose hidden
        // closed loc the host clicked to no effect; a shut one holds them, and
        // the caller's landing judgement refuses the crossing.
        void retryUnmovedCrossing(const format::TransitionRecord &tx, const WwTile &start,
                                  WwTile &ioPosition, runtime::WorldView &view);

        // Deal with one open conversation page, if any, while the player is at
        // `at`: confirm the Content Warning System modal (confirmContentWarning),
        // else answer the option list inside a dialog zone, else continue a
        // plain chat page. Spends one dialog action of the current step's
        // budget; false (and nothing done) when nothing was open or the budget
        // is gone. Called from every walk poll and every landing wait.
        bool handleOpenDialog(const WwTile &at);

        // When the Content Warning System modal (1262) is open, click its Yes
        // (1262:2) through runChainStep. Generic: any loc that raises it is
        // confirmed, with no dataset field. True when one was sent. Never
        // clicks No or the "don't ask again" toggle.
        bool confirmContentWarning() const;

        // When the option list (1188) is open and `at` is inside a dialog zone,
        // send the host the zone's next answer to pick (a DialogueAnswer
        // runChainStep). Outside every zone it never picks anything.
        bool answerOptionList(const WwTile &at);

        // The first dialog zone with answers that holds `at`, or nullptr.
        const format::DialogZoneRecord *dialogZoneAt(const WwTile &at) const;

        // Continue the first open plain chat page (npc, player, paired chat,
        // message or item box) with a queued DIALOGUE action through
        // runChainStep; never an option list. True when one was continued.
        // A door can raise such a page before it lets the player through
        // (Draynor Manor), and until it is continued nothing moves.
        bool continueOpenChat() const;

        // True when `at` counts as having crossed tx from `start`: on the
        // destination tile, or moved to within a tile of it and not short of
        // the crossing (isShortOfCrossing).
        static bool hasLanded(const format::TransitionRecord &tx, const WwTile &start,
                              const WwTile &at);

        // True when `at` is still this side of tx: on `start`, where the click
        // was made, or on tx's origin tile, which a door's click walks the
        // player onto when made a tile short of it (the approach hands over
        // within kArrivalChebyshev) and where it leaves them with the door
        // opened in front of them.
        static bool isShortOfCrossing(const format::TransitionRecord &tx, const WwTile &start,
                                      const WwTile &at);

        static bool isSameTile(const WwTile &a, const WwTile &b);

        // True when `at` is too far from tx's destination (or on another plane)
        // for the transition to have been crossed: the player fell, or the
        // teleport was refused. A skipped open door stays within the slack.
        static bool isOffCourse(const format::TransitionRecord &tx, const WwTile &at);

        // What the baked area grid says about a local transition clicked from
        // `start` that left the player at `at`: Crossed when `at` is in the
        // destination's area, Refused when it is in any other area (the one
        // the click was made from, or a third the rest of the plan does not
        // walk). Unknown when the grid cannot tell: inside a dynamic region,
        // when start and destination share an area, or when one of the three
        // tiles is in no area (the player standing on the loc's own tile
        // mid-climb).
        enum class AreaVerdict
        {
            Crossed,
            Refused,
            Unknown,
        };
        static AreaVerdict judgeLandingArea(const format::TransitionRecord &tx,
                                            const WwTile &start, const WwTile &at,
                                            runtime::WorldView &view);

        // True when a same-floor crossing clicked from `start` left the player
        // at `at` still strictly nearer `start` than the destination: on the
        // near side of the loc. On the loc's own tile (equidistant) the
        // crossing is under way, so that is not the near side.
        static bool isOnNearSide(const format::TransitionRecord &tx, const WwTile &start,
                                 const WwTile &at);

        // After a same-floor crossing was skipped from `from` as an open door
        // and the walk beyond it stalled at `at`: whether the player is still
        // on the side they skipped it from, so the crossing was not open. By
        // area where the baked grid can tell (`at` in `from`'s area and not
        // the destination's), else by distance (isOnNearSide). A player who
        // got through and stalled further on is not held back by it.
        static bool isHeldBackBy(const format::TransitionRecord &tx, const WwTile &from,
                                 const WwTile &at, runtime::WorldView &view);

        // Whether `step`, which failed with the player at `at`, is a walk that
        // stalled right after `skipped` was skipped, held back by it: the
        // crossing was never open and is as missing as a loc the host cannot
        // find. False with no skip, and for a failed Transition.
        bool isStalledBehindSkip(const std::optional<SkippedCrossing> &skipped,
                                 const runtime::Step &step, const WwTile &at,
                                 runtime::WorldView &view) const;

        // Whether a transition that acted, clicked from `start`, did not put
        // the player across it at `at`. Off course by distance always counts
        // (isOffCourse); a global teleport is judged by nothing else. A local
        // transition is also judged by area (judgeLandingArea), because a
        // stile or gate that refuses the player leaves them within the
        // distance slack of a destination two tiles away, and without this
        // the run walked on into the wall until the stuck budget ran out.
        // Where the area grid cannot tell, a same-floor crossing falls back to
        // which side of it the player is on (isOnNearSide). This only ever
        // adds misses to the distance test; it never excuses one.
        static bool hasMissedLanding(const format::TransitionRecord &tx, const WwTile &start,
                                     const WwTile &at, runtime::WorldView &view);

        // Run every chain step of `tx` in order with a cancel poll between
        // steps. Arrived when the whole chain ran; the first non-Arrived
        // step result otherwise. After a ClickItem that sent a worn-direct
        // variant, the dialog steps (WaitInterface, DialogueSelect) are
        // skipped: the worn op teleported without opening one.
        WwStatus runChain(const format::TransitionRecord &tx) const;

        // Whether `tx` starts at an NPC rather than a loc: its chain opens
        // with a ClickNpc (a charter ship's crewmember). Such a transition has
        // no loc to interact with; its chain is the whole action, and a chain
        // that fails is its origin gone missing.
        bool hasNpcOrigin(const format::TransitionRecord &tx) const;

        // Perform one chain step: the executor handles Wait / WaitInterface
        // itself and gates a COMPONENT Click on its interface being open; the
        // host-resolved kinds are forwarded. Arrived means "continue". A
        // ClickItem sets outSkipsDialog to whether it sent a worn-direct
        // variant; every other kind leaves it as it was.
        WwStatus runChainStep(const format::TransitionRecord &tx,
                              const format::ChainStepRecord &cs, bool &outSkipsDialog) const;

        // Poll isInterfaceOpen(interfaceId) with sleepTicks between polls until
        // it opens. Returns Arrived when open, Cancelled if shouldCancel trips,
        // Failed if the poll budget elapses first.
        WwStatus waitForInterface(int32_t interfaceId) const;

        // Sleep `ticks` game ticks one at a time with a cancel poll between.
        // The count comes straight from the scripter-editable teleport JSON,
        // so a typo'd wait must not pin the run past cancellation, and a
        // negative one must never reach the host's sleep.
        WwStatus sleepCancellable(int32_t ticks) const;

        // Forward one chain step to the host's runChainStep, passing the kind
        // discriminant and all nine generic slots so the host can resolve
        // host-side kinds (DialogueSelect paging).
        void dispatchChainStep(const format::ChainStepRecord &cs) const;

        // DialFairyRing: wait for the ring interface, turn each dial to its
        // face (cs.a..c, 0..3) and press Teleport. Failed when a dial will not
        // reach its face within the turn budget.
        WwStatus dialFairyRing(const format::ChainStepRecord &cs) const;

        // Click one dial's turn buttons until its varbit reads `target`.
        WwStatus turnFairyDial(int32_t dial, int32_t target) const;

        // Resolve a ClickItem step's worn-vs-backpack variant using `tx`'s item
        // requirements (the candidate item ids) + the isItemWorn callback, then
        // forward the chosen variant (iface, comp, option, sub, special) to the
        // host. The host maps `special` to the COMPONENT_SPECIAL action type.
        // True when it sent the worn variant.
        bool dispatchClickItem(const format::TransitionRecord &tx,
                               const format::ChainStepRecord &cs) const;

        // Emit one progress event when the host wired onEvent; no-op otherwise.
        // stepIndex / transitionIndex default to -1 to signal "not applicable";
        // interactionHint defaults to 0, "unknown" (see WwEvent).
        void emit(WwEventKind kind,
                  int32_t stepIndex = -1,
                  int32_t transitionIndex = -1,
                  int32_t interactionHint = 0) const;

        // WwEvent::interactionHint for a walk clicked at plan.steps[i]: 1 + the
        // path tiles from its target to the next Transition's approach step
        // (the last Walk before it) or to the plan's end, capped at
        // kMaxInteractionHint.
        int32_t interactionHintFor(std::size_t i) const;

        const format::ArtifactReader *artifact;
        runtime::ContextPool *pool;
        const Callbacks *callbacks;

        // Varbits read on every (re-)plan: the distinct ids any transition
        // requirement references (ArtifactReader::rebuildRequirementIdLists)
        // plus the combat varbit the teleport policy consults, which no
        // requirement names. Owned, because the artifact's list is not the
        // whole set; copying a few dozen ints per run costs nothing next to
        // the pipe round-trip they feed.
        std::vector<int32_t> planVarbitIds;

        // Distinct item ids referenced by any transition requirement, borrowed
        // from the artifact that outlives the Executor.
        std::span<const int32_t> requirementItemIds;

        // Distinct item ids an ItemWorn gate names, borrowed likewise.
        std::span<const int32_t> requirementWornItemIds;

        // Reused per (re-)plan so consecutive plans share their backing
        // storage. CapabilitySnapshot has its own clear() that preserves
        // vector capacity; Plan's steps vector grows once and is then reused
        // across stuck-recovery re-plans within one ww_executor_run.
        runtime::CapabilitySnapshot snapshot;
        runtime::Plan plan;
        // Scratch for planCostFrom: a plan only ever read for its cost.
        runtime::Plan costProbe;

        // Scratch output buffers for the batched readVarbits / readItemCounts
        // callbacks. Sized to the artifact's requirement id lists at construct
        // time; reused across (re-)plans so the host writes into the same
        // storage without per-plan allocation.
        std::vector<int32_t> varbitValues;
        std::vector<int32_t> itemValues;

        // The dialog actions one stretch of the run may spend: kMaxDialogActions
        // plus the largest dialog zone's answer count, fixed at construction,
        // so a single transition can try every answer of any zone once and
        // still continue the plain pages around them.
        int32_t dialogBudget{0};

        // Dialog actions left in the current stretch: refilled to dialogBudget
        // at run() entry (the walks before the first transition) and at every
        // Transition step (it and the walks after it). Bounded per step so a
        // page that never closes cannot pin the run, while a route through many
        // talking doors (Stronghold of Security) does not run dry at the
        // second one. answerCursor is which answer of the current zone the
        // next option-list pick sends; it resets only at run() entry, since
        // any answerCount consecutive picks cover a zone whatever it starts at.
        int32_t dialogActionsLeft{0};
        std::size_t answerCursor{0};

        // The seed a test pinned, if any, and the generator every leg,
        // handoff and idle is drawn from; reseeded at run() entry.
        std::optional<uint32_t> fixedSeed;
        std::mt19937 rng;
        // The generator range clicks are drawn from (planRangeClick), seeded
        // at run() entry from the same seed, salted: one of their own, so a
        // walk's strides and leads replay as they did whether or not a
        // transition lies ahead.
        std::mt19937 clickRng;

        // The player's pace in tiles a game tick as the walk polls last saw it
        // (notePace); a leading handoff keeps at least a tick of it in hand.
        // Assumed running at run() entry, the pace that needs the longer lead.
        int32_t tilesPerTick{2};

        // What readPlayer() found in this run: no player for too long, a cancel
        // while waiting for one, and whether one came back after a wait (the
        // walk loop clears it before each read).
        bool     isPlayerLost{false};
        bool     isCancelledWaiting{false};
        bool     hasPlayerReturned{false};

        // Highest leg drawLeg may draw this run: kLegMaxTiles at run() entry,
        // lowered by shortenLegs after each stuck walk hop.
        int32_t legCeilingTiles{22};
        // Highest recoverLegs may raise the ceiling to: kLegMaxTiles at run()
        // entry, then kLegShrinkTiles below the leg of the last hop that stalled.
        int32_t legRecoverCapTiles{22};

        // Movement categories (format::MoveCategory bits) every plan and
        // re-plan of this run refuses; see ww_executor_run_ex.
        uint32_t disabledMoves{0};

        // Transitions the caller excluded for the whole run (ww_executor_run_opts).
        // Every plan refuses them alongside RunState::excludedTransitions; see
        // the class comment for why the two lists are never merged.
        std::vector<uint32_t> callerExcludedTransitions;

        // The caller's avoid areas (ww_executor_run_opts), handed to every
        // plan's snapshot and to the hop fence (fenceBoxesAt).
        std::vector<format::WildernessRegion> callerAvoidBoxes;
    };
}

#endif  // WORLDWALKER_EXEC_EXECUTOR_H
