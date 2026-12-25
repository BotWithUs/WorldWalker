#include "cli/WallShapeTests.h"

#include "build/HopWorth.h"
#include "data/DoorEdges.h"
#include "data/DoorOptions.h"
#include "format/ClipFlags.h"
#include "format/WallApproach.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

// Phase 6b — Wall-shape unit tests over ww::data::doorEdgeMask.
//
// The wall-shape math is well-defined geometry: shape 0 = a single straight
// wall edge on one side; shape 1 = a single diagonal across one corner; shape
// 2 = an L-bend covering two adjacent sides; shape 3 = a thicker diagonal
// equivalent to shape 1 for collision purposes. Each rotation turns the pattern
// 90 degrees clockwise around the source tile.
//
// Every check below calls doorEdgeMask. The vendored reference values survive
// only as the EXPECTED side of the first check; nothing here re-derives what the
// function is supposed to return.
namespace
{
    using ww::data::doorEdgeMask;

    using ww::format::CLIP_WALL_E;
    using ww::format::CLIP_WALL_N;
    using ww::format::CLIP_WALL_NE;
    using ww::format::CLIP_WALL_NW;
    using ww::format::CLIP_WALL_S;
    using ww::format::CLIP_WALL_SE;
    using ww::format::CLIP_WALL_SW;
    using ww::format::CLIP_WALL_W;

    constexpr int kShapeCount    = 4;   // shapes 0..3 are the wall-bearing ones
    constexpr int kRotationCount = 4;

    // Vendored expected values: the own-tile wall bits the prior reference math
    // at collision_map.cpp:91 produces per (shape, rotation). Shapes 4..8 are
    // corner/diagonal decoration variants the reference maps onto shape 1 at the
    // call site; shapes 9..21 are objects and shape 22 is floor decoration —
    // none of those produce wall edges, which is the tail of this check.
    constexpr std::array<std::array<std::uint32_t, kRotationCount>, kShapeCount> kExpected{{
        // shape 0 — straight wall along one side.
        {{CLIP_WALL_W, CLIP_WALL_N, CLIP_WALL_E, CLIP_WALL_S}},
        // shape 1 — thin diagonal across one corner.
        {{CLIP_WALL_NW, CLIP_WALL_NE, CLIP_WALL_SE, CLIP_WALL_SW}},
        // shape 2 — L-bend covering two adjacent sides.
        {{CLIP_WALL_W | CLIP_WALL_N, CLIP_WALL_N | CLIP_WALL_E,
          CLIP_WALL_E | CLIP_WALL_S, CLIP_WALL_S | CLIP_WALL_W}},
        // shape 3 — thick diagonal; same collision as shape 1.
        {{CLIP_WALL_NW, CLIP_WALL_NE, CLIP_WALL_SE, CLIP_WALL_SW}},
    }};

    // Edge-pair contract: a wall edge on a tile is the same physical wall as the
    // opposing edge on the neighbour across it. Used to reflect a whole mask.
    struct PairRule
    {
        std::uint32_t flag;
        std::uint32_t opposite;
    };

    constexpr std::array<PairRule, 8> kPairRules{{
        {CLIP_WALL_N,  CLIP_WALL_S },
        {CLIP_WALL_S,  CLIP_WALL_N },
        {CLIP_WALL_E,  CLIP_WALL_W },
        {CLIP_WALL_W,  CLIP_WALL_E },
        {CLIP_WALL_NE, CLIP_WALL_SW},
        {CLIP_WALL_SW, CLIP_WALL_NE},
        {CLIP_WALL_NW, CLIP_WALL_SE},
        {CLIP_WALL_SE, CLIP_WALL_NW},
    }};

    // Every edge of `mask` replaced by the edge it reflects onto its neighbour.
    std::uint32_t reflectMask(std::uint32_t mask)
    {
        std::uint32_t out = 0u;
        for (const PairRule &rule : kPairRules)
        {
            if ((mask & rule.flag) != 0u)
            {
                out |= rule.opposite;
            }
        }
        return out;
    }

    // 90-degree CW turn of an edge bit. In RuneScape coordinates +Y is north and
    // the shape table steps rot 0 = W -> rot 1 = N -> rot 2 = E -> rot 3 = S,
    // which is W->N->E->S: a CW step in north-up view.
    // CW on cardinals: N->E, E->S, S->W, W->N. CW on diagonals: NW->NE->SE->SW.
    std::uint32_t rotateFlagCw(std::uint32_t flag)
    {
        std::uint32_t out = 0u;
        if ((flag & CLIP_WALL_N)  != 0u) { out |= CLIP_WALL_E;  }
        if ((flag & CLIP_WALL_E)  != 0u) { out |= CLIP_WALL_S;  }
        if ((flag & CLIP_WALL_S)  != 0u) { out |= CLIP_WALL_W;  }
        if ((flag & CLIP_WALL_W)  != 0u) { out |= CLIP_WALL_N;  }
        if ((flag & CLIP_WALL_NW) != 0u) { out |= CLIP_WALL_NE; }
        if ((flag & CLIP_WALL_NE) != 0u) { out |= CLIP_WALL_SE; }
        if ((flag & CLIP_WALL_SE) != 0u) { out |= CLIP_WALL_SW; }
        if ((flag & CLIP_WALL_SW) != 0u) { out |= CLIP_WALL_NW; }
        return out;
    }

    // Check 1 — production agrees with the vendored reference values, and every
    // shape outside 0..3 owns no wall edge at any rotation.
    int checkAgainstReference()
    {
        int failures = 0;
        for (int shape = 0; shape < kShapeCount; ++shape)
        {
            for (int rot = 0; rot < kRotationCount; ++rot)
            {
                const std::uint32_t got =
                    doorEdgeMask(static_cast<std::uint8_t>(shape),
                                 static_cast<std::uint8_t>(rot));
                const std::uint32_t want =
                    kExpected[static_cast<std::size_t>(shape)][static_cast<std::size_t>(rot)];
                if (got != want)
                {
                    std::printf("walltest: FAIL reference — shape=%d rot=%d doorEdgeMask=0x%08x,"
                                " expected 0x%08x\n", shape, rot, got, want);
                    ++failures;
                }
            }
        }
        for (int shape = 4; shape <= 22; ++shape)
        {
            for (int rot = 0; rot < kRotationCount; ++rot)
            {
                const std::uint32_t got =
                    doorEdgeMask(static_cast<std::uint8_t>(shape),
                                 static_cast<std::uint8_t>(rot));
                if (got != 0u)
                {
                    std::printf("walltest: FAIL reference — non-wall shape=%d rot=%d owns"
                                " edges 0x%08x\n", shape, rot, got);
                    ++failures;
                }
            }
        }
        return failures;
    }

    // Check 2 — reflection. A shape's edges reflected onto their neighbours are
    // the same edges the shape turned 180 degrees owns on its own tile, so a
    // single-side regression (one rotation's entry edited alone) breaks the pair.
    int checkReflectionInvariant(int shape)
    {
        int failures = 0;
        for (int rot = 0; rot < kRotationCount; ++rot)
        {
            const std::uint32_t mask =
                doorEdgeMask(static_cast<std::uint8_t>(shape), static_cast<std::uint8_t>(rot));
            const std::uint32_t opposed =
                doorEdgeMask(static_cast<std::uint8_t>(shape),
                             static_cast<std::uint8_t>((rot + 2) & 3));
            const std::uint32_t reflected = reflectMask(mask);
            if (reflected != opposed)
            {
                std::printf("walltest: FAIL reflection — shape=%d rot=%d mask=0x%08x reflects to"
                            " 0x%08x, but rot=%d owns 0x%08x\n",
                            shape, rot, mask, reflected, (rot + 2) & 3, opposed);
                ++failures;
            }
            if (mask == 0u)
            {
                std::printf("walltest: FAIL reflection — shape=%d rot=%d owns no wall edge\n",
                            shape, rot);
                ++failures;
            }
        }
        return failures;
    }

    // Check 3 — rotational symmetry. Rotation N is rotation 0 turned CW N times,
    // and the rotation field is two bits wide, so a full turn is the identity.
    int checkRotationInvariant(int shape)
    {
        int failures = 0;
        std::uint32_t expected = doorEdgeMask(static_cast<std::uint8_t>(shape), 0);
        for (int rot = 1; rot < kRotationCount; ++rot)
        {
            expected = rotateFlagCw(expected);
            const std::uint32_t got =
                doorEdgeMask(static_cast<std::uint8_t>(shape), static_cast<std::uint8_t>(rot));
            if (got != expected)
            {
                std::printf("walltest: FAIL rotation — shape=%d rot=%d doorEdgeMask=0x%08x,"
                            " CW-derived from rot 0 is 0x%08x\n", shape, rot, got, expected);
                ++failures;
            }
        }
        for (int rot = 0; rot < kRotationCount; ++rot)
        {
            const std::uint32_t base =
                doorEdgeMask(static_cast<std::uint8_t>(shape), static_cast<std::uint8_t>(rot));
            const std::uint32_t wrapped =
                doorEdgeMask(static_cast<std::uint8_t>(shape), static_cast<std::uint8_t>(rot + 4));
            if (base != wrapped)
            {
                std::printf("walltest: FAIL rotation — shape=%d rot=%d did not wrap to rot=%d\n",
                            shape, rot + 4, rot);
                ++failures;
            }
        }
        return failures;
    }

    // Check 4 — format::isWalkWithin, the bake's test for dropping a door
    // whose two sides share an area. A wall runs north-south between x = 0 and
    // x = 1 for |y| <= halfLength, on an open plane; the door is at y = 0, so
    // the way round goes over an end of the wall.
    int checkWalkRound()
    {
        struct Case
        {
            const char *name;
            int halfLength;
            bool isEndBlocked;   // a solid tile off each end, at x = 0
            float limit;
            bool expected;
        };
        // No diagonal may cut the wall's end, so half-length 3 costs 4 north,
        // 1 across and 4 south: 9. Half-length 5 costs 13.
        constexpr std::array<Case, 6> kCases{{
            {"no wall",                  -1, false, 1.0f,  true },
            {"short wall, enough",        3, false, 9.0f,  true },
            {"short wall, too few",       3, false, 8.9f,  false},
            {"long wall",                 5, false, 10.0f, false},
            {"long wall, larger limit",   5, false, 13.0f, true },
            {"blocked end costs more",    3, true,  9.0f,  false},
        }};
        int failures = 0;
        for (const Case &c : kCases)
        {
            const auto clipAt = [&c](int x, int y, int plane) -> std::uint32_t
            {
                const int fromEnd = (y < 0 ? -y : y) - c.halfLength;
                if (plane != 0 || (c.isEndBlocked && x == 0 && fromEnd == 1))
                {
                    return ww::format::CLIP_BLOCKED;
                }
                const bool isWalled = x == 0 && fromEnd <= 0;
                return isWalled ? static_cast<std::uint32_t>(CLIP_WALL_E) : 0u;
            };
            if (ww::format::isWalkWithin(clipAt, 0, 0, 1, 0, 0, c.limit) != c.expected)
            {
                std::printf("walltest: FAIL walk round — %s: expected %s within %.1f\n", c.name,
                            c.expected ? "a walk" : "no walk", c.limit);
                ++failures;
            }
        }
        std::printf("walltest: walk round a door — %d/%d cases ok\n",
                    static_cast<int>(kCases.size()) - failures, static_cast<int>(kCases.size()));
        return failures;
    }

    std::uint32_t wallToward(int dx, int dy)
    {
        if (dx != 0)
        {
            return dx > 0 ? ww::format::CLIP_WALL_E : ww::format::CLIP_WALL_W;
        }
        return dy > 0 ? ww::format::CLIP_WALL_N : ww::format::CLIP_WALL_S;
    }

    // Check 5: no diagonal slips round the end of a wall. Four edges meet at the
    // corner a diagonal crosses, two on the tile it leaves and two on the one it
    // enters. A wall on any one of them refuses the diagonal, whichever of the
    // edge's two tiles carries the bit (a reflection outside its square is
    // dropped), and leaves two straight steps round the other side.
    int checkWallEnds()
    {
        constexpr float kDiagonal = 1.42f;
        constexpr float kTwoStraight = 2.0f;
        // Each edge as a tile and the direction across it, in units of the
        // diagonal's own dx and dy.
        constexpr std::array<std::array<int, 4>, 4> kEdges{{
            {0, 0, 1, 0}, {0, 0, 0, 1}, {1, 0, 0, 1}, {0, 1, 1, 0},
        }};
        int total = 0;
        int failures = 0;
        const auto expectWalk = [&](const auto &clipAt, int dx, int dy, int edge, float limit,
                                    bool isExpected)
        {
            ++total;
            if (ww::format::isWalkWithin(clipAt, 0, 0, dx, dy, 0, limit) != isExpected)
            {
                std::printf("walltest: FAIL wall end, step (%d, %d), edge %d: expected %s within "
                            "%.2f\n", dx, dy, edge, isExpected ? "a walk" : "no walk", limit);
                ++failures;
            }
        };
        for (int diagonal = 0; diagonal < 4; ++diagonal)
        {
            const int dx = (diagonal & 1) != 0 ? 1 : -1;
            const int dy = (diagonal & 2) != 0 ? 1 : -1;
            const auto openAt = [](int, int, int) -> std::uint32_t { return 0u; };
            expectWalk(openAt, dx, dy, -1, kDiagonal, true);
            for (int side = 0; side < 8; ++side)
            {
                const std::array<int, 4> &edge = kEdges[static_cast<std::size_t>(side / 2)];
                const int acrossX = edge[2] * dx;
                const int acrossY = edge[3] * dy;
                const bool isFarSide = side % 2 != 0;
                const int wallX = edge[0] * dx + (isFarSide ? acrossX : 0);
                const int wallY = edge[1] * dy + (isFarSide ? acrossY : 0);
                const std::uint32_t wall = isFarSide ? wallToward(-acrossX, -acrossY)
                                                     : wallToward(acrossX, acrossY);
                const auto clipAt = [&](int x, int y, int) -> std::uint32_t
                {
                    return x == wallX && y == wallY ? wall : 0u;
                };
                expectWalk(clipAt, dx, dy, side / 2, kDiagonal, false);
                expectWalk(clipAt, dx, dy, side / 2, kTwoStraight, true);
            }
        }
        std::printf("walltest: wall ends, %d/%d cases ok\n", total - failures, total);
        return failures;
    }
}

// The rule that decides which wall locs are doors (data/DoorOptions.h): a door
// whose every option is a known dead end is dropped, and one with an option that
// lets a player through clicks that option. Runs on a hand-made table, so it
// needs no definitions.
namespace
{
    using ww::data::DoorVerdict;

    constexpr std::int32_t kDoor = 1;

    struct DoorOptionCase
    {
        const char *name;
        std::int32_t locId;
        std::vector<ww::data::OptionText> own;
        std::vector<std::vector<ww::data::OptionText>> morphs;
        std::uint8_t clicked;
        DoorVerdict verdict;
        std::uint8_t slot;
    };

    std::vector<DoorOptionCase> doorOptionCases()
    {
        constexpr auto kPass = DoorVerdict::Passable;
        constexpr auto kKeep = DoorVerdict::Unreviewed;
        constexpr auto kDrop = DoorVerdict::Impassable;
        return {
            {"open",                    kDoor, {{0, "Open"}}, {}, 0, kPass, 0},
            {"separator and case",      kDoor, {{0, "go_THROUGH"}}, {}, 0, kPass, 0},
            {"bank counter door",       24389, {{0, "Knock-at"}}, {}, 0, kDrop, 0},
            {"secret wall, same text",  26940, {{0, "Knock-at"}}, {}, 0, kPass, 0},
            {"kept until tried",        83498, {{0, "Unlock"}}, {}, 0, kPass, 0},
            {"same text elsewhere",     kDoor, {{0, "Unlock"}}, {}, 0, kDrop, 0},
            {"door placed open",        kDoor, {{0, "Close"}}, {}, 0, kDrop, 0},
            {"broken fence",            kDoor, {{2, "Repair"}}, {}, 2, kDrop, 2},
            {"passes in another slot",  kDoor, {{0, "Shout-through"}, {1, "Open"}}, {}, 0, kPass, 1},
            {"clicked slot is kept",    kDoor, {{0, "Pick-lock"}, {1, "Open"}}, {}, 0, kPass, 0},
            {"clicked beats lower",     kDoor, {{0, "Open"}, {1, "Enter"}}, {}, 1, kPass, 1},
            {"lowest passing slot",     kDoor, {{0, "Look"}, {3, "Enter"}, {2, "Open"}}, {}, 0, kPass, 2},
            {"unreviewed text is kept", kDoor, {{2, "Frobnicate"}}, {}, 2, kKeep, 2},
            {"unreviewed, dead end",    kDoor, {{0, "Close"}, {1, "Frobnicate"}}, {}, 0, kKeep, 0},
            {"unreviewed, way through", kDoor, {{0, "Frobnicate"}, {1, "Open"}}, {}, 0, kPass, 1},
            {"unreviewed morph",        kDoor, {}, {{{0, "Frobnicate"}}, {}}, 0, kKeep, 0},
            {"every option a dead end", kDoor, {{0, "Close"}, {1, "Knock"}}, {}, 0, kDrop, 0},
            {"door through a morph",    kDoor, {}, {{}, {{0, "Open"}}}, 0, kPass, 0},
            {"no morph passes",         kDoor, {}, {{{0, "Unfurl"}}, {}}, 0, kDrop, 0},
            {"no option anywhere",      kDoor, {}, {}, 0, kDrop, 0},
        };
    }

    int checkDoorOptions()
    {
        int failures = 0;
        for (const DoorOptionCase &c : doorOptionCases())
        {
            ww::data::OpTable table;
            ww::data::OpDefinition &door = table.locs[c.locId];
            door.options = c.own;
            std::vector<std::int32_t> morphIds;
            for (std::size_t i = 0; i < c.morphs.size(); ++i)
            {
                const std::int32_t morphId = 1000 + static_cast<std::int32_t>(i);
                morphIds.push_back(morphId);
                table.locs[morphId].options = c.morphs[i];
            }
            table.locs[c.locId].morphs = std::move(morphIds);
            const ww::data::DoorChoice got = ww::data::chooseDoorOption(table, c.locId, c.clicked);
            if (got.verdict != c.verdict || got.slot != c.slot)
            {
                std::printf("walltest: door option '%s' FAIL verdict=%d slot=%d\n",
                            c.name, static_cast<int>(got.verdict), static_cast<int>(got.slot));
                ++failures;
            }
        }
        // An id newer than the definitions is no evidence against the door.
        const ww::data::DoorChoice unknown = ww::data::chooseDoorOption({}, kDoor, 3);
        failures += unknown.verdict == DoorVerdict::UnknownDefinition && unknown.slot == 3 ? 0 : 1;
        // A text on both lists would silently count as passing.
        for (const std::string_view text : ww::data::kBlockedDoorOptions)
        {
            if (std::ranges::find(ww::data::kPassingDoorOptions, text)
                != std::end(ww::data::kPassingDoorOptions))
            {
                std::printf("walltest: door option '%s' is on both lists\n",
                            std::string(text).c_str());
                ++failures;
            }
        }
        return failures;
    }
}

// The rule that decides which crossings between two tiles of one area the bake
// keeps (build/HopWorth.h). The map is one north-south wall between x = 0 and
// x = 1 on open ground, so both its sides are in one area. In the cases that say
// so the wall counts as endless, and its sides as two areas.
namespace
{
    using ww::build::HopWorth;

    struct HopCase
    {
        const char *name;
        // A wall this far either side of y = 0 is walked round for 13 at
        // length 5 and 9 at length 3.
        int halfLength;
        std::array<int, 4> hop;   // from x, y to x, y
        const char *option;       // of the clicked slot
        bool hasRequirement;
        HopWorth expected;
        bool isOnMorph{};         // the option is on a loc the clicked one becomes
        bool isOriginBlocked{};
        float cost{3.0f};
        const char *otherOption{};  // of another slot
        bool isBetweenAreas{};
    };

    std::vector<HopCase> hopCases()
    {
        constexpr auto kEdge = HopWorth::Edge;
        constexpr auto kWalk = HopWorth::WalkSuffices;
        constexpr auto kUngated = HopWorth::UngatedObstacle;
        constexpr std::array<int, 4> kEast{0, 0, 1, 0};
        constexpr std::array<int, 4> kWest{1, 0, 0, 0};
        return {
            {"gate, going east",              5, kEast, "Open", false, kEdge},
            {"gate, going west",              5, kWest, "Open", false, kEdge},
            {"short way round, going east",   3, kEast, "Open", false, kWalk},
            {"short way round, going west",   3, kWest, "Open", false, kWalk},
            {"short way round, gated",        3, kEast, "Open", true, kWalk},
            {"hop dearer than the way round", 5, kEast, "Open", false, kWalk, false, false, 13.0f},
            {"round only by a cut, east",     5, kEast, "Open", false, kEdge, false, false, 12.5f},
            {"round only by a cut, west",     5, kWest, "Open", false, kEdge, false, false, 12.5f},
            {"blocked origin, going east",    5, kEast, "Open", false, kWalk, false, true},
            {"blocked origin, going west",    5, kWest, "Open", true, kWalk, false, true},
            {"two tiles across",              5, {0, 0, 2, 0}, "Open", false, kUngated},
            {"two tiles along",               5, {0, 0, 1, 2}, "Open", false, kUngated},
            {"two tiles across, gated",       5, {0, 0, 2, 0}, "Open", true, kEdge},
            {"32 tiles is not long",          5, {0, 0, 32, 0}, "Open", false, kUngated},
            {"33 tiles is long",              5, {0, 0, 33, 0}, "Open", false, kEdge},
            {"obstacle",                      5, kEast, "Squeeze-through", false, kUngated},
            {"obstacle, going west",          5, kWest, "Squeeze-through", false, kUngated},
            {"obstacle, gated",               5, kEast, "Squeeze-through", true, kEdge},
            {"obstacle on a morph",           5, kEast, "Squeeze-through", false, kUngated, true},
            {"obstacle on a morph, gated",    5, kEast, "Squeeze-through", true, kEdge, true},
            {"gate on a morph",               5, kEast, "Open", false, kEdge, true},
            {"obstacle in another slot",      5, kEast, "Open", false, kEdge, false, false, 3.0f,
             "Climb-over"},
            {"door between areas, east",      5, kEast, "Open", false, kWalk, false, false, 3.0f,
             nullptr, true},
            {"door between areas, west",      5, kWest, "Open", false, kWalk, false, false, 3.0f,
             nullptr, true},
            {"door between areas, gated",     5, kEast, "Open", true, kWalk, false, false, 3.0f,
             nullptr, true},
            {"33 tiles, between areas",       5, {0, 0, 33, 0}, "Open", false, kEdge, false, false,
             3.0f, nullptr, true},
        };
    }

    HopWorth judgeCase(const HopCase &c, bool hasDefinitions)
    {
        constexpr std::int32_t kLoc = 1;
        constexpr std::int32_t kMorph = 2;
        constexpr std::uint8_t kClicked = 1;
        ww::data::Transition t;
        t.originX = c.hop[0];
        t.originY = c.hop[1];
        t.destX = c.hop[2];
        t.destY = c.hop[3];
        t.objectId = kLoc;
        t.optionIndex = kClicked;
        t.cost = c.cost;
        t.requirements.resize(c.hasRequirement ? 1u : 0u);

        ww::data::OpTable table;
        ww::data::OpDefinition &loc = table.locs[kLoc];
        if (c.isOnMorph)
        {
            loc.morphs = {kMorph};
        }
        if (c.otherOption != nullptr)
        {
            loc.options.push_back({0, c.otherOption});
        }
        table.locs[c.isOnMorph ? kMorph : kLoc].options.push_back({kClicked, c.option});

        const auto isBlockedAt = [&c](int x, int y)
        {
            return c.isOriginBlocked && x == c.hop[0] && y == c.hop[1];
        };
        const auto clipAt = [&](int x, int y, int plane) -> std::uint32_t
        {
            const bool isBlocked = isBlockedAt(x, y);
            const bool isWalled = x == 0 && y >= -c.halfLength && y <= c.halfLength;
            const std::uint32_t wall = isWalled ? static_cast<std::uint32_t>(CLIP_WALL_E) : 0u;
            return plane != 0 || isBlocked ? wall | ww::format::CLIP_BLOCKED : wall;
        };
        const auto areaAt = [&](int x, int y, int plane) -> std::int32_t
        {
            const std::int32_t side = c.isBetweenAreas && x > 0 ? 1 : 0;
            return plane != 0 || isBlockedAt(x, y) ? -1 : side;
        };
        return ww::build::judgeHop(clipAt, areaAt, t, hasDefinitions ? &table : nullptr);
    }

    int checkHopRule()
    {
        std::vector<HopCase> cases = hopCases();
        // Each word on its own, so that none can go missing from the list.
        for (const char *option : {"Jump-over", "Squeeze-past", "Climb-into", "Crawl-through",
                                   "Traverse", "Cross", "Step-over", "Swing-on", "Balance-across",
                                   "Vault", "Scale", "Leap_across", "Grapple", "Slash"})
        {
            cases.push_back({option, 5, {0, 0, 1, 0}, option, false, HopWorth::UngatedObstacle});
        }
        int failures = 0;
        for (const HopCase &c : cases)
        {
            const HopWorth got = judgeCase(c, true);
            if (got != c.expected)
            {
                std::printf("walltest: FAIL same-area hop '%s': verdict %d, expected %d\n",
                            c.name, static_cast<int>(got), static_cast<int>(c.expected));
                ++failures;
            }
        }
        // With no definitions nothing marks an obstacle, so it counts as a door.
        const HopCase unnamed{"no definitions", 5, {0, 0, 1, 0}, "Squeeze-through", false,
                              HopWorth::Edge};
        if (judgeCase(unnamed, false) != unnamed.expected)
        {
            std::printf("walltest: FAIL same-area hop '%s'\n", unnamed.name);
            ++failures;
        }
        const int total = static_cast<int>(cases.size()) + 1;
        std::printf("walltest: same-area hops — %d/%d cases ok\n", total - failures, total);
        return failures;
    }
}

int runWallShapeTests()
{
    std::printf("walltest: %d (shape, rotation) cases under test against ww::data::doorEdgeMask\n",
                kShapeCount * kRotationCount);

    const int refFail = checkAgainstReference();
    std::printf("walltest: vendored reference values — %d/%d cases ok\n",
                (kShapeCount * kRotationCount) - refFail, kShapeCount * kRotationCount);

    int reflectOk = 0;
    int rotOk = 0;
    int reflectFail = 0;
    int rotFail = 0;
    for (int shape = 0; shape < kShapeCount; ++shape)
    {
        const int r = checkReflectionInvariant(shape);
        reflectFail += r;
        reflectOk += (r == 0) ? 1 : 0;
        const int t = checkRotationInvariant(shape);
        rotFail += t;
        rotOk += (t == 0) ? 1 : 0;
    }
    std::printf("walltest: reflection invariant — %d/%d shapes ok\n", reflectOk, kShapeCount);
    std::printf("walltest: rotational symmetry — %d/%d shapes ok\n", rotOk, kShapeCount);

    const int optionFail = checkDoorOptions();
    std::printf("walltest: door options — %d failure(s)\n", optionFail);

    const int totalFail = refFail + reflectFail + rotFail + optionFail + checkWalkRound()
                        + checkWallEnds() + checkHopRule();
    if (totalFail == 0)
    {
        std::printf("walltest: PASS (all invariants hold)\n");
        return 0;
    }
    std::printf("walltest: FAIL (%d failures)\n", totalFail);
    return 1;
}
