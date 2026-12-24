#include "cli/ExecutorTests.h"

#include "c_api/worldwalker_c.h"
#include "cli/HarnessPicks.h"
#include "data/Transitions.h"
#include "exec/Callbacks.h"
#include "exec/Executor.h"
#include "format/Artifact.h"
#include "format/ClipFlags.h"
#include "format/MoveCategory.h"
#include "runtime/AreaSearch.h"
#include "runtime/CapabilitySnapshot.h"
#include "runtime/ContextPool.h"
#include "runtime/PathAssembler.h"
#include "runtime/RuntimeTeleports.h"
#include "runtime/TeleportPolicy.h"
#include "runtime/TileScan.h"
#include "runtime/TileSearch.h"
#include "runtime/TransitionShape.h"
#include "runtime/WorldView.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <utility>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace ww::cli
{
    namespace
    {
        // Counters + simulated position for the Executor harness. Routed via the
        // Callbacks.user cookie so each function pointer stays a plain extern "C"
        // entry. Four modes share the same struct:
        //   AbortOnAction        — short-circuit / start==goal tests; any action
        //                          callback is a failure (the executor must not
        //                          try to walk when it is already there).
        //   SimulateInstantWalk  — walk-loop test; walkTo updates `position` so
        //                          the next readPosition reports the player as
        //                          arrived at the clicked tile. sleepTicks and
        //                          shouldCancel are silent no-ops. interact /
        //                          runChainStep are still forbidden (a walk-only
        //                          plan must not touch them).
        //   SimulateTransition   — walk + transition test; walkTo / sleepTicks /
        //                          shouldCancel as above; interact / runChainStep
        //                          count silently and land the simulated player
        //                          on transitionDest (the engine commits the
        //                          destination after the click); isInterfaceOpen
        //                          reports the dialog open immediately so the
        //                          chain doesn't stall on the open-poll budget.
        //   SimulateReplanRecovery — the re-plan path. walkTo only updates the
        //                          simulated position when walkToUpdatesPosition
        //                          is true — initially false so the first walk
        //                          stalls and trips the stuck event. On the
        //                          ReplanStarted event the harness flips the flag
        //                          so the re-planned walk arrives normally.
        enum class ExecHarnessMode : std::uint8_t
        {
            AbortOnAction          = 0,
            SimulateInstantWalk    = 1,
            SimulateTransition     = 2,
            SimulateReplanRecovery = 3,
        };

        std::vector<exec::WwTile> gameWalkTo(runtime::WorldView &view, const exec::WwTile &from,
                                             const exec::WwTile &to);

        // One walk hop as the executor announced it: the plan step it named,
        // the plan it belongs to, its interaction hint, where the player stood,
        // and the tile the walkTo straight after the announcement clicked
        // (isClicked stays false until one does). Under a paced walk
        // (tilesPerTick), whether the player was still walking the previous
        // click when this hop was announced.
        struct HopRecord
        {
            std::int32_t stepIndex;
            int          plan;
            std::int32_t hint;
            exec::WwTile from;
            exec::WwTile target;
            bool         isClicked;
            bool         isMoving;
        };

        // One StepAdvanced of either kind, in order: the step, the plan,
        // whether it was a Transition (and which), its interaction hint, and
        // where the player stood when it was announced.
        struct StepRecord
        {
            std::int32_t stepIndex;
            int          plan;
            bool         isTransition;
            std::int32_t hint;
            std::int32_t transitionIndex;
            exec::WwTile at;
            exec::WwTile target{};  // a walk hop's click (harnessWalkTo)
        };

        // How the doorway of testLastDoor behaves when it is not a plain shut
        // door: already open, open until the player walks at it and shut from
        // then on, or a crossing whose loc is never there and never lets
        // anyone through.
        enum class Doorway : std::uint8_t
        {
            None = 0,
            Open,
            ShutsOnWalk,
            NeverOpens,
        };

        struct ExecHarness
        {
            exec::WwTile      position;
            ExecHarnessMode   mode;
            int               readPositionCalls;
            int               onEventCalls;
            int               walkToCalls;
            int               sleepTicksCalls;
            int               shouldCancelCalls;
            int               interactCalls;
            int               runChainStepCalls;
            int               isInterfaceOpenCalls;
            // Two classes of surprise with two different policies, so two
            // counters. An action the mode forbids is a real failure: the
            // executor did something the plan did not call for. A read the
            // harness does not model is reported but does not fail — the
            // executor is entitled to ask, and the zeroed answer it gets back is
            // a legitimate one. Sharing one counter let a read spend the
            // action budget and made "abort=0" mean less than it looked.
            int               unexpectedActions;
            int               unmodelledReads;
            int               stuckEvents;
            int               replanStartedEvents;
            bool              walkToUpdatesPosition;
            exec::WwEventKind lastEventKind;
            exec::WwTile      transitionDest;   // SimulateTransition: where the click lands
            // The combat varbit is modelled, not a surprise: every plan reads
            // it. It answers 1 (in combat) for this many reads, then 0.
            int               inCombatReadsLeft;
            int               combatReads;
            // SimulateTransition: interact answers 0 ("no such loc here") and
            // does not move the player, as the host does for a loc it cannot
            // find near the origin.
            bool              isLocMissing;
            // Interacts aimed at one transition (its loc id from its origin
            // tile), so a test can tell a retry of that transition from the
            // interacts of whatever route replaced it.
            std::int32_t      watchedObjectId;
            exec::WwTile      watchedOrigin;
            int               watchedInteracts;
            // transitionIndex of the last Failed event: the failing transition,
            // or -1 when the run failed somewhere other than a transition.
            int               failedTransitionIndex;
            // Walk clicks the game drops before one lands, as it does for a
            // click made while the player is still in a forced move.
            int               droppedWalkClicks;
            // SimulateTransition: this many interacts land the player on
            // `failedLanding` instead of transitionDest, like a failed agility
            // jump dropping them into a pit.
            int               failedLandingsLeft;
            exec::WwTile      failedLanding;
            // SimulateTransition, when non-empty: every interact lands on the
            // destination of the transition it names (looked up here by loc,
            // origin and option), except the first loc the executor clicks,
            // whose first brokenLandingsLeft clicks do not move the player: a
            // transport that does not land. brokenInteracts counts every click
            // on that loc.
            std::span<const format::TransitionRecord> landingRecords;
            int               brokenLandingsLeft;
            // With landingRecords: the broken loc is not there at all. Every
            // interact on it answers 0, as the host does for a loc it cannot
            // find near the origin (Shantay Pass's gate, 2 tiles from the row).
            bool              isBrokenLocAbsent;
            // SimulateTransition: every interact walks the player onto the
            // origin tile it names and never takes them across, as a door's
            // Open does (Amberfell bank, 2026-09-30). With
            // isDoorShutUntilClicked the first click opens the door and every
            // later one finds no closed loc (answers 0); without it the door
            // is already open and the host clicks the closed loc it hides, to
            // no effect, every time.
            bool              isClickStoppingShort;
            bool              isDoorShutUntilClicked;
            bool              isDoorOpened;
            bool              hasBrokenLoc;
            std::int32_t      brokenObjectId;
            exec::WwTile      brokenOrigin;
            int               brokenInteracts;
            // When set, a walk click moves the player only within the area of
            // the baked grid they stand in, as walls do: a walk into the next
            // area stalls. Without it the harness walk passes through any wall,
            // so a refused crossing followed by a walk would still arrive.
            runtime::WorldView *areaWalls;
            // SimulateTransition: ClickNpc steps received, and whether the NPC is
            // absent (the click does nothing and no interface ever opens).
            // npcOriginClicks counts only those searching from npcOrigin, the
            // transition under test, since a detour may start at another NPC.
            int               npcClicks;
            bool              isNpcAbsent;
            exec::WwTile      npcOrigin;
            int               npcOriginClicks;
            // SimulateTransition: a door that walks the player through itself.
            // The landing commits `landingDelayTicks` ticks after the click; a
            // walk clicked before then cancels it, as the game does, and is
            // counted in cancelledLandings. droppedInteracts clicks do nothing.
            int               landingDelayTicks;
            int               pendingLandingTicks;
            int               cancelledLandings;
            int               droppedInteracts;
            // SimulateTransition with tilesPerTick: a loc click walks the
            // player at that pace onto the origin it names and lands them on
            // transitionDest on arrival, as the game walks a click from range
            // in. A walk clicked on the way replaces it.
            bool              isInteractWalkingUp;
            bool              isWalkingUpToLoc;
            // SimulateTransition: the door raises a plain message box (1186)
            // on its first click and lets the player through only once that
            // page is continued. continueClicks counts the continues.
            bool              hasEntryChat;
            bool              isEntryChatDone;  // the first click has raised it
            bool              isChatOpen;
            // The open chat was raised by a loc click (the entry chat), so its
            // closing starts the landing; one a walk click raised does not
            // carry the player anywhere.
            bool              isChatFromLoc;
            int               continueClicks;
            // The next walk click opens a message box (chatOnNextWalk) or the
            // option list (optionListOnNextWalk) instead of moving the player;
            // while either is open no walk moves. chatNeverCloses keeps the
            // message box open through every continue.
            bool              chatOnNextWalk;
            bool              chatNeverCloses;
            bool              optionListOnNextWalk;
            bool              isOptionListOpen;
            // An option list up from the start of the run that no answer
            // closes and that holds no one, as a list left open outside any
            // dialog zone: up already when a click from range is made.
            bool              isStaleOptionListOpen;
            // DialogueAnswer steps the executor sent, and the last answer's text.
            int               answerCalls;
            char              lastAnswer[40];
            // What the stride tests read back: every walk hop and crossing in
            // the order the executor announced them (StepAdvanced), numbered
            // by plan (planGeneration counts ReplanStarted events), with the
            // tile the player stood on and the tile clicked for each hop. A
            // hop's StepAdvanced comes first; the next walkTo is its click
            // (isHopClickPending), any later one a re-click.
            int                     planGeneration;
            // Where the player stood at each ReplanStarted, in order: the
            // start of plan generation 1, 2, ...
            std::vector<exec::WwTile> replanFroms;
            bool                    isHopClickPending;
            std::vector<HopRecord>  hops;
            std::vector<StepRecord> steps;
            // Walk clicks that leave the player walking but never on the
            // target: wanderPollsLeft polls of heading away from it (a winding
            // long hop), then the target; or, with isWanderingForever, a
            // player pacing between two tiles until the executor calls it
            // Stuck, with the time from that first click to the Stuck event.
            int                     wanderPollsLeft;
            bool                    isWanderingForever;
            bool                    hasWanderTarget;
            exec::WwTile            wanderTarget;
            std::chrono::steady_clock::time_point wanderStart;
            std::int64_t            wanderStuckMs;
            // SimulateInstantWalk / SimulateTransition, when above 0: a walk
            // click does not land at once but sets walkGoal, and every tick
            // slept carries the player up to this many tiles towards it (a
            // diagonal step is one tile), as the game walks (1) or runs (2).
            // A loc click ends the walk. ticksSlept counts every tick slept.
            int                     tilesPerTick;
            // With tilesPerTick: ticks after a walk click before the player
            // starts moving, as the game sets them walking the tick after the
            // click (0: at once).
            int                     walkStartDelayTicks;
            int                     walkDelayLeft;
            bool                    hasWalkGoal;
            exec::WwTile            walkGoal;
            int                     ticksSlept;
            // With tilesPerTick: every tile the paced walk stepped onto, in
            // order, so a test can see the tiles between two polls.
            std::vector<exec::WwTile> trail;
            // When set (runSeeded sets it), a walk click moves the player as
            // the game's pathfinder does: along a least-step walk that keeps
            // to the collision (gameWalkTo), or, when no walk reaches the
            // click, to the reachable tile nearest it, and there it stops.
            // Unset, the walk is a straight line that passes through walls
            // and blocked tiles, which can leave the player on a tile no
            // player stands on, or one nobody can walk out of.
            runtime::WorldView     *walkView;
            std::vector<exec::WwTile> walkPath;
            std::size_t             walkPathNext;
            // With tilesPerTick and walkStartDelayTicks: when set, the player
            // keeps walking the previous click through the delay, as the game
            // carries a moving player on until the new walk takes, instead of
            // standing. walkStarts holds, for every click, the tile the player
            // stood on when its walk took, and the tile clicked.
            bool                    keepsWalkingOnDelay;
            bool                    hasPendingGoal;
            exec::WwTile            pendingGoal;
            std::vector<std::pair<exec::WwTile, exec::WwTile>> walkStarts;
            // SimulateTransition: a chain click on one of these interfaces does
            // not move the player, as the server answers a teleport it refuses
            // ("This teleport has vanished."). inertClicks counts those clicks
            // and teleportEvents every TeleportInitiated.
            std::vector<std::int32_t> inertInterfaces;
            int                     inertClicks;
            int                     teleportEvents;
            // SimulateTransition: these interfaces never open, as a teleport
            // item's dialog does not when nothing operated the item (the
            // Slayer cape rows that only clicked inside 720, BWU-C6QCWA).
            std::vector<std::int32_t> closedInterfaces;
            // SimulateTransition, when non-zero: the one teleport item the
            // player holds (read back as count 1), worn when isHeldItemWorn. A
            // backpack click on it opens its dialog (kItemDialog), which stays
            // closed for the next itemDialogClosedPolls polls, and a
            // DialogueSelect on the open dialog lands the player; a worn click
            // lands them at once and never opens the dialog, as a worn ring of
            // duelling's own destination op does. itemDialogPolls counts every
            // poll of the dialog.
            std::int32_t            heldItem;
            bool                    isHeldItemWorn;
            // A fairy ring dial (interface 784) when hasFairyRing: the three
            // dial faces (varbits 12072-12074), the code Teleport lands on,
            // the turn clicks and Teleport presses seen, and a stuck dial 0
            // that ignores every turn. A ClickItem only opens the dial.
            bool                    hasFairyRing;
            std::int32_t            fairyDials[3];
            std::int32_t            fairyTarget[3];
            int                     fairyTurns;
            int                     fairyTeleports;
            bool                    isFairyDialStuck;
            bool                    isItemDialogPending;
            int                     itemDialogClosedPolls;
            int                     itemDialogPolls;
            int                     wornItemClicks;
            int                     backpackItemClicks;
            int                     dialogueSelects;
            // The last DialogueSelect's option text (slots f..i) unpacked to a
            // C string, empty when the pick carried none. A chooser like the
            // one Dave's spellbook opens lists only the charged destinations,
            // so the pick must carry the destination's text as well as the
            // fallback index.
            char                    lastSelectText[20];
            // SimulateTransition, when non-zero: every loc click raises a
            // warning that holds the player until a DIALOGUE click on this
            // component hash confirms it (Shantay Pass, 565:2), which carries
            // them across. A walk click closes it unconfirmed. The first
            // earlyConfirmsLeft confirms reach the server before the warning
            // is up and do nothing.
            std::int32_t            warningConfirm;
            bool                    isWarningOpen;
            int                     earlyConfirmsLeft;
            int                     warningConfirms;
            int                     closedWarnings;
            // From gapStartTick on (when above 0), for gapTicks ticks, the host
            // has no player: the position reads (0,0,0), the player stands, and
            // every walk, loc and chain click is counted in actionsInGap and
            // does nothing. playerLostEvents counts the event of that name.
            int                     gapStartTick;
            int                     gapTicks;
            int                     actionsInGap;
            int                     playerLostEvents;
            // SimulateTransition, when non-zero: the menu every loc click that
            // is not dropped opens, menuDelayTicks later. While it is shut no
            // chain click lands the player. The requirements of the row it
            // belongs to are read back as met (varbits only).
            std::int32_t      menuInterface;
            int               menuDelayTicks;
            int               menuTicksLeft;
            bool              isMenuComing;
            std::span<const format::RequirementRecord> metRequirements;
            // SimulateTransition, with hasContentWarning: every loc click
            // raises the Content Warning System modal (1262) and holds the
            // player (no walk moves them) until a COMPONENT click with option
            // 1 on 1262:2 confirms it, which lands them on transitionDest.
            // cwsClicks counts every click on any 1262 component, cwsConfirms
            // the confirms that closed an open modal, and cwsForbiddenClicks
            // the clicks on No (1262:3), the "don't ask again" toggle (1262:5)
            // or Yes with the wrong arguments, each also an unexpected action.
            bool                    hasContentWarning;
            bool                    isContentWarningOpen;
            int                     cwsClicks;
            int                     cwsConfirms;
            int                     cwsForbiddenClicks;
            // A chat page opened by chatOnNextWalk or hasEntryChat closes only
            // after this many continues (0 or 1: the first one).
            int                     chatPages;
            int                     chatPagesLeft;
            // Every loc click: the tile the player stood on, and the tile the
            // last walk click before it aimed at (lastWalkClick).
            std::vector<exec::WwTile> interactFroms;
            std::vector<exec::WwTile> interactWalkTargets;
            exec::WwTile            lastWalkClick;
            // Every walk click, hop or re-click, measured from the tile the
            // player stood on when it was made: the farthest in a straight
            // line (squared), and how many were on another plane.
            std::int64_t            farthestClickSq;
            int                     otherPlaneClicks;
            // When above 0, a walk click farther than this in a straight line
            // is refused and moves no one, as the agent refuses a minimap click
            // the minimap cannot reach. refusedClicks counts them, and
            // refusedAfterReplan those made after the first re-plan.
            std::int32_t            refuseBeyondTiles;
            int                     refusedClicks;
            int                     refusedAfterReplan;
            // A forced move: on the displaceOnRead-th position read after walk
            // click number displaceAfterClick (1-based), the player is moved to
            // displaceTo, once. displaceGapSq is the squared straight-line
            // distance from there to that click's target, and staleClicks
            // counts walk clicks made in the same plan after the move.
            int                     displaceAfterClick;
            int                     displaceOnRead;
            exec::WwTile            displaceTo;
            bool                    hasDisplaced;
            int                     readsSinceClick;
            std::int64_t            displaceGapSq;
            int                     displacedPlan;
            int                     staleClicks;
            // The executor of the run (runSeeded), for its leg ceiling at
            // each walk click (lastClickCeiling) and each loc click
            // (interactCeilings). A click from range is planned under the
            // ceiling of that loc click when made where the player stands,
            // and under a ceiling no higher when walked to (an arrived hop
            // only raises it).
            const exec::Executor   *executor;
            std::int32_t            lastClickCeiling;
            std::vector<std::int32_t> interactCeilings;
            // For each loc click, the crossing it was made for: the plan
            // generation and step index of the last Transition StepAdvanced.
            std::vector<std::pair<int, std::int32_t>> interactPlanSteps;
            // After a loc click droppedInteracts swallowed (a click from range
            // the game drops), what the executor did next: a walk click
            // (fallbackClicks; fallbackPastCeiling when past its ceiling) or a
            // re-plan (fallbackReplans). With isDisplacedOnDroppedInteract the
            // dropped click also moves the player to displaceTo.
            bool                    isFallbackPending;
            int                     fallbackClicks;
            int                     fallbackPastCeiling;
            int                     fallbackReplans;
            bool                    isDisplacedOnDroppedInteract;
            // With isWalkInRefused: the walk-in after a dropped click from
            // range (a walk click onto the approach of the crossing just
            // clicked, in the same plan) is refused, and so is every later
            // click on that tile until the next re-plan, as a minimap that
            // cannot reach it from here refuses it each time. refusedWalkIns
            // counts the walk-ins so refused.
            bool                    isWalkInRefused;
            bool                    hasRefusedTarget;
            exec::WwTile            refusedTarget;
            int                     refusedWalkIns;
            // SimulateTransition, when not None: the one door of the route. An
            // interact finds it (and lands on transitionDest) only while it is
            // shut, and a walk into another area of doorwayView passes only
            // while it is open.
            Doorway                 doorway;
            runtime::WorldView     *doorwayView;
        };

        // Every callback that can surprise the harness. The class each one
        // belongs to is decided in recordUnexpected below and nowhere else, so a
        // new callback cannot quietly join the wrong accumulator.
        enum class HarnessCallback : std::uint8_t
        {
            WalkTo,
            Interact,
            RunChainStep,
            SleepTicks,
            ShouldCancel,
            ReadItemCount,
            ReadVarbits,
            ReadItemCounts,
            IsItemWorn,
            IsInterfaceOpen,
        };

        // The single place a harness callback records "the executor did
        // something this mode did not model", and the single place the class
        // rule lives.
        void recordUnexpected(ExecHarness *harness, HarnessCallback which)
        {
            switch (which)
            {
                case HarnessCallback::WalkTo:
                case HarnessCallback::Interact:
                case HarnessCallback::RunChainStep:
                case HarnessCallback::SleepTicks:
                case HarnessCallback::ShouldCancel:
                    ++harness->unexpectedActions;
                    return;
                case HarnessCallback::ReadItemCount:
                case HarnessCallback::ReadVarbits:
                case HarnessCallback::ReadItemCounts:
                case HarnessCallback::IsItemWorn:
                case HarnessCallback::IsInterfaceOpen:
                    ++harness->unmodelledReads;
                    return;
            }
        }

        bool isInGap(const ExecHarness &h)
        {
            return h.gapStartTick > 0 && h.ticksSlept >= h.gapStartTick
                && h.ticksSlept - h.gapStartTick < h.gapTicks;
        }

        // A click made while there is no player: counted, and lost.
        bool isLostInGap(ExecHarness *h)
        {
            h->actionsInGap += isInGap(*h) ? 1 : 0;
            return isInGap(*h);
        }

        extern "C" void harnessReadPosition(void *user, exec::WwTile *outTile)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            ++h->readPositionCalls;
            if (isInGap(*h))
            {
                *outTile = exec::WwTile{ 0, 0, 0 };
                return;
            }
            const bool isDisplaceDue = h->displaceAfterClick > 0 && !h->hasDisplaced
                && h->walkToCalls == h->displaceAfterClick
                && ++h->readsSinceClick == h->displaceOnRead;
            if (isDisplaceDue)
            {
                const std::int64_t dx = h->displaceTo.x - h->lastWalkClick.x;
                const std::int64_t dy = h->displaceTo.y - h->lastWalkClick.y;
                h->displaceGapSq = dx * dx + dy * dy;
                h->position = h->displaceTo;
                h->hasDisplaced = true;
                h->displacedPlan = h->planGeneration;
            }
            *outTile = h->position;
        }

        extern "C" void harnessReadCapability(void *user, exec::WwCapabilitySnapshot *outSnapshot)
        {
            // planFrom() always pulls a snapshot, so this fires on every plan /
            // re-plan. An empty snapshot exercises the capability-aware overload
            // without admitting any req-bearing transition (the transition test
            // picks ungated transitions for that reason).
            static_cast<void>(user);
            *outSnapshot = exec::WwCapabilitySnapshot{};
        }

        extern "C" void harnessReadInstance(void *user, exec::WwInstanceChunks *outChunks)
        {
            // planFrom() pulls this on every plan / re-plan, so unlike the
            // reserved readVarbit slot it replaced, being called is NOT a
            // surprise. The harness walks the static overworld and answers with
            // a zeroed struct — "not an instance" — exactly as a host does for
            // an ordinary scene.
            static_cast<void>(user);
            *outChunks = exec::WwInstanceChunks{};
        }

        bool isHeldItem(const ExecHarness &h, std::int32_t itemId)
        {
            return h.heldItem != 0 && itemId == h.heldItem;
        }

        extern "C" std::int32_t harnessReadItemCount(void *user, std::int32_t itemId)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            if (isHeldItem(*h, itemId))
            {
                return 1;
            }
            recordUnexpected(h, HarnessCallback::ReadItemCount);
            return 0;
        }

        extern "C" void harnessReadVarbits(void *user, const std::int32_t *ids, size_t count,
                                           std::int32_t *out)
        {
            // The batched variant is invoked at every (re-)plan and after every
            // step, always carrying the combat varbit. That one is modelled;
            // any other id is an unmodelled read answered 0.
            ExecHarness *h = static_cast<ExecHarness *>(user);
            bool hasOtherId = false;
            for (size_t i = 0; i < count; ++i)
            {
                out[i] = 0;
                const std::int32_t dial = ids[i] - data::kFairyRingDialVarbits[0];
                if (h->hasFairyRing && dial >= 0 && dial < 3)
                {
                    out[i] = h->fairyDials[dial];
                    continue;
                }
                if (ids[i] != runtime::kInCombatVarbitId)
                {
                    for (const format::RequirementRecord &req : h->metRequirements)
                    {
                        out[i] = req.id == ids[i] ? req.amount : out[i];
                    }
                    hasOtherId = true;
                    continue;
                }
                ++h->combatReads;
                if (h->inCombatReadsLeft > 0)
                {
                    --h->inCombatReadsLeft;
                    out[i] = 1;
                }
            }
            if (hasOtherId)
            {
                recordUnexpected(h, HarnessCallback::ReadVarbits);
            }
        }

        extern "C" void harnessReadItemCounts(void *user, const std::int32_t *ids, size_t count,
                                              std::int32_t *out)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            bool hasOtherId = false;
            for (size_t i = 0; i < count; ++i)
            {
                const bool isHeld = isHeldItem(*h, ids[i]);
                out[i] = isHeld ? 1 : 0;
                hasOtherId = hasOtherId || !isHeld;
            }
            if (hasOtherId)
            {
                recordUnexpected(h, HarnessCallback::ReadItemCounts);
            }
        }

        // The plain chat pages the executor continues, and the one the entry
        // chat test opens (1186 MESBOX_V2, continue 1186:8).
        constexpr std::int32_t kMessageBox = 1186;
        constexpr std::int32_t kMessageBoxContinue = (kMessageBox << 16) | 8;
        constexpr std::int32_t kDialogueAction = 30;
        constexpr std::int32_t kOptionList = 1188;
        constexpr std::int32_t kDialogueAnswerKind =
            static_cast<std::int32_t>(data::ChainStepKind::DialogueAnswer);
        constexpr std::int32_t kClickNpcKind =
            static_cast<std::int32_t>(data::ChainStepKind::ClickNpc);
        // The Content Warning System modal and its components (gameval names):
        // 1262:2 CWS_WARNING_MAIN__YES_TEXT, 1262:3 NO_TEXT, 1262:5
        // CWS_TOGGLE_BUTTON. The confirm is GameAction(COMPONENT=57, 1, -1, Yes).
        constexpr std::int32_t kContentWarning = 1262;
        constexpr std::int32_t kContentWarningYes = 82706434;
        constexpr std::int32_t kContentWarningNo = 82706435;
        constexpr std::int32_t kContentWarningToggle = 82706437;
        constexpr std::int32_t kComponentAction = 57;
        constexpr std::int32_t kClickKind = static_cast<std::int32_t>(data::ChainStepKind::Click);
        static_assert(kContentWarningYes == ((kContentWarning << 16) | 2));
        static_assert(kContentWarningNo == ((kContentWarning << 16) | 3));
        static_assert(kContentWarningToggle == ((kContentWarning << 16) | 5));

        // The executor's dialog budget for one stretch of a run (the walks
        // before the first transition, or one transition step and the walks
        // after it), as specified: 20 plain actions plus one try at every
        // answer of the artifact's largest dialog zone.
        int dialogActionsPerStep(const format::ArtifactReader &reader)
        {
            int largest = 0;
            for (const format::DialogZoneRecord &zone : reader.dialogZones())
            {
                largest = std::max<int>(largest, zone.answerCount);
            }
            return 20 + largest;
        }

        // The teleport item dialog (720) and the chain steps that work it.
        constexpr std::int32_t kItemDialog = 720;
        constexpr std::int32_t kDialogueSelectKind =
            static_cast<std::int32_t>(data::ChainStepKind::DialogueSelect);
        constexpr std::int32_t kClickItemKind =
            static_cast<std::int32_t>(data::ChainStepKind::ClickItem);

        bool isChatInterface(std::int32_t interfaceId)
        {
            return interfaceId == 1184 || interfaceId == 1191 || interfaceId == 1187
                || interfaceId == 1186 || interfaceId == 1189;
        }

        extern "C" std::int32_t harnessIsItemWorn(void *user, std::int32_t itemId)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            if (isHeldItem(*h, itemId))
            {
                return h->isHeldItemWorn ? 1 : 0;
            }
            recordUnexpected(h, HarnessCallback::IsItemWorn);
            return 0;
        }

        bool isItemDialogOpen(const ExecHarness &h)
        {
            return h.isItemDialogPending && h.itemDialogClosedPolls == 0;
        }

        // One poll of the held item's dialog: closed until a backpack click
        // opened it and its closed polls ran out.
        std::int32_t pollItemDialog(ExecHarness *h)
        {
            ++h->itemDialogPolls;
            if (h->isItemDialogPending && h->itemDialogClosedPolls > 0)
            {
                --h->itemDialogClosedPolls;
                return 0;
            }
            return isItemDialogOpen(*h) ? 1 : 0;
        }

        bool isMenuOpen(const ExecHarness &h)
        {
            return h.isMenuComing && h.menuTicksLeft == 0;
        }

        extern "C" std::int32_t harnessIsInterfaceOpen(void *user, std::int32_t interfaceId)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            ++h->isInterfaceOpenCalls;
            if (isChatInterface(interfaceId))
            {
                return (h->isChatOpen && interfaceId == kMessageBox) ? 1 : 0;
            }
            if (interfaceId == kOptionList)
            {
                return (h->isOptionListOpen || h->isStaleOptionListOpen) ? 1 : 0;
            }
            if (interfaceId == kContentWarning)
            {
                return h->isContentWarningOpen ? 1 : 0;
            }
            if (h->menuInterface != 0 && interfaceId == h->menuInterface)
            {
                return isMenuOpen(*h) ? 1 : 0;
            }
            if (h->mode == ExecHarnessMode::SimulateTransition && h->heldItem != 0
                && interfaceId == kItemDialog)
            {
                return pollItemDialog(h);
            }
            if (h->mode == ExecHarnessMode::SimulateTransition)
            {
                const bool isClosed = std::find(h->closedInterfaces.begin(),
                                                h->closedInterfaces.end(), interfaceId)
                                   != h->closedInterfaces.end();
                return (h->isNpcAbsent || isClosed) ? 0 : 1;
            }
            recordUnexpected(h, HarnessCallback::IsInterfaceOpen);
            return 0;
        }

        // Whether a walk from `from` may reach `to` under areaWalls: both in
        // the same area of the baked grid.
        bool isSameArea(runtime::WorldView &view, const exec::WwTile &from, const exec::WwTile &to)
        {
            const std::int32_t fromArea = view.areaAt(from.x, from.y, from.plane);
            return fromArea >= 0 && fromArea == view.areaAt(to.x, to.y, to.plane);
        }

        bool isSameTile(const exec::WwTile &a, const exec::WwTile &b);

        // Squared straight-line distance between two tiles, plane ignored.
        std::int64_t straightSq(const exec::WwTile &a, const exec::WwTile &b)
        {
            const std::int64_t dx = a.x - b.x;
            const std::int64_t dy = a.y - b.y;
            return dx * dx + dy * dy;
        }

        // Whether the walk just announced is the approach of the last crossing
        // clicked, in the same plan: the walk-in of a click from range.
        bool isWalkIn(const ExecHarness &h)
        {
            if (h.steps.empty() || h.interactPlanSteps.empty())
            {
                return false;
            }
            const StepRecord &walk = h.steps.back();
            const auto [plan, crossing] = h.interactPlanSteps.back();
            return !walk.isTransition && walk.plan == plan && walk.stepIndex + 1 == crossing;
        }

        // A walk click taking: the player heads for `goal`, along the game's
        // walk when the harness has the collision (walkView), else in a
        // straight line.
        void startWalk(ExecHarness *h, const exec::WwTile &goal)
        {
            h->walkGoal = goal;
            h->walkPath.clear();
            h->walkPathNext = 0;
            if (h->walkView != nullptr && h->position.plane == goal.plane)
            {
                h->walkPath = gameWalkTo(*h->walkView, h->position, goal);
                h->hasWalkGoal = !h->walkPath.empty();
                return;
            }
            h->hasWalkGoal = !isSameTile(h->position, goal);
        }

        extern "C" void harnessWalkTo(void *user, exec::WwTile target)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            ++h->walkToCalls;
            h->lastWalkClick = target;
            if (isLostInGap(h))
            {
                return;
            }
            const std::int64_t reachSq = straightSq(h->position, target);
            if (h->executor != nullptr)
            {
                h->lastClickCeiling = h->executor->legCeiling();
                if (std::exchange(h->isFallbackPending, false))
                {
                    ++h->fallbackClicks;
                    const std::int64_t ceilingSq =
                        std::int64_t{ h->lastClickCeiling } * h->lastClickCeiling;
                    h->fallbackPastCeiling += reachSq > ceilingSq ? 1 : 0;
                    if (h->isWalkInRefused && isWalkIn(*h))
                    {
                        h->hasRefusedTarget = true;
                        h->refusedTarget = target;
                        ++h->refusedWalkIns;
                    }
                }
            }
            if (h->isHopClickPending)
            {
                h->isHopClickPending = false;
                h->hops.back().target = target;
                h->hops.back().isClicked = true;
                h->steps.back().target = target;
            }
            h->staleClicks += (h->hasDisplaced && h->planGeneration == h->displacedPlan) ? 1 : 0;
            if (h->position.plane != target.plane)
            {
                ++h->otherPlaneClicks;
            }
            else
            {
                h->farthestClickSq = std::max(h->farthestClickSq, reachSq);
            }
            if (h->refuseBeyondTiles > 0 && h->position.plane == target.plane
                && reachSq > static_cast<std::int64_t>(h->refuseBeyondTiles) * h->refuseBeyondTiles)
            {
                ++h->refusedClicks;
                h->refusedAfterReplan += h->planGeneration > 0 ? 1 : 0;
                return;
            }
            if (h->hasRefusedTarget && isSameTile(h->refusedTarget, target))
            {
                ++h->refusedClicks;
                return;
            }
            if (h->isChatOpen || h->isOptionListOpen || h->isContentWarningOpen)
            {
                return;
            }
            if (h->isWarningOpen)
            {
                h->isWarningOpen = false;
                ++h->closedWarnings;
                return;
            }
            if (h->chatOnNextWalk)
            {
                h->chatOnNextWalk = false;
                h->isChatOpen = true;
                h->isChatFromLoc = false;
                h->chatPagesLeft = h->chatPages;
                return;
            }
            if (h->optionListOnNextWalk)
            {
                h->optionListOnNextWalk = false;
                h->isOptionListOpen = true;
                return;
            }
            if (h->pendingLandingTicks > 0)
            {
                h->pendingLandingTicks = 0;
                ++h->cancelledLandings;
                return;
            }
            if (h->droppedWalkClicks > 0)
            {
                --h->droppedWalkClicks;
                return;
            }
            if (h->areaWalls != nullptr && !isSameArea(*h->areaWalls, h->position, target))
            {
                return;
            }
            if (h->doorway != Doorway::None && h->doorway != Doorway::Open
                && !isSameArea(*h->doorwayView, h->position, target))
            {
                // Shut in the player's face: from now on a plain shut door.
                h->doorway = h->doorway == Doorway::ShutsOnWalk ? Doorway::None : h->doorway;
                h->areaWalls = h->doorwayView;
                return;
            }
            if (h->wanderPollsLeft > 0 || h->isWanderingForever)
            {
                // A re-click keeps the wander (and its clock) going.
                if (!h->hasWanderTarget)
                {
                    h->wanderStart = std::chrono::steady_clock::now();
                }
                h->wanderTarget = target;
                h->hasWanderTarget = true;
                return;
            }
            const bool isWalkingMode = h->mode == ExecHarnessMode::SimulateInstantWalk
                                    || h->mode == ExecHarnessMode::SimulateTransition;
            if (isWalkingMode && h->tilesPerTick > 0 && h->keepsWalkingOnDelay)
            {
                h->pendingGoal = target;
                h->hasPendingGoal = true;
                h->isWalkingUpToLoc = false;
                h->walkDelayLeft = h->walkStartDelayTicks;
            }
            else if (isWalkingMode && h->tilesPerTick > 0)
            {
                startWalk(h, target);
                h->isWalkingUpToLoc = false;
                h->walkDelayLeft = h->walkStartDelayTicks;
            }
            else if (isWalkingMode && h->walkView != nullptr && h->position.plane == target.plane)
            {
                const std::vector<exec::WwTile> walk = gameWalkTo(*h->walkView, h->position, target);
                h->position = walk.empty() ? h->position : walk.back();
            }
            else if (isWalkingMode)
            {
                h->position = target;
            }
            else if (h->mode == ExecHarnessMode::SimulateReplanRecovery)
            {
                // Stall until the harness flips walkToUpdatesPosition on the
                // executor's first ReplanStarted event. The first walk never
                // moves the simulated player, so the unmoved-player stall counter
                // trips at kStalledPollsTrip polls -> Stuck -> run() re-plans.
                if (h->walkToUpdatesPosition)
                {
                    h->position = target;
                }
            }
            else
            {
                recordUnexpected(h, HarnessCallback::WalkTo);
            }
        }

        bool isSameTile(const exec::WwTile &a, const exec::WwTile &b)
        {
            return a.x == b.x && a.y == b.y && a.plane == b.plane;
        }

        // landingRecords mode: the first loc clicked is latched as broken and
        // does not move the player while brokenLandingsLeft lasts; every other
        // click lands on its own row's destination. False when the click found
        // no loc (the broken loc under isBrokenLocAbsent).
        bool landOnRecord(ExecHarness *h, std::int32_t objectId, const exec::WwTile &origin,
                          std::int32_t option)
        {
            if (!h->hasBrokenLoc)
            {
                h->hasBrokenLoc   = true;
                h->brokenObjectId = objectId;
                h->brokenOrigin   = origin;
            }
            const bool isBroken =
                objectId == h->brokenObjectId && isSameTile(origin, h->brokenOrigin);
            if (isBroken)
            {
                ++h->brokenInteracts;
            }
            if (isBroken && h->isBrokenLocAbsent)
            {
                return false;
            }
            if (isBroken && h->brokenLandingsLeft > 0)
            {
                --h->brokenLandingsLeft;
                return true;
            }
            for (const format::TransitionRecord &tx : h->landingRecords)
            {
                const exec::WwTile txOrigin{ tx.originX, tx.originY,
                                             static_cast<std::int32_t>(tx.originPlane) };
                if (tx.objectId == objectId && isSameTile(txOrigin, origin)
                    && static_cast<std::int32_t>(tx.optionIndex) == option)
                {
                    h->position = exec::WwTile{ tx.destX, tx.destY,
                                                static_cast<std::int32_t>(tx.destPlane) };
                    return true;
                }
            }
            return true;
        }

        extern "C" std::int32_t harnessInteract(void *user, std::int32_t objectId,
                                                exec::WwTile origin, std::int32_t option)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            ++h->interactCalls;
            if (isLostInGap(h))
            {
                return 1;
            }
            h->interactFroms.push_back(h->position);
            h->interactWalkTargets.push_back(h->lastWalkClick);
            h->interactCeilings.push_back(h->executor != nullptr ? h->executor->legCeiling() : 0);
            const auto lastCrossing = std::find_if(h->steps.rbegin(), h->steps.rend(),
                                                   [](const StepRecord &r) { return r.isTransition; });
            h->interactPlanSteps.emplace_back(lastCrossing == h->steps.rend() ? -1 : lastCrossing->plan,
                                              lastCrossing == h->steps.rend() ? -1 : lastCrossing->stepIndex);
            h->hasWalkGoal = false;  // a loc click replaces the walk
            h->isWalkingUpToLoc = false;
            if (objectId == h->watchedObjectId && origin.x == h->watchedOrigin.x
                && origin.y == h->watchedOrigin.y && origin.plane == h->watchedOrigin.plane)
            {
                ++h->watchedInteracts;
            }
            if (h->mode != ExecHarnessMode::SimulateTransition)
            {
                recordUnexpected(h, HarnessCallback::Interact);
            }
            else if (h->isLocMissing || h->doorway != Doorway::None)
            {
                return 0;
            }
            else if (h->warningConfirm != 0)
            {
                h->isWarningOpen = true;
            }
            else if (h->hasContentWarning)
            {
                h->isContentWarningOpen = true;
            }
            else if (h->isClickStoppingShort)
            {
                if (h->isDoorShutUntilClicked && h->isDoorOpened)
                {
                    return 0;
                }
                h->isDoorOpened = true;
                h->position = origin;
            }
            else if (!h->landingRecords.empty())
            {
                if (!landOnRecord(h, objectId, origin, option))
                {
                    return 0;
                }
            }
            else if (h->failedLandingsLeft > 0)
            {
                --h->failedLandingsLeft;
                h->position = h->failedLanding;
            }
            else if (h->droppedInteracts > 0)
            {
                --h->droppedInteracts;
                h->isFallbackPending = true;
                if (h->isDisplacedOnDroppedInteract)
                {
                    h->position = h->displaceTo;
                }
            }
            else if (h->menuInterface != 0)
            {
                h->isMenuComing = true;
                h->menuTicksLeft = h->menuDelayTicks;
            }
            else if (h->isInteractWalkingUp && !isSameTile(h->position, origin))
            {
                h->walkGoal = origin;
                h->hasWalkGoal = true;
                h->walkPath.clear();
                h->walkPathNext = 0;
                h->isWalkingUpToLoc = true;
            }
            else if (h->hasEntryChat && !h->isEntryChatDone)
            {
                h->isEntryChatDone = true;
                h->isChatOpen = true;
                h->isChatFromLoc = true;
                h->chatPagesLeft = h->chatPages;
            }
            else if (h->landingDelayTicks > 0)
            {
                h->pendingLandingTicks = h->landingDelayTicks;
            }
            else
            {
                h->position = h->transitionDest;
            }
            // Otherwise the harness "issues" the action, so the executor settles
            // as before — the SimulateTransition step counts depend on that wait.
            return 1;
        }

        // A DialogueAnswer step: unpack the answer, and close the option list
        // when it is the reply the harness's conversation wants ("Yes.").
        void harnessAnswer(ExecHarness *h, const std::int32_t (&slots)[9])
        {
            ++h->answerCalls;
            static_assert(sizeof(slots) < sizeof(h->lastAnswer));
            std::memcpy(h->lastAnswer, slots, sizeof(slots));
            h->lastAnswer[sizeof(slots)] = '\0';
            if (h->isOptionListOpen && std::strcmp(h->lastAnswer, "Yes.") == 0)
            {
                h->isOptionListOpen = false;
            }
        }

        // A Click step whose interface (param3 >> 16) the harness refuses.
        bool isInertClick(const ExecHarness &h, std::int32_t kind, std::int32_t hash)
        {
            if (kind != static_cast<std::int32_t>(data::ChainStepKind::Click))
            {
                return false;
            }
            const std::int32_t interfaceId = hash >> 16;
            return std::find(h.inertInterfaces.begin(), h.inertInterfaces.end(), interfaceId)
                != h.inertInterfaces.end();
        }

        // The warning's confirm: too early, it does nothing; with the warning
        // up, it closes it and carries the player across; with none up (the
        // game drops a click on a closed interface), nothing.
        void confirmWarning(ExecHarness *h)
        {
            if (h->earlyConfirmsLeft > 0)
            {
                --h->earlyConfirmsLeft;
                return;
            }
            if (!h->isWarningOpen)
            {
                return;
            }
            h->isWarningOpen = false;
            ++h->warningConfirms;
            h->position = h->transitionDest;
            h->hasWalkGoal = false;
        }

        // A click on any 1262 component. Only the confirm (a Click step of
        // GameAction(COMPONENT, 1, -1, 1262:2)) is legitimate: with the modal
        // up it closes it and carries the player across; with none up the game
        // drops it. Anything else (No, the "don't ask again" toggle, Yes sent
        // with other arguments) is a click the walker must never make.
        void clickContentWarning(ExecHarness *h, std::int32_t kind, std::int32_t a,
                                 std::int32_t b, std::int32_t c, std::int32_t d)
        {
            ++h->cwsClicks;
            const bool isConfirm = kind == kClickKind && a == kComponentAction && b == 1
                                && c == -1 && d == kContentWarningYes;
            if (!isConfirm)
            {
                ++h->cwsForbiddenClicks;
                recordUnexpected(h, HarnessCallback::RunChainStep);
                return;
            }
            if (!h->isContentWarningOpen)
            {
                return;
            }
            h->isContentWarningOpen = false;
            ++h->cwsConfirms;
            h->position = h->transitionDest;
            h->hasWalkGoal = false;
        }

        bool isHeldItemStep(const ExecHarness &h, std::int32_t kind)
        {
            return h.heldItem != 0 && (kind == kClickItemKind || kind == kDialogueSelectKind);
        }

        // A step on the held item: a pick in its dialog, or a click on the
        // item itself (carriedItem is the backpack variant's item id, 0 for the
        // worn variant).
        void workHeldItem(ExecHarness *h, std::int32_t kind, std::int32_t carriedItem)
        {
            if (kind == kDialogueSelectKind)
            {
                ++h->dialogueSelects;
                if (isItemDialogOpen(*h))
                {
                    h->isItemDialogPending = false;
                    h->position = h->transitionDest;
                }
                return;
            }
            if (carriedItem != 0)
            {
                ++h->backpackItemClicks;
                h->isItemDialogPending = true;
                return;
            }
            ++h->wornItemClicks;
            h->position = h->transitionDest;
        }

        // A click while the fairy ring fixture is up: the item click opens the
        // dial (nothing to do), a turn button moves its dial one face, and
        // Teleport lands the player only when the dials read the target code.
        void workFairyRing(ExecHarness *h, std::int32_t kind, std::int32_t hash)
        {
            if (kind != static_cast<std::int32_t>(data::ChainStepKind::Click)
                || (hash >> 16) != data::kFairyRingInterface)
            {
                return;
            }
            const std::int32_t comp = hash & 0xFFFF;
            if (comp == 23)
            {
                ++h->fairyTeleports;
                const bool isSet = h->fairyDials[0] == h->fairyTarget[0]
                                && h->fairyDials[1] == h->fairyTarget[1]
                                && h->fairyDials[2] == h->fairyTarget[2];
                if (isSet)
                {
                    h->position    = h->transitionDest;
                    h->hasWalkGoal = false;
                }
                return;
            }
            // ACW 7/16/25, CW 8/17/26: dial = (comp - 7) / 9, CW one past ACW.
            const std::int32_t dial = (comp - 7) / 9;
            const std::int32_t step = ((comp - 7) % 9) == 1 ? 1 : -1;
            ++h->fairyTurns;
            if (dial < 0 || dial > 2 || (dial == 0 && h->isFairyDialStuck))
            {
                return;
            }
            h->fairyDials[dial] = (h->fairyDials[dial] + step) & 3;
        }

        extern "C" void harnessRunChainStep(void *user, std::int32_t kind, std::int32_t a,
                                            std::int32_t b, std::int32_t c, std::int32_t d,
                                            std::int32_t e, std::int32_t f, std::int32_t g,
                                            std::int32_t hh, std::int32_t i)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            if (isLostInGap(h))
            {
                return;
            }
            if (kind == kDialogueAnswerKind)
            {
                harnessAnswer(h, { a, b, c, d, e, f, g, hh, i });
                return;
            }
            if (h->hasFairyRing)
            {
                workFairyRing(h, kind, d);
                return;
            }
            if (a == kDialogueAction && d == kMessageBoxContinue && h->isChatOpen)
            {
                // The page closes (and a walk-through door starts carrying the
                // player in), unless the test wants a page that never does.
                ++h->continueClicks;
                --h->chatPagesLeft;
                if (!h->chatNeverCloses && h->chatPagesLeft <= 0)
                {
                    h->isChatOpen = false;
                    h->pendingLandingTicks = h->isChatFromLoc ? h->landingDelayTicks : 0;
                }
                return;
            }
            if (h->warningConfirm != 0 && a == kDialogueAction && d == h->warningConfirm)
            {
                confirmWarning(h);
                return;
            }
            if ((d >> 16) == kContentWarning)
            {
                clickContentWarning(h, kind, a, b, c, d);
                return;
            }
            ++h->runChainStepCalls;
            const bool isNpcClick = kind == kClickNpcKind;
            if (kind == kDialogueSelectKind)
            {
                // The pick's option text (f..i, four printable ASCII bytes per
                // slot little-endian) is already a C string once laid into a
                // zero-padded buffer.
                const std::int32_t textSlots[4] = {f, g, hh, i};
                std::memcpy(h->lastSelectText, textSlots, sizeof(textSlots));
                h->lastSelectText[16] = '\0';
            }
            if (isNpcClick)
            {
                ++h->npcClicks;
                // ClickNpc carries its search centre in b..d.
                const bool isAtOrigin =
                    b == h->npcOrigin.x && c == h->npcOrigin.y && d == h->npcOrigin.plane;
                h->npcOriginClicks += isAtOrigin ? 1 : 0;
            }
            if (h->mode != ExecHarnessMode::SimulateTransition)
            {
                recordUnexpected(h, HarnessCallback::RunChainStep);
            }
            else if (isHeldItemStep(*h, kind))
            {
                workHeldItem(h, kind, f);
            }
            else if (h->menuInterface != 0 && !isMenuOpen(*h))
            {
                return;
            }
            else if (isInertClick(*h, kind, d))
            {
                ++h->inertClicks;
            }
            else if (!(isNpcClick && h->isNpcAbsent))
            {
                h->position = h->transitionDest;
                h->hasWalkGoal = false;
            }
        }

        // One poll's worth of a wandering walk. Pacing forever: two tiles well
        // outside any arrival radius, alternately, so the player moves on every
        // poll and never lands; a real millisecond passes too, so the wait for
        // the wall-clock deadline is not a hot loop. Otherwise one tile further
        // from the target per poll, and on the last poll the target itself.
        void wanderOnePoll(ExecHarness *h)
        {
            if (h->isWanderingForever)
            {
                const std::int32_t paceX = h->position.x == h->wanderTarget.x + 10 ? 11 : 10;
                h->position = exec::WwTile{ h->wanderTarget.x + paceX, h->wanderTarget.y,
                                            h->wanderTarget.plane };
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return;
            }
            --h->wanderPollsLeft;
            if (h->wanderPollsLeft <= 0)
            {
                h->position = h->wanderTarget;
                h->hasWanderTarget = false;
                return;
            }
            h->position.x += h->position.x >= h->wanderTarget.x ? 1 : -1;
        }

        // One tick of a paced walk: up to tilesPerTick single-tile steps (a
        // diagonal step moves both axes) towards walkGoal, stopping on it.
        void walkOneTick(ExecHarness *h)
        {
            if (isInGap(*h))
            {
                h->hasWalkGoal = false;  // back in the world, the player stands
                return;
            }
            const bool isDelayed = h->walkDelayLeft > 0;
            if (isDelayed)
            {
                --h->walkDelayLeft;
                if (!h->keepsWalkingOnDelay)
                {
                    return;
                }
            }
            else if (h->hasPendingGoal)
            {
                h->hasPendingGoal = false;
                h->walkStarts.emplace_back(h->position, h->pendingGoal);
                startWalk(h, h->pendingGoal);
            }
            for (int t = 0; t < h->tilesPerTick && h->hasWalkGoal; ++t)
            {
                if (h->walkPathNext < h->walkPath.size())
                {
                    h->position = h->walkPath[h->walkPathNext++];
                    h->hasWalkGoal = h->walkPathNext < h->walkPath.size();
                    h->trail.push_back(h->position);
                    continue;
                }
                const std::int32_t dx = h->walkGoal.x - h->position.x;
                const std::int32_t dy = h->walkGoal.y - h->position.y;
                h->position.x += (dx > 0) - (dx < 0);
                h->position.y += (dy > 0) - (dy < 0);
                h->position.plane = h->walkGoal.plane;
                h->hasWalkGoal = !isSameTile(h->position, h->walkGoal);
                h->trail.push_back(h->position);
            }
            if (h->isWalkingUpToLoc && !h->hasWalkGoal)
            {
                h->isWalkingUpToLoc = false;
                h->position = h->transitionDest;
            }
        }

        extern "C" void harnessSleepTicks(void *user, std::int32_t ticks)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            ++h->sleepTicksCalls;
            h->ticksSlept += ticks;
            for (std::int32_t t = 0; t < ticks; ++t)
            {
                walkOneTick(h);
            }
            if (h->hasWanderTarget)
            {
                wanderOnePoll(h);
            }
            h->menuTicksLeft = std::max(0, h->menuTicksLeft - ticks);
            if (h->pendingLandingTicks > 0)
            {
                h->pendingLandingTicks -= ticks;
                if (h->pendingLandingTicks <= 0)
                {
                    h->pendingLandingTicks = 0;
                    h->position = h->transitionDest;
                }
            }
            if (h->mode == ExecHarnessMode::AbortOnAction)
            {
                recordUnexpected(h, HarnessCallback::SleepTicks);
            }
        }

        extern "C" std::int32_t harnessShouldCancel(void *user)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            ++h->shouldCancelCalls;
            if (h->mode == ExecHarnessMode::AbortOnAction)
            {
                recordUnexpected(h, HarnessCallback::ShouldCancel);
            }
            return 0;
        }

        extern "C" void harnessOnEvent(void *user, const exec::WwEvent *event)
        {
            ExecHarness *h = static_cast<ExecHarness *>(user);
            ++h->onEventCalls;
            const auto kind = static_cast<exec::WwEventKind>(event->kind);
            h->lastEventKind = kind;
            h->playerLostEvents += kind == exec::WwEventKind::PlayerLost ? 1 : 0;
            if (kind == exec::WwEventKind::StepAdvanced)
            {
                const bool isTransition = event->transitionIndex >= 0;
                h->steps.push_back({ event->stepIndex, h->planGeneration, isTransition,
                                     event->interactionHint, event->transitionIndex,
                                     h->position });
                if (!isTransition)
                {
                    h->hops.push_back({ event->stepIndex, h->planGeneration,
                                        event->interactionHint, h->position, exec::WwTile{},
                                        false, h->hasWalkGoal });
                    h->isHopClickPending = true;
                }
            }
            else if (kind == exec::WwEventKind::Stuck)
            {
                ++h->stuckEvents;
                if (h->isWanderingForever)
                {
                    // Deadline reached: stop pacing and let the re-plan land.
                    const auto elapsed = std::chrono::steady_clock::now() - h->wanderStart;
                    h->wanderStuckMs =
                        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
                    h->isWanderingForever = false;
                    h->hasWanderTarget = false;
                    h->position = h->wanderTarget;
                }
            }
            else if (kind == exec::WwEventKind::Failed)
            {
                h->failedTransitionIndex = event->transitionIndex;
            }
            else if (kind == exec::WwEventKind::TeleportInitiated)
            {
                ++h->teleportEvents;
            }
            else if (kind == exec::WwEventKind::ReplanStarted)
            {
                h->fallbackReplans += std::exchange(h->isFallbackPending, false) ? 1 : 0;
                h->hasRefusedTarget = false;
                ++h->replanStartedEvents;
                ++h->planGeneration;
                h->replanFroms.push_back(h->position);
                // SimulateReplanRecovery: the executor has just consumed one
                // re-plan from its budget. Flipping the flag lets the next walk
                // arrive normally so the run terminates Arrived.
                if (h->mode == ExecHarnessMode::SimulateReplanRecovery)
                {
                    h->walkToUpdatesPosition = true;
                }
            }
        }

        const exec::Callbacks kCallbackPrototype{
            nullptr,
            harnessReadPosition,
            harnessReadCapability,
            harnessReadInstance,
            harnessReadItemCount,
            harnessReadVarbits,
            harnessReadItemCounts,
            harnessIsItemWorn,
            harnessIsInterfaceOpen,
            harnessWalkTo,
            harnessInteract,
            harnessRunChainStep,
            harnessSleepTicks,
            harnessShouldCancel,
            harnessOnEvent,
        };

        // What every test in this file needs: the artifact, a context pool, a
        // view over it, and the walk-only start/goal pair the walk, re-plan and
        // FFI tests all reuse.
        struct ExecContext
        {
            const format::ArtifactReader &reader;
            runtime::ContextPool         &pool;
            runtime::WorldView           &view;
            const format::AreaNodeRecord &node;
            std::int32_t                  plane;
            runtime::TilePoint            farthest;
        };

        ExecHarness makeHarness(ExecHarnessMode mode, std::int32_t x, std::int32_t y,
                                std::int32_t plane)
        {
            ExecHarness harness{};
            harness.mode          = mode;
            harness.position      = exec::WwTile{ x, y, plane };
            harness.lastEventKind = exec::WwEventKind::Failed;
            harness.failedTransitionIndex = -1;
            return harness;
        }

        // The two counters, printed together on every test's second line. Only
        // unexpectedActions gates; unmodelledReads is context for the reader.
        void printCallPattern(const char *label, const ExecHarness &h)
        {
            std::printf("  exec:   %swalks=%d sleeps=%d cancels=%d reads=%d events=%d"
                        " actions=%d (expect 0) unmodelled-reads=%d\n",
                        label, h.walkToCalls, h.sleepTicksCalls, h.shouldCancelCalls,
                        h.readPositionCalls, h.onEventCalls, h.unexpectedActions,
                        h.unmodelledReads);
        }

        void printLanding(const char *label, const ExecHarness &h, runtime::TilePoint goal,
                          std::int32_t plane)
        {
            std::printf("  exec:   %s landed at (%d,%d,p%d), goal (%d,%d,p%d)\n", label,
                        h.position.x, h.position.y, h.position.plane, goal.x, goal.y, plane);
        }

        // Test 1: start == goal -> short-circuit Arrived. No action callback
        // should fire.
        std::size_t testStartEqualsGoal(ExecContext &ctx)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::AbortOnAction, ctx.node.centroidX,
                                              ctx.node.centroidY, ctx.plane);
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ ctx.node.centroidX, ctx.node.centroidY, ctx.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   start==goal status=%d (expect 0=Arrived) free=%zu\n",
                        static_cast<int>(status), ctx.pool.freeCount());
            std::printf("  exec:   readPosition=%d onEvent=%d lastEvent=%d (expect 1,1,%d)"
                        " actions=%d (expect 0) unmodelled-reads=%d\n",
                        harness.readPositionCalls, harness.onEventCalls,
                        static_cast<int>(harness.lastEventKind),
                        static_cast<int>(exec::WwEventKind::Arrived),
                        harness.unexpectedActions, harness.unmodelledReads);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += (harness.readPositionCalls == 1 && harness.onEventCalls == 1
                         && harness.lastEventKind == exec::WwEventKind::Arrived) ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 2: walk-only plan from the centroid to the farthest same-area
        // tile within 24 hops. With SimulateInstantWalk every walkTo flips the
        // simulated position to the target, so each Walk step arrives on its
        // first poll.
        std::size_t testWalkLoop(ExecContext &ctx)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              ctx.node.centroidX, ctx.node.centroidY, ctx.plane);
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ ctx.farthest.x, ctx.farthest.y, ctx.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   walk-loop status=%d (expect 0=Arrived) free=%zu"
                        " lastEvent=%d (expect %d)\n",
                        static_cast<int>(status), ctx.pool.freeCount(),
                        static_cast<int>(harness.lastEventKind),
                        static_cast<int>(exec::WwEventKind::Arrived));
            printCallPattern("", harness);
            printLanding("walk-loop", harness, ctx.farthest, ctx.plane);
            std::size_t failures = (status == exec::WwStatus::Arrived
                                    && harness.lastEventKind == exec::WwEventKind::Arrived)
                                       ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Count the Click / Wait steps of a transition's embedded chain, which
        // is what the transition test expects the executor to dispatch.
        void countChain(const format::ArtifactReader &reader, const format::TransitionRecord &tx,
                        std::int32_t &outClicks, std::int32_t &outWaits)
        {
            outClicks = 0;
            outWaits  = 0;
            const auto chain = reader.chainSteps();
            for (std::uint32_t i = 0; i < tx.chainCount; ++i)
            {
                // Both reach the host: a Click, and the ClickNpc an NPC origin
                // opens its chain with.
                const std::uint8_t kind = chain[tx.chainStart + i].kind;
                if (kind == static_cast<std::uint8_t>(data::ChainStepKind::Click)
                    || kind == static_cast<std::uint8_t>(data::ChainStepKind::ClickNpc))
                {
                    ++outClicks;
                }
                else
                {
                    ++outWaits;
                }
            }
        }

        // Test 3: cross-area plan that crosses one Transition. Prefer a chained
        // transition so the Click/Wait dispatch in the chain loop is exercised;
        // if the artifact has none, fall back to any traversable edge — that
        // still verifies the interact + loop machinery + post-chain settle.
        std::size_t testTransition(ExecContext &ctx)
        {
            CrossAreaPick pick{};
            if (!pickCrossAreaPair(ctx.reader, ctx.view, acceptChainedUngated, pick)
                && !pickCrossAreaPair(ctx.reader, ctx.view, acceptAnyTransition, pick))
            {
                std::printf("  exec:   transition test skipped (no traversable cross-area edge)\n");
                return 0;
            }
            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            const auto &tx   = ctx.reader.transitions()[edge.transitionIndex];
            // The any-transition fallback admits req-bearing transitions; with an
            // empty capability snapshot the planner would filter them out and the
            // test would lose its picked edge. Skip in that case (rare on
            // realistic artifacts; chained ungated edges dominate).
            if (tx.requirementCount != 0u)
            {
                std::printf("  exec:   transition test skipped (picked edge tx%u has %u reqs)\n",
                            edge.transitionIndex, tx.requirementCount);
                return 0;
            }
            const bool isGlobal = (tx.flags & format::kTransitionFlagGlobalOrigin) != 0;
            // A global teleport and an NPC origin click no loc.
            const std::uint32_t chainAt = tx.chainStart;
            const bool isNpcOrigin = tx.chainCount != 0u
                && chainAt < ctx.reader.chainSteps().size()
                && ctx.reader.chainSteps()[chainAt].kind == static_cast<std::uint8_t>(kClickNpcKind);
            const int wantInteracts = (isGlobal || isNpcOrigin) ? 0 : 1;
            std::int32_t clickCount = 0;
            std::int32_t waitCount  = 0;
            countChain(ctx.reader, tx, clickCount, waitCount);
            std::printf("  exec:   tx%u kind=%u global=%d chain: %d clicks + %d waits\n",
                        edge.transitionIndex, tx.kind, isGlobal ? 1 : 0, clickCount, waitCount);

            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                              pick.start.y, pick.startPlane);
            harness.transitionDest =
                exec::WwTile{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane) };
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   transition status=%d (expect 0=Arrived) free=%zu"
                        " lastEvent=%d (expect %d)\n",
                        static_cast<int>(status), ctx.pool.freeCount(),
                        static_cast<int>(harness.lastEventKind),
                        static_cast<int>(exec::WwEventKind::Arrived));
            std::printf("  exec:   interacts=%d (expect %d) chainSteps=%d (expect %d)"
                        " ifaceOpen=%d (>= %d)\n",
                        harness.interactCalls, wantInteracts, harness.runChainStepCalls,
                        clickCount, harness.isInterfaceOpenCalls, clickCount);
            printCallPattern("", harness);
            std::size_t failures = (status == exec::WwStatus::Arrived
                                    && harness.lastEventKind == exec::WwEventKind::Arrived)
                                       ? 0u : 1u;
            failures += (harness.interactCalls == wantInteracts
                         && harness.runChainStepCalls == clickCount) ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4: stuck -> re-plan -> recover. The first walk's walkTo does NOT
        // advance the simulated position, so the unmoved-player stall counter trips
        // and walkOneStep emits Stuck and returns Failed. run() then issues
        // ReplanStarted; on that event the harness flips walkToUpdatesPosition,
        // so the re-planned walk arrives on its first poll. Final terminal:
        // Arrived. This exercises the whole re-plan path — capability snapshot
        // pull, planFrom, walk-failure recovery — without touching transitions.
        std::size_t testReplanRecovery(ExecContext &ctx)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateReplanRecovery,
                                              ctx.node.centroidX, ctx.node.centroidY, ctx.plane);
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ ctx.farthest.x, ctx.farthest.y, ctx.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   replan status=%d (expect 0=Arrived) free=%zu"
                        " lastEvent=%d (expect %d)\n",
                        static_cast<int>(status), ctx.pool.freeCount(),
                        static_cast<int>(harness.lastEventKind),
                        static_cast<int>(exec::WwEventKind::Arrived));
            std::printf("  exec:   stucks=%d replans=%d (expect stucks>=1, replans>=1)\n",
                        harness.stuckEvents, harness.replanStartedEvents);
            printCallPattern("", harness);
            std::size_t failures = (status == exec::WwStatus::Arrived
                                    && harness.lastEventKind == exec::WwEventKind::Arrived)
                                       ? 0u : 1u;
            failures += (harness.stuckEvents >= 1 && harness.replanStartedEvents >= 1) ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            printLanding("replan", harness, ctx.farthest, ctx.plane);
            return failures;
        }

        // Ungated local transitions a missing loc may be skipped on (doors),
        // and ones it may not (ladders, cave mouths, long rides).
        bool acceptUngatedDoor(const format::TransitionRecord &tx)
        {
            return tx.requirementCount == 0u && runtime::isSameFloorCrossing(tx);
        }

        bool acceptUngatedNonDoor(const format::TransitionRecord &tx)
        {
            const bool isGlobal = (tx.flags & format::kTransitionFlagGlobalOrigin) != 0;
            return tx.requirementCount == 0u && !isGlobal && !runtime::isSameFloorCrossing(tx);
        }

        // Test 4b: the host cannot find the loc a transition names. A
        // same-floor crossing (a door already open) is skipped after one try and
        // the run carries on past it. Anything else is retried, then excluded
        // for the rest of the run and re-planned around: it must never be tried
        // again (the live bug was a map loc chosen, missed and chosen again on
        // every walk). Run once per kind, with `filter` choosing which.
        //
        // Whether either run then ARRIVES is not this test's business: the
        // harness player never crosses, and every other non-door loc is missing
        // too, so a detour may fail as well. What is checked is that a door was
        // not what failed its run, and that a missing non-door loc was tried
        // exactly kMissingLocAttempts times and then re-planned around.
        std::size_t testMissingLoc(ExecContext &ctx, TransitionFilter filter, const char *label)
        {
            CrossAreaPick pick{};
            if (!pickCrossAreaPair(ctx.reader, ctx.view, filter, pick))
            {
                std::printf("  exec:   missing-loc %s skipped (no traversable cross-area edge)\n",
                            label);
                return 0;
            }
            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            const auto &tx   = ctx.reader.transitions()[edge.transitionIndex];
            const bool isSkippable = runtime::isSameFloorCrossing(tx);

            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                              pick.start.y, pick.startPlane);
            harness.transitionDest =
                exec::WwTile{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane) };
            harness.isLocMissing = true;
            harness.watchedObjectId = tx.objectId;
            harness.watchedOrigin =
                exec::WwTile{ tx.originX, tx.originY, static_cast<std::int32_t>(tx.originPlane) };
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            const exec::WwStatus status = executor.run(goal);

            const int txIndex = static_cast<int>(edge.transitionIndex);
            const bool isFailedOnTx = status == exec::WwStatus::Failed
                                   && harness.failedTransitionIndex == txIndex;
            const int wantInteracts = isSkippable ? 1 : 3;
            std::printf("  exec:   missing-loc %s tx%d status=%d failedOnTx=%d"
                        " interacts-on-tx=%d (expect %d) replans=%d (expect %s)\n",
                        label, txIndex, static_cast<int>(status), isFailedOnTx ? 1 : 0,
                        harness.watchedInteracts, wantInteracts, harness.replanStartedEvents,
                        isSkippable ? "0" : ">= 1");
            printCallPattern("missing-loc ", harness);
            std::size_t failures = 0u;
            if (isSkippable)
            {
                // A skipped door must not be what failed the run.
                failures += isFailedOnTx ? 1u : 0u;
                failures += harness.replanStartedEvents == 0 ? 0u : 1u;
            }
            else
            {
                failures += status != exec::WwStatus::Cancelled ? 0u : 1u;
                failures += harness.replanStartedEvents >= 1 ? 0u : 1u;
            }
            failures += harness.watchedInteracts == wantInteracts ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // An ungated one-tile door: the click is made from a tile already
        // within a tile of the far side.
        bool acceptUngatedOneTileDoor(const format::TransitionRecord &tx)
        {
            const int hop = std::max(std::abs(tx.originX - tx.destX),
                                     std::abs(tx.originY - tx.destY));
            return acceptUngatedDoor(tx) && hop == 1;
        }

        // Test 4f: a door that walks the player through itself, a few ticks
        // after the click (Draynor Manor's front door). The next walk must not
        // be clicked before the player is through, or the game cancels the
        // walk-through; with `droppedInteracts` the first click does nothing
        // and the door is clicked again; with `hasEntryChat` the first click
        // raises a message box the executor must continue before anything moves.
        std::size_t testWalkThroughDoor(ExecContext &ctx, int droppedInteracts, bool hasEntryChat)
        {
            CrossAreaPick pick{};
            if (!pickCrossAreaPair(ctx.reader, ctx.view, acceptUngatedOneTileDoor, pick))
            {
                std::printf("  exec:   walk-through door test skipped (no one-tile door)\n");
                return 0;
            }
            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            const auto &tx   = ctx.reader.transitions()[edge.transitionIndex];

            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                              pick.start.y, pick.startPlane);
            harness.transitionDest =
                exec::WwTile{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane) };
            harness.landingDelayTicks = 4;
            harness.droppedInteracts  = droppedInteracts;
            harness.hasEntryChat      = hasEntryChat;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            const exec::WwStatus status = executor.run(goal);

            const int wantInteracts = 1 + droppedInteracts;
            const int wantContinues = hasEntryChat ? 1 : 0;
            std::printf("  exec:   walk-through door tx%u dropped=%d chat=%d status=%d (expect 0)"
                        " interacts=%d (expect %d) continues=%d (expect %d) cancelled=%d"
                        " stucks=%d (expect 0, 0)\n",
                        edge.transitionIndex, droppedInteracts, hasEntryChat ? 1 : 0,
                        static_cast<int>(status), harness.interactCalls, wantInteracts,
                        harness.continueClicks, wantContinues, harness.cancelledLandings,
                        harness.stuckEvents);
            printCallPattern("walk-through ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.interactCalls == wantInteracts ? 0u : 1u;
            failures += (harness.cancelledLandings == 0 && harness.stuckEvents == 0) ? 0u : 1u;
            failures += harness.continueClicks == wantContinues ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Shantay Pass, southbound: the row the live walk failed on
        // (2026-10-03), and the desert warning its click raises (565:2).
        constexpr exec::WwTile kShantayOrigin{ 3303, 3117, 0 };
        constexpr exec::WwTile kShantayDest{ 3304, 3115, 0 };
        constexpr std::int32_t kDesertWarningConfirm = (565 << 16) | 2;

        const format::TransitionRecord *findShantaySouth(const format::ArtifactReader &reader)
        {
            for (const format::TransitionRecord &tx : reader.transitions())
            {
                const bool isOrigin = tx.originX == kShantayOrigin.x
                                   && tx.originY == kShantayOrigin.y && tx.originPlane == 0;
                const bool isDest = tx.destX == kShantayDest.x && tx.destY == kShantayDest.y
                                 && tx.destPlane == 0;
                if (isOrigin && isDest)
                {
                    return &tx;
                }
            }
            return nullptr;
        }

        // Test 4ab: the Shantay Pass gate raises the desert warning, which
        // holds the player until it is confirmed and closes on any walk. The
        // baked row's chain confirms it, so the walk crosses on one click;
        // with `earlyConfirms` the first confirm beats the warning to the
        // server, and the retried click must confirm again rather than leave
        // the warning up for the fallback walk to close.
        std::size_t testShantayWarning(ExecContext &ctx, int earlyConfirms)
        {
            const format::TransitionRecord *tx = findShantaySouth(ctx.reader);
            if (tx == nullptr)
            {
                std::printf("  exec:   shantay warning test skipped (no southbound row)\n");
                return 0;
            }
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                              kShantayOrigin.x, kShantayOrigin.y, 0);
            harness.transitionDest    = kShantayDest;
            harness.areaWalls         = &ctx.view;
            harness.warningConfirm    = kDesertWarningConfirm;
            harness.earlyConfirmsLeft = earlyConfirms;
            harness.watchedObjectId   = tx->objectId;
            harness.watchedOrigin     = kShantayOrigin;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ kShantayDest.x, kShantayDest.y, kShantayDest.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            const int wantInteracts = 1 + earlyConfirms;
            std::printf("  exec:   shantay warning early=%d status=%d (expect 0) interacts=%d"
                        " (expect %d) confirms=%d (expect 1) closed=%d replans=%d"
                        " (expect 0, 0)\n",
                        earlyConfirms, static_cast<int>(status), harness.watchedInteracts,
                        wantInteracts, harness.warningConfirms, harness.closedWarnings,
                        harness.replanStartedEvents);
            printCallPattern("shantay ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.watchedInteracts == wantInteracts ? 0u : 1u;
            failures += harness.warningConfirms == 1 ? 0u : 1u;
            failures += harness.closedWarnings == 0 ? 0u : 1u;
            failures += harness.replanStartedEvents == 0 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4g: a walk click raises a plain chat page. The walk continues
        // it and clicks on, rather than reading the held player as a stall.
        std::size_t testChatDuringWalk(ExecContext &ctx)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              ctx.node.centroidX, ctx.node.centroidY, ctx.plane);
            harness.chatOnNextWalk = true;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ ctx.farthest.x, ctx.farthest.y, ctx.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   walk-chat status=%d (expect 0) continues=%d (expect 1)"
                        " stucks=%d replans=%d (expect 0, 0)\n",
                        static_cast<int>(status), harness.continueClicks, harness.stuckEvents,
                        harness.replanStartedEvents);
            printCallPattern("walk-chat ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.continueClicks == 1 ? 0u : 1u;
            failures += (harness.stuckEvents == 0 && harness.replanStartedEvents == 0) ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4h: a chat page that never closes. The route is walk-only, so
        // the run has one stretch and one dialog budget (no transition step
        // refills it): it spends that budget and no more, then fails like any
        // other stuck walk rather than continuing the page forever.
        std::size_t testChatNeverCloses(ExecContext &ctx)
        {
            const int wantContinues = dialogActionsPerStep(ctx.reader);
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              ctx.node.centroidX, ctx.node.centroidY, ctx.plane);
            harness.chatOnNextWalk = true;
            harness.chatNeverCloses = true;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ ctx.farthest.x, ctx.farthest.y, ctx.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   stuck-chat status=%d (expect 1) continues=%d (expect %d)\n",
                        static_cast<int>(status), harness.continueClicks, wantContinues);
            std::size_t failures = status == exec::WwStatus::Failed ? 0u : 1u;
            failures += harness.continueClicks == wantContinues ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // The Transition steps the executor announced in one run.
        int countTransitionSteps(const ExecHarness &h)
        {
            int count = 0;
            for (const StepRecord &step : h.steps)
            {
                count += step.isTransition ? 1 : 0;
            }
            return count;
        }

        // A standable tile in `pick`'s start area a few tiles from its start
        // and within kNoRangeClickTiles of the loc's origin, so the run walks
        // to the crossing before clicking it (the executor clicks a loc from
        // range only from 5 tiles out); false when no other tile is in reach.
        bool pickApproachStart(ExecContext &ctx, const CrossAreaPick &pick,
                               runtime::TilePoint &outStart)
        {
            constexpr std::int32_t kNoRangeClickTiles = 4;
            const std::int32_t area = ctx.view.areaAt(pick.start.x, pick.start.y, pick.startPlane);
            if (area < 0)
            {
                return false;
            }
            const auto &tx = ctx.reader.transitions()[ctx.reader.areaEdges()[pick.edgeIndex]
                                                          .transitionIndex];
            outStart = farthestInArea(ctx.view, tx.originX, tx.originY, pick.startPlane, area,
                                      kNoRangeClickTiles);
            const bool isOrigin = outStart.x == tx.originX && outStart.y == tx.originY;
            return !isOrigin && (outStart.x != pick.start.x || outStart.y != pick.start.y);
        }

        // An ungated loc crossing with no chain, off the floor (a ladder, like
        // the Stronghold of Security's) or on it: only the loc click and
        // whatever dialog it raises can move the player, so the harness cannot
        // land them through a chain click that skipped the dialog.
        bool acceptPlainLocClimb(const format::TransitionRecord &tx)
        {
            return acceptUngatedNonDoor(tx) && tx.objectId > 0 && tx.chainCount == 0u;
        }

        bool acceptPlainLocDoor(const format::TransitionRecord &tx)
        {
            return acceptUngatedDoor(tx) && tx.objectId > 0 && tx.chainCount == 0u;
        }

        // Test 4ad: the dialog budget is per transition, not per run (the
        // Stronghold of Security's doors each ask their own question). The
        // walk up to a crossing raises a conversation of just over half a
        // budget, and the crossing's click raises another: more than one
        // budget in all, which a per-run budget could not continue, so the
        // run arrives only if the transition step refilled it. Every
        // continue still comes from a bounded stretch: at most one budget for
        // the walks before the first transition and one per transition step.
        std::size_t testDialogBudgetPerTransition(ExecContext &ctx)
        {
            CrossAreaPick pick{};
            runtime::TilePoint start{};
            // A climb, not a door: a walk from a few tiles back can go round
            // or through an open doorway without the crossing, but not up a
            // floor.
            if (!pickCrossAreaPair(ctx.reader, ctx.view, acceptPlainLocClimb, pick)
                || !pickApproachStart(ctx, pick, start))
            {
                std::printf("  exec:   dialog-budget test skipped (no plain climb to walk to)\n");
                return 0;
            }
            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            const auto &tx   = ctx.reader.transitions()[edge.transitionIndex];
            const int budget = dialogActionsPerStep(ctx.reader);
            const int pages  = budget / 2 + 1;

            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, start.x,
                                              start.y, pick.startPlane);
            harness.transitionDest =
                exec::WwTile{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane) };
            harness.landingDelayTicks = 1;
            harness.chatOnNextWalk    = true;
            harness.hasEntryChat      = true;
            harness.chatPages         = pages;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            const exec::WwStatus status = executor.run(goal);

            const int crossings = countTransitionSteps(harness);
            const int bound = budget * (1 + crossings);
            std::printf("  exec:   dialog-budget tx%u status=%d (expect 0) continues=%d"
                        " (expect %d, > budget %d, <= %d) crossings=%d (expect 1)\n",
                        edge.transitionIndex, static_cast<int>(status), harness.continueClicks,
                        2 * pages, budget, bound, crossings);
            printCallPattern("dialog-budget ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.continueClicks == 2 * pages ? 0u : 1u;
            failures += harness.continueClicks > budget ? 0u : 1u;
            failures += harness.continueClicks <= bound ? 0u : 1u;
            failures += crossings == 1 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4ae: a transition whose click raises a chat page that never
        // closes. Every transition step refills the dialog budget, but the
        // steps themselves are bounded (re-plans, reroutes), so the run still
        // ends, and no stretch spends more than one budget.
        std::size_t testChatNeverClosesAtCrossing(ExecContext &ctx)
        {
            CrossAreaPick pick{};
            if (!pickCrossAreaPair(ctx.reader, ctx.view, acceptUngatedOneTileDoor, pick))
            {
                std::printf("  exec:   stuck-chat crossing test skipped (no one-tile door)\n");
                return 0;
            }
            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            const auto &tx   = ctx.reader.transitions()[edge.transitionIndex];
            const int budget = dialogActionsPerStep(ctx.reader);

            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                              pick.start.y, pick.startPlane);
            harness.transitionDest =
                exec::WwTile{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane) };
            harness.hasEntryChat    = true;
            harness.chatNeverCloses = true;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            const exec::WwStatus status = executor.run(goal);

            const int crossings = countTransitionSteps(harness);
            const int bound = budget * (1 + crossings);
            std::printf("  exec:   stuck-chat crossing tx%u status=%d (expect not 2=Cancelled)"
                        " continues=%d (expect >= %d, <= %d) crossings=%d (expect >= 1)\n",
                        edge.transitionIndex, static_cast<int>(status), harness.continueClicks,
                        budget, bound, crossings);
            printCallPattern("stuck-chat crossing ", harness);
            std::size_t failures = status != exec::WwStatus::Cancelled ? 0u : 1u;
            failures += harness.continueClicks >= budget ? 0u : 1u;
            failures += harness.continueClicks <= bound ? 0u : 1u;
            failures += crossings >= 1 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4ac: a crossing whose click raises the Content Warning System
        // modal (1262, the Stronghold of Security's ladders). With the warning
        // up, the landing wait confirms it with exactly one Yes and the run
        // arrives; with it switched off on the account (`hasWarning` false,
        // "don't ask me this again" ticked), no 1262 click is ever sent. In
        // neither case is No or the toggle clicked.
        std::size_t testContentWarning(ExecContext &ctx, bool hasWarning)
        {
            CrossAreaPick pick{};
            if (!pickCrossAreaPair(ctx.reader, ctx.view, acceptPlainLocClimb, pick)
                && !pickCrossAreaPair(ctx.reader, ctx.view, acceptPlainLocDoor, pick))
            {
                std::printf("  exec:   content warning test skipped (no ungated crossing)\n");
                return 0;
            }
            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            const auto &tx   = ctx.reader.transitions()[edge.transitionIndex];

            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                              pick.start.y, pick.startPlane);
            harness.transitionDest =
                exec::WwTile{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane) };
            harness.hasContentWarning = hasWarning;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            const exec::WwStatus status = executor.run(goal);

            const int wantConfirms = hasWarning ? 1 : 0;
            std::printf("  exec:   content warning tx%u up=%d status=%d (expect 0) confirms=%d"
                        " clicks=%d (expect %d, %d) forbidden=%d replans=%d (expect 0, 0)\n",
                        edge.transitionIndex, hasWarning ? 1 : 0, static_cast<int>(status),
                        harness.cwsConfirms, harness.cwsClicks, wantConfirms, wantConfirms,
                        harness.cwsForbiddenClicks, harness.replanStartedEvents);
            printCallPattern("content-warning ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.cwsConfirms == wantConfirms ? 0u : 1u;
            failures += harness.cwsClicks == wantConfirms ? 0u : 1u;
            failures += harness.cwsForbiddenClicks == 0 ? 0u : 1u;
            failures += harness.isContentWarningOpen ? 1u : 0u;
            failures += harness.replanStartedEvents == 0 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // A standable tile inside the first dialog zone, and a walk goal a few
        // tiles on in the same area; false when the artifact has no zone.
        bool pickZoneWalk(ExecContext &ctx, runtime::TilePoint &outStart,
                          runtime::TilePoint &outGoal, std::int32_t &outPlane,
                          const char *&outAnswer)
        {
            const auto zones = ctx.reader.dialogZones();
            if (zones.empty())
            {
                return false;
            }
            const format::DialogZoneRecord &zone = zones[0];
            outPlane = static_cast<std::int32_t>(zone.planeMin);
            outAnswer = ctx.reader.dialogAnswers()[zone.answerStart].text;
            for (std::int32_t y = zone.minY; y <= zone.maxY; ++y)
            {
                for (std::int32_t x = zone.minX; x <= zone.maxX; ++x)
                {
                    const std::int32_t area = ctx.view.areaAt(x, y, outPlane);
                    if (area < 0)
                    {
                        continue;
                    }
                    outStart = { x, y };
                    outGoal = farthestInArea(ctx.view, x, y, outPlane, area, 6);
                    if (outGoal.x != x || outGoal.y != y)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        // Test 4i: inside a dialog zone, a walk click raises the option list.
        // The executor sends the zone's answer and walks on once it closes.
        std::size_t testZoneAnswer(ExecContext &ctx)
        {
            runtime::TilePoint start{};
            runtime::TilePoint goal{};
            std::int32_t plane = 0;
            const char *answer = nullptr;
            if (!pickZoneWalk(ctx, start, goal, plane, answer))
            {
                std::printf("  exec:   zone-answer test skipped (artifact has no dialog zone)\n");
                return 0;
            }
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk, start.x,
                                              start.y, plane);
            harness.optionListOnNextWalk = true;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwStatus status = executor.run(exec::WwGoal{ goal.x, goal.y, plane, 0 });

            const bool isAnswerRight = std::strncmp(harness.lastAnswer, answer, 36) == 0;
            std::printf("  exec:   zone-answer (%d,%d,p%d) status=%d (expect 0) answers=%d"
                        " (expect 1) sent='%s' (expect '%.36s')\n",
                        start.x, start.y, plane, static_cast<int>(status), harness.answerCalls,
                        harness.lastAnswer, answer);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += (harness.answerCalls == 1 && isAnswerRight) ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4j: the same option list outside every dialog zone. The
        // executor must never pick an option there.
        std::size_t testNoZoneNeverAnswers(ExecContext &ctx)
        {
            for (const format::DialogZoneRecord &z : ctx.reader.dialogZones())
            {
                if (ctx.node.centroidX >= z.minX && ctx.node.centroidX <= z.maxX
                    && ctx.node.centroidY >= z.minY && ctx.node.centroidY <= z.maxY)
                {
                    std::printf("  exec:   no-zone test skipped (start lies in a zone)\n");
                    return 0;
                }
            }
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              ctx.node.centroidX, ctx.node.centroidY, ctx.plane);
            harness.optionListOnNextWalk = true;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ ctx.farthest.x, ctx.farthest.y, ctx.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   no-zone status=%d (expect 1) answers=%d (expect 0)\n",
                        static_cast<int>(status), harness.answerCalls);
            std::size_t failures = status == exec::WwStatus::Failed ? 0u : 1u;
            failures += harness.answerCalls == 0 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4d: the game drops the first walk click (the player was still in
        // an agility obstacle's forced move). The stall re-clicks once before
        // calling it stuck, so the walk arrives without a Stuck or a re-plan.
        std::size_t testDroppedWalkClick(ExecContext &ctx)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              ctx.node.centroidX, ctx.node.centroidY, ctx.plane);
            harness.droppedWalkClicks = 1;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ ctx.farthest.x, ctx.farthest.y, ctx.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   dropped-click status=%d (expect 0=Arrived) stucks=%d replans=%d"
                        " (expect 0, 0) walks=%d (expect >= 2)\n",
                        static_cast<int>(status), harness.stuckEvents,
                        harness.replanStartedEvents, harness.walkToCalls);
            printCallPattern("dropped-click ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += (harness.stuckEvents == 0 && harness.replanStartedEvents == 0) ? 0u : 1u;
            failures += harness.walkToCalls >= 2 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4e: every transition lands the player back where they started
        // (a failed jump into a pit) `failedLandings` times. Each is a re-plan
        // from the live position that spends no stuck budget; one failure is
        // recovered, endless failures end on a transition once the reroute
        // budget is gone rather than looping. Which transitions the reroutes
        // try (a detour, or the same one again when it is the only way) is
        // tests 4f and 4g's business; this one counts attempts.
        std::size_t testOffCourseLanding(ExecContext &ctx, int failedLandings, bool isRecoverable)
        {
            CrossAreaPick pick{};
            if (!pickCrossAreaPair(ctx.reader, ctx.view, acceptUngatedNonDoor, pick))
            {
                std::printf("  exec:   off-course test skipped (no traversable non-door edge)\n");
                return 0;
            }
            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            const auto &tx   = ctx.reader.transitions()[edge.transitionIndex];
            const exec::WwTile start{ pick.start.x, pick.start.y, pick.startPlane };
            const exec::WwTile dest{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane) };
            const std::int32_t spread = std::max(std::abs(start.x - dest.x),
                                                 std::abs(start.y - dest.y));
            if (start.plane == dest.plane && spread <= runtime::kMaxSameFloorHop + 1)
            {
                std::printf("  exec:   off-course test skipped (tx%u lands too near its start)\n",
                            edge.transitionIndex);
                return 0;
            }

            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, start.x,
                                              start.y, start.plane);
            harness.transitionDest     = dest;
            harness.failedLandingsLeft = failedLandings;
            harness.failedLanding      = start;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            const exec::WwStatus status = executor.run(goal);

            // One interact per attempt: the first plus one per reroute, and the
            // reroute budget is 3.
            const int wantInteracts = isRecoverable ? failedLandings + 1 : 4;
            const int txIndex = static_cast<int>(edge.transitionIndex);
            const bool isStatusRight = isRecoverable
                ? status == exec::WwStatus::Arrived
                : (status == exec::WwStatus::Failed && harness.failedTransitionIndex >= 0);
            std::printf("  exec:   off-course tx%d fails=%d status=%d (expect %d) interacts=%d"
                        " (expect %d) failedOn=tx%d stucks=%d (expect 0)\n",
                        txIndex, failedLandings, static_cast<int>(status),
                        isRecoverable ? 0 : 1, harness.interactCalls, wantInteracts,
                        harness.failedTransitionIndex, harness.stuckEvents);
            printCallPattern("off-course ", harness);
            std::size_t failures = isStatusRight ? 0u : 1u;
            failures += harness.interactCalls == wantInteracts ? 0u : 1u;
            failures += harness.stuckEvents == 0 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // A transition the off-course test can watch miss: local, ungated, not
        // a door, no chain (the landing is decided at the interact), and a
        // destination far enough from its origin that staying put reads as
        // off course.
        bool isFarLandingNonDoor(const format::TransitionRecord &tx)
        {
            const std::int32_t spread = std::max(std::abs(tx.originX - tx.destX),
                                                 std::abs(tx.originY - tx.destY));
            const bool isFar = tx.originPlane != tx.destPlane
                            || spread > runtime::kMaxSameFloorHop + 3;
            return acceptUngatedNonDoor(tx) && tx.objectId > 0 && tx.chainCount == 0u && isFar;
        }

        bool isSameLocRow(const format::TransitionRecord &a, const format::TransitionRecord &b)
        {
            return a.objectId == b.objectId && a.originX == b.originX
                && a.originY == b.originY && a.originPlane == b.originPlane;
        }

        // Two edges between the same pair of areas through different locs, both
        // accepted by `filter`: a route with a spare. The pick starts on the
        // first edge's interact tile and ends on its destination.
        bool pickParallelPair(const format::ArtifactReader &reader, runtime::WorldView &view,
                              TransitionFilter filter, CrossAreaPick &outPick)
        {
            const auto edges = reader.areaEdges();
            const auto txs   = reader.transitions();
            for (std::size_t i = 0; i < edges.size(); ++i)
            {
                const format::TransitionRecord &a = txs[edges[i].transitionIndex];
                if (!filter(a))
                {
                    continue;
                }
                for (std::size_t j = i + 1; j < edges.size(); ++j)
                {
                    const format::TransitionRecord &b = txs[edges[j].transitionIndex];
                    const bool isSpare = edges[j].fromArea == edges[i].fromArea
                                      && edges[j].toArea == edges[i].toArea
                                      && filter(b) && !isSameLocRow(a, b);
                    if (!isSpare)
                    {
                        continue;
                    }
                    const std::int32_t plane = static_cast<std::int32_t>(a.originPlane);
                    const auto standableInArea = [&](std::int32_t x, std::int32_t y)
                    {
                        return view.isStandable(x, y, plane)
                            && view.areaAt(x, y, plane) == edges[i].fromArea;
                    };
                    std::int32_t startX = 0;
                    std::int32_t startY = 0;
                    if (!runtime::findNearestTile(a.originX, a.originY,
                                                  data::kTransitionApproachRadius, true,
                                                  standableInArea, a.originX, a.originY,
                                                  startX, startY))
                    {
                        break;
                    }
                    outPick.start      = { startX, startY };
                    outPick.startPlane = plane;
                    outPick.goal       = { a.destX, a.destY };
                    outPick.goalPlane  = static_cast<std::int32_t>(a.destPlane);
                    outPick.edgeIndex  = i;
                    return true;
                }
            }
            return false;
        }

        // Test 4f: the transition the plan picks never lands (the live bug: the
        // campus map chosen, missed and chosen again until the reroute budget
        // ran out). Another loc reaches the same area, so the reroute must go
        // round: the broken loc is clicked once, the spare once, and the run
        // arrives.
        std::size_t testOffCourseWithSpare(ExecContext &ctx)
        {
            CrossAreaPick pick{};
            if (!pickParallelPair(ctx.reader, ctx.view, isFarLandingNonDoor, pick))
            {
                std::printf("  exec:   off-course spare test skipped (no parallel edge pair)\n");
                return 0;
            }
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                              pick.start.y, pick.startPlane);
            harness.landingRecords     = ctx.reader.transitions();
            harness.brokenLandingsLeft = 99;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   off-course spare edge%zu status=%d (expect 0) broken-loc=%d"
                        " clicks=%d (expect 1) interacts=%d (expect 2) replans=%d (expect >= 1)\n",
                        pick.edgeIndex, static_cast<int>(status), harness.brokenObjectId,
                        harness.brokenInteracts, harness.interactCalls,
                        harness.replanStartedEvents);
            printCallPattern("off-course spare ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.brokenInteracts == 1 ? 0u : 1u;
            failures += harness.interactCalls == 2 ? 0u : 1u;
            failures += harness.replanStartedEvents >= 1 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // An edge `filter` accepts that is the only edge into its area. Areas
        // are walk-connected components, so nothing but that edge reaches it
        // (the harness snapshot admits no global teleport): once it is ruled
        // out the planner has no route.
        bool pickSoleEntry(const format::ArtifactReader &reader, runtime::WorldView &view,
                           TransitionFilter filter, CrossAreaPick &outPick)
        {
            const auto edges = reader.areaEdges();
            const auto txs   = reader.transitions();
            std::vector<std::uint32_t> entries(reader.areaNodes().size(), 0u);
            for (const format::AreaEdgeRecord &edge : edges)
            {
                if (static_cast<std::size_t>(edge.toArea) < entries.size())
                {
                    ++entries[static_cast<std::size_t>(edge.toArea)];
                }
            }
            for (std::size_t i = 0; i < edges.size(); ++i)
            {
                const format::AreaEdgeRecord &edge = edges[i];
                const format::TransitionRecord &tx = txs[edge.transitionIndex];
                const bool isSole = static_cast<std::size_t>(edge.toArea) < entries.size()
                                 && entries[static_cast<std::size_t>(edge.toArea)] == 1u
                                 && edge.fromArea != edge.toArea;
                if (!isSole || !filter(tx))
                {
                    continue;
                }
                const std::int32_t plane = static_cast<std::int32_t>(tx.originPlane);
                const auto standableInArea = [&](std::int32_t x, std::int32_t y)
                {
                    return view.isStandable(x, y, plane) && view.areaAt(x, y, plane) == edge.fromArea;
                };
                std::int32_t startX = 0;
                std::int32_t startY = 0;
                if (!runtime::findNearestTile(tx.originX, tx.originY,
                                              data::kTransitionApproachRadius, true,
                                              standableInArea, tx.originX, tx.originY,
                                              startX, startY))
                {
                    continue;
                }
                outPick.start      = { startX, startY };
                outPick.startPlane = plane;
                outPick.goal       = { tx.destX, tx.destY };
                outPick.goalPlane  = static_cast<std::int32_t>(tx.destPlane);
                outPick.edgeIndex  = i;
                return true;
            }
            return false;
        }

        // Test 4g: the only transition into the goal's area misses once (a
        // failed jump on the only way across). Ruling it out leaves no route,
        // so the reroute puts it back and tries again: clicked twice, arrived.
        std::size_t testOffCourseSoleEntry(ExecContext &ctx)
        {
            CrossAreaPick pick{};
            if (!pickSoleEntry(ctx.reader, ctx.view, isFarLandingNonDoor, pick))
            {
                std::printf("  exec:   off-course sole-entry test skipped (no such edge)\n");
                return 0;
            }
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                              pick.start.y, pick.startPlane);
            harness.landingRecords     = ctx.reader.transitions();
            harness.brokenLandingsLeft = 1;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            const exec::WwStatus status = executor.run(goal);

            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            std::printf("  exec:   off-course sole-entry tx%u status=%d (expect 0) clicks=%d"
                        " (expect 2) interacts=%d (expect 2)\n",
                        edge.transitionIndex, static_cast<int>(status), harness.brokenInteracts,
                        harness.interactCalls);
            printCallPattern("off-course sole-entry ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.brokenInteracts == 2 ? 0u : 1u;
            failures += harness.interactCalls == 2 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // A crossing the refusal tests can watch: an ungated same-floor crossing
        // (stile, gate, door) with a loc and no chain, so the landing is decided
        // at the interact. Its two sides lie within the executor's distance
        // slack of each other, so distance alone cannot tell a refusal.
        bool isShortCrossing(const format::TransitionRecord &tx)
        {
            return acceptUngatedDoor(tx) && tx.objectId > 0 && tx.chainCount == 0u;
        }

        // Whether the loc the harness latched as broken is a same-floor
        // crossing, so a refusal test knows the planner clicked the kind of
        // crossing it meant to refuse and not some detour.
        bool isBrokenLocShort(const ExecHarness &h)
        {
            for (const format::TransitionRecord &tx : h.landingRecords)
            {
                const exec::WwTile origin{ tx.originX, tx.originY,
                                           static_cast<std::int32_t>(tx.originPlane) };
                if (tx.objectId == h.brokenObjectId && isSameTile(origin, h.brokenOrigin))
                {
                    return runtime::isSameFloorCrossing(tx);
                }
            }
            return false;
        }

        // Runs one walk from `pick` with every interact landing on its row's
        // destination except the first loc clicked, which refuses the player
        // `refusals` times (they stay where they clicked), or is not there at
        // all when `isLocAbsent`, and walls that keep each walk inside its area.
        exec::WwStatus runRefusalWalk(ExecContext &ctx, const CrossAreaPick &pick, int refusals,
                                      bool isLocAbsent, ExecHarness &outHarness)
        {
            outHarness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                     pick.start.y, pick.startPlane);
            outHarness.landingRecords     = ctx.reader.transitions();
            outHarness.brokenLandingsLeft = refusals;
            outHarness.isBrokenLocAbsent  = isLocAbsent;
            outHarness.areaWalls          = &ctx.view;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &outHarness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            return executor.run(exec::WwGoal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 });
        }

        // Test 4k: the live Tree Gnome Stronghold stile. A crossing two tiles
        // wide refuses the player, who stays within the distance slack of its
        // far side; another crossing joins the same two areas. The player is
        // still in the area they clicked from, so the crossing is excluded
        // after its one attempt (the click and the same-floor re-click) and
        // the run goes round by the spare. The old executor judged by
        // distance, walked on into the wall and spent its stuck budget.
        std::size_t testRefusedCrossingWithSpare(ExecContext &ctx)
        {
            CrossAreaPick pick{};
            if (!pickParallelPair(ctx.reader, ctx.view, isShortCrossing, pick))
            {
                std::printf("  exec:   refused-crossing spare test skipped (no parallel pair)\n");
                return 0;
            }
            ExecHarness harness{};
            const exec::WwStatus status = runRefusalWalk(ctx, pick, 99, false, harness);

            const bool isShort = isBrokenLocShort(harness);
            std::printf("  exec:   refused-crossing spare edge%zu status=%d (expect 0) broken-loc=%d"
                        " short=%d (expect 1) clicks=%d (expect 2) interacts=%d (expect 3)"
                        " stucks=%d (expect 0) replans=%d (expect >= 1)\n",
                        pick.edgeIndex, static_cast<int>(status), harness.brokenObjectId,
                        isShort ? 1 : 0, harness.brokenInteracts, harness.interactCalls,
                        harness.stuckEvents, harness.replanStartedEvents);
            printCallPattern("refused-crossing spare ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += isShort ? 0u : 1u;
            failures += harness.brokenInteracts == 2 ? 0u : 1u;
            failures += harness.interactCalls == 3 ? 0u : 1u;
            failures += harness.stuckEvents == 0 ? 0u : 1u;
            failures += harness.replanStartedEvents >= 1 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4l: the only crossing into an area refuses the player every
        // time. Each refusal is a reroute (ruled out, nothing else reaches the
        // goal, put back, tried again) and never a walk into the wall, so the
        // run fails on the crossing once the reroute budget is spent: four
        // attempts of two clicks, no Stuck.
        std::size_t testRefusedSoleCrossing(ExecContext &ctx)
        {
            CrossAreaPick pick{};
            if (!pickSoleEntry(ctx.reader, ctx.view, isShortCrossing, pick))
            {
                std::printf("  exec:   refused-crossing sole test skipped (no such edge)\n");
                return 0;
            }
            ExecHarness harness{};
            const exec::WwStatus status = runRefusalWalk(ctx, pick, 99, false, harness);

            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            std::printf("  exec:   refused-crossing sole tx%u status=%d (expect 1) failedOn=tx%d"
                        " clicks=%d (expect 8) interacts=%d (expect 8) stucks=%d (expect 0)\n",
                        edge.transitionIndex, static_cast<int>(status),
                        harness.failedTransitionIndex, harness.brokenInteracts,
                        harness.interactCalls, harness.stuckEvents);
            printCallPattern("refused-crossing sole ", harness);
            std::size_t failures = status == exec::WwStatus::Failed ? 0u : 1u;
            failures += harness.failedTransitionIndex >= 0 ? 0u : 1u;
            failures += harness.brokenInteracts == 8 ? 0u : 1u;
            failures += harness.interactCalls == 8 ? 0u : 1u;
            failures += harness.stuckEvents == 0 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4l2: the only crossing into an area is a door already open, and
        // the host clicks the closed loc the open one hides (Sinclair Mansion's
        // gate, Falador castle's doors): every click is issued and none moves
        // the player. No walls, since the doorway is open. After the click and
        // the re-click the executor walks across, and the run arrives on that
        // one attempt instead of rerouting onto the same door until it fails.
        std::size_t testDeadClickOnOpenCrossing(ExecContext &ctx)
        {
            CrossAreaPick pick{};
            if (!pickSoleEntry(ctx.reader, ctx.view, isShortCrossing, pick))
            {
                std::printf("  exec:   dead-click open crossing test skipped (no such edge)\n");
                return 0;
            }
            // Not runRefusalWalk: it walls every area, and this doorway is open.
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                  pick.start.y, pick.startPlane);
            harness.landingRecords     = ctx.reader.transitions();
            harness.brokenLandingsLeft = 99;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwStatus status =
                executor.run(exec::WwGoal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 });

            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            std::printf("  exec:   dead-click open crossing tx%u status=%d (expect 0) clicks=%d"
                        " (expect 2) replans=%d (expect 0) stucks=%d (expect 0)\n",
                        edge.transitionIndex, static_cast<int>(status), harness.brokenInteracts,
                        harness.replanStartedEvents, harness.stuckEvents);
            printCallPattern("dead-click open crossing ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.brokenInteracts == 2 ? 0u : 1u;
            failures += harness.replanStartedEvents == 0 ? 0u : 1u;
            failures += harness.stuckEvents == 0 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Move `ioPick`'s goal from its crossing's destination to a standable
        // tile of the destination's area 3 to 6 tiles further from the origin,
        // so the plan ends in a walk beyond the crossing rather than on it: a
        // skipped crossing is only walked through by the walk after it. False
        // when the area has no such tile.
        bool movePickGoalPastCrossing(ExecContext &ctx, CrossAreaPick &ioPick)
        {
            const format::AreaEdgeRecord &edge = ctx.reader.areaEdges()[ioPick.edgeIndex];
            const format::TransitionRecord &tx = ctx.reader.transitions()[edge.transitionIndex];
            const std::int32_t plane = ioPick.goalPlane;
            const std::int32_t destArea = ctx.view.areaAt(ioPick.goal.x, ioPick.goal.y, plane);
            const std::int32_t destReach = std::max(std::abs(tx.destX - tx.originX),
                                                    std::abs(tx.destY - tx.originY));
            for (std::int32_t ring = 3; ring <= 6; ++ring)
            {
                for (std::int32_t dy = -ring; dy <= ring; ++dy)
                {
                    for (std::int32_t dx = -ring; dx <= ring; ++dx)
                    {
                        const std::int32_t x = ioPick.goal.x + dx;
                        const std::int32_t y = ioPick.goal.y + dy;
                        const std::int32_t reach = std::max(std::abs(x - tx.originX),
                                                            std::abs(y - tx.originY));
                        const bool isPast = reach > destReach + 1
                                         && ctx.view.isStandable(x, y, plane)
                                         && ctx.view.areaAt(x, y, plane) == destArea;
                        if (isPast)
                        {
                            ioPick.goal = { x, y };
                            return true;
                        }
                    }
                }
            }
            return false;
        }

        // Test 4o: the live Shantay Pass. A same-floor crossing's loc is not
        // there, so the executor skips it as an open door, but nothing is open
        // and the walk beyond stalls on the near side. The crossing is then
        // excluded like a missing loc and the run goes round by the spare,
        // never clicking it again. The old executor re-planned onto the same
        // crossing after every stall and failed the walk with its re-plan
        // budget spent (four clicks, four Stucks).
        std::size_t testAbsentCrossingWithSpare(ExecContext &ctx)
        {
            CrossAreaPick pick{};
            if (!pickParallelPair(ctx.reader, ctx.view, isShortCrossing, pick)
                || !movePickGoalPastCrossing(ctx, pick))
            {
                std::printf("  exec:   absent-crossing spare test skipped (no parallel pair)\n");
                return 0;
            }
            ExecHarness harness{};
            const exec::WwStatus status = runRefusalWalk(ctx, pick, 0, true, harness);

            const bool isShort = isBrokenLocShort(harness);
            std::printf("  exec:   absent-crossing spare edge%zu status=%d (expect 0) broken-loc=%d"
                        " short=%d (expect 1) clicks=%d (expect 1) stucks=%d (expect 1)"
                        " replans=%d (expect >= 1)\n",
                        pick.edgeIndex, static_cast<int>(status), harness.brokenObjectId,
                        isShort ? 1 : 0, harness.brokenInteracts, harness.stuckEvents,
                        harness.replanStartedEvents);
            printCallPattern("absent-crossing spare ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += isShort ? 0u : 1u;
            failures += harness.brokenInteracts == 1 ? 0u : 1u;
            failures += harness.stuckEvents == 1 ? 0u : 1u;
            failures += harness.replanStartedEvents >= 1 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // A blocked tile within `radius` of (cx, cy) whose every standable tile
        // within the goal-snap reach (3) lies in `area`, so wherever the
        // planner snaps it stays in the start's area.
        bool pickBlockedGoal(runtime::WorldView &view, std::int32_t cx, std::int32_t cy,
                             std::int32_t plane, std::int32_t area, std::int32_t radius,
                             runtime::TilePoint &outGoal)
        {
            constexpr std::int32_t kSnapReach = 3;
            for (std::int32_t x = cx - radius; x <= cx + radius; ++x)
            {
                for (std::int32_t y = cy - radius; y <= cy + radius; ++y)
                {
                    if (view.isStandable(x, y, plane))
                    {
                        continue;
                    }
                    bool hasStandIn = false;
                    bool isAllInArea = true;
                    for (std::int32_t dx = -kSnapReach; dx <= kSnapReach; ++dx)
                    {
                        for (std::int32_t dy = -kSnapReach; dy <= kSnapReach; ++dy)
                        {
                            if (!view.isStandable(x + dx, y + dy, plane))
                            {
                                continue;
                            }
                            hasStandIn = true;
                            isAllInArea = isAllInArea && view.areaAt(x + dx, y + dy, plane) == area;
                        }
                    }
                    if (hasStandIn && isAllInArea)
                    {
                        outGoal = { x, y };
                        return true;
                    }
                }
            }
            return false;
        }

        // Test 4q: the goal tile is blocked (the Rusty Anchor's bartender at
        // 3050,3257), so the plan ends on the nearest standable tile. Reaching
        // it is arrival; the old executor judged the drained run by the goal
        // tile alone and returned Failed on the last step.
        std::size_t testBlockedGoal(ExecContext &ctx)
        {
            // The first roomy area whose centroid is its own standable tile
            // and has a blocked tile in reach.
            constexpr std::uint32_t kMinTiles = 64;
            const auto nodes = ctx.reader.areaNodes();
            runtime::TilePoint start{};
            runtime::TilePoint goal{};
            std::int32_t plane = 0;
            bool isPicked = false;
            for (std::size_t a = 0; a < nodes.size() && !isPicked; ++a)
            {
                const format::AreaNodeRecord &n = nodes[a];
                plane = static_cast<std::int32_t>(n.plane);
                const auto area = static_cast<std::int32_t>(a);
                start = { n.centroidX, n.centroidY };
                isPicked = n.tileCount >= kMinTiles
                    && ctx.view.areaAt(start.x, start.y, plane) == area
                    && pickBlockedGoal(ctx.view, start.x, start.y, plane, area, 8, goal);
            }
            if (!isPicked)
            {
                std::printf("  exec:   blocked-goal test skipped (no blocked tile in reach)\n");
                return 0;
            }
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              start.x, start.y, plane);
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwStatus status = executor.run(exec::WwGoal{ goal.x, goal.y, plane, 0 });

            const std::int32_t off = std::max(std::abs(harness.position.x - goal.x),
                                              std::abs(harness.position.y - goal.y));
            std::printf("  exec:   blocked-goal status=%d (expect 0) off=%d (expect 1..3)\n",
                        static_cast<int>(status), off);
            printLanding("blocked-goal", harness, goal, plane);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += (off >= 1 && off <= 3) ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4r: the goal tile can be stood on but sits in a sealed pocket.
        // East Ardougne's north bank: the walk to the bank targeted the
        // banker's tile 2614,3330 behind the booth row, which no baked edge
        // reaches, and failed with no route eight times (live 2026-09-29). The
        // plan must end across the booth on 2614,3332, where the player banks,
        // not on 2614,3329 behind the bank's south wall, and standing there is
        // arrival. A fixed fixture on purpose: the rule is what is under test,
        // so the case is not re-derived by it.
        std::size_t testPocketGoal(ExecContext &ctx)
        {
            constexpr std::int32_t kPlane = 0;
            const runtime::TilePoint start{ 2614, 3334 };
            const runtime::TilePoint goal{ 2614, 3330 };
            const runtime::TilePoint expected{ 2614, 3332 };
            const std::int32_t startArea = ctx.view.areaAt(start.x, start.y, kPlane);
            const std::int32_t goalArea = ctx.view.areaAt(goal.x, goal.y, kPlane);
            if (startArea < 0 || goalArea < 0 || startArea == goalArea
                || ctx.view.areaAt(expected.x, expected.y, kPlane) != startArea)
            {
                std::printf("  exec:   pocket-goal test skipped (East Ardougne bank not baked"
                            " as a pocket)\n");
                return 0;
            }
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              start.x, start.y, kPlane);
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwStatus status = executor.run(exec::WwGoal{ goal.x, goal.y, kPlane, 0 });

            const bool isOnExpected = harness.position.x == expected.x
                && harness.position.y == expected.y && harness.position.plane == kPlane;
            std::printf("  exec:   pocket-goal status=%d (expect 0) at=(%d,%d) (expect %d,%d)\n",
                        static_cast<int>(status), harness.position.x, harness.position.y,
                        expected.x, expected.y);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += isOnExpected ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4r2: the player stands on a tile the cache marks solid. Leaving
        // the Wendlewick mine's cave drops them on 3517,1694, inside a rock
        // (blocked terrain under loc 136468's 7x7 footprint), and every walk
        // from there failed at plan time with no route (live 2026-09-30). The
        // plan must open with a Walk onto 3517,1693, the mine's open tile just
        // south, and the run must arrive. A fixed fixture on purpose, like 4r.
        std::size_t testBlockedStart(ExecContext &ctx)
        {
            constexpr std::int32_t kPlane = 0;
            const runtime::TilePoint start{ 3517, 1694 };
            const runtime::TilePoint standIn{ 3517, 1693 };
            const runtime::TilePoint goal{ 3517, 1680 };
            const std::int32_t goalArea = ctx.view.areaAt(goal.x, goal.y, kPlane);
            if (ctx.view.areaAt(start.x, start.y, kPlane) >= 0 || goalArea < 0
                || ctx.view.areaAt(standIn.x, standIn.y, kPlane) != goalArea)
            {
                std::printf("  exec:   blocked-start test skipped (Wendlewick mine exit not"
                            " baked as a blocked tile)\n");
                return 0;
            }
            runtime::Plan plan;
            bool isPlanned = false;
            {
                runtime::ContextLease lease = ctx.pool.acquire();
                isPlanned = lease->assembler.assemble(start.x, start.y, kPlane, goal.x, goal.y,
                                                      kPlane, plan);
            }
            const bool isFirstStepStandIn = isPlanned && !plan.steps.empty()
                && plan.steps.front().kind == runtime::StepKind::Walk
                && plan.steps.front().targetX == standIn.x
                && plan.steps.front().targetY == standIn.y;

            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              start.x, start.y, kPlane);
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwStatus status = executor.run(exec::WwGoal{ goal.x, goal.y, kPlane, 0 });

            const bool isOnGoal = harness.position.x == goal.x && harness.position.y == goal.y
                && harness.position.plane == kPlane;
            std::printf("  exec:   blocked-start planned=%d first-step-on-stand-in=%d status=%d"
                        " (expect 1 1 0) at=(%d,%d) (expect %d,%d)\n",
                        isPlanned ? 1 : 0, isFirstStepStandIn ? 1 : 0, static_cast<int>(status),
                        harness.position.x, harness.position.y, goal.x, goal.y);
            std::size_t failures = isFirstStepStandIn ? 0u : 1u;
            failures += status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += isOnGoal ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4p: as 4o, but the absent crossing is the only way into the
        // goal's area. Once the stall shows it is not open, it is excluded and
        // nothing else reaches the goal, so the run fails on that crossing
        // after one click and one Stuck instead of looping on it.
        std::size_t testAbsentSoleCrossing(ExecContext &ctx)
        {
            CrossAreaPick pick{};
            if (!pickSoleEntry(ctx.reader, ctx.view, isShortCrossing, pick)
                || !movePickGoalPastCrossing(ctx, pick))
            {
                std::printf("  exec:   absent-crossing sole test skipped (no such edge)\n");
                return 0;
            }
            ExecHarness harness{};
            const exec::WwStatus status = runRefusalWalk(ctx, pick, 0, true, harness);

            const bool isShort = isBrokenLocShort(harness);
            std::printf("  exec:   absent-crossing sole edge%zu status=%d (expect 1) failedOn=tx%d"
                        " short=%d (expect 1) clicks=%d (expect 1) stucks=%d (expect 1)\n",
                        pick.edgeIndex, static_cast<int>(status), harness.failedTransitionIndex,
                        isShort ? 1 : 0, harness.brokenInteracts, harness.stuckEvents);
            printCallPattern("absent-crossing sole ", harness);
            std::size_t failures = status == exec::WwStatus::Failed ? 0u : 1u;
            failures += harness.failedTransitionIndex >= 0 ? 0u : 1u;
            failures += isShort ? 0u : 1u;
            failures += harness.brokenInteracts == 1 ? 0u : 1u;
            failures += harness.stuckEvents == 1 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Tests 4m and 4n: a crossing that lets the player through still
        // counts as landed under the area judgement, short (`filter` =
        // isShortCrossing, the two sides within the distance slack) or long
        // (isFarLandingNonDoor, a ladder or ride). One click, no reroute, no
        // Stuck, arrived.
        std::size_t testCrossingLands(ExecContext &ctx, TransitionFilter filter, const char *label)
        {
            CrossAreaPick pick{};
            if (!pickCrossAreaPair(ctx.reader, ctx.view, filter, pick))
            {
                std::printf("  exec:   %s landing test skipped (no such edge)\n", label);
                return 0;
            }
            ExecHarness harness{};
            const exec::WwStatus status = runRefusalWalk(ctx, pick, 0, false, harness);

            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            std::printf("  exec:   %s landing tx%u status=%d (expect 0) interacts=%d (expect 1)"
                        " replans=%d stucks=%d (expect 0, 0)\n",
                        label, edge.transitionIndex, static_cast<int>(status),
                        harness.interactCalls, harness.replanStartedEvents, harness.stuckEvents);
            printCallPattern("landing ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.interactCalls == 1 ? 0u : 1u;
            failures += (harness.replanStartedEvents == 0 && harness.stuckEvents == 0) ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // An ungated edge whose transition starts at an NPC (its chain opens
        // with ClickNpc), with the pick starting on a standable tile beside the
        // NPC's tile. Only an artifact baked with an enabled `npc` row has one.
        bool pickNpcOrigin(const format::ArtifactReader &reader, runtime::WorldView &view,
                           CrossAreaPick &outPick)
        {
            const auto edges = reader.areaEdges();
            const auto txs   = reader.transitions();
            const auto chain = reader.chainSteps();
            for (std::size_t i = 0; i < edges.size(); ++i)
            {
                const format::AreaEdgeRecord &edge = edges[i];
                const format::TransitionRecord &tx = txs[edge.transitionIndex];
                const bool isNpc = tx.chainCount != 0u && tx.chainStart < chain.size()
                    && chain[tx.chainStart].kind == static_cast<std::uint8_t>(kClickNpcKind);
                if (!isNpc || tx.requirementCount != 0u)
                {
                    continue;
                }
                const std::int32_t plane = static_cast<std::int32_t>(tx.originPlane);
                const auto standableInArea = [&](std::int32_t x, std::int32_t y)
                {
                    return view.isStandable(x, y, plane) && view.areaAt(x, y, plane) == edge.fromArea;
                };
                std::int32_t startX = 0;
                std::int32_t startY = 0;
                if (!runtime::findNearestTile(tx.originX, tx.originY,
                                              data::kTransitionApproachRadius, true,
                                              standableInArea, tx.originX, tx.originY,
                                              startX, startY))
                {
                    continue;
                }
                outPick.start      = { startX, startY };
                outPick.startPlane = plane;
                outPick.goal       = { tx.destX, tx.destY };
                outPick.goalPlane  = static_cast<std::int32_t>(tx.destPlane);
                outPick.edgeIndex  = i;
                return true;
            }
            return false;
        }

        // Test 4h: a transition that starts at an NPC. Present, it is crossed
        // through its chain alone: one ClickNpc, no loc interact. Absent (no
        // NPC, so its interface never opens), it is routed around like a
        // missing loc rather than ending the run: clicked once, then a
        // re-plan. Whether that re-plan finds another way is the artifact's
        // business, not this test's.
        std::size_t testNpcOrigin(ExecContext &ctx, bool isNpcAbsent)
        {
            CrossAreaPick pick{};
            if (!pickNpcOrigin(ctx.reader, ctx.view, pick))
            {
                std::printf("  exec:   npc-origin test skipped (no enabled npc transition)\n");
                return 0;
            }
            const auto &edge = ctx.reader.areaEdges()[pick.edgeIndex];
            const auto &tx   = ctx.reader.transitions()[edge.transitionIndex];
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                              pick.start.y, pick.startPlane);
            harness.transitionDest =
                exec::WwTile{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane) };
            harness.isNpcAbsent = isNpcAbsent;
            harness.npcOrigin =
                exec::WwTile{ tx.originX, tx.originY, static_cast<std::int32_t>(tx.originPlane) };
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwGoal goal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   npc-origin tx%u absent=%d status=%d npc-clicks=%d here=%d"
                        " (expect %s, 1 here) interacts=%d (expect %s) replans=%d (expect %s)\n",
                        edge.transitionIndex, isNpcAbsent ? 1 : 0, static_cast<int>(status),
                        harness.npcClicks, harness.npcOriginClicks, isNpcAbsent ? ">= 1" : "1",
                        harness.interactCalls, isNpcAbsent ? "any" : "0",
                        harness.replanStartedEvents, isNpcAbsent ? ">= 1" : "0");
            printCallPattern("npc-origin ", harness);
            // Absent, the detour may click locs and other NPCs of its own (every
            // NPC is absent here, so another port's charter fails the same
            // way); only this transition's NPC must not be tried again.
            std::size_t failures = harness.npcOriginClicks == 1 ? 0u : 1u;
            if (isNpcAbsent)
            {
                failures += harness.replanStartedEvents >= 1 ? 0u : 1u;
            }
            else
            {
                failures += harness.npcClicks == 1 ? 0u : 1u;
                failures += harness.interactCalls == 0 ? 0u : 1u;
                failures += status == exec::WwStatus::Arrived ? 0u : 1u;
            }
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Walk hops (tests 4s-4x). The executor clicks ahead over a random
        // leg of the plan's Walk steps, so each test drives many pinned seeds
        // and checks a rule every one of them must keep. The limits mirror
        // the executor's own; a test that re-derived them from the executor
        // would pass whatever the executor did. kMaxLegTiles is the reach of
        // a minimap click with margin (nxt-library #70: 27.5 tiles at default
        // zoom), measured in a straight line.
        constexpr std::uint32_t kStrideSeeds       = 25;
        constexpr std::int32_t  kMaxLegTiles       = 22;
        constexpr std::int64_t  kMaxLegSq          = std::int64_t{ kMaxLegTiles } * kMaxLegTiles;
        constexpr std::int32_t  kWildernessMargin  = 8;
        constexpr std::int32_t  kOldStepTiles      = 16;  // the fixed click before strides
        // The farthest planned path a loc is clicked from range over.
        constexpr std::int32_t  kClickRangeMaxTiles = 12;

        std::int32_t tileChebyshev(const exec::WwTile &a, const exec::WwTile &b)
        {
            return std::max(std::abs(a.x - b.x), std::abs(a.y - b.y));
        }

        exec::WwTile stepTile(const runtime::Step &step)
        {
            return exec::WwTile{ step.targetX, step.targetY, static_cast<std::int32_t>(step.plane) };
        }

        // The plan the executor makes for a walk: the same assembler over the
        // same empty capabilities the harness reports. Each stride test also
        // checks every clicked target against it, so a plan that differed
        // would fail the test rather than hide behind it.
        bool planLikeExecutor(ExecContext &ctx, const exec::WwTile &start,
                              const exec::WwGoal &goal, runtime::Plan &outPlan,
                              std::uint32_t disabledMoves = 0,
                              std::span<const format::WildernessRegion> avoidBoxes = {})
        {
            runtime::AreaSearch    areaSearch(ctx.reader);
            runtime::TileSearch    tileSearch(ctx.view);
            runtime::PathAssembler assembler(ctx.reader, ctx.view, areaSearch, tileSearch);
            runtime::CapabilitySnapshot none;
            none.disableMoves(disabledMoves, ctx.reader.moveCategories(), ctx.reader.membersOnly());
            none.setAvoidBoxes(avoidBoxes);
            return assembler.assemble(start.x, start.y, start.plane, goal.x, goal.y, goal.plane,
                                      &none, outPlan)
                && !outPlan.steps.empty();
        }

        // Run one walk from `harness` with the executor's seed pinned.
        exec::WwStatus runSeeded(ExecContext &ctx, ExecHarness &ioHarness, const exec::WwGoal &goal,
                                 std::uint32_t seed)
        {
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &ioHarness;
            exec::Executor executor(ctx.reader, ctx.pool, cb, seed);
            ioHarness.executor = &executor;
            ioHarness.walkView = &ctx.view;
            const exec::WwStatus status = executor.run(goal);
            ioHarness.executor = nullptr;
            return status;
        }

        // Whether `at` is a tile short of `to` on the line to it from `from`,
        // as the executor walks it.
        bool isOnLineTo(const exec::WwTile &from, const exec::WwTile &to, const exec::WwTile &at)
        {
            const std::int32_t len = tileChebyshev(from, to);
            for (std::int32_t d = 1; d < len; ++d)
            {
                const exec::WwTile t{ to.x + (from.x - to.x) * d / len,
                                      to.y + (from.y - to.y) * d / len, to.plane };
                if (isSameTile(t, at))
                {
                    return true;
                }
            }
            return false;
        }

        // Whether hop `hop` clicked its step's target, or (a click from range
        // made between two targets) a tile short of it on the line to it from
        // the step before or from where the hop was clicked.
        bool isHopOnPlan(const HopRecord &hop, const runtime::Plan &plan)
        {
            const std::size_t at = static_cast<std::size_t>(hop.stepIndex);
            const exec::WwTile target = stepTile(plan.steps[at]);
            return isSameTile(target, hop.target) || isOnLineTo(hop.from, target, hop.target)
                || (at > 0 && isOnLineTo(stepTile(plan.steps[at - 1]), target, hop.target));
        }

        // Whether every hop of the first plan clicked its own step's target
        // (isHopOnPlan) and the hops only ever moved forward. A hop whose leg
        // ran out short of its step is followed by one to the same step.
        bool hopsFollowPlan(const ExecHarness &h, const runtime::Plan &plan)
        {
            std::int32_t prev = -1;
            bool isPrevShort = false;
            for (const HopRecord &hop : h.hops)
            {
                if (hop.plan != 0)
                {
                    continue;
                }
                const bool isForward = hop.stepIndex > prev || (isPrevShort && hop.stepIndex == prev);
                const bool isInPlan = hop.isClicked && isForward
                    && static_cast<std::size_t>(hop.stepIndex) < plan.steps.size()
                    && isHopOnPlan(hop, plan);
                if (!isInPlan)
                {
                    return false;
                }
                prev = hop.stepIndex;
                isPrevShort = !isSameTile(hop.target, stepTile(plan.steps[static_cast<std::size_t>(prev)]));
            }
            return true;
        }

        // A long walk-only route: from the centroid of the largest area whose
        // centroid lies in it to its farthest tile within 96, when the plan
        // has at least eight Walk steps and no Transition.
        bool pickLongWalk(ExecContext &ctx, exec::WwTile &outStart, exec::WwGoal &outGoal,
                          runtime::Plan &outPlan)
        {
            const auto nodes = ctx.reader.areaNodes();
            std::size_t best = nodes.size();
            for (std::size_t a = 0; a < nodes.size(); ++a)
            {
                const format::AreaNodeRecord &n = nodes[a];
                const bool isOwnCentroid = ctx.view.areaAt(n.centroidX, n.centroidY,
                    static_cast<std::int32_t>(n.plane)) == static_cast<std::int32_t>(a);
                if (isOwnCentroid && (best == nodes.size() || n.tileCount > nodes[best].tileCount))
                {
                    best = a;
                }
            }
            if (best == nodes.size())
            {
                return false;
            }
            const format::AreaNodeRecord &n = nodes[best];
            const std::int32_t plane = static_cast<std::int32_t>(n.plane);
            const runtime::TilePoint far = farthestInArea(ctx.view, n.centroidX, n.centroidY, plane,
                                                          static_cast<std::int32_t>(best), 96);
            outStart = exec::WwTile{ n.centroidX, n.centroidY, plane };
            outGoal = exec::WwGoal{ far.x, far.y, plane, 0 };
            if (!planLikeExecutor(ctx, outStart, outGoal, outPlan) || outPlan.steps.size() < 8)
            {
                return false;
            }
            return std::all_of(outPlan.steps.begin(), outPlan.steps.end(), [](const runtime::Step &s)
            {
                return s.kind == runtime::StepKind::Walk;
            });
        }

        // Test 4s: on a long walk, no click ever lands beyond the leg cap
        // (Chebyshev or straight line), every hop clicks a step of the plan
        // (or a tile short of one) and moves forward, the last hop lands on
        // the goal, and across the seeds some clicks reach past the old fixed
        // 16 tiles.
        std::size_t testStrideCap(ExecContext &ctx)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickLongWalk(ctx, start, goal, plan))
            {
                std::printf("  exec:   stride-cap test skipped (no long walk-only route)\n");
                return 0;
            }
            std::size_t failures = 0;
            std::int32_t longest = 0;
            std::int32_t shortest = std::numeric_limits<std::int32_t>::max();
            int overCap = 0;
            int hopCount = 0;
            int finalOffGoal = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                                  start.x, start.y, start.plane);
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                failures += (status == exec::WwStatus::Arrived && hopsFollowPlan(harness, plan)
                             && harness.unexpectedActions == 0) ? 0u : 1u;
                for (const HopRecord &hop : harness.hops)
                {
                    const std::int32_t click = tileChebyshev(hop.from, hop.target);
                    longest = std::max(longest, click);
                    shortest = std::min(shortest, click);
                    overCap += (click > kMaxLegTiles || straightSq(hop.from, hop.target) > kMaxLegSq)
                        ? 1 : 0;
                    ++hopCount;
                }
                overCap += harness.farthestClickSq > kMaxLegSq ? 1 : 0;
                const bool isLastOnGoal = !harness.hops.empty()
                    && isSameTile(harness.hops.back().target, exec::WwTile{ goal.x, goal.y, goal.plane });
                finalOffGoal += isLastOnGoal ? 0 : 1;
            }
            std::printf("  exec:   leg-cap (%d,%d)->(%d,%d) plan=%zu steps: %d hops over %u seeds,"
                        " click %d..%d tiles (expect max > %d, <= %d) over-cap=%d final-off-goal=%d"
                        " (expect 0, 0)\n",
                        start.x, start.y, goal.x, goal.y, plan.steps.size(), hopCount, kStrideSeeds,
                        shortest, longest, kOldStepTiles, kMaxLegTiles, overCap, finalOffGoal);
            failures += overCap == 0 ? 0u : 1u;
            failures += finalOffGoal == 0 ? 0u : 1u;
            failures += longest > kOldStepTiles ? 0u : 1u;
            return failures;
        }

        bool isSameHops(const ExecHarness &a, const ExecHarness &b)
        {
            if (a.hops.size() != b.hops.size() || a.sleepTicksCalls != b.sleepTicksCalls)
            {
                return false;
            }
            for (std::size_t i = 0; i < a.hops.size(); ++i)
            {
                const HopRecord &x = a.hops[i];
                const HopRecord &y = b.hops[i];
                if (x.stepIndex != y.stepIndex || !isSameTile(x.from, y.from)
                    || !isSameTile(x.target, y.target))
                {
                    return false;
                }
            }
            return true;
        }

        // Test 4t: a pinned seed replays the same walk (the same hops and the
        // same idles); another seed walks it differently.
        std::size_t testStrideDeterministic(ExecContext &ctx)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickLongWalk(ctx, start, goal, plan))
            {
                std::printf("  exec:   stride-seed test skipped (no long walk-only route)\n");
                return 0;
            }
            ExecHarness first = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                            start.x, start.y, start.plane);
            ExecHarness again = first;
            ExecHarness other = first;
            const exec::WwStatus s1 = runSeeded(ctx, first, goal, 7);
            const exec::WwStatus s2 = runSeeded(ctx, again, goal, 7);
            const exec::WwStatus s3 = runSeeded(ctx, other, goal, 8);
            const bool isReplayed = isSameHops(first, again);
            const bool isVaried = !isSameHops(first, other);
            std::printf("  exec:   stride-seed status=%d,%d,%d (expect 0,0,0) hops=%zu,%zu,%zu"
                        " sleeps=%d,%d,%d same-seed-equal=%d (expect 1) other-seed-differs=%d"
                        " (expect 1)\n",
                        static_cast<int>(s1), static_cast<int>(s2), static_cast<int>(s3),
                        first.hops.size(), again.hops.size(), other.hops.size(),
                        first.sleepTicksCalls, again.sleepTicksCalls, other.sleepTicksCalls,
                        isReplayed ? 1 : 0, isVaried ? 1 : 0);
            std::size_t failures = (s1 == exec::WwStatus::Arrived && s2 == exec::WwStatus::Arrived
                                    && s3 == exec::WwStatus::Arrived) ? 0u : 1u;
            failures += isReplayed ? 0u : 1u;
            failures += isVaried ? 0u : 1u;
            return failures;
        }

        // How many Walk steps come straight before step `t` of `plan`.
        std::size_t walksBefore(const runtime::Plan &plan, std::size_t t)
        {
            std::size_t n = 0;
            while (n < t && plan.steps[t - 1 - n].kind == runtime::StepKind::Walk)
            {
                ++n;
            }
            return n;
        }

        // A route that walks at least three steps up to a crossing: from the
        // far side of the first short crossing's area to its destination.
        bool pickWalkToCrossing(ExecContext &ctx, exec::WwTile &outStart, exec::WwGoal &outGoal,
                                runtime::Plan &outPlan)
        {
            CrossAreaPick pick{};
            if (!pickCrossAreaPair(ctx.reader, ctx.view, isShortCrossing, pick))
            {
                return false;
            }
            const std::int32_t area = ctx.view.areaAt(pick.start.x, pick.start.y, pick.startPlane);
            const runtime::TilePoint far =
                farthestInArea(ctx.view, pick.start.x, pick.start.y, pick.startPlane, area, 48);
            outStart = exec::WwTile{ far.x, far.y, pick.startPlane };
            outGoal = exec::WwGoal{ pick.goal.x, pick.goal.y, pick.goalPlane, 0 };
            if (!planLikeExecutor(ctx, outStart, outGoal, outPlan))
            {
                return false;
            }
            for (std::size_t t = 0; t < outPlan.steps.size(); ++t)
            {
                if (outPlan.steps[t].kind == runtime::StepKind::Transition && walksBefore(outPlan, t) >= 3)
                {
                    return true;
                }
            }
            return false;
        }

        // Planned path tiles from plan.steps[from] to plan.steps[to].
        std::int32_t planTilesBetween(const runtime::Plan &plan, std::size_t from, std::size_t to)
        {
            std::int32_t tiles = 0;
            for (std::size_t j = from + 1; j <= to; ++j)
            {
                tiles += tileChebyshev(stepTile(plan.steps[j - 1]), stepTile(plan.steps[j]));
            }
            return tiles;
        }

        // Whether the Transition at step t was clicked from range: announced
        // straight after the walk to an earlier step `prev` than its approach,
        // within kClickRangeMaxTiles of planned path of the approach.
        bool isClickedFromRange(const runtime::Plan &plan, std::int32_t prev, std::size_t t)
        {
            if (prev < 0 || static_cast<std::size_t>(prev) + 1 >= t)
            {
                return false;
            }
            const std::size_t from = static_cast<std::size_t>(prev);
            return planTilesBetween(plan, from, t - 1) <= kClickRangeMaxTiles;
        }

        // Whether the first plan's announced steps kept every Transition they
        // reached: each one announced straight after the step before it, or
        // clicked from range (isClickedFromRange), and no two announced steps
        // with a Transition between them. Counts the hops that passed over
        // steps into ioSkips.
        bool keepsEveryCrossing(const ExecHarness &h, const runtime::Plan &plan, int &ioSkips)
        {
            std::int32_t prev = -1;
            for (const StepRecord &rec : h.steps)
            {
                if (rec.plan != 0)
                {
                    break;
                }
                for (std::int32_t k = prev + 1; k < rec.stepIndex; ++k)
                {
                    if (plan.steps[static_cast<std::size_t>(k)].kind != runtime::StepKind::Walk)
                    {
                        return false;  // passed over a Transition
                    }
                }
                const std::size_t at = static_cast<std::size_t>(rec.stepIndex);
                const bool isApproached = prev == rec.stepIndex - 1
                                       || isClickedFromRange(plan, prev, at);
                if (rec.isTransition && rec.stepIndex > 0 && !isApproached)
                {
                    return false;  // neither walked up to nor clicked from range
                }
                if (rec.isTransition != (plan.steps[at].kind == runtime::StepKind::Transition))
                {
                    return false;
                }
                ioSkips += rec.stepIndex > prev + 1 ? 1 : 0;
                prev = rec.stepIndex;
            }
            return prev >= 0;
        }

        // Test 4u: striding never passes a Transition. Walking a few steps up
        // to a crossing, the walk clicked last before it is always the step
        // straight before it, whatever the seed, while hops elsewhere still
        // pass over steps.
        std::size_t testStrideStopsAtCrossing(ExecContext &ctx)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickWalkToCrossing(ctx, start, goal, plan))
            {
                std::printf("  exec:   stride-crossing test skipped (no long walk to a crossing)\n");
                return 0;
            }
            std::size_t failures = 0;
            int skips = 0;
            int broken = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  start.x, start.y, start.plane);
                harness.landingRecords = ctx.reader.transitions();
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                const bool isKept = status == exec::WwStatus::Arrived
                                 && harness.replanStartedEvents == 0
                                 && hopsFollowPlan(harness, plan)
                                 && keepsEveryCrossing(harness, plan, skips)
                                 && harness.unexpectedActions == 0;
                broken += isKept ? 0 : 1;
            }
            std::printf("  exec:   stride-crossing (%d,%d)->(%d,%d) plan=%zu steps: broken=%d of %u"
                        " seeds (expect 0) skipping-hops=%d (expect > 0)\n",
                        start.x, start.y, goal.x, goal.y, plan.steps.size(), broken, kStrideSeeds,
                        skips);
            failures += broken == 0 ? 0u : 1u;
            failures += skips > 0 ? 0u : 1u;
            return failures;
        }

        bool isNearWilderness(const format::ArtifactReader &reader, const exec::WwTile &at)
        {
            for (const format::WildernessRegion &w : reader.wildernessRegions())
            {
                const std::int32_t dx = std::max({ w.minX - at.x, at.x - w.maxX, 0 });
                const std::int32_t dy = std::max({ w.minY - at.y, at.y - w.maxY, 0 });
                const bool isOnPlane = at.plane >= w.planeMin && at.plane <= w.planeMax;
                if (isOnPlane && std::max(dx, dy) <= kWildernessMargin)
                {
                    return true;
                }
            }
            return false;
        }

        // Test 4v: along the Wilderness ditch north of Edgeville, a hop never
        // passes over a step near the fence: there each step is clicked in
        // turn, since the game's own pathfinder would route a far click
        // through the fenced tiles. A fixed fixture on purpose (the ditch is
        // what is under test); skipped when the artifact does not bake it.
        std::size_t testStrideWildernessFence(ExecContext &ctx)
        {
            const exec::WwTile start{ 3094, 3491, 0 };
            const exec::WwGoal goal{ 3130, 3516, 0, 0 };
            runtime::Plan plan;
            std::size_t nearSteps = 0;
            if (ctx.reader.wildernessRegions().empty() || !planLikeExecutor(ctx, start, goal, plan))
            {
                std::printf("  exec:   stride-wilderness test skipped (no Edgeville ditch walk)\n");
                return 0;
            }
            for (const runtime::Step &step : plan.steps)
            {
                nearSteps += isNearWilderness(ctx.reader, stepTile(step)) ? 1u : 0u;
            }
            if (nearSteps == 0)
            {
                std::printf("  exec:   stride-wilderness test skipped (route keeps clear of the"
                            " fence)\n");
                return 0;
            }
            std::size_t failures = 0;
            int crossedNear = 0;
            int nearHops = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                                  start.x, start.y, start.plane);
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                failures += (status == exec::WwStatus::Arrived && hopsFollowPlan(harness, plan))
                                ? 0u : 1u;
                std::int32_t prev = -1;
                for (const HopRecord &hop : harness.hops)
                {
                    bool isSpanNear = false;
                    for (std::int32_t k = prev + 1; k <= hop.stepIndex; ++k)
                    {
                        isSpanNear = isSpanNear || isNearWilderness(ctx.reader,
                            stepTile(plan.steps[static_cast<std::size_t>(k)]));
                    }
                    nearHops += isSpanNear ? 1 : 0;
                    crossedNear += (isSpanNear && hop.stepIndex > prev + 1) ? 1 : 0;
                    prev = hop.stepIndex;
                }
            }
            std::printf("  exec:   stride-wilderness plan=%zu steps (%zu near the fence):"
                        " near-fence hops=%d multi-step-near=%d (expect 0)\n",
                        plan.steps.size(), nearSteps, nearHops, crossedNear);
            failures += crossedNear == 0 ? 0u : 1u;
            failures += nearHops > 0 ? 0u : 1u;
            return failures;
        }

        // Test 4w: a long hop winds away from its target for several polls
        // (round a building) before it gets there. The player moves on every
        // poll, so it is not a stall: no re-click, no Stuck. The old test,
        // distance to the target not falling, re-clicked at the third poll
        // and gave up at the sixth.
        std::size_t testWindingHopNoStall(ExecContext &ctx)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              ctx.node.centroidX, ctx.node.centroidY, ctx.plane);
            harness.wanderPollsLeft = 8;
            const exec::WwGoal goal{ ctx.farthest.x, ctx.farthest.y, ctx.plane, 0 };
            const exec::WwStatus status = runSeeded(ctx, harness, goal, 3);

            const int reclicks = harness.walkToCalls - static_cast<int>(harness.hops.size());
            std::printf("  exec:   winding-hop status=%d (expect 0) stucks=%d replans=%d re-clicks=%d"
                        " (expect 0, 0, 0)\n",
                        static_cast<int>(status), harness.stuckEvents, harness.replanStartedEvents,
                        reclicks);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += (harness.stuckEvents == 0 && harness.replanStartedEvents == 0
                         && reclicks == 0) ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4x: the stuck deadline grows with the hop. The arithmetic
        // against fixed values, then the live clock: a player who paces
        // forever (moving, so never a stall) is called Stuck no sooner than
        // the deadline of the hop's length and not long after. Takes that
        // deadline (about 9 s) of wall-clock time.
        std::size_t testStuckDeadline(ExecContext &ctx)
        {
            const bool isScaled = exec::Executor::stuckDeadlineMs(0) == 8000
                               && exec::Executor::stuckDeadlineMs(1) == 8900
                               && exec::Executor::stuckDeadlineMs(35) == 39500;
            const runtime::TilePoint near = farthestInArea(ctx.view, ctx.node.centroidX,
                                                           ctx.node.centroidY, ctx.plane,
                                                           ctx.view.areaAt(ctx.node.centroidX,
                                                                           ctx.node.centroidY,
                                                                           ctx.plane),
                                                           2);
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              ctx.node.centroidX, ctx.node.centroidY, ctx.plane);
            harness.isWanderingForever = true;
            const exec::WwStatus status =
                runSeeded(ctx, harness, exec::WwGoal{ near.x, near.y, ctx.plane, 0 }, 1);

            const std::int32_t hopTiles = harness.hops.empty()
                ? 0 : tileChebyshev(harness.hops[0].from, harness.hops[0].target);
            const std::int64_t wantMs = exec::Executor::stuckDeadlineMs(hopTiles);
            constexpr std::int64_t kLateSlackMs = 2000;
            const bool isOnTime = harness.wanderStuckMs >= wantMs
                               && harness.wanderStuckMs <= wantMs + kLateSlackMs;
            std::printf("  exec:   stuck-deadline table=%d (expect 1) hop=%d tiles stuck after %lld ms"
                        " (expect %lld..%lld) stucks=%d (expect 1) status=%d (expect 0)\n",
                        isScaled ? 1 : 0, hopTiles, static_cast<long long>(harness.wanderStuckMs),
                        static_cast<long long>(wantMs),
                        static_cast<long long>(wantMs + kLateSlackMs), harness.stuckEvents,
                        static_cast<int>(status));
            std::size_t failures = isScaled ? 0u : 1u;
            failures += (!harness.hops.empty() && isOnTime && harness.stuckEvents == 1) ? 0u : 1u;
            failures += status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Interaction hints (test 4y). The value the WwEvent contract promises
        // for a walk clicked at plan step i, worked out from the plan alone:
        // 1 + the Chebyshev path tiles from its target through the following
        // Walk steps up to the next Transition or the plan's end, capped.
        constexpr std::int32_t kMaxInteractionHint = 1001;

        std::int32_t promisedHint(const runtime::Plan &plan, std::size_t i)
        {
            std::int64_t tiles = 0;
            for (std::size_t k = i + 1;
                 k < plan.steps.size() && plan.steps[k].kind == runtime::StepKind::Walk; ++k)
            {
                tiles += tileChebyshev(stepTile(plan.steps[k - 1]), stepTile(plan.steps[k]));
            }
            return static_cast<std::int32_t>(std::min<std::int64_t>(tiles + 1, kMaxInteractionHint));
        }

        // What one run's first plan got wrong about hints: walk hops whose
        // hint is not the promised one (or 0), walk hops whose hint did not
        // fall from the hop before them on the way to the same interaction,
        // and Transition announcements carrying anything but 0. Also counts
        // the hops that ended on the step right before an interaction and
        // said so with a 1.
        struct HintTally
        {
            int wrong{0};
            int notFalling{0};
            int transitionNonZero{0};
            int approachOnes{0};
            int rangeClicks{0};
        };

        void tallyHints(const ExecHarness &h, const runtime::Plan &plan, HintTally &io)
        {
            std::int32_t lastHint = 0;  // 0: no walk hop since the last Transition
            std::int32_t lastWalk = -1;
            for (std::size_t r = 0; r < h.steps.size(); ++r)
            {
                const StepRecord &rec = h.steps[r];
                if (rec.plan != 0)
                {
                    break;
                }
                if (rec.isTransition)
                {
                    io.transitionNonZero += rec.hint != 0 ? 1 : 0;
                    io.rangeClicks += (lastHint != 0 && lastWalk != rec.stepIndex - 1) ? 1 : 0;
                    lastHint = 0;
                    continue;
                }
                lastWalk = rec.stepIndex;
                const std::size_t at = static_cast<std::size_t>(rec.stepIndex);
                const bool isBeforeInteraction = at + 1 == plan.steps.size()
                    || plan.steps[at + 1].kind != runtime::StepKind::Walk;
                // A click short of its step promises the rest of the step on
                // top when its leg ran out part-way. A Walk announced after it
                // says it did; a crossing announced after it fits either that
                // (the crossing then clicked from range where the player
                // stood) or a click from range made short of the step.
                const bool isShort = !isSameTile(rec.target, stepTile(plan.steps[at]));
                const bool isNextWalk = r + 1 < h.steps.size() && h.steps[r + 1].plan == 0
                    && !h.steps[r + 1].isTransition;
                const std::int32_t plain = promisedHint(plan, at);
                const std::int32_t withRest = std::min(
                    plain + tileChebyshev(rec.target, stepTile(plan.steps[at])), kMaxInteractionHint);
                const bool isPromised = (!isShort && rec.hint == plain)
                    || (isShort && isNextWalk && rec.hint == withRest)
                    || (isShort && !isNextWalk && (rec.hint == plain || rec.hint == withRest));
                io.wrong += (rec.hint <= 0 || !isPromised) ? 1 : 0;
                io.notFalling += (lastHint != 0 && rec.hint >= lastHint) ? 1 : 0;
                io.approachOnes += (isBeforeInteraction && rec.hint == 1) ? 1 : 0;
                lastHint = rec.hint;
            }
        }

        // Test 4y: every walk hop's StepAdvanced carries the interaction hint
        // and comes before its walkTo (the harness fills each hop's target
        // from the walkTo straight after it, so a click made before its event
        // lands on the wrong hop and fails hopsFollowPlan). On a walk up to a
        // crossing the hint counts down to 1 on the crossing's approach step
        // (or the crossing is clicked from range before it), and the
        // crossing's own StepAdvanced carries 0; on a long walk-only route it
        // counts down to 1 on the step at the goal.
        std::size_t testInteractionHint(ExecContext &ctx)
        {
            struct Fixture
            {
                const char       *label;
                bool              isFound;
                exec::WwTile      start;
                exec::WwGoal      goal;
                runtime::Plan     plan;
                ExecHarnessMode   mode;
            };
            Fixture fixtures[2]{};
            fixtures[0].label = "crossing";
            fixtures[0].mode = ExecHarnessMode::SimulateTransition;
            fixtures[0].isFound = pickWalkToCrossing(ctx, fixtures[0].start, fixtures[0].goal,
                                                     fixtures[0].plan);
            fixtures[1].label = "goal";
            fixtures[1].mode = ExecHarnessMode::SimulateInstantWalk;
            fixtures[1].isFound = pickLongWalk(ctx, fixtures[1].start, fixtures[1].goal,
                                               fixtures[1].plan);
            std::size_t failures = 0;
            for (Fixture &f : fixtures)
            {
                if (!f.isFound)
                {
                    std::printf("  exec:   hint %s test skipped (no such route)\n", f.label);
                    continue;
                }
                HintTally tally{};
                int unordered = 0;
                for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
                {
                    ExecHarness harness = makeHarness(f.mode, f.start.x, f.start.y, f.start.plane);
                    harness.landingRecords = ctx.reader.transitions();
                    const exec::WwStatus status = runSeeded(ctx, harness, f.goal, seed);
                    const bool isOrdered = status == exec::WwStatus::Arrived
                                        && harness.replanStartedEvents == 0
                                        && hopsFollowPlan(harness, f.plan);
                    unordered += isOrdered ? 0 : 1;
                    tallyHints(harness, f.plan, tally);
                }
                std::printf("  exec:   hint %s plan=%zu steps over %u seeds: unordered=%d wrong=%d"
                            " not-falling=%d transition-nonzero=%d (expect 0,0,0,0)"
                            " approach-ones=%d + from-range=%d (expect %u)\n",
                            f.label, f.plan.steps.size(), kStrideSeeds, unordered, tally.wrong,
                            tally.notFalling, tally.transitionNonZero, tally.approachOnes,
                            tally.rangeClicks, kStrideSeeds);
                failures += (unordered == 0 && tally.wrong == 0 && tally.notFalling == 0
                             && tally.transitionNonZero == 0) ? 0u : 1u;
                const int approached = tally.approachOnes + tally.rangeClicks;
                failures += approached >= static_cast<int>(kStrideSeeds) ? 0u : 1u;
            }
            return failures;
        }

        // Transitions of movement category `category` the run announced, in
        // any of its plans.
        int crossingsIn(const ExecHarness &h, const format::ArtifactReader &reader,
                        std::uint8_t category)
        {
            const auto categories = reader.moveCategories();
            int n = 0;
            for (const StepRecord &rec : h.steps)
            {
                const bool isInCategory = rec.isTransition && rec.transitionIndex >= 0
                    && static_cast<std::size_t>(rec.transitionIndex) < categories.size()
                    && categories[static_cast<std::size_t>(rec.transitionIndex)] == category;
                n += isInCategory ? 1 : 0;
            }
            return n;
        }

        // A door the executor's plan crosses from beside it, and which it can
        // also walk round when doors are disabled: the masked plan exists and
        // starts with a walk (so a dropped click can stall it). Searches the
        // first kMaxDetourTries door edges.
        constexpr std::size_t kMaxDetourTries = 5000;

        bool pickDetouredDoor(ExecContext &ctx, exec::WwTile &outStart, exec::WwGoal &outGoal)
        {
            constexpr auto kDoors = static_cast<std::uint8_t>(format::MoveCategory::Doors);
            const auto edges = ctx.reader.areaEdges();
            const auto txs = ctx.reader.transitions();
            std::size_t tries = 0;
            for (std::size_t i = 0; i < edges.size() && tries < kMaxDetourTries; ++i)
            {
                const std::uint32_t t = edges[i].transitionIndex;
                if (t >= txs.size() || ctx.reader.moveCategories()[t] != kDoors
                    || !isShortCrossing(txs[t]))
                {
                    continue;
                }
                ++tries;
                const format::TransitionRecord &tx = txs[t];
                const std::int32_t plane = static_cast<std::int32_t>(tx.originPlane);
                const auto isInFromArea = [&](std::int32_t x, std::int32_t y)
                {
                    return ctx.view.isStandable(x, y, plane)
                        && ctx.view.areaAt(x, y, plane) == edges[i].fromArea;
                };
                std::int32_t x = 0;
                std::int32_t y = 0;
                if (!runtime::findNearestTile(tx.originX, tx.originY,
                                              data::kTransitionApproachRadius, true, isInFromArea,
                                              tx.originX, tx.originY, x, y))
                {
                    continue;
                }
                const exec::WwTile start{ x, y, plane };
                const exec::WwGoal goal{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane),
                                         0 };
                runtime::Plan direct;
                runtime::Plan detour;
                const bool isUsable = planLikeExecutor(ctx, start, goal, direct)
                    && planLikeExecutor(ctx, start, goal, detour, 1u << kDoors)
                    && detour.steps.front().kind == runtime::StepKind::Walk
                    && std::any_of(direct.steps.begin(), direct.steps.end(),
                                   [&](const runtime::Step &s)
                                   {
                                       return s.kind == runtime::StepKind::Transition
                                           && ctx.reader.moveCategories()[s.transitionIndex]
                                                  == kDoors;
                                   });
                if (isUsable)
                {
                    outStart = start;
                    outGoal = goal;
                    return true;
                }
            }
            return false;
        }

        // Test 4z: the executor's disabledMoves keeps every plan of the run,
        // the first and each re-plan, off the category. Beside a door that
        // can also be walked round: with the mask off the run goes through
        // the door; with doors disabled and the first two walk clicks dropped
        // (a stall, so a Stuck and a re-plan) it walks round, and no door is
        // announced in any plan.
        std::size_t testDisabledMoves(ExecContext &ctx)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            if (!pickDetouredDoor(ctx, start, goal))
            {
                std::printf("  exec:   disabled-moves test skipped (no door with a way round)\n");
                return 0;
            }
            const auto category = static_cast<std::uint8_t>(format::MoveCategory::Doors);
            ExecHarness open = makeHarness(ExecHarnessMode::SimulateTransition,
                                           start.x, start.y, start.plane);
            std::printf("  exec:   disabled-moves door walk (%d,%d,p%d)->(%d,%d,p%d)\n", start.x,
                        start.y, start.plane, goal.x, goal.y, goal.plane);
            open.landingRecords = ctx.reader.transitions();
            ExecHarness shut = open;
            shut.droppedWalkClicks = 2;
            const exec::WwStatus openStatus = runSeeded(ctx, open, goal, 1);
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &shut;
            exec::Executor executor(ctx.reader, ctx.pool, cb, 1u, 1u << category);
            const exec::WwStatus shutStatus = executor.run(goal);
            const int openUses = crossingsIn(open, ctx.reader, category);
            const int shutUses = crossingsIn(shut, ctx.reader, category);
            std::printf("  exec:   disabled-moves category=%s off: status=%d uses=%d (expect 0, >= 1)"
                        " on: status=%d uses=%d (expect 0, 0) stucks=%d replans=%d (expect >= 1)\n",
                        format::moveCategoryName(static_cast<format::MoveCategory>(category)),
                        static_cast<int>(openStatus), openUses, static_cast<int>(shutStatus),
                        shutUses, shut.stuckEvents, shut.replanStartedEvents);
            std::size_t failures = (openStatus == exec::WwStatus::Arrived && openUses >= 1) ? 0u : 1u;
            failures += (shutStatus == exec::WwStatus::Arrived && shutUses == 0
                         && shut.replanStartedEvents >= 1) ? 0u : 1u;
            failures += (open.unexpectedActions == 0 && shut.unexpectedActions == 0) ? 0u : 1u;
            return failures;
        }

        // How many of the run's announced Transition steps are one of `indices`.
        int crossingsOf(const ExecHarness &h, std::span<const std::uint32_t> indices)
        {
            int n = 0;
            for (const StepRecord &rec : h.steps)
            {
                const bool isListed = rec.isTransition && rec.transitionIndex >= 0
                    && std::find(indices.begin(), indices.end(),
                                 static_cast<std::uint32_t>(rec.transitionIndex)) != indices.end();
                n += isListed ? 1 : 0;
            }
            return n;
        }

        // Test 4z2: ww_executor_run_opts keeps every plan of the run, the first
        // and each re-plan, off the transitions the caller excluded. The door
        // walk of test 4z: with no options the run goes through the door; with
        // exactly the plan's transitions excluded, and the first two walk clicks
        // dropped (a stall, so a Stuck and a re-plan), it arrives without
        // announcing any of them. An out-of-range index fails the run before
        // anything is clicked.
        std::size_t testExcludedTransitions(ExecContext &ctx, const char *artifactPath)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan direct;
            if (artifactPath == nullptr || !pickDetouredDoor(ctx, start, goal)
                || !planLikeExecutor(ctx, start, goal, direct))
            {
                std::printf("  exec:   excluded-transitions test skipped (no door with a way round)\n");
                return 0;
            }
            std::vector<std::uint32_t> excluded;
            for (const runtime::Step &s : direct.steps)
            {
                if (s.kind == runtime::StepKind::Transition)
                {
                    excluded.push_back(s.transitionIndex);
                }
            }
            ww_artifact *cArt = ww_artifact_open(artifactPath);
            ww_context_pool *cPool = cArt != nullptr ? ww_context_pool_create(cArt, 1) : nullptr;
            if (cPool == nullptr)
            {
                std::printf("  exec:   excluded-transitions could not open the C ABI: %s\n",
                            ww_last_error());
                ww_artifact_close(cArt);
                return 1;
            }
            ExecHarness open = makeHarness(ExecHarnessMode::SimulateTransition,
                                           start.x, start.y, start.plane);
            open.landingRecords = ctx.reader.transitions();
            ExecHarness shut = open;
            shut.droppedWalkClicks = 2;
            ExecHarness refused = open;

            WwPlanOptions options{};
            options.structSize = sizeof(WwPlanOptions);
            options.excludedTransitions = excluded.data();
            options.excludedTransitionCount = excluded.size();
            const std::uint32_t pastEnd = static_cast<std::uint32_t>(ctx.reader.transitions().size());
            WwPlanOptions outOfRange = options;
            outOfRange.excludedTransitions = &pastEnd;
            outOfRange.excludedTransitionCount = 1;

            WwCallbacks cb = kCallbackPrototype;
            cb.user = &open;
            const std::int32_t openStatus = ww_executor_run_opts(cArt, cPool, goal, &cb, nullptr);
            cb.user = &shut;
            const std::int32_t shutStatus = ww_executor_run_opts(cArt, cPool, goal, &cb, &options);
            cb.user = &refused;
            const std::int32_t refusedStatus = ww_executor_run_opts(cArt, cPool, goal, &cb, &outOfRange);
            const std::string refusal = ww_last_error();
            ww_context_pool_destroy(cPool);
            ww_artifact_close(cArt);

            const int openUses = crossingsOf(open, excluded);
            const int shutUses = crossingsOf(shut, excluded);
            const int refusedActions = refused.walkToCalls + refused.interactCalls + refused.runChainStepCalls;
            std::printf("  exec:   excluded-transitions door walk (%d,%d,p%d)->(%d,%d,p%d) excluded=%zu"
                        " none: status=%d uses=%d (expect 0, >= 1) excluded: status=%d uses=%d"
                        " (expect 0, 0) stucks=%d replans=%d (expect >= 1) out-of-range: status=%d"
                        " actions=%d (expect 1, 0) \"%s\"\n",
                        start.x, start.y, start.plane, goal.x, goal.y, goal.plane, excluded.size(),
                        openStatus, openUses, shutStatus, shutUses, shut.stuckEvents,
                        shut.replanStartedEvents, refusedStatus, refusedActions, refusal.c_str());
            std::size_t failures = (openStatus == WW_STATUS_ARRIVED && openUses >= 1) ? 0u : 1u;
            failures += (shutStatus == WW_STATUS_ARRIVED && shutUses == 0
                         && shut.replanStartedEvents >= 1) ? 0u : 1u;
            failures += (refusedStatus == WW_STATUS_FAILED && refusedActions == 0
                         && !refusal.empty()) ? 0u : 1u;
            failures += (open.unexpectedActions == 0 && shut.unexpectedActions == 0) ? 0u : 1u;
            return failures;
        }

        bool isNearBox(const format::WildernessRegion &box, const exec::WwTile &at, std::int32_t margin)
        {
            const std::int32_t dx = std::max({ box.minX - at.x, at.x - box.maxX, 0 });
            const std::int32_t dy = std::max({ box.minY - at.y, at.y - box.maxY, 0 });
            const bool isOnPlane = at.plane >= box.planeMin && at.plane <= box.planeMax;
            return isOnPlane && std::max(dx, dy) <= margin;
        }

        // The Walk step of `plan` nearest its middle that lies at least
        // `clear` tiles from both ends, on the start's plane.
        bool pickMidWalk(const runtime::Plan &plan, const exec::WwTile &start, const exec::WwGoal &goal,
                         std::int32_t clear, exec::WwTile &outTile)
        {
            const std::size_t mid = plan.steps.size() / 2;
            for (std::size_t off = 0; off <= mid; ++off)
            {
                for (const std::size_t i : { mid - off, mid + off })
                {
                    if (i >= plan.steps.size() || plan.steps[i].kind != runtime::StepKind::Walk)
                    {
                        continue;
                    }
                    const exec::WwTile t = stepTile(plan.steps[i]);
                    const bool isClear = t.plane == start.plane
                        && std::max(std::abs(t.x - start.x), std::abs(t.y - start.y)) >= clear
                        && std::max(std::abs(t.x - goal.x), std::abs(t.y - goal.y)) >= clear;
                    if (isClear)
                    {
                        outTile = t;
                        return true;
                    }
                }
            }
            return false;
        }

        // One seeded run of the avoided-area walk. Adds to the counters: hops
        // clicked into, or from inside, the box; hops near it that pass more
        // than one planned step. Returns 1 when the run did not arrive along
        // `plan`.
        std::size_t runAvoidingSeed(ExecContext &ctx, const exec::WwTile &start, const exec::WwGoal &goal,
                                    const format::WildernessRegion &box, const runtime::Plan &plan,
                                    std::uint32_t seed, int &ioInBox, int &ioMultiNear)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk, start.x, start.y,
                                              start.plane);
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(ctx.reader, ctx.pool, cb, seed, 0u, {}, { box });
            harness.executor = &executor;
            const exec::WwStatus status = executor.run(goal);
            harness.executor = nullptr;
            std::int32_t prev = -1;
            for (const HopRecord &hop : harness.hops)
            {
                ioInBox += (isNearBox(box, hop.target, 0) || isNearBox(box, hop.from, 0)) ? 1 : 0;
                bool isSpanNear = hop.plan == 0 && isNearBox(box, hop.from, kWildernessMargin);
                for (std::int32_t k = prev + 1; hop.plan == 0 && k <= hop.stepIndex; ++k)
                {
                    const auto &step = plan.steps[static_cast<std::size_t>(k)];
                    isSpanNear = isSpanNear || isNearBox(box, stepTile(step), kWildernessMargin);
                }
                ioMultiNear += (isSpanNear && hop.stepIndex > prev + 1) ? 1 : 0;
                prev = hop.plan == 0 ? hop.stepIndex : prev;
            }
            return (status == exec::WwStatus::Arrived && hopsFollowPlan(harness, plan)
                    && harness.unexpectedActions == 0) ? 0u : 1u;
        }

        // Test 4z3: the caller's avoid areas (ww_executor_run_opts) reach the
        // executor's plans and its clicks. A Lumbridge -> Varrock walk with a
        // 9x9 box on the middle of its direct route, over the stride seeds.
        // Failure: a run that does not arrive along the plan the planner makes
        // with the box, any hop clicked into the box or from inside it, a hop
        // near the box that passes more than one planned step (near it the
        // run clicks a step at a time, as near the Wilderness), or a direct
        // route that never entered the box (the test would prove nothing).
        std::size_t testAvoidedArea(ExecContext &ctx)
        {
            const exec::WwTile start{ 3222, 3218, 0 };
            const exec::WwGoal goal{ 3212, 3428, 0, 0 };
            runtime::Plan direct;
            exec::WwTile mid{};
            if (!planLikeExecutor(ctx, start, goal, direct) || !pickMidWalk(direct, start, goal, 20, mid))
            {
                std::printf("  exec:   avoided-area test skipped (no Lumbridge->Varrock walk)\n");
                return 0;
            }
            format::WildernessRegion box{};
            box.minX = mid.x - 4;
            box.minY = mid.y - 4;
            box.maxX = mid.x + 4;
            box.maxY = mid.y + 4;
            box.planeMin = static_cast<std::uint8_t>(mid.plane);
            box.planeMax = static_cast<std::uint8_t>(mid.plane);
            const std::span<const format::WildernessRegion> boxes(&box, 1u);
            runtime::Plan avoiding;
            const bool isPlanned = planLikeExecutor(ctx, start, goal, avoiding, 0u, boxes);
            const bool isDirectIn = std::any_of(direct.steps.begin(), direct.steps.end(),
                                                [&](const runtime::Step &s) { return isNearBox(box, stepTile(s), 0); });
            std::size_t failures = (isPlanned && isDirectIn) ? 0u : 1u;
            int inBox = 0;
            int multiNear = 0;
            for (std::uint32_t seed = 1; isPlanned && seed <= kStrideSeeds; ++seed)
            {
                failures += runAvoidingSeed(ctx, start, goal, box, avoiding, seed, inBox, multiNear);
            }
            std::printf("  exec:   avoided-area box (%d..%d,%d..%d,p%d): direct enters=%d (expect 1)"
                        " planned=%d (expect 1) hops in box=%d multi-step-near=%d (expect 0 0)"
                        " failures=%zu\n",
                        box.minX, box.maxX, box.minY, box.maxY, mid.plane, isDirectIn ? 1 : 0,
                        isPlanned ? 1 : 0, inBox, multiNear, failures);
            failures += (inBox == 0 && multiNear == 0) ? 0u : 1u;
            return failures;
        }

        // Random walks for the leg tests: up to `count` start/goal pairs, each
        // an area centroid to another on its plane between 60 and 300 tiles
        // away that the executor's planner routes, drawn from a fixed seed so
        // the set is the same every run. Routes may cross doors and stairs.
        struct LegRoute
        {
            exec::WwTile start;
            exec::WwGoal goal;
        };

        std::vector<LegRoute> pickLegRoutes(ExecContext &ctx, std::size_t count)
        {
            const auto nodes = ctx.reader.areaNodes();
            std::vector<LegRoute> routes;
            if (nodes.size() < 2)
            {
                return routes;
            }
            std::mt19937 pick(0x1E65u);
            std::uniform_int_distribution<std::size_t> any(0, nodes.size() - 1);
            const auto isOwnCentroid = [&](const format::AreaNodeRecord &n)
            {
                return ctx.view.areaAt(n.centroidX, n.centroidY, static_cast<std::int32_t>(n.plane))
                    >= 0;
            };
            std::vector<std::size_t> near;
            for (int tries = 0; tries < 3000 && routes.size() < count; ++tries)
            {
                const format::AreaNodeRecord &a = nodes[any(pick)];
                if (!isOwnCentroid(a))
                {
                    continue;
                }
                near.clear();
                for (std::size_t k = 0; k < nodes.size(); ++k)
                {
                    const format::AreaNodeRecord &b = nodes[k];
                    const std::int32_t far = std::max(std::abs(a.centroidX - b.centroidX),
                                                      std::abs(a.centroidY - b.centroidY));
                    if (b.plane == a.plane && far >= 60 && far <= 300)
                    {
                        near.push_back(k);
                    }
                }
                if (near.empty())
                {
                    continue;
                }
                const format::AreaNodeRecord &b =
                    nodes[near[std::uniform_int_distribution<std::size_t>(0, near.size() - 1)(pick)]];
                if (!isOwnCentroid(b))
                {
                    continue;
                }
                const std::int32_t plane = static_cast<std::int32_t>(a.plane);
                const LegRoute route{ exec::WwTile{ a.centroidX, a.centroidY, plane },
                                      exec::WwGoal{ b.centroidX, b.centroidY, plane, 1 } };
                runtime::Plan plan;
                if (planLikeExecutor(ctx, route.start, route.goal, plan) && plan.steps.size() >= 6)
                {
                    routes.push_back(route);
                }
            }
            return routes;
        }

        // Test 4ab: over many random routes, doors and stairs included, no
        // walk click (hop, re-click, or the walk across a door that opened
        // short) is ever farther than kMaxLegTiles from the player in a
        // straight line, so the minimap reaches every one; and the hop lengths
        // vary rather than settle on one number.
        std::size_t testLegRandomRoutes(ExecContext &ctx)
        {
            const std::vector<LegRoute> routes = pickLegRoutes(ctx, 40);
            if (routes.size() < 10)
            {
                std::printf("  exec:   leg-random test skipped (%zu routes found)\n", routes.size());
                return 0;
            }
            int overCap = 0;
            int arrived = 0;
            int crossings = 0;
            int hopCount = 0;
            std::int64_t farthestSq = 0;
            std::vector<int> byLength(kMaxLegTiles * 2 + 1, 0);
            std::uint32_t seed = 1;
            for (const LegRoute &route : routes)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  route.start.x, route.start.y, route.start.plane);
                harness.landingRecords = ctx.reader.transitions();
                const exec::WwStatus status = runSeeded(ctx, harness, route.goal, seed++);
                arrived += status == exec::WwStatus::Arrived ? 1 : 0;
                overCap += harness.farthestClickSq > kMaxLegSq ? 1 : 0;
                farthestSq = std::max(farthestSq, harness.farthestClickSq);
                crossings += harness.interactCalls;
                for (const HopRecord &hop : harness.hops)
                {
                    if (hop.isClicked && hop.from.plane == hop.target.plane)
                    {
                        const std::int32_t click = tileChebyshev(hop.from, hop.target);
                        ++byLength[static_cast<std::size_t>(std::min(click, kMaxLegTiles * 2))];
                        ++hopCount;
                    }
                }
            }
            // Variety: how many lengths from 14 up each take at least 2% of hops.
            int commonLengths = 0;
            for (std::int32_t len = 14; len <= kMaxLegTiles; ++len)
            {
                commonLengths += byLength[static_cast<std::size_t>(len)] * 50 >= hopCount ? 1 : 0;
            }
            const int arrivedMin = (static_cast<int>(routes.size()) * 9 + 9) / 10;
            std::printf("  exec:   leg-random %zu routes: arrived=%d (expect >= %d) hops=%d crossings=%d farthest=%.1f"
                        " tiles over-cap=%d (expect 0) common lengths in 14..%d=%d (expect >= 5)\n",
                        routes.size(), arrived, arrivedMin, hopCount, crossings,
                        std::sqrt(static_cast<double>(farthestSq)), overCap, kMaxLegTiles,
                        commonLengths);
            std::size_t failures = overCap == 0 ? 0u : 1u;
            failures += commonLengths >= 5 ? 0u : 1u;
            failures += arrived * 10 >= static_cast<int>(routes.size()) * 9 ? 0u : 1u;
            return failures;
        }

        // Test 4ac: a walk up to a door clicks within the leg cap on every
        // seed, crosses the door and arrives.
        std::size_t testLegDoorRoute(ExecContext &ctx)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickWalkToCrossing(ctx, start, goal, plan))
            {
                std::printf("  exec:   leg-door test skipped (no long walk to a crossing)\n");
                return 0;
            }
            int overCap = 0;
            int arrived = 0;
            int crossed = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  start.x, start.y, start.plane);
                harness.landingRecords = ctx.reader.transitions();
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                arrived += status == exec::WwStatus::Arrived ? 1 : 0;
                crossed += harness.interactCalls > 0 ? 1 : 0;
                overCap += harness.farthestClickSq > kMaxLegSq ? 1 : 0;
            }
            std::printf("  exec:   leg-door (%d,%d)->(%d,%d) plan=%zu steps: arrived=%d crossed=%d"
                        " (expect %u, %u) over-cap=%d (expect 0)\n",
                        start.x, start.y, goal.x, goal.y, plan.steps.size(), arrived, crossed,
                        kStrideSeeds, kStrideSeeds, overCap);
            std::size_t failures = overCap == 0 ? 0u : 1u;
            failures += arrived == static_cast<int>(kStrideSeeds) ? 0u : 1u;
            failures += crossed == static_cast<int>(kStrideSeeds) ? 0u : 1u;
            return failures;
        }

        // Test 4ad: the backstop for a refused walk click. The harness's
        // minimap reaches only `reach` tiles, so the agent refuses every
        // farther click and the player never moves: the hop stalls, is
        // re-clicked, and is called Stuck. The run must re-plan with shorter
        // legs and arrive, and once the legs have come down far enough no
        // click of the re-planned walk is refused.
        std::size_t testLegRefusalReplan(ExecContext &ctx, std::int32_t reach)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickLongWalk(ctx, start, goal, plan))
            {
                std::printf("  exec:   leg-refusal test skipped (no long walk-only route)\n");
                return 0;
            }
            int arrived = 0;
            int refusedRuns = 0;
            int lateRefusals = 0;
            int replans = 0;
            // Click lengths of the re-planned walk, across the seeds: once the
            // legs have come down they still vary rather than settle on one.
            std::vector<int> lateLengths(kMaxLegTiles + 1, 0);
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                                  start.x, start.y, start.plane);
                harness.refuseBeyondTiles = reach;
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                arrived += status == exec::WwStatus::Arrived ? 1 : 0;
                refusedRuns += harness.refusedClicks > 0 ? 1 : 0;
                replans += harness.replanStartedEvents;
                // Refusals in the last plan of the run: the legs never came
                // down far enough.
                for (const HopRecord &hop : harness.hops)
                {
                    const bool isLastPlan = hop.plan == harness.planGeneration;
                    const bool isRefused = hop.isClicked && hop.from.plane == hop.target.plane
                        && straightSq(hop.from, hop.target) > std::int64_t{ reach } * reach;
                    lateRefusals += (isLastPlan && isRefused) ? 1 : 0;
                    const bool isLastWalkHop = isLastPlan && hop.isClicked
                        && hop.from.plane == hop.target.plane
                        && !isSameTile(hop.target, exec::WwTile{ goal.x, goal.y, goal.plane });
                    if (isLastWalkHop)
                    {
                        const int len = std::min(tileChebyshev(hop.from, hop.target), kMaxLegTiles);
                        ++lateLengths[static_cast<std::size_t>(len)];
                    }
                }
            }
            const auto distinct = std::count_if(lateLengths.begin(), lateLengths.end(),
                                                [](int n) { return n > 0; });
            std::printf("  exec:   leg-refusal reach=%d: arrived=%d (expect %u) runs-refused=%d"
                        " (expect > 0) replans=%d (expect > 0) refused-in-last-plan=%d (expect 0)"
                        " re-planned lengths=%d distinct (expect >= 3)\n",
                        reach, arrived, kStrideSeeds, refusedRuns, replans, lateRefusals,
                        static_cast<int>(distinct));
            std::size_t failures = arrived == static_cast<int>(kStrideSeeds) ? 0u : 1u;
            failures += (refusedRuns > 0 && replans > 0) ? 0u : 1u;
            failures += lateRefusals == 0 ? 0u : 1u;
            failures += distinct >= 3 ? 0u : 1u;
            return failures;
        }

        // Test 4ae: a forced move carries the player far off the walk, out of
        // the minimap's reach of the hop's target. On the walk's own poll
        // (onRead 2) the executor would re-click that target from where the
        // player now stands; on the read the next hop is chosen from (onRead
        // 3) it would choose a hop off the plan. Either way it must re-plan
        // from where the player stands instead: no walk click past the leg cap
        // from the player's real tile, none more toward the old plan, no
        // Stuck (the leg did nothing wrong), and the run arrives.
        std::size_t testLegDisplaced(ExecContext &ctx, int onRead, const char *label)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickLongWalk(ctx, start, goal, plan))
            {
                std::printf("  exec:   leg-displaced %s test skipped (no long walk-only route)\n",
                            label);
                return 0;
            }
            constexpr int kDisplaceAfterClick = 3;
            int arrived = 0;
            int displaced = 0;
            int outOfReach = 0;
            int overCap = 0;
            int stale = 0;
            int stucks = 0;
            int replans = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                                  start.x, start.y, start.plane);
                harness.displaceAfterClick = kDisplaceAfterClick;
                harness.displaceOnRead = onRead;
                harness.displaceTo = start;
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                arrived += status == exec::WwStatus::Arrived ? 1 : 0;
                displaced += harness.hasDisplaced ? 1 : 0;
                outOfReach += harness.displaceGapSq > kMaxLegSq ? 1 : 0;
                overCap += harness.farthestClickSq > kMaxLegSq ? 1 : 0;
                stale += harness.staleClicks;
                stucks += harness.stuckEvents;
                replans += harness.replanStartedEvents;
            }
            std::printf("  exec:   leg-displaced %s: arrived=%d displaced=%d out-of-reach=%d"
                        " (expect %u, %u, %u) over-cap=%d stale-clicks=%d stucks=%d (expect 0,0,0)"
                        " replans=%d (expect >= %u)\n",
                        label, arrived, displaced, outOfReach, kStrideSeeds, kStrideSeeds,
                        kStrideSeeds, overCap, stale, stucks, replans, kStrideSeeds);
            const int all = static_cast<int>(kStrideSeeds);
            std::size_t failures = (arrived == all && displaced == all && outOfReach == all) ? 0u : 1u;
            failures += (overCap == 0 && stale == 0 && stucks == 0) ? 0u : 1u;
            failures += replans >= all ? 0u : 1u;
            return failures;
        }

        // Every plan of one run, generation by generation, rebuilt as the
        // executor built it from where each re-plan began.
        std::vector<runtime::Plan> rebuildPlans(ExecContext &ctx, const ExecHarness &harness,
                                                const runtime::Plan &firstPlan,
                                                const exec::WwGoal &goal)
        {
            std::vector<runtime::Plan> plans(1, firstPlan);
            for (const exec::WwTile &from : harness.replanFroms)
            {
                plans.emplace_back();
                planLikeExecutor(ctx, from, goal, plans.back());
            }
            return plans;
        }

        // What a part-way test reads off one run (tallyPartWays).
        //   partWays   walk clicks short of their own step, followed in the
        //              same plan by another walk hop
        //   tooNear    of those, clicked within kMinPartTiles - 1 of the player
        //   nearStops  clicked within kPartLeadTiles (inside a hop's lead)
        //   unmoved    followed by a hop from the very tile this one began on
        struct PartWayTally
        {
            int partWays;
            int tooNear;
            int nearStops;
            int unmoved;
        };

        constexpr std::int32_t kMinPartTiles  = 2;
        constexpr std::int32_t kPartLeadTiles = 5;

        // Adds one run's part-way hops to `io`. A hop counts when it was
        // clicked, not refused past `refuseBeyond` (0: none refused), stops
        // short of its own step in the plan the executor followed (rebuilt
        // from where each re-plan began), and hands over to another walk hop
        // of the same plan, not to a crossing (a click from range stops short
        // of its step too).
        void tallyPartWays(ExecContext &ctx, const ExecHarness &harness,
                           const runtime::Plan &firstPlan, const exec::WwGoal &goal,
                           std::int32_t refuseBeyond, PartWayTally &io)
        {
            const std::vector<runtime::Plan> plans = rebuildPlans(ctx, harness, firstPlan, goal);
            const std::vector<StepRecord> &steps = harness.steps;
            std::size_t k = 0;  // harness.hops[k] is steps[s], the walk records in order
            for (std::size_t s = 0; s < steps.size(); ++s)
            {
                if (steps[s].isTransition)
                {
                    continue;
                }
                const std::size_t at = k++;
                if (at + 1 >= harness.hops.size() || s + 1 >= steps.size() || steps[s + 1].isTransition)
                {
                    continue;
                }
                const HopRecord &hop = harness.hops[at];
                const HopRecord &next = harness.hops[at + 1];
                const bool isRefused = refuseBeyond > 0
                    && straightSq(hop.from, hop.target) > std::int64_t{ refuseBeyond } * refuseBeyond;
                const std::size_t gen = static_cast<std::size_t>(hop.plan);
                const bool isKnownStep = gen < plans.size()
                    && static_cast<std::size_t>(hop.stepIndex) < plans[gen].steps.size();
                if (!hop.isClicked || isRefused || next.plan != hop.plan || !isKnownStep)
                {
                    continue;
                }
                const runtime::Step &step = plans[gen].steps[static_cast<std::size_t>(hop.stepIndex)];
                if (isSameTile(hop.target, stepTile(step)))
                {
                    continue;
                }
                ++io.partWays;
                const std::int32_t reach = tileChebyshev(hop.from, hop.target);
                io.tooNear += reach < kMinPartTiles ? 1 : 0;
                io.nearStops += reach <= kPartLeadTiles ? 1 : 0;
                io.unmoved += isSameTile(next.from, hop.from) ? 1 : 0;
            }
        }

        // How a leg test presses on the legs: a minimap that refuses walk
        // clicks past refuseBeyond tiles (0: none), the first droppedClicks
        // walk clicks dropped, and the walk paced at tilesPerTick (0: the
        // player lands at once), starting startDelayTicks after each click.
        struct LegPressure
        {
            const char  *label;
            std::int32_t refuseBeyond;
            int          droppedClicks;
            int          tilesPerTick;
            int          startDelayTicks;
        };

        void applyPressure(ExecHarness &ioHarness, const LegPressure &pressure)
        {
            ioHarness.refuseBeyondTiles = pressure.refuseBeyond;
            ioHarness.droppedWalkClicks = pressure.droppedClicks;
            ioHarness.tilesPerTick = pressure.tilesPerTick;
            ioHarness.walkStartDelayTicks = pressure.startDelayTicks;
        }

        // The game's walk, stated here apart from TileSearch: eight compass
        // steps, each blocked by a whole-tile blocker on the tile stepped onto
        // or a wall on either side of the edge crossed; a diagonal also by
        // either flanking cardinal. kGameWalkReach bounds the window searched.
        constexpr std::int32_t kGameStepDx[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
        constexpr std::int32_t kGameStepDy[8] = { 1, 1, 0, -1, -1, -1, 0, 1 };
        constexpr std::uint32_t kGameStepWalls[8][2] = {
            { format::CLIP_WALL_N, format::CLIP_WALL_S },   { format::CLIP_WALL_NE, format::CLIP_WALL_SW },
            { format::CLIP_WALL_E, format::CLIP_WALL_W },   { format::CLIP_WALL_SE, format::CLIP_WALL_NW },
            { format::CLIP_WALL_S, format::CLIP_WALL_N },   { format::CLIP_WALL_SW, format::CLIP_WALL_NE },
            { format::CLIP_WALL_W, format::CLIP_WALL_E },   { format::CLIP_WALL_NW, format::CLIP_WALL_SE },
        };
        constexpr std::int32_t kGameWalkReach = 24;
        constexpr std::int32_t kFenceMarginTiles = 8;

        bool isPlainGameStep(runtime::WorldView &view, const exec::WwTile &at, int dir)
        {
            const std::uint32_t from = view.clipAt(at.x, at.y, at.plane);
            const std::uint32_t to = view.clipAt(at.x + kGameStepDx[dir], at.y + kGameStepDy[dir], at.plane);
            return (from & kGameStepWalls[dir][0]) == 0 && (to & kGameStepWalls[dir][1]) == 0
                && (to & format::kClipStandBlockedMask) == 0;
        }

        bool isGameStep(runtime::WorldView &view, const exec::WwTile &at, int dir)
        {
            const bool isCornerOpen = (dir & 1) == 0
                || (isPlainGameStep(view, at, dir - 1) && isPlainGameStep(view, at, (dir + 1) & 7));
            return isCornerOpen && isPlainGameStep(view, at, dir);
        }

        // Index of `t` in the window of kGameWalkReach round `centre`, or -1.
        std::ptrdiff_t gameWalkCell(const exec::WwTile &t, const exec::WwTile &centre)
        {
            const std::int32_t col = t.x - centre.x + kGameWalkReach;
            const std::int32_t row = t.y - centre.y + kGameWalkReach;
            const std::int32_t side = 2 * kGameWalkReach + 1;
            return (col < 0 || row < 0 || col >= side || row >= side)
                ? -1 : static_cast<std::ptrdiff_t>(row) * side + col;
        }

        // Fewest game steps from `end` to each tile of the window round
        // `centre` (or, when isInbound, from each tile to `end`); -1 where
        // none stays inside the window.
        std::vector<std::int32_t> gameWalkSteps(runtime::WorldView &view, const exec::WwTile &end,
                                                const exec::WwTile &centre, bool isInbound)
        {
            const std::size_t side = 2 * kGameWalkReach + 1;
            std::vector<std::int32_t> steps(side * side, -1);
            const std::ptrdiff_t first = gameWalkCell(end, centre);
            if (first < 0)
            {
                return steps;
            }
            steps[static_cast<std::size_t>(first)] = 0;
            std::vector<exec::WwTile> queue(1, end);
            for (std::size_t head = 0; head < queue.size(); ++head)
            {
                const exec::WwTile at = queue[head];
                const std::int32_t count = steps[static_cast<std::size_t>(gameWalkCell(at, centre))];
                for (int dir = 0; dir < 8; ++dir)
                {
                    const std::int32_t sign = isInbound ? -1 : 1;
                    const exec::WwTile next{ at.x + sign * kGameStepDx[dir], at.y + sign * kGameStepDy[dir],
                                             at.plane };
                    const std::ptrdiff_t cell = gameWalkCell(next, centre);
                    if (cell < 0 || steps[static_cast<std::size_t>(cell)] >= 0
                        || !isGameStep(view, isInbound ? next : at, dir))
                    {
                        continue;
                    }
                    steps[static_cast<std::size_t>(cell)] = count + 1;
                    queue.push_back(next);
                }
            }
            return steps;
        }

        // The tiles a walk click from `from` to `to` steps onto, in order, as
        // the game's pathfinder walks it: a least-step game walk (gameWalkSteps)
        // to `to`, or, when none within kGameWalkReach reaches it, to the
        // reachable tile nearest `to` in a straight line (fewest steps on a
        // tie). Empty when the player cannot get any nearer.
        std::vector<exec::WwTile> gameWalkTo(runtime::WorldView &view, const exec::WwTile &from,
                                             const exec::WwTile &to)
        {
            const std::vector<std::int32_t> out = gameWalkSteps(view, from, from, false);
            const std::int32_t side = 2 * kGameWalkReach + 1;
            const auto tileOf = [&](std::size_t cell)
            {
                return exec::WwTile{ from.x - kGameWalkReach + static_cast<std::int32_t>(cell) % side,
                                     from.y - kGameWalkReach + static_cast<std::int32_t>(cell) / side,
                                     from.plane };
            };
            const auto distSq = [&](const exec::WwTile &t)
            {
                const std::int64_t dx = t.x - to.x;
                const std::int64_t dy = t.y - to.y;
                return dx * dx + dy * dy;
            };
            std::size_t best = static_cast<std::size_t>(gameWalkCell(from, from));
            for (std::size_t c = 0; c < out.size(); ++c)
            {
                const bool isNearer = out[c] >= 0
                    && (distSq(tileOf(c)) < distSq(tileOf(best))
                        || (distSq(tileOf(c)) == distSq(tileOf(best)) && out[c] < out[best]));
                best = isNearer ? c : best;
            }
            // Back from the end tile, one step at a time onto a tile one step
            // nearer `from` from which the game may step here. The search
            // reached every counted tile that way, so one always exists; were
            // it ever missing, the player is left standing.
            std::vector<exec::WwTile> walk;
            exec::WwTile at = tileOf(best);
            bool isStepped = true;
            while (isStepped && out[static_cast<std::size_t>(gameWalkCell(at, from))] > 0)
            {
                walk.push_back(at);
                const std::int32_t count = out[static_cast<std::size_t>(gameWalkCell(at, from))];
                isStepped = false;
                for (int dir = 0; dir < 8 && !isStepped; ++dir)
                {
                    const exec::WwTile prev{ at.x - kGameStepDx[dir], at.y - kGameStepDy[dir], at.plane };
                    const std::ptrdiff_t cell = gameWalkCell(prev, from);
                    isStepped = cell >= 0 && out[static_cast<std::size_t>(cell)] == count - 1
                        && isGameStep(view, prev, dir);
                    at = isStepped ? prev : at;
                }
            }
            if (!isStepped)
            {
                return {};
            }
            std::reverse(walk.begin(), walk.end());
            return walk;
        }

        bool isNearWildernessBox(ExecContext &ctx, const exec::WwTile &t)
        {
            for (const format::WildernessRegion &w : ctx.reader.wildernessRegions())
            {
                const std::int32_t dx = std::max({ w.minX - t.x, t.x - w.maxX, 0 });
                const std::int32_t dy = std::max({ w.minY - t.y, t.y - w.maxY, 0 });
                const bool isOnPlane = t.plane >= w.planeMin && t.plane <= w.planeMax;
                if (isOnPlane && std::max(dx, dy) <= kFenceMarginTiles)
                {
                    return true;
                }
            }
            return false;
        }

        bool isInWildernessBox(ExecContext &ctx, const exec::WwTile &t)
        {
            return runtime::isInWilderness(ctx.reader, t.x, t.y, t.plane);
        }

        // What the fence check reads off fenced runs. Of every walk click:
        // those onto a box tile, and those made from one. Of the walk clicks
        // near a box made from outside one: those the game's pathfinder could
        // walk into a box, on any one of its least-step walks to the click,
        // when the click is short of its own step (boxWalks) or is the step
        // (stepWalks), and, short of the step, those whose walk the window
        // could not settle. nearClicks counts the clicks short of their step.
        struct FenceWalkTally
        {
            int nearClicks;
            int boxWalks;
            int stepWalks;
            int unsettled;
            int offGround;
            int boxClicks;
            int boxStarts;
        };

        // Whether some least-step game walk from `from` to `to` steps onto a
        // Wilderness box tile, `to` included. A walk of fewest steps passes a
        // tile exactly when the steps out to it and on from it add up to the
        // walk's length; every tile of the window is looked at.
        template <typename IsInBox>
        bool canGameWalkEnter(ExecContext &ctx, const exec::WwTile &from, const exec::WwTile &to,
                              const IsInBox &isInBox, bool &outUnsettled)
        {
            const std::vector<std::int32_t> out = gameWalkSteps(ctx.view, from, from, false);
            const std::vector<std::int32_t> into = gameWalkSteps(ctx.view, to, from, true);
            const std::ptrdiff_t toCell = gameWalkCell(to, from);
            outUnsettled = toCell < 0 || out[static_cast<std::size_t>(toCell)] < 0;
            if (outUnsettled)
            {
                return false;
            }
            const std::int32_t walk = out[static_cast<std::size_t>(toCell)];
            for (std::int32_t y = from.y - kGameWalkReach; y <= from.y + kGameWalkReach; ++y)
            {
                for (std::int32_t x = from.x - kGameWalkReach; x <= from.x + kGameWalkReach; ++x)
                {
                    const exec::WwTile t{ x, y, from.plane };
                    const std::size_t c = static_cast<std::size_t>(gameWalkCell(t, from));
                    if (out[c] >= 0 && into[c] >= 0 && out[c] + into[c] == walk && isInBox(t))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        bool canGameWalkEnterBox(ExecContext &ctx, const exec::WwTile &from, const exec::WwTile &to,
                                 bool &outUnsettled)
        {
            return canGameWalkEnter(ctx, from, to,
                                    [&](const exec::WwTile &t) { return isInWildernessBox(ctx, t); },
                                    outUnsettled);
        }

        // Adds one fenced run's walk clicks to `io`. A click is near the fence
        // when its target is, or the player is: a click from beside a box to
        // a target past the margin can walk across the box too. No such click
        // may leave the game's pathfinder a walk into the Wilderness,
        // whichever of its least-step walks it takes: a click short of its
        // step (the executor's choice, boxWalks) nor a click on the step
        // itself (the planner's, stepWalks). Left out, and counted on their
        // own: a click made from a box tile (boxStarts), where the run is not
        // fenced, and a click on the step made from ground nobody stands on
        // (offGround), where only the harness, walking straight through
        // objects, can put the player: the executor has no tile short of the
        // step to offer from there, as no walk out of it is shown.
        void tallyFenceWalks(ExecContext &ctx, const ExecHarness &harness,
                             const runtime::Plan &firstPlan, const exec::WwGoal &goal,
                             FenceWalkTally &io)
        {
            const std::vector<runtime::Plan> plans = rebuildPlans(ctx, harness, firstPlan, goal);
            for (const HopRecord &hop : harness.hops)
            {
                if (!hop.isClicked)
                {
                    continue;
                }
                const bool isFromBox = isInWildernessBox(ctx, hop.from);
                const bool isOffGround = !ctx.view.isStandable(hop.from.x, hop.from.y, hop.from.plane);
                io.boxClicks += isInWildernessBox(ctx, hop.target) ? 1 : 0;
                io.boxStarts += isFromBox ? 1 : 0;
                const std::size_t gen = static_cast<std::size_t>(hop.plan);
                if (isFromBox || gen >= plans.size()
                    || static_cast<std::size_t>(hop.stepIndex) >= plans[gen].steps.size()
                    || hop.target.plane != hop.from.plane
                    || (!isNearWildernessBox(ctx, hop.target) && !isNearWildernessBox(ctx, hop.from)))
                {
                    continue;
                }
                const exec::WwTile step = stepTile(plans[gen].steps[static_cast<std::size_t>(hop.stepIndex)]);
                const bool isWholeStep = isSameTile(hop.target, step);
                bool isUnsettled = false;
                const bool isEntering = canGameWalkEnterBox(ctx, hop.from, hop.target, isUnsettled);
                io.nearClicks += isWholeStep ? 0 : 1;
                io.boxWalks += (isEntering && !isWholeStep) ? 1 : 0;
                io.unsettled += (isUnsettled && !isWholeStep) ? 1 : 0;
                io.stepWalks += (isEntering && isWholeStep && !isOffGround) ? 1 : 0;
                io.offGround += (isWholeStep && isOffGround) ? 1 : 0;
            }
        }

        // One avoid box across a short walk, as the live client test lays it:
        // a 7x3 box across the middle of a straight 14-tile leg.
        struct PacedAvoidCase
        {
            const char              *label;
            exec::WwTile             start;
            exec::WwGoal             goal;
            format::WildernessRegion box;
        };

        // How hard a paced avoid run presses: the game's pace, and the ticks
        // after a click before the new walk takes (the player walks the old
        // one meanwhile, keepsWalkingOnDelay).
        struct PacedAvoidPace
        {
            const char *label;
            int         tilesPerTick;
            int         startDelayTicks;
        };

        // What the paced avoid runs saw, over every seed of one case and pace.
        struct PacedAvoidTally
        {
            int          runs;
            int          notArrived;
            int          runsInBox;    // runs whose walking player stepped onto a box tile
            int          trailInBox;   // the box tiles stepped onto, over every run
            int          clicksInBox;  // walk clicks aimed at a box tile
            int          walksInBox;   // walks with a least-step game walk, from where they took, into the box
            int          unsettled;    // walks the game-walk window could not settle
            exec::WwTile firstInBox;
            exec::WwTile firstWalkFrom;
            exec::WwTile firstWalkTo;
        };

        // Adds one finished run's walk to `io`: the tiles it stepped onto, the
        // tiles it clicked, and every least-step game walk from the tile each
        // click's walk took on, against the game's own collision.
        void tallyPacedAvoid(ExecContext &ctx, const ExecHarness &harness,
                             const format::WildernessRegion &box, PacedAvoidTally &io)
        {
            const auto isInBox = [&](const exec::WwTile &t) { return isNearBox(box, t, 0); };
            const auto inTrail = std::find_if(harness.trail.begin(), harness.trail.end(), isInBox);
            if (inTrail != harness.trail.end() && io.runsInBox == 0)
            {
                io.firstInBox = *inTrail;
            }
            io.runsInBox += inTrail != harness.trail.end() ? 1 : 0;
            io.trailInBox += static_cast<int>(std::count_if(harness.trail.begin(), harness.trail.end(), isInBox));
            for (const HopRecord &hop : harness.hops)
            {
                io.clicksInBox += (hop.isClicked && isInBox(hop.target)) ? 1 : 0;
            }
            for (const auto &[from, to] : harness.walkStarts)
            {
                bool isUnsettled = false;
                const bool isEntering = !isInBox(from) && canGameWalkEnter(ctx, from, to, isInBox, isUnsettled);
                if (isEntering && io.walksInBox == 0)
                {
                    io.firstWalkFrom = from;
                    io.firstWalkTo = to;
                }
                io.walksInBox += isEntering ? 1 : 0;
                io.unsettled += isUnsettled ? 1 : 0;
            }
        }

        void runPacedAvoidSeed(ExecContext &ctx, const PacedAvoidCase &c, const PacedAvoidPace &pace,
                               std::uint32_t seed, PacedAvoidTally &io)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk, c.start.x,
                                              c.start.y, c.start.plane);
            harness.tilesPerTick = pace.tilesPerTick;
            harness.walkStartDelayTicks = pace.startDelayTicks;
            harness.keepsWalkingOnDelay = true;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(ctx.reader, ctx.pool, cb, seed, 0u, {}, { c.box });
            harness.executor = &executor;
            const exec::WwStatus status = executor.run(c.goal);
            harness.executor = nullptr;
            ++io.runs;
            io.notArrived += (status == exec::WwStatus::Arrived && harness.unexpectedActions == 0) ? 0 : 1;
            tallyPacedAvoid(ctx, harness, c.box, io);
        }

        // Prints one case and pace; returns 1 unless every run arrived clean.
        std::size_t reportPacedAvoid(const PacedAvoidCase &c, const PacedAvoidPace &pace,
                                     const PacedAvoidTally &tally)
        {
            std::printf("  exec:   avoided-area-paced %s %s box (%d..%d,%d..%d): runs=%d"
                        " not-arrived=%d runs-in-box=%d tiles-in-box=%d clicks-in-box=%d"
                        " game-walks-into-box=%d unsettled=%d (expect 0 each)\n",
                        c.label, pace.label, c.box.minX, c.box.maxX, c.box.minY, c.box.maxY,
                        tally.runs, tally.notArrived, tally.runsInBox, tally.trailInBox,
                        tally.clicksInBox, tally.walksInBox, tally.unsettled);
            if (tally.runsInBox > 0 || tally.walksInBox > 0)
            {
                std::printf("  exec:     first tile in box (%d,%d); first game walk into it"
                            " (%d,%d)->(%d,%d)\n",
                            tally.firstInBox.x, tally.firstInBox.y, tally.firstWalkFrom.x,
                            tally.firstWalkFrom.y, tally.firstWalkTo.x, tally.firstWalkTo.y);
            }
            const bool isClean = tally.notArrived == 0 && tally.runsInBox == 0 && tally.clicksInBox == 0
                && tally.walksInBox == 0 && tally.unsettled == 0;
            return isClean ? 0u : 1u;
        }

        format::WildernessRegion planeZeroBox(std::int32_t minX, std::int32_t minY, std::int32_t maxX,
                                              std::int32_t maxY)
        {
            format::WildernessRegion box{};
            box.minX = minX;
            box.minY = minY;
            box.maxX = maxX;
            box.maxY = maxY;
            return box;
        }

        // Test 4z4: an avoid box across a short walk, with the player walked
        // at the game's pace (W2, JBotWithUsV2 #156 live: one walk in three
        // was sampled on box tile 3212,3276 though the plan avoided the box).
        // castle-north is the live run's box and leg; castle-south the leg the
        // PR quotes. The executor hands a hop over with a lead, so the next
        // click is judged from a tile the player is still walking off: the
        // game carries them a tile or two on before the new walk takes, and
        // beside a box that tile decides whether the walk clips its corner.
        // The harness walks each click diagonal first, tile by tile, from
        // where the player is when the walk takes. Failure: a run that does
        // not arrive, any tile walked inside the box, any click into it, or
        // any walk with a least-step game walk (the game's collision) from
        // where it took into the box.
        std::size_t testAvoidedAreaPaced(ExecContext &ctx)
        {
            const PacedAvoidCase cases[] = {
                { "castle-north", { 3214, 3283, 0 }, { 3214, 3269, 0, 0 }, planeZeroBox(3211, 3275, 3217, 3277) },
                { "castle-south", { 3215, 3256, 0 }, { 3215, 3270, 0, 0 }, planeZeroBox(3212, 3262, 3218, 3264) },
            };
            const PacedAvoidPace paces[] = {
                { "run", 2, 0 },
                { "run+1", 2, 1 },
                { "run+2", 2, 2 },
                { "walk+1", 1, 1 },
            };
            std::size_t failures = 0;
            for (const PacedAvoidCase &c : cases)
            {
                runtime::Plan avoiding;
                if (!planLikeExecutor(ctx, c.start, c.goal, avoiding, 0u, { &c.box, 1u }))
                {
                    std::printf("  exec:   avoided-area-paced %s: no avoiding plan (expect one)\n", c.label);
                    ++failures;
                    continue;
                }
                for (const PacedAvoidPace &pace : paces)
                {
                    PacedAvoidTally tally{};
                    for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
                    {
                        runPacedAvoidSeed(ctx, c, pace, seed, tally);
                    }
                    failures += reportPacedAvoid(c, pace, tally);
                }
            }
            return failures;
        }

        struct FencedRoute
        {
            exec::WwTile start;
            exec::WwTile goal;
        };

        // The Edgeville ditch: walks along the Wilderness wall.
        constexpr FencedRoute kDitchRoutes[] = {
            { { 3094, 3491, 0 }, { 3130, 3516, 0 } },
            { { 3130, 3516, 0 }, { 3094, 3491, 0 } },
            { { 3040, 3515, 0 }, { 3140, 3518, 0 } },
            { { 3140, 3518, 0 }, { 3040, 3515, 0 } },
            { { 3165, 3480, 0 }, { 3090, 3516, 0 } },
        };

        // Fort Forinthry's south-west corner, where the first Wilderness box
        // ends at (3281, 3521) and the fort, outside it, starts at x 3282:
        // walks into and out of the fort whose straight lines clip the box
        // (#38 re-review 4, W1).
        constexpr FencedRoute kCornerRoutes[] = {
            { { 3270, 3510, 0 }, { 3283, 3524, 0 } },
            { { 3278, 3514, 0 }, { 3282, 3524, 0 } },
            { { 3276, 3516, 0 }, { 3285, 3528, 0 } },
            { { 3274, 3514, 0 }, { 3284, 3530, 0 } },
            { { 3265, 3505, 0 }, { 3286, 3525, 0 } },
            { { 3283, 3524, 0 }, { 3270, 3510, 0 } },
            { { 3282, 3524, 0 }, { 3278, 3514, 0 } },
            { { 3285, 3528, 0 }, { 3266, 3512, 0 } },
            { { 3290, 3530, 0 }, { 3272, 3508, 0 } },
        };

        struct FencedRouteSet
        {
            const char                  *name;
            std::span<const FencedRoute> routes;
            int                          minPlanned;
        };

        // Test 4af: walks along the Edgeville Wilderness ditch, where every hop
        // near the fence is a single step, after the legs have come down. The
        // ditch fence (WorldWalker #38 re-review, R1): a fenced step a little
        // past a short leg must be cut to the leg, not called off the plan, or
        // every re-plan meets the same step and the run spends its budget.
        // Paced (re-review 3, R2): a hop handed over a lead short of a step
        // finds it past a ceiling a refusal lowered, and must be cut within
        // that ceiling, or the click is refused again and again. Under each
        // pressure every seed of every route arrives, with no walk click past
        // the cap and no part-way click within a tile of the player. No walk
        // click lands on a Wilderness box tile, and no click near the fence
        // short of its step leaves the game's pathfinder a walk into a box,
        // or a walk too long to be shown at all (tallyFenceWalks). The same
        // over kCornerRoutes (re-review 4, W1).
        //
        // Nor does a click near the fence on the planned step itself leave a
        // walk into a box. At the fort corner the box's own corner tiles can
        // be stood on, so a plan that hugs them, or a player led onto the
        // tile beside them, leaves every click on towards the fort a walk
        // across them: the planner keeps a margin off such tiles
        // (TileSearch, kFenceMargin), and the executor looks for a tile clear
        // of them on any least-step walk (partWayClearOfBoxes). A click made
        // from beside the corner counts as near the fence even when its step
        // lies past the margin: the margin's longer last step out of the fort
        // can walk back across the corner (#40 review, V1), so the executor
        // clicks one step at a time there too (isHopNearFence).
        //
        // Hops made from a box tile are counted, not failed: the harness
        // walks diagonals first and through walls, so it can cross the
        // corner on a click whose every game walk keeps out, which the
        // fence check above has already passed.
        std::size_t testLegFenced(ExecContext &ctx, const FencedRouteSet &set,
                                  const LegPressure &pressure)
        {
            int planned = 0;
            int runs = 0;
            int arrived = 0;
            int overCap = 0;
            PartWayTally tally{};
            FenceWalkTally fence{};
            for (const FencedRoute &r : set.routes)
            {
                const exec::WwGoal goal{ r.goal.x, r.goal.y, r.goal.plane, 1 };
                runtime::Plan plan;
                if (ctx.view.areaAt(r.start.x, r.start.y, r.start.plane) < 0
                    || !planLikeExecutor(ctx, r.start, goal, plan))
                {
                    continue;
                }
                ++planned;
                for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
                {
                    ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                      r.start.x, r.start.y, r.start.plane);
                    harness.landingRecords = ctx.reader.transitions();
                    applyPressure(harness, pressure);
                    const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                    ++runs;
                    arrived += status == exec::WwStatus::Arrived ? 1 : 0;
                    overCap += harness.farthestClickSq > kMaxLegSq ? 1 : 0;
                    tallyPartWays(ctx, harness, plan, goal, pressure.refuseBeyond, tally);
                    tallyFenceWalks(ctx, harness, plan, goal, fence);
                }
            }
            std::printf("  exec:   leg-%s %s: %d of %zu routes planned (expect >= %d), arrived=%d of %d"
                        " (expect all) over-cap=%d too-near=%d box-clicks=%d box-walks=%d step-box-walks=%d"
                        " unsettled=%d (expect 0 each) part-way hops=%d near-fence part-way clicks=%d"
                        " hops from a box tile=%d step clicks from blocked ground=%d\n",
                        set.name, pressure.label, planned, set.routes.size(), set.minPlanned, arrived, runs,
                        overCap, tally.tooNear, fence.boxClicks, fence.boxWalks, fence.stepWalks,
                        fence.unsettled, tally.partWays, fence.nearClicks, fence.boxStarts, fence.offGround);
            std::size_t failures = (planned >= set.minPlanned && arrived == runs) ? 0u : 1u;
            failures += (overCap == 0 && tally.tooNear == 0) ? 0u : 1u;
            failures += (fence.boxClicks == 0 && fence.boxWalks == 0 && fence.unsettled == 0) ? 0u : 1u;
            failures += fence.stepWalks == 0 ? 0u : 1u;
            return failures;
        }

        // Tests 4af and 4ai: each fenced route set under each pressure.
        std::size_t testLegFencedRoutes(ExecContext &ctx)
        {
            static constexpr LegPressure kPressures[] = {
                { "refused", 10, 0, 0, 0 },
                { "one-stall", 0, 2, 0, 0 },
                { "paced walk reach 10", 10, 0, 1, 1 },
                { "paced run reach 10", 10, 0, 2, 1 },
                { "paced walk reach 8", 8, 0, 1, 1 },
                { "paced run reach 8", 8, 0, 2, 1 },
                { "paced run reach 9", 9, 0, 2, 1 },
            };
            const FencedRouteSet sets[] = {
                { "ditch", kDitchRoutes, 4 },
                { "corner", kCornerRoutes, 8 },
            };
            std::size_t failures = 0;
            for (const FencedRouteSet &set : sets)
            {
                for (const LegPressure &pressure : kPressures)
                {
                    failures += testLegFenced(ctx, set, pressure);
                }
            }
            return failures;
        }

        // Test 4ah: a walk whose straight line to the next step is blocked
        // close to the player (#38 re-review 3, R2, the obstructed variant).
        // With legs come down to the 5-tile floor, no tile of that line is
        // standable within the leg, and the step whole lies past the ceiling
        // a refusal lowered: the hop must find a tile within the ceiling. And
        // the nearest standable tile of such a line is often the one beside
        // the player, which a part-way click must pass over (#38 L4,
        // kLegMinPartTiles). Paced at a run under a minimap refusing past 9
        // tiles, every seed arrives, with no walk click past the cap and no
        // part-way click within a tile of the player.
        std::size_t testLegObstructedLine(ExecContext &ctx)
        {
            const exec::WwTile start{ 4652, 11468, 0 };
            const exec::WwGoal goal{ 4495, 11613, 0, 1 };
            constexpr LegPressure kPressure{ "paced run reach 9", 9, 0, 2, 1 };
            runtime::Plan plan;
            if (ctx.view.areaAt(start.x, start.y, start.plane) < 0
                || !planLikeExecutor(ctx, start, goal, plan))
            {
                std::printf("  exec:   leg-obstructed test skipped (no plan)\n");
                return 0;
            }
            int arrived = 0;
            int overCap = 0;
            PartWayTally tally{};
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  start.x, start.y, start.plane);
                harness.landingRecords = ctx.reader.transitions();
                applyPressure(harness, kPressure);
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                arrived += status == exec::WwStatus::Arrived ? 1 : 0;
                overCap += harness.farthestClickSq > kMaxLegSq ? 1 : 0;
                tallyPartWays(ctx, harness, plan, goal, kPressure.refuseBeyond, tally);
            }
            std::printf("  exec:   leg-obstructed (%d,%d)->(%d,%d) %s: arrived=%d (expect %u)"
                        " over-cap=%d too-near=%d (expect 0, 0) part-way hops=%d (expect > 0)\n",
                        start.x, start.y, goal.x, goal.y, kPressure.label, arrived, kStrideSeeds,
                        overCap, tally.tooNear, tally.partWays);
            std::size_t failures = arrived == static_cast<int>(kStrideSeeds) ? 0u : 1u;
            failures += (overCap == 0 && tally.tooNear == 0) ? 0u : 1u;
            failures += tally.partWays > 0 ? 0u : 1u;
            return failures;
        }

        // Test 4ag: the part-way guards (#38 F4), on a paced walk whose legs a
        // minimap refusing past 10 tiles has brought down to 5..8, and where
        // the player starts moving a tick after each click, as in the game.
        // Part-way stops then come within a hop's own lead. Every part-way
        // click is at least kMinPartTiles from the player, and no part-way
        // hop hands over to the next with the player not yet moved: a lead
        // longer than the hop would. Fails if no part-way stop within
        // kPartLeadTiles was seen, so it cannot pass by not looking.
        std::size_t testLegPartWayGuards(ExecContext &ctx)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickLongWalk(ctx, start, goal, plan))
            {
                std::printf("  exec:   leg-partway test skipped (no long walk-only route)\n");
                return 0;
            }
            constexpr LegPressure kPressure{ "paced walk reach 10", 10, 0, 1, 1 };
            int arrived = 0;
            PartWayTally tally{};
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                                  start.x, start.y, start.plane);
                applyPressure(harness, kPressure);
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                arrived += status == exec::WwStatus::Arrived ? 1 : 0;
                tallyPartWays(ctx, harness, plan, goal, kPressure.refuseBeyond, tally);
            }
            std::printf("  exec:   leg-partway (%s): arrived=%d (expect %u) part-way hops=%d"
                        " near-stops=%d (expect > 0) too-near=%d unmoved-handoffs=%d (expect 0, 0)\n",
                        kPressure.label, arrived, kStrideSeeds, tally.partWays, tally.nearStops,
                        tally.tooNear, tally.unmoved);
            std::size_t failures = arrived == static_cast<int>(kStrideSeeds) ? 0u : 1u;
            failures += tally.nearStops > 0 ? 0u : 1u;
            failures += (tally.tooNear == 0 && tally.unmoved == 0) ? 0u : 1u;
            return failures;
        }

        // Test 4aa: the live hang of 2026-09-30. FortWithUs walked from the
        // Varrock lodestone to Fort Forinthry's hub; after the hop clicked at
        // (3292,3474) the run went quiet for minutes with the player standing on
        // that very tile. Replay the leg the live re-plan walked (walk-only; the
        // Varrock east transport was not taken) across the stride seeds, the
        // player landing exactly on each clicked tile as it did live. Every run
        // must arrive with no Stuck and no re-plan, the hops must follow the
        // plan, and a hop that lands on (3292,3474) must never be the last one:
        // the executor itself always clicks on from there.
        std::size_t testFortWalkReplay(ExecContext &ctx)
        {
            const exec::WwTile start{ 3222, 3377, 0 };
            const exec::WwTile frozeAt{ 3292, 3474, 0 };
            const exec::WwGoal goal{ 3286, 3555, 0, 1 };
            const std::uint32_t noTransports =
                1u << static_cast<std::uint8_t>(format::MoveCategory::Transports);
            runtime::Plan plan;
            const bool isPlanned = ctx.view.areaAt(start.x, start.y, start.plane) >= 0
                && planLikeExecutor(ctx, start, goal, plan, noTransports);
            const bool isOnRoute = isPlanned
                && std::any_of(plan.steps.begin(), plan.steps.end(), [&](const runtime::Step &s)
                {
                    return s.kind == runtime::StepKind::Walk && isSameTile(stepTile(s), frozeAt);
                });
            if (!isOnRoute)
            {
                std::printf("  exec:   fort-walk replay skipped (route does not pass (3292,3474))\n");
                return 0;
            }
            std::size_t failures = 0;
            int arrived = 0;
            int landedThere = 0;
            int stoppedThere = 0;
            int stucks = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                                  start.x, start.y, start.plane);
                exec::Callbacks cb = kCallbackPrototype;
                cb.user = &harness;
                exec::Executor executor(ctx.reader, ctx.pool, cb, seed, noTransports);
                const exec::WwStatus status = executor.run(goal);
                arrived += status == exec::WwStatus::Arrived ? 1 : 0;
                stucks += harness.stuckEvents + harness.replanStartedEvents;
                for (std::size_t k = 0; k < harness.hops.size(); ++k)
                {
                    if (!isSameTile(harness.hops[k].target, frozeAt))
                    {
                        continue;
                    }
                    ++landedThere;
                    stoppedThere += k + 1 == harness.hops.size() ? 1 : 0;
                }
                failures += (hopsFollowPlan(harness, plan) && harness.unexpectedActions == 0)
                    ? 0u : 1u;
            }
            std::printf("  exec:   fort-walk replay (%d,%d)->(%d,%d) plan=%zu steps: arrived=%d/%u"
                        " stucks+replans=%d (expect 0) hops onto (3292,3474)=%d, last hop there=%d"
                        " (expect 0)\n",
                        start.x, start.y, goal.x, goal.y, plan.steps.size(), arrived, kStrideSeeds,
                        stucks, landedThere, stoppedThere);
            failures += arrived == static_cast<int>(kStrideSeeds) ? 0u : 1u;
            failures += (stucks == 0 && stoppedThere == 0) ? 0u : 1u;
            return failures;
        }

        // Lead clicks (test 4ab). The live walks of 2026-09-30 clicked each
        // next waypoint only once the player stood on the last, so the avatar
        // stopped at every click. The paced harness walks the player there a
        // tick at a time, and every Walk-to-Walk handoff is judged by where
        // the player stood when the next hop was announced. The limits mirror
        // the executor's own lead range and full-stop share (5%, with room for
        // 25 seeds' worth of chance); a test that re-derived them from the
        // executor would pass whatever the executor did.
        constexpr std::int32_t kLeadMaxTiles       = 5;
        constexpr int          kMaxFullStopPercent = 15;
        constexpr int          kRunTilesPerTick    = 2;
        constexpr int          kWalkTilesPerTick   = 1;
        constexpr std::int32_t kApproachChebyshev  = 1;

        // What the paced walks showed at their Walk-to-Walk handoffs: clicked
        // on with the player still moving and 2..kLeadMaxTiles short of the
        // last click (leading), on or next to it (stopped: a full stop), still
        // moving but farther out (early), or 2+ short and not moving (late).
        // Plus walk clicks beyond one per hop, and hops that clicked the tile
        // the hop before them clicked.
        struct LeadTally
        {
            int handoffs;
            int leading;
            int stopped;
            int early;
            int late;
            int reclicks;
            int repeats;
            std::int32_t nearest;
            std::int32_t farthest;
        };

        // Whether a Transition of `plan` lies between its steps `from` and
        // `to` (exclusive): the hop after it starts from the far side.
        bool isCrossingBetween(const runtime::Plan &plan, std::int32_t from, std::int32_t to)
        {
            const auto size = static_cast<std::int32_t>(plan.steps.size());
            for (std::int32_t k = from + 1; k < to && k < size; ++k)
            {
                if (plan.steps[static_cast<std::size_t>(k)].kind != runtime::StepKind::Walk)
                {
                    return true;
                }
            }
            return false;
        }

        // Tallies the first plan's hops (hopsFollowPlan vouches that their
        // step indices are that plan's).
        void tallyLeads(const ExecHarness &h, const runtime::Plan &plan, LeadTally &io)
        {
            io.reclicks += h.walkToCalls - static_cast<int>(h.hops.size());
            for (std::size_t k = 1; k < h.hops.size(); ++k)
            {
                const HopRecord &prev = h.hops[k - 1];
                const HopRecord &hop = h.hops[k];
                if (prev.plan != 0 || hop.plan != 0
                    || isCrossingBetween(plan, prev.stepIndex, hop.stepIndex))
                {
                    continue;
                }
                ++io.handoffs;
                io.repeats += isSameTile(prev.target, hop.target) ? 1 : 0;
                const std::int32_t left = tileChebyshev(hop.from, prev.target);
                if (left <= kApproachChebyshev)
                {
                    ++io.stopped;
                    continue;
                }
                io.nearest = std::min(io.nearest, left);
                io.farthest = std::max(io.farthest, left);
                if (!hop.isMoving)
                {
                    ++io.late;
                }
                else if (left > kLeadMaxTiles)
                {
                    ++io.early;
                }
                else
                {
                    ++io.leading;
                }
            }
        }

        // Test 4ab (open ground): on a long walk-only route, walked (1 tile a
        // tick) and run (2), every seed arrives exactly on the goal with the
        // player at rest and the hops following the plan; each handoff clicks
        // on while the player is still moving, 2..kLeadMaxTiles short of the
        // last click, bar the occasional full stop; no click is repeated.
        std::size_t testLeadClicks(ExecContext &ctx, int tilesPerTick, const char *pace)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickLongWalk(ctx, start, goal, plan))
            {
                std::printf("  exec:   lead-click test skipped (no long walk-only route)\n");
                return 0;
            }
            LeadTally tally{ 0, 0, 0, 0, 0, 0, 0, std::numeric_limits<std::int32_t>::max(), 0 };
            int broken = 0;
            int ticks = 0;
            const exec::WwTile goalTile{ goal.x, goal.y, goal.plane };
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                                  start.x, start.y, start.plane);
                harness.tilesPerTick = tilesPerTick;
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                const bool isWhole = status == exec::WwStatus::Arrived
                                  && isSameTile(harness.position, goalTile)
                                  && !harness.hasWalkGoal && harness.stuckEvents == 0
                                  && harness.replanStartedEvents == 0
                                  && hopsFollowPlan(harness, plan)
                                  && harness.unexpectedActions == 0;
                broken += isWhole ? 0 : 1;
                ticks += harness.ticksSlept;
                tallyLeads(harness, plan, tally);
            }
            std::printf("  exec:   lead-click %s (%d,%d)->(%d,%d) plan=%zu steps, %u seeds: broken=%d"
                        " (expect 0) handoffs=%d leading=%d stopped=%d (expect <= %d%%) early=%d"
                        " late=%d re-clicks=%d repeats=%d (expect 0,0,0,0) lead %d..%d tiles"
                        " ticks=%d\n",
                        pace, start.x, start.y, goal.x, goal.y, plan.steps.size(), kStrideSeeds,
                        broken, tally.handoffs, tally.leading, tally.stopped, kMaxFullStopPercent,
                        tally.early, tally.late, tally.reclicks, tally.repeats,
                        tally.leading > 0 ? tally.nearest : 0, tally.farthest, ticks);
            std::size_t failures = broken == 0 ? 0u : 1u;
            failures += tally.leading > 0 ? 0u : 1u;
            failures += tally.stopped * 100 <= kMaxFullStopPercent * tally.handoffs ? 0u : 1u;
            failures += (tally.early == 0 && tally.late == 0) ? 0u : 1u;
            failures += (tally.reclicks == 0 && tally.repeats == 0) ? 0u : 1u;
            return failures;
        }

        // Whether every Transition the first plan announced found the player
        // within kApproachChebyshev of the walk clicked straight before it,
        // or, clicked from range (that walk not its approach step), within
        // that walk's lead at a run.
        bool isEveryCrossingReached(const ExecHarness &h, int &ioCrossings)
        {
            std::size_t hop = 0;
            bool hasHop = false;
            exec::WwTile approach{};
            std::int32_t approachStep = -1;
            for (const StepRecord &rec : h.steps)
            {
                if (rec.plan != 0)
                {
                    break;
                }
                if (!rec.isTransition)
                {
                    approach = h.hops[hop].target;
                    approachStep = h.hops[hop].stepIndex;
                    hasHop = true;
                    ++hop;
                    continue;
                }
                ++ioCrossings;
                const bool isRanged = approachStep != rec.stepIndex - 1;
                const std::int32_t reach =
                    isRanged ? kLeadMaxTiles + kRunTilesPerTick : kApproachChebyshev;
                if (!hasHop || tileChebyshev(rec.at, approach) > reach)
                {
                    return false;
                }
            }
            return true;
        }

        // Test 4ab (crossing): walked and run up to a crossing, the walk
        // before it still arrives on its approach tile before the loc is
        // clicked (or within its lead of the tile the loc is clicked from
        // range at), on every seed, while the hops before that lead; and the
        // run still ends exactly on the goal.
        std::size_t testLeadStopsAtCrossing(ExecContext &ctx, int tilesPerTick, const char *pace)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickWalkToCrossing(ctx, start, goal, plan))
            {
                std::printf("  exec:   lead-crossing test skipped (no long walk to a crossing)\n");
                return 0;
            }
            int broken = 0;
            int crossings = 0;
            int skips = 0;
            LeadTally tally{ 0, 0, 0, 0, 0, 0, 0, std::numeric_limits<std::int32_t>::max(), 0 };
            const exec::WwTile goalTile{ goal.x, goal.y, goal.plane };
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  start.x, start.y, start.plane);
                harness.landingRecords = ctx.reader.transitions();
                harness.tilesPerTick = tilesPerTick;
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                const bool isKept = status == exec::WwStatus::Arrived
                                 && isSameTile(harness.position, goalTile)
                                 && harness.replanStartedEvents == 0
                                 && hopsFollowPlan(harness, plan)
                                 && keepsEveryCrossing(harness, plan, skips)
                                 && isEveryCrossingReached(harness, crossings)
                                 && harness.unexpectedActions == 0;
                broken += isKept ? 0 : 1;
                tallyLeads(harness, plan, tally);
            }
            std::printf("  exec:   lead-crossing %s (%d,%d)->(%d,%d) plan=%zu steps: broken=%d of %u"
                        " (expect 0) crossings reached=%d (expect > 0) walk handoffs=%d leading=%d"
                        " early=%d late=%d (expect 0,0)\n",
                        pace, start.x, start.y, goal.x, goal.y, plan.steps.size(), broken,
                        kStrideSeeds, crossings, tally.handoffs, tally.leading, tally.early,
                        tally.late);
            std::size_t failures = broken == 0 ? 0u : 1u;
            failures += crossings > 0 ? 0u : 1u;
            failures += (tally.early == 0 && tally.late == 0) ? 0u : 1u;
            return failures;
        }

        // The approach step of the first Transition of `plan` (the Walk
        // straight before it), or plan.steps.size() when there is none.
        std::size_t firstApproachStep(const runtime::Plan &plan)
        {
            for (std::size_t t = 1; t < plan.steps.size(); ++t)
            {
                if (plan.steps[t].kind == runtime::StepKind::Transition)
                {
                    return t - 1;
                }
            }
            return plan.steps.size();
        }

        // Test 4ac: run up to a crossing over a long walk, the loc is clicked
        // from range on every seed (from off the approach tile, no walk
        // clicked onto that tile first, so the game walks the rest; the stop
        // may fall between two planned targets), never walked right up to,
        // and every run still ends exactly on the goal.
        std::size_t testRangeClick(ExecContext &ctx)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickWalkToCrossing(ctx, start, goal, plan))
            {
                std::printf("  exec:   range-click test skipped (no long walk to a crossing)\n");
                return 0;
            }
            const exec::WwTile approach = stepTile(plan.steps[firstApproachStep(plan)]);
            const exec::WwTile goalTile{ goal.x, goal.y, goal.plane };
            int broken = 0;
            int ranged = 0;
            int walkedUp = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  start.x, start.y, start.plane);
                harness.landingRecords = ctx.reader.transitions();
                harness.tilesPerTick = kRunTilesPerTick;
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                const bool isKept = status == exec::WwStatus::Arrived
                                 && isSameTile(harness.position, goalTile)
                                 && harness.replanStartedEvents == 0
                                 && harness.unexpectedActions == 0
                                 && !harness.interactFroms.empty();
                broken += isKept ? 0 : 1;
                if (!isKept)
                {
                    continue;
                }
                const bool isFar =
                    tileChebyshev(harness.interactFroms[0], approach) > kApproachChebyshev;
                const bool isWalkedOn = isSameTile(harness.interactWalkTargets[0], approach);
                ranged += (isFar && !isWalkedOn) ? 1 : 0;
                walkedUp += (!isFar && isWalkedOn) ? 1 : 0;
            }
            std::printf("  exec:   range-click (%d,%d)->(%d,%d) plan=%zu steps: broken=%d of %u"
                        " (expect 0) from-range=%d walked-up=%d (expect %u, 0)\n",
                        start.x, start.y, goal.x, goal.y, plan.steps.size(), broken,
                        kStrideSeeds, ranged, walkedUp, kStrideSeeds);
            std::size_t failures = broken == 0 ? 0u : 1u;
            failures += (ranged == static_cast<int>(kStrideSeeds) && walkedUp == 0) ? 0u : 1u;
            return failures;
        }

        // Test 4ad: a click from range the game drops (the harness click does
        // nothing and ends the walk, so the player stands short of the loc)
        // makes the executor walk the rest onto the approach tile and click
        // once more from there; the run still ends exactly on the goal. Seeds
        // that walk right up to the loc are passed over. With
        // `hasStaleDialog` an option list is up from the start and stays up:
        // a dialog already open at the click is not the click taking, so the
        // dropped click must fall back the same way.
        std::size_t testRangeClickFallback(ExecContext &ctx, bool hasStaleDialog)
        {
            const char *label = hasStaleDialog ? "range-fallback stale-dialog" : "range-fallback";
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            const bool isPicked = pickWalkToCrossing(ctx, start, goal, plan);
            const std::size_t approachStep = isPicked ? firstApproachStep(plan) : 0;
            const auto isTransition = [](const runtime::Step &step)
            {
                return step.kind == runtime::StepKind::Transition;
            };
            if (!isPicked || std::count_if(plan.steps.begin(), plan.steps.end(), isTransition) != 1)
            {
                std::printf("  exec:   %s test skipped (no walk to one crossing)\n", label);
                return 0;
            }
            const format::TransitionRecord &tx =
                ctx.reader.transitions()[plan.steps[approachStep + 1].transitionIndex];
            const exec::WwTile approach = stepTile(plan.steps[approachStep]);
            const exec::WwTile goalTile{ goal.x, goal.y, goal.plane };
            int ranged = 0;
            int fellBack = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  start.x, start.y, start.plane);
                harness.tilesPerTick = kRunTilesPerTick;
                harness.transitionDest = exec::WwTile{ tx.destX, tx.destY,
                                                       static_cast<std::int32_t>(tx.destPlane) };
                harness.droppedInteracts = 1;
                harness.isStaleOptionListOpen = hasStaleDialog;
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                const auto &froms = harness.interactFroms;
                if (froms.empty() || tileChebyshev(froms[0], approach) <= kApproachChebyshev)
                {
                    continue;
                }
                ++ranged;
                const bool isFellBack = status == exec::WwStatus::Arrived
                    && isSameTile(harness.position, goalTile) && froms.size() == 2
                    && tileChebyshev(froms[1], approach) <= kApproachChebyshev
                    && isSameTile(harness.interactWalkTargets[1], approach)
                    && harness.replanStartedEvents == 0 && harness.unexpectedActions == 0;
                fellBack += isFellBack ? 1 : 0;
            }
            std::printf("  exec:   %s (%d,%d)->(%d,%d): from-range=%d (expect > 0)"
                        " fell-back=%d (expect %d)\n",
                        label, start.x, start.y, goal.x, goal.y, ranged, fellBack, ranged);
            return (ranged > 0 && fellBack == ranged) ? 0u : 1u;
        }

        // Test 4ae: a click from range that walks the player in at walking
        // pace (a tile a tick, the slowest the game walks them) is watched
        // until they land: no walk clicked onto the approach tile and no
        // second click on the loc, however far from it the click was made.
        std::size_t testRangeClickWalkIn(ExecContext &ctx)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            const bool isPicked = pickWalkToCrossing(ctx, start, goal, plan);
            const std::size_t approachStep = isPicked ? firstApproachStep(plan) : 0;
            if (!isPicked || approachStep + 1 >= plan.steps.size())
            {
                std::printf("  exec:   range-walk-in test skipped (no walk to a crossing)\n");
                return 0;
            }
            const format::TransitionRecord &tx =
                ctx.reader.transitions()[plan.steps[approachStep + 1].transitionIndex];
            const exec::WwTile approach = stepTile(plan.steps[approachStep]);
            const exec::WwTile goalTile{ goal.x, goal.y, goal.plane };
            int ranged = 0;
            int walkedIn = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  start.x, start.y, start.plane);
                harness.tilesPerTick = kWalkTilesPerTick;
                harness.transitionDest = exec::WwTile{ tx.destX, tx.destY,
                                                       static_cast<std::int32_t>(tx.destPlane) };
                harness.isInteractWalkingUp = true;
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                const auto &froms = harness.interactFroms;
                if (froms.empty() || tileChebyshev(froms[0], approach) <= kApproachChebyshev)
                {
                    continue;
                }
                ++ranged;
                const bool isWalkedIn = status == exec::WwStatus::Arrived
                    && isSameTile(harness.position, goalTile) && froms.size() == 1
                    && harness.replanStartedEvents == 0 && harness.unexpectedActions == 0;
                walkedIn += isWalkedIn ? 1 : 0;
            }
            std::printf("  exec:   range-walk-in (%d,%d)->(%d,%d): from-range=%d (expect > 0)"
                        " one-click=%d (expect %d)\n",
                        start.x, start.y, goal.x, goal.y, ranged, walkedIn, ranged);
            return (ranged > 0 && walkedIn == ranged) ? 0u : 1u;
        }

        // The local loc nearest `centre` (within kTownTxRadius) that climbs
        // from the ground floor to the first, its index in `outIndex`.
        bool pickTownStairs(const ExecContext &ctx, runtime::TilePoint centre, std::size_t &outIndex)
        {
            constexpr std::int32_t kTownTxRadius = 24;
            const auto txs = ctx.reader.transitions();
            std::int32_t best = kTownTxRadius + 1;
            for (std::size_t i = 0; i < txs.size(); ++i)
            {
                const format::TransitionRecord &tx = txs[i];
                const bool isLocalClimb = (tx.flags & format::kTransitionFlagGlobalOrigin) == 0
                    && tx.kind == 0 && tx.originPlane == 0 && tx.destPlane == 1;
                const std::int32_t d =
                    std::max(std::abs(tx.originX - centre.x), std::abs(tx.originY - centre.y));
                if (isLocalClimb && d < best)
                {
                    best = d;
                    outIndex = i;
                }
            }
            return best <= kTownTxRadius;
        }

        // Path cost of the least-cost walk between two tiles on one plane,
        // or nullopt when there is none.
        std::optional<float> walkCost(runtime::TileSearch &search, const exec::WwTile &a,
                                      const exec::WwTile &b)
        {
            runtime::TilePath path;
            if (a.plane != b.plane
                || !search.findPath(a.x, a.y, b.x, b.y, a.plane, runtime::TileSearch::kAnyArea, path))
            {
                return std::nullopt;
            }
            return path.cost;
        }

        // A tile the executor walked the player to on the first hop of a
        // run, the planned stretch it lies on, and what walking through it
        // costs over walking that stretch: a stop it then clicks a loc from
        // range at (findRangeStop), or a tile part-way along a step where the
        // hop's leg ran out.
        struct HopStop
        {
            exec::WwTile at;
            exec::WwTile lineFrom;
            exec::WwTile lineTo;
            float        detour;
        };

        enum class HopStopKind
        {
            RangeStop,
            PartWay,
        };

        // What walking through `stop` costs over the planned stretch it lies
        // on: from the start to the first target, or between consecutive
        // targets up to step t - 1. A tile on more than one is measured on
        // the one it costs least on, as the run does not say which it was
        // taken from. Infinite when there is no walk through it at all.
        HopStop measureHopStop(runtime::TileSearch &search, const runtime::Plan &plan,
                               const exec::WwTile &start, std::size_t t, const exec::WwTile &stop)
        {
            HopStop best{ stop, start, start, std::numeric_limits<float>::infinity() };
            for (std::size_t j = 0; j < t; ++j)
            {
                const exec::WwTile a = j == 0 ? start : stepTile(plan.steps[j - 1]);
                const exec::WwTile b = stepTile(plan.steps[j]);
                if (!isSameTile(stop, b) && !isOnLineTo(a, b, stop))
                {
                    continue;
                }
                const std::optional<float> toStop = walkCost(search, a, stop);
                const std::optional<float> onFromStop = walkCost(search, stop, b);
                const std::optional<float> direct = walkCost(search, a, b);
                const float detour = (toStop && onFromStop && direct)
                    ? *toStop + *onFromStop - *direct
                    : std::numeric_limits<float>::infinity();
                if (detour < best.detour || isSameTile(best.lineFrom, best.lineTo))
                {
                    best = HopStop{ stop, a, b, detour };
                }
            }
            return best;
        }

        // The tile the first hop of the run from `start` (over `plan`, whose
        // first local loc is step t) walked to, when it is one the executor
        // chose between planned targets: a range stop, when the loc was
        // clicked straight after that hop and the hop's interaction hint is
        // the plain path to the loc (a part-way hop adds the rest of its
        // step to it); else a part-way tile. Only the first hop is looked at:
        // it is clicked from `start` itself, against the plan built here,
        // which a later hop may have left behind on a re-plan.
        std::optional<std::pair<HopStopKind, HopStop>>
        firstHopStop(runtime::TileSearch &search, const ExecHarness &h, const runtime::Plan &plan,
                     const exec::WwTile &start, std::size_t t)
        {
            if (h.hops.empty() || h.steps.empty() || !h.hops[0].isClicked || h.hops[0].plan != 0
                || !isSameTile(h.hops[0].from, start))
            {
                return std::nullopt;
            }
            const HopRecord &hop = h.hops[0];
            const std::size_t i = static_cast<std::size_t>(hop.stepIndex);
            if (i >= t || isSameTile(hop.target, stepTile(plan.steps[i])))
            {
                return std::nullopt;  // past the loc, or the whole step
            }
            const std::int32_t plainHint = 1 + planTilesBetween(plan, i, t - 1);
            const bool isClickedNext = h.steps.size() >= 2 && h.steps[1].isTransition
                && h.steps[1].plan == 0 && static_cast<std::size_t>(h.steps[1].stepIndex) == t
                && !h.interactWalkTargets.empty() && isSameTile(h.interactWalkTargets[0], hop.target);
            const bool isRangeStop = isClickedNext && hop.hint == plainHint;
            const bool isPartWay = hop.hint > plainHint;
            if (!isRangeStop && !isPartWay)
            {
                return std::nullopt;
            }
            return std::pair{ isRangeStop ? HopStopKind::RangeStop : HopStopKind::PartWay,
                              measureHopStop(search, plan, start, t, hop.target) };
        }

        // Whether the run's first local loc (step t of the first plan) was
        // clicked from off its approach tile, from any hop.
        bool isClickedFromRangeAtAll(const ExecHarness &h, const runtime::Plan &plan, std::size_t t)
        {
            return h.replanStartedEvents == 0 && !h.interactFroms.empty()
                && tileChebyshev(h.interactFroms[0], stepTile(plan.steps[t - 1])) > kApproachChebyshev;
        }

        // Keeps the worst measure of each distinct tile in `ioSeen`.
        void keepWorst(std::vector<HopStop> &ioSeen, const HopStop &stop)
        {
            const auto known = std::find_if(ioSeen.begin(), ioSeen.end(),
                [&](const HopStop &s) { return isSameTile(s.at, stop.at); });
            if (known == ioSeen.end())
            {
                ioSeen.push_back(stop);
            }
            else if (stop.detour > known->detour)
            {
                *known = stop;
            }
        }

        // Tiles of `seen` whose detour passes kStopDetourMax, printed, and
        // their detours summed into ioWalkBack. A tile beside the planned
        // line is walked to, and on from, within a step or so of the
        // straight walk each way: a diagonal each, 2 * sqrt(2) in all. A
        // tile across a wall costs the walk round it, several tiles more.
        int countAcrossWall(const std::vector<HopStop> &seen, const char *label, const char *town,
                            std::size_t txIndex, float &ioWalkBack)
        {
            constexpr float kStopDetourMax = 3.0f;
            int across = 0;
            for (const HopStop &s : seen)
            {
                if (s.detour > kStopDetourMax)
                {
                    ++across;
                    ioWalkBack += s.detour;
                    std::printf("  exec:   %s %s tx%zu (%d,%d) on (%d,%d)->(%d,%d) detour=%.1f"
                                " (across a wall)\n",
                                label, town, txIndex, s.at.x, s.at.y, s.lineFrom.x, s.lineFrom.y,
                                s.lineTo.x, s.lineTo.y, static_cast<double>(s.detour));
                }
            }
            return across;
        }

        // Test 4aj: a click from range never stops on a tile across a wall
        // from the planned path. For the ground-floor stairs of a set of
        // towns, the executor is run up them from every other standable tile
        // on rings around them whose plan walks to a local loc (the stairs,
        // or a door on the way), over a few seeds (the range and leg are
        // drawn per seed). Every distinct tile its first hop walks to between
        // planned targets (firstHopStop) is measured by the least-cost walk
        // through it: from the planned target before it (or the start, on
        // the first stretch) to the tile and on to the target after it,
        // against the walk between those two. A tile on the path, or beside
        // it on its line (a corner clipped), costs at most kStopDetourMax
        // more; one across a wall costs the walk round the wall and back.
        // Range stops and part-way tiles (a hop's leg run out between two
        // targets, partWayAlong) are both held to that.
        // So that the test cannot pass by measuring nothing, it also needs
        // kMinStops distinct range stops in all, and some in kMinStopTowns
        // towns, and kMinPartWays distinct part-way tiles: on the 2026-10-22
        // artifact it finds 1249 stops in 13 towns and 358 part-way tiles,
        // so the floors leave room for a planner or data change to move a
        // fifth of them, or three towns, without a false failure.
        std::size_t testRangeStopWalls(ExecContext &ctx)
        {
            constexpr std::uint32_t kStopSeeds = 8;
            constexpr std::int32_t  kRings[] = { 10, 14, 18 };
            constexpr int           kMinStops = 1000;
            constexpr int           kMinStopTowns = 10;
            constexpr int           kMinPartWays = 280;
            struct Town
            {
                const char        *name;
                runtime::TilePoint centre;
            };
            const Town towns[] = {
                { "lumbridge-castle", { 3215, 3218 } }, { "varrock", { 3212, 3428 } },
                { "falador", { 2965, 3380 } },          { "draynor", { 3093, 3244 } },
                { "al-kharid", { 3293, 3174 } },        { "edgeville", { 3094, 3493 } },
                { "port-sarim", { 3023, 3208 } },       { "rimmington", { 2957, 3214 } },
                { "catherby", { 2813, 3447 } },         { "seers-village", { 2725, 3485 } },
                { "east-ardougne", { 2662, 3305 } },    { "burthorpe", { 2899, 3544 } },
                { "taverley", { 2895, 3443 } },         { "yanille", { 2606, 3093 } },
                { "canifis", { 3494, 3483 } },
            };
            runtime::TileSearch search(ctx.view);
            int towned = 0;
            int stopTowns = 0;
            int runs = 0;
            int rangeRuns = 0;
            int stops = 0;
            int stopsAcross = 0;
            float stopWalkBack = 0.0f;
            int parts = 0;
            int partsAcross = 0;
            float partWalkBack = 0.0f;
            for (const Town &town : towns)
            {
                std::size_t index = 0;
                if (!pickTownStairs(ctx, town.centre, index))
                {
                    std::printf("  exec:   range-stop-walls %s: no stairs (skipped)\n", town.name);
                    continue;
                }
                const format::TransitionRecord &tx = ctx.reader.transitions()[index];
                const exec::WwGoal goal{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane), 0 };
                int starts = 0;
                std::vector<HopStop> seenStops;
                std::vector<HopStop> seenParts;
                for (const std::int32_t r : kRings)
                {
                    for (std::int32_t i = 0; i < 8 * r; i += 2)
                    {
                        const std::int32_t side = i / (2 * r);
                        const std::int32_t along = i % (2 * r) - r;
                        const std::int32_t dx[] = { along, r, -along, -r };
                        const std::int32_t dy[] = { -r, along, r, -along };
                        const exec::WwTile start{ tx.originX + dx[side], tx.originY + dy[side], 0 };
                        runtime::Plan plan;
                        if (!ctx.view.isStandable(start.x, start.y, 0)
                            || ctx.view.areaAt(start.x, start.y, 0) < 0
                            || !planLikeExecutor(ctx, start, goal, plan))
                        {
                            continue;
                        }
                        const std::size_t t = firstApproachStep(plan) + 1;
                        if (t >= plan.steps.size()
                            || (ctx.reader.transitions()[plan.steps[t].transitionIndex].flags
                                & format::kTransitionFlagGlobalOrigin) != 0)
                        {
                            continue;
                        }
                        ++starts;
                        for (std::uint32_t seed = 1; seed <= kStopSeeds; ++seed)
                        {
                            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                              start.x, start.y, start.plane);
                            harness.landingRecords = ctx.reader.transitions();
                            harness.tilesPerTick = kRunTilesPerTick;
                            runSeeded(ctx, harness, goal, seed);
                            ++runs;
                            rangeRuns += isClickedFromRangeAtAll(harness, plan, t) ? 1 : 0;
                            const auto stop = firstHopStop(search, harness, plan, start, t);
                            if (stop.has_value())
                            {
                                keepWorst(stop->first == HopStopKind::RangeStop ? seenStops : seenParts,
                                          stop->second);
                            }
                        }
                    }
                }
                towned += starts > 0 ? 1 : 0;
                stopTowns += seenStops.empty() ? 0 : 1;
                const int townStops = countAcrossWall(seenStops, "range-stop-walls stop", town.name,
                                                      index, stopWalkBack);
                const int townParts = countAcrossWall(seenParts, "range-stop-walls part-way",
                                                      town.name, index, partWalkBack);
                stops += static_cast<int>(seenStops.size());
                stopsAcross += townStops;
                parts += static_cast<int>(seenParts.size());
                partsAcross += townParts;
                std::printf("  exec:   range-stop-walls %s tx%zu origin (%d,%d): starts=%d stops=%zu"
                            " across-wall=%d part-way=%zu across-wall=%d\n",
                            town.name, index, tx.originX, tx.originY, starts, seenStops.size(),
                            townStops, seenParts.size(), townParts);
            }
            std::printf("  exec:   range-stop-walls: towns=%d with-stops=%d (expect >= %d) runs=%d"
                        " clicked-from-range=%d stops=%d (expect >= %d) across-wall=%d (expect 0)"
                        " walk-back=%.1f; part-way=%d (expect >= %d) across-wall=%d (expect 0)"
                        " walk-back=%.1f\n",
                        towned, stopTowns, kMinStopTowns, runs, rangeRuns, stops, kMinStops,
                        stopsAcross, static_cast<double>(stopWalkBack), parts, kMinPartWays,
                        partsAcross, static_cast<double>(partWalkBack));
            const bool areStopsBeside = stopTowns >= kMinStopTowns && stops >= kMinStops
                && stopsAcross == 0;
            const bool arePartWaysBeside = parts >= kMinPartWays && partsAcross == 0;
            return areStopsBeside && arePartWaysBeside ? 0u : 1u;
        }

        // Test 4ai: the walk-in after a click from range the game drops
        // (#38 L1), with the leg ceiling read from the executor at each walk
        // click. Under a minimap refusing past 8 tiles the ceiling comes down
        // on the walk to the crossing. A click from range is then made only
        // from a stop within the ceiling of the approach tile (planRangeClick),
        // and the walk-in onto it is clicked only within the ceiling of where
        // the player stands (clickFromRange). With `isDisplaced` the dropped
        // click also moves the player back to the start, past any leg from
        // the approach: no walk-in is clicked, and the run re-plans from there.
        std::size_t testLegRangeFallback(ExecContext &ctx, bool isDisplaced)
        {
            const char *label = isDisplaced ? "displaced" : "reach 8";
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            const bool isPicked = pickWalkToCrossing(ctx, start, goal, plan);
            const std::size_t approachStep = isPicked ? firstApproachStep(plan) : 0;
            const auto isTransition = [](const runtime::Step &step)
            {
                return step.kind == runtime::StepKind::Transition;
            };
            if (!isPicked || std::count_if(plan.steps.begin(), plan.steps.end(), isTransition) != 1)
            {
                std::printf("  exec:   leg-range %s test skipped (no walk to one crossing)\n", label);
                return 0;
            }
            const format::TransitionRecord &tx =
                ctx.reader.transitions()[plan.steps[approachStep + 1].transitionIndex];
            const exec::WwTile approach = stepTile(plan.steps[approachStep]);
            if (isDisplaced && straightSq(start, approach) <= kMaxLegSq)
            {
                std::printf("  exec:   leg-range %s test skipped (start within a leg of the crossing)\n",
                            label);
                return 0;
            }
            int arrived = 0;
            int overCap = 0;
            int lowered = 0;
            int stopPastCeiling = 0;
            int fallbackClicks = 0;
            int fallbackPastCeiling = 0;
            int fallbackReplans = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  start.x, start.y, start.plane);
                harness.tilesPerTick = kRunTilesPerTick;
                harness.transitionDest = exec::WwTile{ tx.destX, tx.destY,
                                                       static_cast<std::int32_t>(tx.destPlane) };
                harness.droppedInteracts = 1;
                harness.refuseBeyondTiles = isDisplaced ? 0 : 8;
                harness.isDisplacedOnDroppedInteract = isDisplaced;
                harness.displaceTo = start;
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                arrived += status == exec::WwStatus::Arrived ? 1 : 0;
                overCap += harness.farthestClickSq > kMaxLegSq ? 1 : 0;
                const std::vector<runtime::Plan> plans = rebuildPlans(ctx, harness, plan, goal);
                for (std::size_t c = 0; c < harness.interactFroms.size(); ++c)
                {
                    // The approach of the crossing this click was for, in the
                    // plan the executor was following.
                    const auto [gen, crossing] = harness.interactPlanSteps[c];
                    const bool isKnown = gen >= 0 && static_cast<std::size_t>(gen) < plans.size()
                        && crossing >= 1
                        && static_cast<std::size_t>(crossing) < plans[static_cast<std::size_t>(gen)].steps.size();
                    if (!isKnown)
                    {
                        continue;
                    }
                    const exec::WwTile txApproach = stepTile(
                        plans[static_cast<std::size_t>(gen)].steps[static_cast<std::size_t>(crossing) - 1]);
                    if (tileChebyshev(harness.interactFroms[c], txApproach) <= kApproachChebyshev)
                    {
                        continue;  // clicked at the loc, not from range
                    }
                    // The stop is the last walk click, or, for a click from
                    // range made where the player stands, a planned tile
                    // within kArrivalChebyshev of it: a tile apart either way.
                    const std::int32_t ceiling = harness.interactCeilings[c];
                    lowered += ceiling < kMaxLegTiles ? 1 : 0;
                    const exec::WwTile &stop = harness.interactWalkTargets[c];
                    const std::int64_t dx =
                        std::max<std::int64_t>(std::abs(stop.x - txApproach.x) - kApproachChebyshev, 0);
                    const std::int64_t dy =
                        std::max<std::int64_t>(std::abs(stop.y - txApproach.y) - kApproachChebyshev, 0);
                    stopPastCeiling += dx * dx + dy * dy > std::int64_t{ ceiling } * ceiling ? 1 : 0;
                }
                fallbackClicks += harness.fallbackClicks;
                fallbackPastCeiling += harness.fallbackPastCeiling;
                fallbackReplans += harness.fallbackReplans;
            }
            std::printf("  exec:   leg-range %s: arrived=%d (expect %u) over-cap=%d stops-past-ceiling=%d"
                        " walk-ins-past-ceiling=%d (expect 0, 0, 0) from range under a lowered ceiling=%d"
                        " walk-ins=%d re-plans=%d\n",
                        label, arrived, kStrideSeeds, overCap, stopPastCeiling, fallbackPastCeiling,
                        lowered, fallbackClicks, fallbackReplans);
            std::size_t failures = arrived == static_cast<int>(kStrideSeeds) ? 0u : 1u;
            failures += (overCap == 0 && stopPastCeiling == 0 && fallbackPastCeiling == 0) ? 0u : 1u;
            // Each variant must have met what it is about: clicks from range
            // under a lowered ceiling, or walk-ins refused by the move.
            failures += (isDisplaced ? fallbackReplans > 0 : lowered > 0) ? 0u : 1u;
            return failures;
        }

        // Test 4ak: the walk-in after a dropped click from range is a walk
        // click like any other, and a minimap may refuse it: here it refuses
        // the walk-in and every re-click of it. That is a walk that went
        // nowhere, not a crossing that failed: the run must lower the leg
        // ceiling and re-plan, as for any refused hop, and arrive, instead
        // of failing on the crossing it never got to click from the approach.
        std::size_t testWalkInRefused(ExecContext &ctx)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            const bool isPicked = pickWalkToCrossing(ctx, start, goal, plan);
            const std::size_t approachStep = isPicked ? firstApproachStep(plan) : 0;
            if (!isPicked || approachStep + 1 >= plan.steps.size())
            {
                std::printf("  exec:   walk-in-refused test skipped (no walk to one crossing)\n");
                return 0;
            }
            const format::TransitionRecord &tx =
                ctx.reader.transitions()[plan.steps[approachStep + 1].transitionIndex];
            int arrived = 0;
            int refusedRuns = 0;
            int crossingFailures = 0;
            int replansAfter = 0;
            for (std::uint32_t seed = 1; seed <= kStrideSeeds; ++seed)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  start.x, start.y, start.plane);
                harness.tilesPerTick = kRunTilesPerTick;
                harness.transitionDest = exec::WwTile{ tx.destX, tx.destY,
                                                       static_cast<std::int32_t>(tx.destPlane) };
                harness.droppedInteracts = 1;
                harness.isWalkInRefused = true;
                const exec::WwStatus status = runSeeded(ctx, harness, goal, seed);
                arrived += status == exec::WwStatus::Arrived ? 1 : 0;
                refusedRuns += harness.refusedWalkIns > 0 ? 1 : 0;
                crossingFailures += harness.failedTransitionIndex >= 0 ? 1 : 0;
                replansAfter += harness.refusedWalkIns > 0 && harness.replanStartedEvents > 0 ? 1 : 0;
            }
            std::printf("  exec:   walk-in-refused: arrived=%d (expect %u) runs with a refused walk-in=%d"
                        " (expect > 0) re-planned=%d (expect the same) failed on the crossing=%d"
                        " (expect 0)\n",
                        arrived, kStrideSeeds, refusedRuns, replansAfter,
                        crossingFailures);
            std::size_t failures = arrived == static_cast<int>(kStrideSeeds) ? 0u : 1u;
            failures += refusedRuns > 0 && replansAfter == refusedRuns ? 0u : 1u;
            failures += crossingFailures == 0 ? 0u : 1u;
            return failures;
        }

        // Test 4c: in combat at the first plan, out of it after the first hop.
        // The walk-only goal needs no teleport, but the flip back out of combat
        // must still re-plan once, since that is the moment teleports come
        // back into consideration (V1 interrupted its walk the same way). The
        // walk is the long one, past the longest stride: a walk one hop can
        // cover arrives before the flip is ever looked at.
        std::size_t testCombatEndReplan(ExecContext &ctx)
        {
            exec::WwTile start{};
            exec::WwGoal goal{};
            runtime::Plan plan;
            if (!pickLongWalk(ctx, start, goal, plan))
            {
                std::printf("  exec:   combat test skipped (no long walk-only route)\n");
                return 0;
            }
            if (!runtime::isTeleportAllowed(ctx.reader, start.x, start.y, start.plane))
            {
                std::printf("  exec:   combat test skipped (start tile is not teleport-allowed)\n");
                return 0;
            }

            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              start.x, start.y, start.plane);
            harness.inCombatReadsLeft = 1;
            const exec::WwStatus status = runSeeded(ctx, harness, goal, 1);

            std::printf("  exec:   combat-end status=%d (expect 0=Arrived) replans=%d (expect 1)"
                        " combat-reads=%d (expect >= 2)\n",
                        static_cast<int>(status), harness.replanStartedEvents,
                        harness.combatReads);
            printCallPattern("combat ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.replanStartedEvents == 1 ? 0u : 1u;
            failures += harness.combatReads >= 2 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 5: drive the same walk-only goal as Test 2 through the public C
        // ABI (ww_executor_run) instead of constructing the C++ Executor
        // directly. Validates that the artifact / pool handles, the WwCallbacks
        // wire-shape, and the FFI entry all round-trip cleanly.
        std::size_t testFfiExecutorRun(ExecContext &ctx, ww_artifact *cArt, ww_context_pool *cPool)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateInstantWalk,
                                              ctx.node.centroidX, ctx.node.centroidY, ctx.plane);
            WwCallbacks cb = kCallbackPrototype;
            cb.user = &harness;

            const WwGoal goal{ ctx.farthest.x, ctx.farthest.y, ctx.plane, 0 };
            const std::int32_t status = ww_executor_run(cArt, cPool, goal, &cb);

            std::printf("  exec:   ffi status=%d (expect 0=Arrived) lastEvent=%d (expect %d)\n",
                        static_cast<int>(status), static_cast<int>(harness.lastEventKind),
                        static_cast<int>(exec::WwEventKind::Arrived));
            printCallPattern("ffi ", harness);
            std::size_t failures = (status == WW_STATUS_ARRIVED
                                    && harness.lastEventKind == exec::WwEventKind::Arrived)
                                       ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            printLanding("ffi", harness, ctx.farthest, ctx.plane);
            return failures;
        }

        // Test 6: drive ww_query (the C ABI query entry) for the same walk-only
        // plan as Test 2 and compare the returned WwPath byte-for-byte to a
        // direct in-process assembler.assemble call. Validates the FFI surface
        // (handles, capability-snapshot wire shape, malloc'd steps buffer,
        // ww_path_free lifecycle) and that the memcpy across the boundary
        // preserves the runtime::Step layout.
        std::size_t testFfiQuery(ExecContext &ctx, ww_artifact *cArt, ww_context_pool *cPool)
        {
            runtime::AreaSearch    refAreaSearch(ctx.reader);
            runtime::TileSearch    refTileSearch(ctx.view);
            runtime::PathAssembler refAssembler(ctx.reader, ctx.view, refAreaSearch, refTileSearch);
            runtime::Plan refPlan;
            const bool refOk = refAssembler.assemble(ctx.node.centroidX, ctx.node.centroidY,
                                                     ctx.plane, ctx.farthest.x, ctx.farthest.y,
                                                     ctx.plane, refPlan);

            const WwTile queryStart{ ctx.node.centroidX, ctx.node.centroidY, ctx.plane };
            const WwGoal queryGoal{ ctx.farthest.x, ctx.farthest.y, ctx.plane, 0 };
            WwPath ffiPath{};
            const ww_result queryStatus = ww_query(cArt, cPool, queryStart, queryGoal,
                                                   nullptr, &ffiPath);

            const bool stepsMatch = (refOk && queryStatus == WW_OK
                                  && ffiPath.stepCount == refPlan.steps.size()
                                  && (ffiPath.stepCount == 0
                                      || std::memcmp(ffiPath.steps, refPlan.steps.data(),
                                                     ffiPath.stepCount * sizeof(WwStep)) == 0));
            const bool costMatch = (refOk && queryStatus == WW_OK
                                  && ffiPath.cost == refPlan.cost);
            std::printf("  exec:   ffi query status=%d (expect 0=OK) steps=%zu (ref=%zu match=%d)"
                        " cost=%.1f (ref=%.1f match=%d)\n",
                        static_cast<int>(queryStatus), ffiPath.stepCount, refPlan.steps.size(),
                        stepsMatch ? 1 : 0, static_cast<double>(ffiPath.cost),
                        static_cast<double>(refPlan.cost), costMatch ? 1 : 0);

            ww_path_free(&ffiPath);
            std::printf("  exec:   ffi query post-free steps=%p stepCount=%zu cost=%.1f\n",
                        static_cast<void *>(ffiPath.steps), ffiPath.stepCount,
                        static_cast<double>(ffiPath.cost));
            return (queryStatus == WW_OK && stepsMatch && costMatch) ? 0u : 1u;
        }

        // Tests 5 and 6 share the C ABI handles, so they are opened, used and
        // closed here rather than by either test.
        std::size_t testFfi(ExecContext &ctx, const char *artifactPath)
        {
            if (artifactPath == nullptr)
            {
                std::printf("  exec:   ffi test skipped (no artifact path)\n");
                return 0;
            }
            ww_artifact *cArt = ww_artifact_open(artifactPath);
            if (cArt == nullptr)
            {
                std::printf("  exec:   ffi ww_artifact_open failed: %s\n", ww_last_error());
                return 1;
            }
            ww_context_pool *cPool = ww_context_pool_create(cArt, 1);
            if (cPool == nullptr)
            {
                std::printf("  exec:   ffi ww_context_pool_create failed: %s\n", ww_last_error());
                ww_artifact_close(cArt);
                return 1;
            }
            std::size_t failures = testFfiExecutorRun(ctx, cArt, cPool);
            failures += testFfiQuery(ctx, cArt, cPool);
            ww_context_pool_destroy(cPool);
            ww_artifact_close(cArt);
            return failures;
        }

        // A loc whose click opens a menu that a component click then picks
        // from, gated on varbits alone (the harness answers those): a canoe
        // station, a wilderness obelisk.
        bool isMenuTransport(const format::ArtifactReader &reader,
                             const format::TransitionRecord &tx)
        {
            const auto chain = reader.chainSteps();
            const auto reqs = reader.requirements();
            const std::size_t end = static_cast<std::size_t>(tx.chainStart) + tx.chainCount;
            if (tx.chainCount < 2 || end > chain.size() || !runtime::isLongLocalHop(tx)
                || chain[tx.chainStart].kind
                       != static_cast<std::uint8_t>(data::ChainStepKind::WaitInterface)
                || chain[tx.chainStart + 1].kind != static_cast<std::uint8_t>(kClickKind)
                || chain[tx.chainStart + 1].a != kComponentAction)
            {
                return false;
            }
            for (std::size_t r = tx.requirementStart; r < tx.requirementStart + tx.requirementCount;
                 ++r)
            {
                const auto kind = static_cast<data::RequirementKind>(reqs[r].kind);
                if (kind != data::RequirementKind::Varbit
                    && kind != data::RequirementKind::VarbitAtLeast)
                {
                    return false;
                }
            }
            return true;
        }

        // The menu transport that carries the player farthest, so that no walk
        // is the cheaper way, started from beside its loc.
        bool pickMenuTransport(ExecContext &ctx, CrossAreaPick &outPick)
        {
            const auto edges = ctx.reader.areaEdges();
            std::int32_t farthest = 0;
            for (std::size_t i = 0; i < edges.size(); ++i)
            {
                const format::TransitionRecord &tx =
                    ctx.reader.transitions()[edges[i].transitionIndex];
                const std::int32_t plane = static_cast<std::int32_t>(tx.originPlane);
                const auto isInArea = [&](std::int32_t x, std::int32_t y)
                {
                    return ctx.view.isStandable(x, y, plane)
                        && ctx.view.areaAt(x, y, plane) == edges[i].fromArea;
                };
                runtime::TilePoint start{};
                if (!isMenuTransport(ctx.reader, tx) || runtime::transitionHop(tx) <= farthest
                    || !runtime::findNearestTile(tx.originX, tx.originY,
                                                 data::kTransitionApproachRadius, true, isInArea,
                                                 tx.originX, tx.originY, start.x, start.y))
                {
                    continue;
                }
                farthest = runtime::transitionHop(tx);
                outPick = CrossAreaPick{ start, { tx.destX, tx.destY }, plane,
                                         static_cast<std::int32_t>(tx.destPlane), i };
            }
            return farthest > 0;
        }

        // The menu opens delayTicks after the first click that is not dropped.
        struct MenuCase
        {
            const char    *label;
            int            droppedClicks;
            int            delayTicks;
            exec::WwStatus status;
            int            clicks;
        };
        constexpr MenuCase kMenuLostClick{ "lost-click", 1, 2, exec::WwStatus::Arrived, 2 };
        constexpr MenuCase kMenuLate{ "late", 0, 18, exec::WwStatus::Arrived, 1 };
        constexpr MenuCase kMenuDead{ "dead", std::numeric_limits<int>::max(), 0,
                                      exec::WwStatus::Failed, 2 };
        constexpr int kMenuMaxTicks = 60;

        // Test 6b: a click on a menu transport that the game drops is made
        // once more and the run arrives; a menu that only opens late gets no
        // second click; and one that never opens fails after two. The old
        // executor failed the run on the first lost click.
        std::size_t testMenuTransport(ExecContext &ctx, const MenuCase &c)
        {
            CrossAreaPick pick{};
            if (!pickMenuTransport(ctx, pick))
            {
                std::printf("  exec:   menu %s test skipped (no menu transport)\n", c.label);
                return 0;
            }
            const std::uint32_t txIndex = ctx.reader.areaEdges()[pick.edgeIndex].transitionIndex;
            const format::TransitionRecord &tx = ctx.reader.transitions()[txIndex];
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, pick.start.x,
                                              pick.start.y, pick.startPlane);
            harness.transitionDest   = exec::WwTile{ pick.goal.x, pick.goal.y, pick.goalPlane };
            harness.droppedInteracts = c.droppedClicks;
            harness.menuInterface    = ctx.reader.chainSteps()[tx.chainStart].a;
            harness.menuDelayTicks   = c.delayTicks;
            harness.metRequirements =
                ctx.reader.requirements().subspan(tx.requirementStart, tx.requirementCount);
            const exec::WwStatus status = runSeeded(
                ctx, harness, exec::WwGoal{ pick.goal.x, pick.goal.y, pick.goalPlane, 1 }, 1);

            std::printf("  exec:   menu %s tx%u obj=%d status=%d (expect %d) clicks=%d (expect %d)"
                        " ticks=%d (expect at most %d)\n",
                        c.label, txIndex, tx.objectId, static_cast<int>(status),
                        static_cast<int>(c.status), harness.interactCalls, c.clicks,
                        harness.ticksSlept, kMenuMaxTicks);
            printCallPattern("menu ", harness);
            std::size_t failures = status == c.status ? 0u : 1u;
            failures += harness.interactCalls == c.clicks ? 0u : 1u;
            failures += harness.ticksSlept <= kMenuMaxTicks ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Lumbridge alone and ungated, with the ability-book cast beside the
        // map pick, so the harness's zeroed varbits admit both and the cheaper
        // cast leads.
        const char *const kRefusedTeleportFixture = R"({
          "lodestones": {
            "config": { "open_interface": 1465, "open_component": 34,
                        "select_interface": 1092, "open_wait": 6, "teleport_wait": 18 },
            "destinations": [
              { "name": "Lumbridge", "x": 3233, "y": 3222, "plane": 0, "component": 17,
                "routes": [
                  { "name": "ability book",
                    "requirements": { "varbit": { "id": 50990, "value": 0 } },
                    "chain": [ { "click": [1461, 1, 1, 234] }, { "wait": 18 } ] }
                ] }
            ]
          }
        })";

        // Interfaces of the fixture's two chains: the book cast, and the map
        // opener and pick.
        constexpr std::int32_t kAbilityBook = 1461;
        constexpr std::int32_t kMinimap = 1465;
        constexpr std::int32_t kLodestoneMap = 1092;

        // Varrock's west bank, teleport-allowed and a walk away from Lumbridge;
        // and an instanced Yeti Town tile outside every baked square, where the
        // only way on is a teleport.
        constexpr exec::WwTile kVarrockStart{ 3185, 3436, 0 };
        constexpr exec::WwTile kOffMapStart{ 10338, 1632, 0 };
        constexpr std::int32_t kStartSnapRadius = 5;

        bool writeFixtureFile(const std::filesystem::path &path, const char *text)
        {
            std::ofstream stream(path, std::ios::binary | std::ios::trunc);
            stream << text;
            stream.close();
            return static_cast<bool>(stream);
        }

        // Stage an item_teleports.json fixture in a directory of its own and
        // append it to `reader`; the number of transitions appended.
        std::size_t appendTeleportFixture(format::ArtifactReader &reader, const char *itemTeleports)
        {
            std::random_device entropy;
            char name[48];
            std::snprintf(name, sizeof(name), "wwcli_teleport_fixture_%08x%08x",
                          static_cast<unsigned>(entropy()), static_cast<unsigned>(entropy()));
            const std::filesystem::path dir = std::filesystem::temp_directory_path() / name;
            std::error_code ignored;
            std::filesystem::create_directories(dir, ignored);
            std::size_t appended = 0;
            if (writeFixtureFile(dir / "spell_teleports.json", R"({ "teleports": [] })")
                && writeFixtureFile(dir / "item_teleports.json", itemTeleports))
            {
                appended = runtime::loadGlobalTeleportsInto(reader, dir.string());
            }
            std::filesystem::remove_all(dir, ignored);
            return appended;
        }

        // One refused-teleport run: the chains' clicks on `inert` interfaces do
        // nothing, every other chain click lands on the lodestone.
        struct RefusedTeleportCase
        {
            const char               *label;
            exec::WwTile              start;
            std::vector<std::int32_t> inert;
            exec::WwStatus            wantStatus;
            int                       wantInertClicks;
            std::int32_t              wantFailedOn;
        };

        std::size_t runRefusedTeleport(const format::ArtifactReader &reader,
                                       runtime::ContextPool &pool, const RefusedTeleportCase &c,
                                       const exec::WwTile &landing)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, c.start.x,
                                              c.start.y, c.start.plane);
            harness.transitionDest  = landing;
            harness.inertInterfaces = c.inert;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(reader, pool, cb);
            const exec::WwGoal goal{ landing.x, landing.y, landing.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            // Each of the two records is tried once: the cast, then the map.
            constexpr int kWantTeleports = 2;
            std::printf("  exec:   refused-teleport %s status=%d (expect %d) teleports=%d"
                        " (expect %d) refused-clicks=%d (expect %d) failedOn=tx%d (expect tx%d)\n",
                        c.label, static_cast<int>(status), static_cast<int>(c.wantStatus),
                        harness.teleportEvents, kWantTeleports, harness.inertClicks,
                        c.wantInertClicks, harness.failedTransitionIndex, c.wantFailedOn);
            printCallPattern("refused-teleport ", harness);
            std::size_t failures = status == c.wantStatus ? 0u : 1u;
            failures += harness.teleportEvents == kWantTeleports ? 0u : 1u;
            failures += harness.inertClicks == c.wantInertClicks ? 0u : 1u;
            failures += harness.failedTransitionIndex == c.wantFailedOn ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 7: a global teleport whose chain completes but leaves the player
        // where they stood, as the server does for a pick it refuses (the
        // lodestone map gained a component and the Wendlewick pick landed on a
        // seasonal hub: "This teleport has vanished."). It is ruled out for the
        // rest of the run. With the map beside it the walker takes the map and
        // arrives; with nothing else left it fails on the teleport after one
        // try each, instead of re-planning onto the same refused record until
        // the reroute budget runs out.
        std::size_t testRefusedTeleport(const char *artifactPath)
        {
            if (artifactPath == nullptr)
            {
                std::printf("  exec:   refused-teleport test skipped (no artifact path)\n");
                return 0;
            }
            format::ArtifactReader reader(artifactPath);
            if (appendTeleportFixture(reader, kRefusedTeleportFixture) != 2)
            {
                std::printf("  exec:   refused-teleport fixture did not append a cast + map\n");
                return 1;
            }
            const auto txs = reader.transitions();
            const std::int32_t mapIndex = static_cast<std::int32_t>(txs.size() - 1);
            const format::TransitionRecord &map = txs[txs.size() - 1];
            const exec::WwTile landing{ map.destX, map.destY,
                                        static_cast<std::int32_t>(map.destPlane) };
            runtime::WorldView view(reader);
            const auto standable = [&](std::int32_t x, std::int32_t y)
            {
                return view.isStandable(x, y, kVarrockStart.plane);
            };
            exec::WwTile varrock = kVarrockStart;
            if (view.areaAt(landing.x, landing.y, landing.plane) < 0
                || !runtime::findNearestTile(kVarrockStart.x, kVarrockStart.y, kStartSnapRadius,
                                             true, standable, kVarrockStart.x, kVarrockStart.y,
                                             varrock.x, varrock.y))
            {
                std::printf("  exec:   refused-teleport test skipped (no Lumbridge landing or"
                            " Varrock start)\n");
                return 0;
            }
            runtime::ContextPool pool(reader, 1);
            std::size_t failures = runRefusedTeleport(
                reader, pool,
                { "spare", varrock, { kAbilityBook }, exec::WwStatus::Arrived, 1, -1 }, landing);
            failures += runRefusedTeleport(
                reader, pool,
                { "sole", kOffMapStart, { kAbilityBook, kMinimap, kLodestoneMap },
                  exec::WwStatus::Failed, 3, mapIndex },
                landing);
            return failures;
        }

        // One dead-chain run: the chains' interfaces in `closed` never open, every
        // other chain click lands on the lodestone.
        struct DeadChainCase
        {
            const char               *label;
            exec::WwTile              start;
            std::vector<std::int32_t> closed;
            exec::WwStatus            wantStatus;
            std::int32_t              wantFailedOn;
        };

        std::size_t runDeadChain(const format::ArtifactReader &reader, runtime::ContextPool &pool,
                                 const DeadChainCase &c, const exec::WwTile &landing)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, c.start.x,
                                              c.start.y, c.start.plane);
            harness.transitionDest   = landing;
            harness.closedInterfaces = c.closed;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(reader, pool, cb);
            const exec::WwGoal goal{ landing.x, landing.y, landing.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            // Each of the two records is tried once: the cast, then the map.
            constexpr int kWantTeleports = 2;
            std::printf("  exec:   dead-chain %s status=%d (expect %d) teleports=%d (expect %d)"
                        " failedOn=tx%d (expect tx%d)\n",
                        c.label, static_cast<int>(status), static_cast<int>(c.wantStatus),
                        harness.teleportEvents, kWantTeleports, harness.failedTransitionIndex,
                        c.wantFailedOn);
            printCallPattern("dead-chain ", harness);
            std::size_t failures = status == c.wantStatus ? 0u : 1u;
            failures += harness.teleportEvents == kWantTeleports ? 0u : 1u;
            failures += harness.failedTransitionIndex == c.wantFailedOn ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 7b: a global teleport whose chain fails before the player moves,
        // its dialog never opening (BWU-C6QCWA: the Slayer cape rows clicked
        // inside 720 with nothing to open it, and every re-issue picked the
        // cape again). It is ruled out for the run and the walk re-planned:
        // with the map beside it the walker takes the map and arrives; with
        // nothing else left it fails on the map after one try each.
        std::size_t testDeadChainTeleport(const char *artifactPath)
        {
            if (artifactPath == nullptr)
            {
                std::printf("  exec:   dead-chain test skipped (no artifact path)\n");
                return 0;
            }
            format::ArtifactReader reader(artifactPath);
            if (appendTeleportFixture(reader, kRefusedTeleportFixture) != 2)
            {
                std::printf("  exec:   dead-chain fixture did not append a cast + map\n");
                return 1;
            }
            const auto txs = reader.transitions();
            const std::int32_t mapIndex = static_cast<std::int32_t>(txs.size() - 1);
            const format::TransitionRecord &map = txs[txs.size() - 1];
            const exec::WwTile landing{ map.destX, map.destY,
                                        static_cast<std::int32_t>(map.destPlane) };
            runtime::WorldView view(reader);
            if (view.areaAt(landing.x, landing.y, landing.plane) < 0)
            {
                std::printf("  exec:   dead-chain test skipped (no Lumbridge landing)\n");
                return 0;
            }
            runtime::ContextPool pool(reader, 1);
            std::size_t failures = runDeadChain(
                reader, pool,
                { "spare", kOffMapStart, { kAbilityBook }, exec::WwStatus::Arrived, -1 },
                landing);
            failures += runDeadChain(
                reader, pool,
                { "sole", kOffMapStart, { kAbilityBook, kMinimap }, exec::WwStatus::Failed,
                  mapIndex },
                landing);
            return failures;
        }

        // An amulet whose worn op teleports straight to Lumbridge, while the
        // carried one opens 720 to pick it, as a ring of duelling's do. 65000
        // is past the last obj id, so no baked row is gated on it.
        constexpr std::int32_t kFixtureItem = 65000;
        const char *const kItemTeleportFixture = R"({
          "teleports": [
            { "name": "fixture amulet: Lumbridge", "global": true,
              "dest_x": 3233, "dest_y": 3222, "dest_plane": 0, "cost": 3.0,
              "requirements": { "items": [ { "id": 65000, "count": 1 } ] },
              "chain": [
                { "click_item": { "worn": [1464, 15, 2, 2], "backpack": [1473, 5, 7, -1],
                                  "worn_direct": true } },
                { "wait_interface": 720 },
                { "dialogue_select": { "interface": 720, "index": 0 } },
                { "wait": 12 } ] }
          ]
        })";
        // Polls the carried amulet's dialog stays shut after the click.
        constexpr int kItemDialogClosedPolls = 2;

        // One run of the fixture amulet, worn or carried, and what it must do.
        struct WornDirectCase
        {
            const char *label;
            bool        isWorn;
            int         wantWornClicks;
            int         wantBackpackClicks;
            int         wantSelects;
            int         wantDialogPolls;
        };

        std::size_t runWornDirect(const format::ArtifactReader &reader, runtime::ContextPool &pool,
                                  const WornDirectCase &c, const exec::WwTile &landing)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, kOffMapStart.x,
                                              kOffMapStart.y, kOffMapStart.plane);
            harness.transitionDest        = landing;
            harness.heldItem              = kFixtureItem;
            harness.isHeldItemWorn        = c.isWorn;
            harness.itemDialogClosedPolls = kItemDialogClosedPolls;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(reader, pool, cb);
            const exec::WwGoal goal{ landing.x, landing.y, landing.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            std::printf("  exec:   worn-direct %s status=%d (expect %d) worn=%d (expect %d)"
                        " backpack=%d (expect %d) selects=%d (expect %d) 720-polls=%d"
                        " (expect %d)\n",
                        c.label, static_cast<int>(status), static_cast<int>(exec::WwStatus::Arrived),
                        harness.wornItemClicks, c.wantWornClicks, harness.backpackItemClicks,
                        c.wantBackpackClicks, harness.dialogueSelects, c.wantSelects,
                        harness.itemDialogPolls, c.wantDialogPolls);
            printCallPattern("worn-direct ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.wornItemClicks == c.wantWornClicks ? 0u : 1u;
            failures += harness.backpackItemClicks == c.wantBackpackClicks ? 0u : 1u;
            failures += harness.dialogueSelects == c.wantSelects ? 0u : 1u;
            failures += harness.itemDialogPolls == c.wantDialogPolls ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 7c: a click_item marked worn_direct. Worn, the amulet's own op
        // teleports and 720 never opens, so the chain skips its wait for 720
        // and its pick, and arrives (waiting for 720 would fail the run after
        // the player had already moved). Carried, the chain still polls until
        // 720 opens and then picks the destination in it.
        std::size_t testWornDirectItem(const char *artifactPath)
        {
            if (artifactPath == nullptr)
            {
                std::printf("  exec:   worn-direct test skipped (no artifact path)\n");
                return 0;
            }
            format::ArtifactReader reader(artifactPath);
            if (appendTeleportFixture(reader, kItemTeleportFixture) != 1)
            {
                std::printf("  exec:   worn-direct fixture did not append the amulet\n");
                return 1;
            }
            const format::TransitionRecord &amulet = reader.transitions().back();
            const exec::WwTile landing{ amulet.destX, amulet.destY,
                                        static_cast<std::int32_t>(amulet.destPlane) };
            runtime::WorldView view(reader);
            if (view.areaAt(landing.x, landing.y, landing.plane) < 0)
            {
                std::printf("  exec:   worn-direct test skipped (no Lumbridge landing)\n");
                return 0;
            }
            runtime::ContextPool pool(reader, 1);
            std::size_t failures = runWornDirect(reader, pool, { "worn", true, 1, 0, 0, 0 },
                                                 landing);
            failures += runWornDirect(reader, pool,
                                      { "carried", false, 0, 1, 1, kItemDialogClosedPolls + 1 },
                                      landing);
            return failures;
        }

        // The fixture amulet, but its teleport needs it WORN (an ItemWorn gate,
        // as the master archaeologist's outfit rows carry one per piece).
        const char *const kWornGateFixture = R"({
          "teleports": [
            { "name": "fixture worn amulet: Lumbridge", "global": true,
              "dest_x": 3233, "dest_y": 3222, "dest_plane": 0, "cost": 3.0,
              "requirements": { "items": [ { "id": 65000, "count": 1 } ],
                                "worn": [ { "id": 65000 } ] },
              "chain": [
                { "click_item": { "worn": [1464, 15, 2, 2], "worn_direct": true } },
                { "wait": 12 } ] }
          ]
        })";

        // One run of the worn-gated amulet from off the map, where only the
        // teleport reaches the goal: worn it is clicked and arrives; carried
        // the gate (read through isItemWorn) refuses it and nothing is clicked.
        std::size_t runWornGate(const format::ArtifactReader &reader, runtime::ContextPool &pool,
                                bool isWorn, const exec::WwTile &landing)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, kOffMapStart.x,
                                              kOffMapStart.y, kOffMapStart.plane);
            harness.transitionDest = landing;
            harness.heldItem       = kFixtureItem;
            harness.isHeldItemWorn = isWorn;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(reader, pool, cb);
            const exec::WwStatus status =
                executor.run(exec::WwGoal{ landing.x, landing.y, landing.plane, 0 });
            const bool isArrived = status == exec::WwStatus::Arrived;
            const int clicks = harness.wornItemClicks + harness.backpackItemClicks;
            std::printf("  exec:   worn gate %s arrived=%d (expect %d) clicks=%d (expect %d)\n",
                        isWorn ? "worn" : "carried", isArrived ? 1 : 0, isWorn ? 1 : 0, clicks,
                        isWorn ? 1 : 0);
            std::size_t failures = isArrived == isWorn ? 0u : 1u;
            failures += clicks == (isWorn ? 1 : 0) ? 0u : 1u;
            return failures;
        }

        // Test 7c': an ItemWorn gate reaches the planner through the executor's
        // isItemWorn reads, so a set carried but not worn is never planned.
        std::size_t testWornGate(const char *artifactPath)
        {
            if (artifactPath == nullptr)
            {
                std::printf("  exec:   worn-gate test skipped (no artifact path)\n");
                return 0;
            }
            format::ArtifactReader reader(artifactPath);
            if (appendTeleportFixture(reader, kWornGateFixture) != 1)
            {
                std::printf("  exec:   worn-gate fixture did not append the amulet\n");
                return 1;
            }
            const format::TransitionRecord &amulet = reader.transitions().back();
            const exec::WwTile landing{ amulet.destX, amulet.destY,
                                        static_cast<std::int32_t>(amulet.destPlane) };
            runtime::WorldView view(reader);
            if (view.areaAt(landing.x, landing.y, landing.plane) < 0)
            {
                std::printf("  exec:   worn-gate test skipped (no Lumbridge landing)\n");
                return 0;
            }
            runtime::ContextPool pool(reader, 1);
            return runWornGate(reader, pool, true, landing) + runWornGate(reader, pool, false, landing);
        }

        // Lumbridge castle's yard to the gate of Al Kharid, on foot.
        constexpr exec::WwTile kYardStart{ 3234, 3222, 0 };
        constexpr exec::WwGoal kGateGoal{ 3293, 3180, 0, 1 };
        constexpr int          kGapStartTick = 10;

        // The host has no player for gapTicks ticks from kGapStartTick on.
        struct NoPlayerCase
        {
            const char    *label;
            int            gapTicks;
            exec::WwStatus status;
            int            lostEvents;
            int            maxTicks;
        };

        std::size_t runNoPlayer(const format::ArtifactReader &reader, runtime::ContextPool &pool,
                                runtime::WorldView &view, const NoPlayerCase &c)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, kYardStart.x,
                                              kYardStart.y, kYardStart.plane);
            harness.transitionDest = kYardStart;
            harness.tilesPerTick   = kRunTilesPerTick;
            harness.walkView       = &view;
            harness.gapStartTick   = kGapStartTick;
            harness.gapTicks       = c.gapTicks;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(reader, pool, cb, 1u);
            const exec::WwStatus status = executor.run(kGateGoal);

            std::printf("  exec:   no-player %s status=%d (expect %d) teleports=%d actions in the"
                        " gap=%d replans=%d (expect 0, 0, 0) lost-events=%d (expect %d) ticks=%d"
                        " (expect at most %d)\n",
                        c.label, static_cast<int>(status), static_cast<int>(c.status),
                        harness.teleportEvents, harness.actionsInGap, harness.replanStartedEvents,
                        harness.playerLostEvents, c.lostEvents, harness.ticksSlept, c.maxTicks);
            printCallPattern("no-player ", harness);
            std::size_t failures = status == c.status ? 0u : 1u;
            failures += harness.teleportEvents == 0 ? 0u : 1u;
            failures += harness.actionsInGap == 0 ? 0u : 1u;
            failures += harness.replanStartedEvents == 0 ? 0u : 1u;
            failures += harness.playerLostEvents == c.lostEvents ? 0u : 1u;
            failures += harness.ticksSlept <= c.maxTicks ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // Test 7c'': a world hop in the middle of a walk, 8 or 16 ticks with no
        // player to read, is waited out and the walk goes on from where it was,
        // with nothing cast or clicked meanwhile; a logout ends the run and says
        // so. The old executor planned from (0,0,0): with the fixture's
        // lodestone it cast at nobody. A start on a tile outside the map is no
        // such reading: refused-teleport's "sole" case still teleports from one.
        std::size_t testNoPlayer(const char *artifactPath)
        {
            if (artifactPath == nullptr)
            {
                std::printf("  exec:   no-player test skipped (no artifact path)\n");
                return 0;
            }
            format::ArtifactReader reader(artifactPath);
            if (appendTeleportFixture(reader, kRefusedTeleportFixture) != 2)
            {
                std::printf("  exec:   no-player fixture did not append a cast + map\n");
                return 1;
            }
            runtime::WorldView view(reader);
            if (view.areaAt(kYardStart.x, kYardStart.y, kYardStart.plane) < 0
                || view.areaAt(kGateGoal.x, kGateGoal.y, kGateGoal.plane) < 0)
            {
                std::printf("  exec:   no-player test skipped (no Lumbridge or Al Kharid)\n");
                return 0;
            }
            runtime::ContextPool pool(reader, 1);
            std::size_t failures = 0;
            for (const NoPlayerCase &c :
                 { NoPlayerCase{ "hop-8", 8, exec::WwStatus::Arrived, 0, 150 },
                   NoPlayerCase{ "hop-16", 16, exec::WwStatus::Arrived, 0, 150 },
                   NoPlayerCase{ "ride-80", 80, exec::WwStatus::Arrived, 0, 200 },
                   NoPlayerCase{ "logout", std::numeric_limits<int>::max(), exec::WwStatus::Failed,
                                 1, 130 } })
            {
                failures += runNoPlayer(reader, pool, view, c);
            }
            return failures;
        }

        // A worn ring that opens the fairy ring dial and dials "dis" (faces
        // 1,0,1 by the letters adcb / ilkj / psrq), as a portable ring row does.
        const char *const kFairyRingFixture = R"({
          "teleports": [
            { "name": "fixture fairy ring: DIS", "global": true,
              "dest_x": 3233, "dest_y": 3222, "dest_plane": 0, "cost": 3.0,
              "requirements": { "items": [ { "id": 65000, "count": 1 } ] },
              "chain": [
                { "click_item": { "worn": [1464, 15, 2, 2] } },
                { "wait_interface": 784 },
                { "fairy_ring_code": "dis" },
                { "wait": 2 } ] }
          ]
        })";

        struct FairyCase
        {
            const char  *label;
            std::int32_t start[3];
            std::int32_t target[3];
            bool         isStuck;
            int          turns;      // expected turn clicks
            bool         isArrived;
        };

        std::size_t runFairyRing(const format::ArtifactReader &reader, runtime::ContextPool &pool,
                                 const FairyCase &fc, const exec::WwTile &landing)
        {
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, kOffMapStart.x,
                                              kOffMapStart.y, kOffMapStart.plane);
            harness.transitionDest   = landing;
            harness.heldItem         = kFixtureItem;
            harness.isHeldItemWorn   = true;
            harness.hasFairyRing     = true;
            harness.isFairyDialStuck = fc.isStuck;
            for (int k = 0; k < 3; ++k)
            {
                harness.fairyDials[k]  = fc.start[k];
                harness.fairyTarget[k] = fc.target[k];
            }
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(reader, pool, cb);
            const exec::WwStatus status =
                executor.run(exec::WwGoal{ landing.x, landing.y, landing.plane, 0 });
            const bool isArrived = status == exec::WwStatus::Arrived;
            std::printf("  exec:   fairy ring %s arrived=%d (expect %d) turns=%d (expect %d)"
                        " teleports=%d\n",
                        fc.label, isArrived ? 1 : 0, fc.isArrived ? 1 : 0, harness.fairyTurns,
                        fc.turns, harness.fairyTeleports);
            std::size_t failures = isArrived == fc.isArrived ? 0u : 1u;
            failures += harness.fairyTurns == fc.turns ? 0u : 1u;
            failures += (harness.fairyTeleports > 0) == fc.isArrived ? 0u : 1u;
            return failures;
        }

        // Test 7c-fairy: the DialFairyRing step turns each dial the short way
        // to its face, reading the dial varbits back, and presses Teleport only
        // once all three are set; a dial that never turns fails the step.
        std::size_t testFairyRingDial(const char *artifactPath)
        {
            if (artifactPath == nullptr)
            {
                std::printf("  exec:   fairy-ring test skipped (no artifact path)\n");
                return 0;
            }
            format::ArtifactReader reader(artifactPath);
            if (appendTeleportFixture(reader, kFairyRingFixture) != 1)
            {
                std::printf("  exec:   fairy-ring fixture did not append the ring\n");
                return 1;
            }
            const format::TransitionRecord &ring = reader.transitions().back();
            const exec::WwTile landing{ ring.destX, ring.destY,
                                        static_cast<std::int32_t>(ring.destPlane) };
            runtime::WorldView view(reader);
            if (view.areaAt(landing.x, landing.y, landing.plane) < 0)
            {
                std::printf("  exec:   fairy-ring test skipped (no Lumbridge landing)\n");
                return 0;
            }
            runtime::ContextPool pool(reader, 1);
            // From 0,0,0: d is one CW turn, s one CW turn (2). From 3,2,2:
            // d two turns, i two turns, s one ACW (5). A stuck dial 0 burns its
            // turn budget (kFairyDialMaxTurns = 6) and never teleports.
            const FairyCase cases[] = {
                { "from aip", { 0, 0, 0 }, { 1, 0, 1 }, false, 2, true },
                { "from bkr", { 3, 2, 2 }, { 1, 0, 1 }, false, 5, true },
                { "stuck",    { 0, 0, 0 }, { 1, 0, 1 }, true,  6, false },
            };
            std::size_t failures = 0;
            for (const FairyCase &fc : cases)
            {
                failures += runFairyRing(reader, pool, fc, landing);
            }
            return failures;
        }

        // A book whose carried click opens the 720 chooser, whose pick carries an
        // option text beside the fallback index, as each Dave's-spellbook row
        // does. 65001 is past the last obj id, so no baked row is gated on it.
        const char *const kSelectTextFixture = R"({
          "teleports": [
            { "name": "fixture book: Ardougne", "global": true,
              "dest_x": 3233, "dest_y": 3222, "dest_plane": 0, "cost": 3.0,
              "requirements": { "items": [ { "id": 65001, "count": 1 } ] },
              "chain": [
                { "click_item": { "backpack": [1473, 5, 1, -1] } },
                { "wait_interface": 720 },
                { "dialogue_select": { "interface": 720, "index": 3, "text": "Ardougne" } },
                { "wait": 12 } ] }
          ]
        })";
        constexpr std::int32_t kSelectTextItem = 65001;

        // Test 7d: the option text of a dialogue_select reaches the host. The
        // chooser a teleport item opens may list only the destinations that
        // still have charges (Dave's spellbook), so the position alone can
        // pick the wrong teleport; the text is the pick's real identity. Run
        // the fixture carried: the pick on the open dialog must land the
        // player AND carry "Ardougne" in f..i, byte for byte.
        std::size_t testDialogueSelectText(const char *artifactPath)
        {
            if (artifactPath == nullptr)
            {
                std::printf("  exec:   dialogue-select-text test skipped (no artifact path)\n");
                return 0;
            }
            format::ArtifactReader reader(artifactPath);
            if (appendTeleportFixture(reader, kSelectTextFixture) != 1)
            {
                std::printf("  exec:   dialogue-select-text fixture did not append the book\n");
                return 1;
            }
            const format::TransitionRecord &book = reader.transitions().back();
            const exec::WwTile landing{ book.destX, book.destY,
                                        static_cast<std::int32_t>(book.destPlane) };
            runtime::WorldView view(reader);
            if (view.areaAt(landing.x, landing.y, landing.plane) < 0)
            {
                std::printf("  exec:   dialogue-select-text test skipped (no Lumbridge landing)\n");
                return 0;
            }
            runtime::ContextPool pool(reader, 1);
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, kOffMapStart.x,
                                              kOffMapStart.y, kOffMapStart.plane);
            harness.transitionDest = landing;
            harness.heldItem       = kSelectTextItem;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;

            exec::Executor executor(reader, pool, cb);
            const exec::WwGoal goal{ landing.x, landing.y, landing.plane, 0 };
            const exec::WwStatus status = executor.run(goal);

            const bool isTextRight = std::strcmp(harness.lastSelectText, "Ardougne") == 0;
            std::printf("  exec:   dialogue-select-text status=%d (expect %d) selects=%d"
                        " (expect 1) text='%s' (expect 'Ardougne')\n",
                        static_cast<int>(status), static_cast<int>(exec::WwStatus::Arrived),
                        harness.dialogueSelects, harness.lastSelectText);
            printCallPattern("dialogue-select-text ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.dialogueSelects == 1 ? 0u : 1u;
            failures += isTextRight ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // The live walk of 2026-09-30 inside Amberfell bank: from 3725,1576 to
        // 3733,1580, 8 tiles, through the one door of a sealed 2x3 pocket (loc
        // 137297, row origin 3726,1576 -> 3727,1576). The approach hop handed
        // over a tile short, the click walked the player onto 3726 and opened
        // the door there, and the executor read that as a refused crossing.
        constexpr exec::WwTile kAmberfellBankStart{ 3725, 1576, 0 };
        constexpr exec::WwGoal kAmberfellGoal{ 3733, 1580, 0, 0 };
        constexpr std::int32_t kAmberfellDoorLoc = 137297;
        constexpr exec::WwTile kAmberfellDoorOrigin{ 3726, 1576, 0 };

        // The row of the Amberfell bank door out of the pocket, or false when
        // the artifact does not carry it (an older bake, a fixture).
        bool findAmberfellDoor(const format::ArtifactReader &reader, std::int32_t &outIndex)
        {
            const auto txs = reader.transitions();
            for (std::size_t i = 0; i < txs.size(); ++i)
            {
                const format::TransitionRecord &tx = txs[i];
                const exec::WwTile origin{ tx.originX, tx.originY,
                                           static_cast<std::int32_t>(tx.originPlane) };
                if (tx.objectId == kAmberfellDoorLoc && isSameTile(origin, kAmberfellDoorOrigin))
                {
                    outIndex = static_cast<std::int32_t>(i);
                    return true;
                }
            }
            return false;
        }

        // One walk out of the bank with the door clicked a tile short of its
        // origin (the approach hop's first click is dropped, so the player is
        // still on the start tile when it hands over, as live) and every door
        // click stopping on the origin.
        exec::WwStatus runAmberfellDoorWalk(const format::ArtifactReader &reader,
                                            runtime::ContextPool &pool, bool isDoorShut,
                                            runtime::WorldView *walls, const exec::WwTile &landing,
                                            ExecHarness &outHarness)
        {
            outHarness = makeHarness(ExecHarnessMode::SimulateTransition, kAmberfellBankStart.x,
                                     kAmberfellBankStart.y, kAmberfellBankStart.plane);
            outHarness.droppedWalkClicks      = 1;
            outHarness.isClickStoppingShort   = true;
            outHarness.isDoorShutUntilClicked = isDoorShut;
            outHarness.areaWalls              = walls;
            outHarness.transitionDest         = landing;
            outHarness.watchedObjectId        = kAmberfellDoorLoc;
            outHarness.watchedOrigin          = kAmberfellDoorOrigin;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &outHarness;
            exec::Executor executor(reader, pool, cb);
            return executor.run(kAmberfellGoal);
        }

        // Test 8: the door clicked a tile short opens in front of the player
        // and leaves them on its origin (`isDoorShut`), or is already open and
        // every click reaches the closed loc it hides and does nothing. Either
        // way the doorway is open: the executor clicks once more and walks
        // through, and the run arrives with no re-plan. The old executor took
        // the origin tile for a landing, judged it by area as refused and
        // excluded the only way out of the pocket.
        std::size_t testDoorOpensShort(ExecContext &ctx, bool isDoorShut)
        {
            const char *label = isDoorShut ? "shut" : "already-open";
            std::int32_t doorIndex = -1;
            if (!findAmberfellDoor(ctx.reader, doorIndex))
            {
                std::printf("  exec:   door-opens-short %s test skipped (no Amberfell door)\n",
                            label);
                return 0;
            }
            ExecHarness harness{};
            const exec::WwStatus status =
                runAmberfellDoorWalk(ctx.reader, ctx.pool, isDoorShut, nullptr, exec::WwTile{},
                                     harness);
            std::printf("  exec:   door-opens-short %s tx%d status=%d (expect 0) door-clicks=%d"
                        " (expect 2) replans=%d stucks=%d teleports=%d (expect 0, 0, 0)\n",
                        label, doorIndex, static_cast<int>(status), harness.watchedInteracts,
                        harness.replanStartedEvents, harness.stuckEvents,
                        harness.teleportEvents);
            printCallPattern("door-opens-short ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.watchedInteracts == 2 ? 0u : 1u;
            failures += harness.replanStartedEvents == 0 ? 0u : 1u;
            failures += harness.stuckEvents == 0 ? 0u : 1u;
            failures += harness.teleportEvents == 0 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // A lodestone onto the Amberfell side of its bridge (3659,1589), a
        // walk of ~75 tiles from the bank: the long way round the door, as
        // the live re-plan's Wendlewick lodestone and bridge were.
        const char *const kAmberfellDetourFixture = R"({
          "lodestones": {
            "config": { "open_interface": 1465, "open_component": 34,
                        "select_interface": 1092, "open_wait": 6, "teleport_wait": 18 },
            "destinations": [
              { "name": "Amberfell bridge", "x": 3659, "y": 1589, "plane": 0, "component": 17,
                "routes": [
                  { "name": "ability book",
                    "requirements": { "varbit": { "id": 50990, "value": 0 } },
                    "chain": [ { "click": [1461, 1, 1, 234] }, { "wait": 18 } ] }
                ] }
            ]
          }
        })";
        constexpr exec::WwTile kAmberfellDetourLanding{ 3659, 1589, 0 };

        std::size_t appendAmberfellDetourFixture(format::ArtifactReader &reader)
        {
            std::random_device entropy;
            char name[48];
            std::snprintf(name, sizeof(name), "wwcli_amberfell_detour_%08x%08x",
                          static_cast<unsigned>(entropy()), static_cast<unsigned>(entropy()));
            const std::filesystem::path dir = std::filesystem::temp_directory_path() / name;
            std::error_code ignored;
            std::filesystem::create_directories(dir, ignored);
            std::size_t appended = 0;
            if (writeFixtureFile(dir / "spell_teleports.json", R"({ "teleports": [] })")
                && writeFixtureFile(dir / "item_teleports.json", kAmberfellDetourFixture))
            {
                appended = runtime::loadGlobalTeleportsInto(reader, dir.string());
            }
            std::filesystem::remove_all(dir, ignored);
            return appended;
        }

        // Test 9: the bank door really refuses (walls hold the player in the
        // pocket) and the only other way to the goal is the fixture lodestone
        // and a long walk, many times the 8 tiles through the door. The first
        // refusal does not buy that detour: the door is tried again (click
        // and re-click, twice over). The second refusal is no misjudgement,
        // and the run takes the lodestone and arrives. The old executor took
        // the detour on the first refusal, after two clicks.
        std::size_t testAbsurdDetour(const char *artifactPath)
        {
            if (artifactPath == nullptr)
            {
                std::printf("  exec:   absurd-detour test skipped (no artifact path)\n");
                return 0;
            }
            format::ArtifactReader reader(artifactPath);
            std::int32_t doorIndex = -1;
            if (!findAmberfellDoor(reader, doorIndex))
            {
                std::printf("  exec:   absurd-detour test skipped (no Amberfell door)\n");
                return 0;
            }
            if (appendAmberfellDetourFixture(reader) == 0)
            {
                std::printf("  exec:   absurd-detour fixture did not append a lodestone\n");
                return 1;
            }
            runtime::ContextPool pool(reader, 1);
            runtime::WorldView view(reader);

            ExecHarness harness{};
            const exec::WwStatus status = runAmberfellDoorWalk(
                reader, pool, false, &view, kAmberfellDetourLanding, harness);
            std::printf("  exec:   absurd-detour tx%d status=%d (expect 0) door-clicks=%d"
                        " (expect 4) teleports=%d (expect 1) stucks=%d (expect 0)\n",
                        doorIndex, static_cast<int>(status), harness.watchedInteracts,
                        harness.teleportEvents, harness.stuckEvents);
            printCallPattern("absurd-detour ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.watchedInteracts == 4 ? 0u : 1u;
            failures += harness.teleportEvents == 1 ? 0u : 1u;
            failures += harness.stuckEvents == 0 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // The live walk of 2026-10-16 at Everlight: from the bridge's south end
        // 3740,3253 to the Amphitheatre 3750,3296 over loc 116631 Bridge
        // [Traverse] (row 3740,3253 -> 3740,3259, a 6-tile hop). The game held
        // the player on the south end for 3s after the click; the executor took
        // three still ticks for a landing 6 tiles short, re-planned, clicked the
        // bridge again, and that queued click carried the player back south.
        constexpr exec::WwTile kEverlightBridgeSouth{ 3740, 3253, 0 };
        constexpr exec::WwTile kEverlightBridgeNorth{ 3740, 3259, 0 };
        constexpr exec::WwGoal kEverlightAmphitheatre{ 3750, 3296, 0, 0 };
        constexpr std::int32_t kEverlightBridgeLoc = 116631;
        constexpr std::int32_t kEverlightWindupTicks = 7;

        bool hasEverlightBridge(const format::ArtifactReader &reader)
        {
            for (const format::TransitionRecord &tx : reader.transitions())
            {
                const exec::WwTile origin{ tx.originX, tx.originY,
                                           static_cast<std::int32_t>(tx.originPlane) };
                if (tx.objectId == kEverlightBridgeLoc && isSameTile(origin, kEverlightBridgeSouth))
                {
                    return true;
                }
            }
            return false;
        }

        // Test 9: the bridge lands kEverlightWindupTicks ticks after one click,
        // with walls between areas. The run must cross on that click and walk
        // on without a re-plan.
        std::size_t testLongHopWindup(ExecContext &ctx)
        {
            if (!hasEverlightBridge(ctx.reader))
            {
                std::printf("  exec:   long-hop windup test skipped (no Everlight bridge)\n");
                return 0;
            }
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                              kEverlightBridgeSouth.x, kEverlightBridgeSouth.y,
                                              kEverlightBridgeSouth.plane);
            harness.transitionDest    = kEverlightBridgeNorth;
            harness.landingDelayTicks = kEverlightWindupTicks;
            harness.areaWalls         = &ctx.view;
            harness.watchedObjectId   = kEverlightBridgeLoc;
            harness.watchedOrigin     = kEverlightBridgeSouth;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(ctx.reader, ctx.pool, cb);
            const exec::WwStatus status = executor.run(kEverlightAmphitheatre);

            std::printf("  exec:   long-hop windup status=%d (expect 0) bridge-clicks=%d"
                        " (expect 1) replans=%d stucks=%d cancelled=%d (expect 0, 0, 0)\n",
                        static_cast<int>(status), harness.watchedInteracts,
                        harness.replanStartedEvents, harness.stuckEvents,
                        harness.cancelledLandings);
            printCallPattern("long-hop windup ", harness);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += harness.watchedInteracts == 1 ? 0u : 1u;
            failures += harness.replanStartedEvents == 0 ? 0u : 1u;
            failures += harness.stuckEvents == 0 ? 0u : 1u;
            failures += harness.cancelledLandings == 0 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }

        // A route whose last step is one local transition, the only one on it.
        struct LastTransitionRoute
        {
            std::uint32_t transitionIndex;
            exec::WwTile  start;
            exec::WwTile  landing;
        };

        exec::WwTile landingOf(const format::TransitionRecord &tx)
        {
            return exec::WwTile{ tx.destX, tx.destY, static_cast<std::int32_t>(tx.destPlane) };
        }

        bool isLastAndOnlyTransition(const runtime::Plan &plan, std::uint32_t transitionIndex)
        {
            const auto isTransition = [](const runtime::Step &step)
            { return step.kind == runtime::StepKind::Transition; };
            return !plan.steps.empty() && isTransition(plan.steps.back())
                && plan.steps.back().transitionIndex == transitionIndex
                && std::count_if(plan.steps.begin(), plan.steps.end(), isTransition) == 1;
        }

        constexpr std::size_t kLastTransitionRoutes = 40;

        // Up to kLastTransitionRoutes routes through a transition `filter`
        // takes, spread over the artifact, each from the farthest tile of its
        // near area within `reach` and at least `minReach` tiles out.
        std::vector<LastTransitionRoute> pickLastTransitionRoutes(ExecContext &ctx,
                                                                 TransitionFilter filter,
                                                                 std::int32_t minReach,
                                                                 std::int32_t reach)
        {
            std::vector<LastTransitionRoute> routes;
            std::vector<const format::AreaEdgeRecord *> edges;
            for (const format::AreaEdgeRecord &edge : ctx.reader.areaEdges())
            {
                if (edge.fromArea != edge.toArea
                    && filter(ctx.reader.transitions()[edge.transitionIndex]))
                {
                    edges.push_back(&edge);
                }
            }
            const std::size_t stride = edges.size() / (kLastTransitionRoutes * 4) + 1;
            for (std::size_t e = 0; e < edges.size() && routes.size() < kLastTransitionRoutes;
                 e += stride)
            {
                const std::uint32_t index = edges[e]->transitionIndex;
                const format::TransitionRecord &tx = ctx.reader.transitions()[index];
                const exec::WwTile origin{ tx.originX, tx.originY,
                                           static_cast<std::int32_t>(tx.originPlane) };
                const runtime::TilePoint farthest = farthestInArea(ctx.view, origin.x, origin.y,
                                                                   origin.plane, edges[e]->fromArea,
                                                                   reach);
                const exec::WwTile start{ farthest.x, farthest.y, origin.plane };
                const exec::WwTile dest = landingOf(tx);
                runtime::Plan plan;
                if (tileChebyshev(start, origin) >= minReach
                    && ctx.view.areaAt(start.x, start.y, start.plane) == edges[e]->fromArea
                    && planLikeExecutor(ctx, start, { dest.x, dest.y, dest.plane, 0 }, plan)
                    && isLastAndOnlyTransition(plan, index))
                {
                    routes.push_back({ index, start, dest });
                }
            }
            return routes;
        }

        bool acceptPlainOneTileDoor(const format::TransitionRecord &tx)
        {
            return acceptPlainLocDoor(tx) && acceptUngatedOneTileDoor(tx);
        }

        // Test 10: the goal is the tile right behind a door, so the door is the
        // plan's last step. Skipped as open, it must still be walked through:
        // the old executor stopped on the near side, failed the run at radius 0
        // and called it arrived at radius 1. A door that shuts as the player
        // walks at it is clicked and lands them too. One that never opens still
        // counts as arrived when its near side is within the radius asked for.
        std::size_t testLastDoor(ExecContext &ctx, Doorway doorway, std::int32_t radius,
                                 const char *label)
        {
            // Far enough out that the approach never ends inside a radius of 1
            // before the door is reached: the click is tried from range first.
            const TransitionFilter filter =
                doorway == Doorway::NeverOpens ? acceptPlainOneTileDoor : acceptPlainLocDoor;
            const std::vector<LastTransitionRoute> routes =
                pickLastTransitionRoutes(ctx, filter, 5, 8);
            if (routes.empty())
            {
                std::printf("  exec:   last-door %s test skipped (no door ends a route)\n", label);
                return 0;
            }
            std::size_t arrived = 0;
            std::size_t onFarTile = 0;
            int unexpected = 0;
            for (const LastTransitionRoute &route : routes)
            {
                ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition,
                                                  route.start.x, route.start.y, route.start.plane);
                harness.transitionDest = route.landing;
                harness.doorway        = doorway;
                harness.doorwayView    = &ctx.view;
                exec::Callbacks cb = kCallbackPrototype;
                cb.user = &harness;
                exec::Executor executor(ctx.reader, ctx.pool, cb, route.transitionIndex);
                const exec::WwStatus status = executor.run(
                    { route.landing.x, route.landing.y, route.landing.plane, radius });
                arrived += status == exec::WwStatus::Arrived ? 1u : 0u;
                onFarTile += isSameTile(harness.position, route.landing) ? 1u : 0u;
                unexpected += harness.unexpectedActions;
            }
            const std::size_t wantOnFarTile = doorway == Doorway::NeverOpens ? 0 : routes.size();
            std::printf("  exec:   last-door %s radius=%d doors=%zu arrived=%zu (expect %zu)"
                        " on-far-tile=%zu (expect %zu) actions=%d (expect 0)\n",
                        label, radius, routes.size(), arrived, routes.size(), onFarTile,
                        wantOnFarTile, unexpected);
            std::size_t failures = arrived == routes.size() ? 0u : 1u;
            failures += onFarTile == wantOnFarTile ? 0u : 1u;
            failures += unexpected == 0 ? 0u : 1u;
            return failures;
        }

        // A blocked tile beside `landing`, which the planner snaps back to it.
        bool pickBlockedNeighbour(runtime::WorldView &view, const exec::WwTile &landing,
                                  exec::WwTile &outGoal)
        {
            for (std::int32_t dx = -1; dx <= 1; ++dx)
            {
                for (std::int32_t dy = -1; dy <= 1; ++dy)
                {
                    outGoal = { landing.x + dx, landing.y + dy, landing.plane };
                    if (!view.isStandable(outGoal.x, outGoal.y, outGoal.plane))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        // A tile of `landing`'s area exactly two tiles from it.
        bool pickTwoTilesOff(runtime::WorldView &view, const exec::WwTile &landing,
                             exec::WwTile &outTile)
        {
            for (std::int32_t dx = -2; dx <= 2; ++dx)
            {
                for (std::int32_t dy = -2; dy <= 2; ++dy)
                {
                    outTile = { landing.x + dx, landing.y + dy, landing.plane };
                    if (tileChebyshev(outTile, landing) == 2 && isSameArea(view, landing, outTile))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        struct LandingTally
        {
            std::size_t routes;
            std::size_t exact;     // landed on the baked tile: arrived there
            std::size_t walkedOn;  // landed two tiles off: walked on to it
            std::size_t held;      // two tiles off and no walk moves: failed
            int         mostReplans;
        };

        // One radius-0 run to `goal` whose transition lands on `landing`.
        exec::WwStatus runToLanding(ExecContext &ctx, const exec::WwTile &start,
                                    const exec::WwTile &goal, const exec::WwTile &landing,
                                    bool isHeldThere, ExecHarness &outHarness)
        {
            outHarness = makeHarness(ExecHarnessMode::SimulateTransition, start.x, start.y,
                                     start.plane);
            outHarness.transitionDest    = landing;
            outHarness.droppedWalkClicks = isHeldThere ? std::numeric_limits<int>::max() : 0;
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &outHarness;
            exec::Executor executor(ctx.reader, ctx.pool, cb, 1u);
            return executor.run({ goal.x, goal.y, goal.plane, 0 });
        }

        // The three landings of a route from `start` that ends on `tile`, its
        // goal the blocked tile beside it.
        void tallyLanding(ExecContext &ctx, const exec::WwTile &start, const exec::WwTile &tile,
                          const exec::WwTile &goal, const exec::WwTile &off, LandingTally &io)
        {
            ExecHarness harness{};
            const auto isEndedOn = [&](const exec::WwTile &landing, bool isHeldThere,
                                       exec::WwStatus wantStatus, const exec::WwTile &wantTile)
            {
                const exec::WwStatus status =
                    runToLanding(ctx, start, goal, landing, isHeldThere, harness);
                io.mostReplans = std::max(io.mostReplans, harness.replanStartedEvents);
                return status == wantStatus && isSameTile(harness.position, wantTile);
            };
            ++io.routes;
            io.exact    += isEndedOn(tile, false, exec::WwStatus::Arrived, tile) ? 1u : 0u;
            io.walkedOn += isEndedOn(off, false, exec::WwStatus::Arrived, tile) ? 1u : 0u;
            io.held     += isEndedOn(off, true, exec::WwStatus::Failed, off) ? 1u : 0u;
        }

        std::size_t reportLandings(const char *label, const LandingTally &tally)
        {
            // The stuck budget of 3 re-plans bounds a run that gets nowhere.
            constexpr int kMostReplans = 3;
            std::printf("  exec:   stand-in-landing %s routes=%zu exact=%zu walked-on=%zu held=%zu"
                        " (expect all %zu) replans<=%d (expect <=%d)\n",
                        label, tally.routes, tally.exact, tally.walkedOn, tally.held,
                        tally.routes, tally.mostReplans, kMostReplans);
            std::size_t failures = tally.exact == tally.routes ? 0u : 1u;
            failures += tally.walkedOn == tally.routes ? 0u : 1u;
            failures += tally.held == tally.routes ? 0u : 1u;
            failures += tally.mostReplans <= kMostReplans ? 0u : 1u;
            return failures;
        }

        // Test 11: the goal is a blocked tile beside a ladder's or stair's
        // landing, so the planner's stand-in for it is the landing itself and
        // the plan ends on the climb. Standing there is arrival; the old
        // executor took only a plan that ends on a Walk and failed the run.
        // Two tiles off is not arrival: the run walks on, or fails if it cannot.
        std::size_t testClimbOntoStandIn(ExecContext &ctx)
        {
            LandingTally tally{};
            for (const LastTransitionRoute &route :
                 pickLastTransitionRoutes(ctx, acceptPlainLocClimb, 0, 4))
            {
                exec::WwTile goal{};
                exec::WwTile off{};
                runtime::Plan plan;
                if (!pickBlockedNeighbour(ctx.view, route.landing, goal)
                    || !pickTwoTilesOff(ctx.view, route.landing, off)
                    || !planLikeExecutor(ctx, route.start, { goal.x, goal.y, goal.plane, 0 }, plan)
                    || !isLastAndOnlyTransition(plan, route.transitionIndex))
                {
                    continue;
                }
                // From the tile the climb is clicked on, so the held run's only
                // walks are the ones after the landing.
                tallyLanding(ctx, stepTile(plan.steps.back()), route.landing, goal, off, tally);
            }
            if (tally.routes == 0)
            {
                std::printf("  exec:   stand-in-landing climb test skipped (no such climb)\n");
                return 0;
            }
            return reportLandings("climb", tally);
        }

        // Test 12: the same for a teleport, the Lumbridge lodestone, whose own
        // tile is blocked and stands right beside its landing.
        std::size_t testTeleportOntoStandIn(const char *artifactPath)
        {
            if (artifactPath == nullptr)
            {
                std::printf("  exec:   stand-in-landing teleport test skipped (no artifact path)\n");
                return 0;
            }
            format::ArtifactReader reader(artifactPath);
            if (appendTeleportFixture(reader, kRefusedTeleportFixture) == 0)
            {
                std::printf("  exec:   stand-in-landing fixture did not append a lodestone\n");
                return 1;
            }
            const exec::WwTile landing = landingOf(reader.transitions().back());
            const exec::WwTile goal{ landing.x, landing.y + 1, landing.plane };
            runtime::WorldView view(reader);
            runtime::ContextPool pool(reader, 1);
            ExecContext ctx{ reader, pool, view, reader.areaNodes()[0], landing.plane, {} };
            exec::WwTile off{};
            if (view.areaAt(landing.x, landing.y, landing.plane) < 0
                || view.isStandable(goal.x, goal.y, goal.plane)
                || !pickTwoTilesOff(view, landing, off))
            {
                std::printf("  exec:   stand-in-landing teleport test skipped (no Lumbridge)\n");
                return 0;
            }
            LandingTally tally{};
            // From off the map, where a teleport is the only way.
            tallyLanding(ctx, kOffMapStart, landing, goal, off, tally);
            return reportLandings("teleport", tally);
        }

        // Test 13: the last door is Shantay Pass, whose row carries a chain
        // that runs even when the host finds no gate to click, and the gate
        // lets no one through. Its near side is within `radius` of the goal, so
        // the run arrives there after one try. The walk through a last door is
        // for one skipped as open; put ahead of the goal test here, it had the
        // run re-plan onto the same gate until its reroutes were spent.
        std::size_t testAbsentChainedLastDoor(ExecContext &ctx, std::int32_t radius)
        {
            // Far enough out that the gate is tried from range: from closer in the
            // approach ends within the radius before the gate is reached.
            constexpr exec::WwTile kNorthOfPass{ 3303, 3124, 0 };
            if (findShantaySouth(ctx.reader) == nullptr
                || !isSameArea(ctx.view, kNorthOfPass, kShantayOrigin))
            {
                std::printf("  exec:   absent-chained-door test skipped (no southbound row)\n");
                return 0;
            }
            ExecHarness harness = makeHarness(ExecHarnessMode::SimulateTransition, kNorthOfPass.x,
                                              kNorthOfPass.y, kNorthOfPass.plane);
            harness.transitionDest  = kShantayDest;
            harness.areaWalls       = &ctx.view;
            harness.isLocMissing    = true;
            harness.inertInterfaces = { kDesertWarningConfirm >> 16 };
            exec::Callbacks cb = kCallbackPrototype;
            cb.user = &harness;
            exec::Executor executor(ctx.reader, ctx.pool, cb, 1u);
            const exec::WwStatus status =
                executor.run({ kShantayDest.x, kShantayDest.y, kShantayDest.plane, radius });

            const bool isOnNearSide = isSameArea(ctx.view, harness.position, kShantayOrigin);
            std::printf("  exec:   absent-chained-door radius=%d status=%d (expect 0) near-side=%d"
                        " (expect 1) confirms=%d (expect 1) replans=%d (expect 0)\n",
                        radius, static_cast<int>(status), isOnNearSide ? 1 : 0,
                        harness.inertClicks, harness.replanStartedEvents);
            printLanding("absent-chained-door", harness, { kShantayDest.x, kShantayDest.y },
                         kShantayDest.plane);
            std::size_t failures = status == exec::WwStatus::Arrived ? 0u : 1u;
            failures += isOnNearSide ? 0u : 1u;
            failures += harness.inertClicks == 1 ? 0u : 1u;
            failures += harness.replanStartedEvents == 0 ? 0u : 1u;
            failures += harness.unexpectedActions == 0 ? 0u : 1u;
            return failures;
        }
    }

    std::size_t runExecutorTests(const format::ArtifactReader &reader, const char *artifactPath,
                                 HarnessFailures &report)
    {
        const auto nodes = reader.areaNodes();
        if (nodes.empty())
        {
            std::printf("  exec:   skipped (no area nodes)\n");
            return 0;
        }
        runtime::ContextPool pool(reader, 1);
        runtime::WorldView   view(reader);
        const format::AreaNodeRecord &n0 = nodes[0];
        const std::int32_t plane = static_cast<std::int32_t>(n0.plane);
        ExecContext ctx{ reader, pool, view, n0, plane, { n0.centroidX, n0.centroidY } };

        std::size_t failures = report.record("exec/start-goal", testStartEqualsGoal(ctx));

        const std::int32_t area0 = view.areaAt(n0.centroidX, n0.centroidY, plane);
        ctx.farthest = farthestInArea(view, n0.centroidX, n0.centroidY, plane, area0, 24);
        if (ctx.farthest.x == n0.centroidX && ctx.farthest.y == n0.centroidY)
        {
            std::printf("  exec:   walk-loop skipped (no in-area target distinct from start)\n");
            return failures;
        }
        failures += report.record("exec/walk-loop", testWalkLoop(ctx));
        failures += report.record("exec/transition", testTransition(ctx));
        failures += report.record("exec/replan", testReplanRecovery(ctx));
        failures += report.record("exec/missing-loc-door", testMissingLoc(ctx, acceptUngatedDoor, "door"));
        failures += report.record("exec/missing-loc-non-door", testMissingLoc(ctx, acceptUngatedNonDoor, "non-door"));
        failures += report.record("exec/combat-end", testCombatEndReplan(ctx));
        failures += report.record("exec/dropped-click", testDroppedWalkClick(ctx));
        failures += report.record("exec/off-course-1", testOffCourseLanding(ctx, 1, true));
        failures += report.record("exec/off-course-99", testOffCourseLanding(ctx, 99, false));
        failures += report.record("exec/off-course-spare", testOffCourseWithSpare(ctx));
        failures += report.record("exec/off-course-sole-entry", testOffCourseSoleEntry(ctx));
        failures += report.record("exec/refused-crossing-spare", testRefusedCrossingWithSpare(ctx));
        failures += report.record("exec/refused-crossing-sole", testRefusedSoleCrossing(ctx));
        failures += report.record("exec/dead-click", testDeadClickOnOpenCrossing(ctx));
        failures += report.record("exec/absent-crossing-spare", testAbsentCrossingWithSpare(ctx));
        failures += report.record("exec/absent-crossing-sole", testAbsentSoleCrossing(ctx));
        failures += report.record("exec/blocked-goal", testBlockedGoal(ctx));
        failures += report.record("exec/pocket-goal", testPocketGoal(ctx));
        failures += report.record("exec/blocked-start", testBlockedStart(ctx));
        failures += report.record("exec/short-crossing", testCrossingLands(ctx, isShortCrossing, "short-crossing"));
        failures += report.record("exec/far-crossing", testCrossingLands(ctx, isFarLandingNonDoor, "far-crossing"));
        failures += report.record("exec/npc-origin-present", testNpcOrigin(ctx, false));
        failures += report.record("exec/npc-origin-absent", testNpcOrigin(ctx, true));
        failures += report.record("exec/walk-through-door", testWalkThroughDoor(ctx, 0, false));
        failures += report.record("exec/walk-through-door-dropped", testWalkThroughDoor(ctx, 1, false));
        failures += report.record("exec/walk-through-door-chat", testWalkThroughDoor(ctx, 0, true));
        failures += report.record("exec/shantay-warning-0", testShantayWarning(ctx, 0));
        failures += report.record("exec/shantay-warning-1", testShantayWarning(ctx, 1));
        failures += report.record("exec/chat-during-walk", testChatDuringWalk(ctx));
        failures += report.record("exec/stuck-chat", testChatNeverCloses(ctx));
        failures += report.record("exec/dialog-budget", testDialogBudgetPerTransition(ctx));
        failures += report.record("exec/stuck-chat-crossing", testChatNeverClosesAtCrossing(ctx));
        failures += report.record("exec/content-warning-up", testContentWarning(ctx, true));
        failures += report.record("exec/content-warning-down", testContentWarning(ctx, false));
        failures += report.record("exec/zone-answer", testZoneAnswer(ctx));
        failures += report.record("exec/no-zone", testNoZoneNeverAnswers(ctx));
        failures += report.record("exec/leg-cap", testStrideCap(ctx));
        failures += report.record("exec/stride-seed", testStrideDeterministic(ctx));
        failures += report.record("exec/stride-crossing", testStrideStopsAtCrossing(ctx));
        failures += report.record("exec/stride-wilderness", testStrideWildernessFence(ctx));
        failures += report.record("exec/winding-hop", testWindingHopNoStall(ctx));
        failures += report.record("exec/stuck-deadline", testStuckDeadline(ctx));
        failures += report.record("exec/hint", testInteractionHint(ctx));
        failures += report.record("exec/disabled-moves", testDisabledMoves(ctx));
        failures += report.record("exec/excluded-transitions", testExcludedTransitions(ctx, artifactPath));
        failures += report.record("exec/avoided-area", testAvoidedArea(ctx));
        failures += report.record("exec/avoided-area-paced", testAvoidedAreaPaced(ctx));
        failures += report.record("exec/fort-walk", testFortWalkReplay(ctx));
        failures += report.record("exec/leg-random", testLegRandomRoutes(ctx));
        failures += report.record("exec/leg-door", testLegDoorRoute(ctx));
        failures += report.record("exec/leg-refusal-15", testLegRefusalReplan(ctx, 15));
        failures += report.record("exec/leg-refusal-10", testLegRefusalReplan(ctx, 10));
        failures += report.record("exec/leg-displaced-re-click", testLegDisplaced(ctx, 2, "re-click"));
        failures += report.record("exec/leg-displaced-next-hop", testLegDisplaced(ctx, 3, "next-hop"));
        failures += report.record("exec/leg-fenced", testLegFencedRoutes(ctx));
        failures += report.record("exec/leg-obstructed", testLegObstructedLine(ctx));
        failures += report.record("exec/leg-partway", testLegPartWayGuards(ctx));
        failures += report.record("exec/leg-range", testLegRangeFallback(ctx, false));
        failures += report.record("exec/leg-range-displaced", testLegRangeFallback(ctx, true));
        failures += report.record("exec/walk-in-refused", testWalkInRefused(ctx));
        failures += report.record("exec/lead-click-run", testLeadClicks(ctx, kRunTilesPerTick, "run"));
        failures += report.record("exec/lead-click-walk", testLeadClicks(ctx, kWalkTilesPerTick, "walk"));
        failures += report.record("exec/lead-crossing-run", testLeadStopsAtCrossing(ctx, kRunTilesPerTick, "run"));
        failures += report.record("exec/lead-crossing-walk", testLeadStopsAtCrossing(ctx, kWalkTilesPerTick, "walk"));
        failures += report.record("exec/range-click", testRangeClick(ctx));
        failures += report.record("exec/range-fallback", testRangeClickFallback(ctx, false));
        failures += report.record("exec/range-fallback-stale-dialog", testRangeClickFallback(ctx, true));
        failures += report.record("exec/range-walk-in", testRangeClickWalkIn(ctx));
        failures += report.record("exec/range-stop-walls", testRangeStopWalls(ctx));
        failures += report.record("exec/ffi", testFfi(ctx, artifactPath));
        failures += report.record("exec/menu-lost-click", testMenuTransport(ctx, kMenuLostClick));
        failures += report.record("exec/menu-late", testMenuTransport(ctx, kMenuLate));
        failures += report.record("exec/menu-dead", testMenuTransport(ctx, kMenuDead));
        failures += report.record("exec/refused-teleport", testRefusedTeleport(artifactPath));
        failures += report.record("exec/dead-chain", testDeadChainTeleport(artifactPath));
        failures += report.record("exec/worn-direct", testWornDirectItem(artifactPath));
        failures += report.record("exec/worn-gate", testWornGate(artifactPath));
        failures += report.record("exec/no-player", testNoPlayer(artifactPath));
        failures += report.record("exec/fairy-ring", testFairyRingDial(artifactPath));
        failures += report.record("exec/dialogue-select-text", testDialogueSelectText(artifactPath));
        failures += report.record("exec/door-opens-short-shut", testDoorOpensShort(ctx, true));
        failures += report.record("exec/door-opens-short-already-open", testDoorOpensShort(ctx, false));
        failures += report.record("exec/long-hop-windup", testLongHopWindup(ctx));
        failures += report.record("exec/absurd-detour", testAbsurdDetour(artifactPath));
        failures += report.record("exec/last-door-shut", testLastDoor(ctx, Doorway::None, 0, "shut"));
        failures += report.record("exec/last-door-open", testLastDoor(ctx, Doorway::Open, 0, "open"));
        failures += report.record("exec/last-door-open-radius-1", testLastDoor(ctx, Doorway::Open, 1, "open"));
        failures += report.record("exec/last-door-shuts", testLastDoor(ctx, Doorway::ShutsOnWalk, 0, "shuts"));
        failures += report.record("exec/last-door-shuts-radius-1", testLastDoor(ctx, Doorway::ShutsOnWalk, 1, "shuts"));
        failures += report.record("exec/last-door-never-opens", testLastDoor(ctx, Doorway::NeverOpens, 1, "never-opens"));
        failures += report.record("exec/stand-in-climb", testClimbOntoStandIn(ctx));
        failures += report.record("exec/stand-in-teleport", testTeleportOntoStandIn(artifactPath));
        failures += report.record("exec/absent-chained-door", testAbsentChainedLastDoor(ctx, 2));
        return failures;
    }
}
