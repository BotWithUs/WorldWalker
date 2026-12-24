#include "cli/RouteAgreementTests.h"

#include "cli/PlainSearch.h"
#include "cli/SyntheticMap.h"
#include "format/Artifact.h"
#include "format/ArtifactReader.h"
#include "runtime/CapabilitySnapshot.h"
#include "runtime/PathAssembler.h"
#include "runtime/RouteSearch.h"
#include "runtime/SearchContext.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace
{
    using ww::cli::PlainSearch;
    using ww::cli::SyntheticMap;
    using Box = SyntheticMap::Box;
    using Tile = SyntheticMap::Tile;

    // The maps lie over map squares (10..12, 10..11).
    constexpr std::int32_t kBase = 640;
    constexpr std::int32_t kWidth = 192;
    constexpr std::int32_t kHeight = 128;
    constexpr Box kWindow{ kBase, kBase, kBase + kWidth - 1, kBase + kHeight - 1 };

    // The planner leaves a plan alone for a gain under 0.01, and adds floats.
    constexpr double kTolerance = 0.02;

    struct Query
    {
        Tile start{};
        Tile goal{};
        std::vector<Box> avoid;
    };

    // A map planned both ways.
    class Contest
    {
    public:
        explicit Contest(const SyntheticMap &drawn)
            : map(drawn),
              plain(map, kWindow),
              path(std::filesystem::temp_directory_path() / "wwcli_routes_contest.wwa")
        {
            map.write(path.string());
            reader = std::make_unique<ww::format::ArtifactReader>(path.string());
            context = std::make_unique<ww::runtime::SearchContext>(*reader);
        }

        ~Contest()
        {
            context.reset();
            reader.reset();
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }

        Contest(const Contest &) = delete;
        Contest &operator=(const Contest &) = delete;

        std::optional<double> planned(const Query &q)
        {
            ww::runtime::CapabilitySnapshot snapshot;
            snapshot.admitEveryRequirement();
            std::vector<ww::format::WildernessRegion> boxes;
            for (const Box &box : q.avoid)
            {
                ww::format::WildernessRegion region{};
                region.minX = box.minX;
                region.minY = box.minY;
                region.maxX = box.maxX;
                region.maxY = box.maxY;
                region.planeMax = 3;
                boxes.push_back(region);
            }
            snapshot.setAvoidBoxes(boxes);
            ww::runtime::Plan plan;
            const bool isOk = context->assembler.assemble(q.start.x, q.start.y, 0, q.goal.x, q.goal.y, 0,
                                                          &snapshot, plan);
            return isOk ? std::optional<double>(plan.cost) : std::nullopt;
        }

        // The plan without the exact search's help.
        std::optional<double> plannedByAreas(const Query &q)
        {
            context->assembler.exactSearch().setTileCap(0);
            const std::optional<double> cost = planned(q);
            context->assembler.exactSearch().setTileCap(ww::runtime::RouteSearch::kTileCap);
            return cost;
        }

        std::optional<double> cheapest(const Query &q)
        {
            return plain.cheapest(q.start, q.goal, q.avoid);
        }

        bool isLinked(const Tile &tile) const
        {
            return plain.isLinked(tile);
        }

    private:
        SyntheticMap map;
        PlainSearch plain;
        std::filesystem::path path;
        std::unique_ptr<ww::format::ArtifactReader> reader;
        std::unique_ptr<ww::runtime::SearchContext> context;
    };

    std::string textOf(const std::optional<double> &cost)
    {
        return cost ? std::to_string(*cost) : "no route";
    }

    bool isSameCost(const std::optional<double> &a, const std::optional<double> &b)
    {
        return a.has_value() == b.has_value() && (!a || std::abs(*a - *b) <= kTolerance);
    }

    int report(bool isPass, const char *name, const std::string &detail)
    {
        std::printf("  routes: %s %-34s %s\n", isPass ? "PASS" : "FAIL", name, detail.c_str());
        return isPass ? 0 : 1;
    }

    Tile at(std::int32_t x, std::int32_t y)
    {
        return { kBase + x, kBase + y };
    }

    Box box(std::int32_t minX, std::int32_t minY, std::int32_t maxX, std::int32_t maxY)
    {
        return { kBase + minX, kBase + minY, kBase + maxX, kBase + maxY };
    }

    // Planned, plain and the cost worked out by hand all agree.
    int expectSame(const char *name, const SyntheticMap &drawn, const Query &q, double low, double high)
    {
        Contest contest(drawn);
        const std::optional<double> planned = contest.planned(q);
        const std::optional<double> plain = contest.cheapest(q);
        const bool isPass = isSameCost(planned, plain) && plain && *plain >= low && *plain <= high;
        return report(isPass, name,
                      "planned " + textOf(planned) + ", plain search " + textOf(plain) + ", want "
                          + std::to_string(low) + ".." + std::to_string(high));
    }

    // Two doors land on one tile of the hall. The dear one is beside the start,
    // so its price for that tile comes first; the cheap one is 22 tiles off and
    // betters it by 5.
    int checkReachedAgain()
    {
        SyntheticMap map;
        map.open(box(5, 5, 105, 7));
        map.open(box(5, 11, 105, 13));
        map.open(box(103, 8, 105, 10));
        map.open(box(5, 30, 25, 32));
        map.addDoor(at(8, 7), at(6, 31), 30.0f);
        map.addDoor(at(30, 7), at(6, 31), 3.0f);
        map.addDoor(at(24, 31), at(8, 11), 3.0f);
        return expectSame("tile reached again, cheaper", map, { at(8, 6), at(8, 12), {} }, 46.0, 49.0);
    }

    // The corridors end at a square's edge, and the door's object stands in the
    // solid tile on the other side of it. Without that door it is a walk of
    // about 80.
    int checkCrossingOverEdge()
    {
        SyntheticMap map;
        map.open(box(20, 5, 63, 7));
        map.open(box(20, 11, 63, 13));
        map.open(box(20, 8, 22, 10));
        map.open(box(70, 5, 90, 7));
        map.addDoor(at(64, 6), at(72, 6), 3.0f);
        map.addDoor(at(72, 7), at(60, 11), 3.0f);
        return expectSame("crossing over a square's edge", map, { at(60, 6), at(60, 12), {} }, 10.0, 13.0);
    }

    // Every tile of the way lies in one square, and the avoid area that makes 45
    // of them dearer begins in the next.
    int checkFenceOverEdge()
    {
        SyntheticMap map;
        map.open(box(62, 2, 66, 60));
        return expectSame("avoid area over a square's edge", map,
                          { at(62, 4), at(62, 56), { box(64, 10, 66, 50) } }, 186.0, 188.0);
    }

    // ---- Maps drawn at random -------------------------------------------------

    // The same numbers with every standard library, unlike its distributions.
    class Dice
    {
    public:
        explicit Dice(std::uint32_t seed)
            : engine(seed)
        {
        }

        std::int32_t between(std::int32_t low, std::int32_t high)
        {
            return low + static_cast<std::int32_t>(engine() % static_cast<std::uint32_t>(high - low + 1));
        }

        bool isOneIn(std::int32_t n)
        {
            return between(1, n) == 1;
        }

    private:
        std::mt19937 engine;
    };

    struct Drawing
    {
        SyntheticMap map;
        std::vector<Tile> ground;  // every open tile

        const Tile &anyTile(Dice &dice) const
        {
            return ground[static_cast<std::size_t>(dice.between(0, static_cast<std::int32_t>(ground.size()) - 1))];
        }
    };

    // Half corridors, half rooms. Those that cross are one area, often with a
    // long way round between two of its tiles.
    void drawRooms(Dice &dice, Drawing &outDrawing)
    {
        constexpr int kRooms = 16;
        for (int i = 0; i < kRooms; ++i)
        {
            const bool isCorridor = dice.isOneIn(2);
            const std::int32_t length = isCorridor ? dice.between(25, 90) : dice.between(5, 22);
            const std::int32_t breadth = isCorridor ? dice.between(1, 3) : dice.between(5, 22);
            const bool isUpright = dice.isOneIn(2);
            const std::int32_t w = isUpright ? breadth : length;
            const std::int32_t h = isUpright ? length : breadth;
            const std::int32_t x = dice.between(0, kWidth - w);
            const std::int32_t y = dice.between(0, kHeight - h);
            outDrawing.map.open(box(x, y, x + w - 1, y + h - 1));
        }
        for (std::int32_t x = kWindow.minX; x <= kWindow.maxX; ++x)
        {
            for (std::int32_t y = kWindow.minY; y <= kWindow.maxY; ++y)
            {
                if (outDrawing.map.isOpen(x, y))
                {
                    outDrawing.ground.push_back({ x, y });
                }
            }
        }
    }

    // Doors on open ground and doors on a solid object beside it; one in five
    // is dear. Every other map has a teleport.
    Drawing drawMap(Dice &dice)
    {
        constexpr int kDoors = 26;
        Drawing drawing;
        drawRooms(dice, drawing);
        for (int i = 0; i < kDoors; ++i)
        {
            Tile origin = drawing.anyTile(dice);
            if (dice.isOneIn(2))
            {
                while (drawing.map.isOpen(origin.x, origin.y))
                {
                    ++origin.x;
                }
            }
            const std::int32_t cost = dice.isOneIn(5) ? dice.between(10, 40) : dice.between(1, 6);
            drawing.map.addDoor(origin, drawing.anyTile(dice), static_cast<float>(cost));
        }
        if (dice.isOneIn(2))
        {
            drawing.map.addTeleport(drawing.anyTile(dice), static_cast<float>(dice.between(15, 60)));
        }
        return drawing;
    }

    Query drawQuery(Dice &dice, const Drawing &drawing)
    {
        Query q{ drawing.anyTile(dice), drawing.anyTile(dice), {} };
        for (int boxes = dice.between(-2, 3); boxes > 0; --boxes)
        {
            const Tile &corner = drawing.anyTile(dice);
            q.avoid.push_back({ corner.x, corner.y, corner.x + dice.between(0, 14), corner.y + dice.between(0, 14) });
        }
        return q;
    }

    struct Tally
    {
        int queries{0};
        int routes{0};
        int bettered{0};  // the exact search improved on the area graph's plan
        int wrong{0};
    };

    void contestQuery(Contest &contest, const Query &q, int mapNumber, Tally &ioTally)
    {
        constexpr int kMostShown = 5;
        const std::optional<double> plain = contest.cheapest(q);
        const std::optional<double> planned = contest.planned(q);
        const std::optional<double> byAreas = contest.plannedByAreas(q);
        ++ioTally.queries;
        ioTally.routes += plain ? 1 : 0;
        ioTally.bettered += plain && !isSameCost(byAreas, plain) ? 1 : 0;
        if (isSameCost(planned, plain))
        {
            return;
        }
        if (++ioTally.wrong <= kMostShown)
        {
            std::printf("  routes:   map %d, (%d,%d) to (%d,%d), %zu avoid areas: planned %s, plain search %s\n",
                        mapNumber, q.start.x, q.start.y, q.goal.x, q.goal.y, q.avoid.size(),
                        textOf(planned).c_str(), textOf(plain).c_str());
        }
    }

    int checkRandomMaps()
    {
        constexpr std::uint32_t kSeed = 86;
        constexpr int kMaps = 120;
        constexpr int kQueries = 25;
        // Fewer would mean that the maps no longer test the exact search.
        constexpr int kLeastBettered = 200;
        Dice dice(kSeed);
        Tally tally;
        for (int mapNumber = 0; mapNumber < kMaps; ++mapNumber)
        {
            const Drawing drawing = drawMap(dice);
            Contest contest(drawing.map);
            for (int i = 0; i < kQueries; ++i)
            {
                const Query q = drawQuery(dice, drawing);
                if (contest.isLinked(q.start) && contest.isLinked(q.goal))
                {
                    contestQuery(contest, q, mapNumber, tally);
                }
            }
        }
        const std::string detail = std::to_string(tally.queries) + " queries, " + std::to_string(tally.routes)
            + " with a route, " + std::to_string(tally.bettered) + " bettered by the exact search, "
            + std::to_string(tally.wrong) + " not the plain search's cost";
        return report(tally.wrong == 0 && tally.bettered >= kLeastBettered, "random maps, against a plain search",
                      detail);
    }
}

int runRouteAgreementTests()
{
    int failures = 0;
    failures += checkReachedAgain();
    failures += checkCrossingOverEdge();
    failures += checkFenceOverEdge();
    failures += checkRandomMaps();
    return failures;
}
