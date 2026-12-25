#include "cli/F2pTests.h"

#include "cli/F2pPlannerTests.h"

#include "c_api/worldwalker_c.h"
#include "data/DatasetLoader.h"
#include "data/F2pZones.h"
#include "data/Transitions.h"
#include "format/Artifact.h"
#include "format/ArtifactReader.h"
#include "format/F2pLand.h"
#include "format/MoveCategory.h"
#include "runtime/CapabilitySnapshot.h"
#include "runtime/RuntimeTeleports.h"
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
#include <fstream>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
    using ww::format::F2pBoxRecord;
    using ww::format::F2pLand;
    using ww::format::LandClass;
    using ww::format::MoveCategory;

    // Cache enum 12260 CHEEVO_LODESTONE_FREE, by the names item_teleports.json
    // uses. The only lodestones a free-to-play plan may seed.
    const std::set<std::string> kFreeLodestones = {
        "Al Kharid", "Ashdale", "Burthorpe", "Draynor Village", "Edgeville", "Falador",
        "Lumbridge", "Port Sarim", "Taverley", "Varrock", "Wilderness Crater",
    };
    // Cache enum 12261 CHEEVO_LODESTONE_MEMBERS.
    const std::set<std::string> kMembersLodestones = {
        "Ardougne", "Bandit Camp", "Canifis", "Catherby", "Eagles' Peak", "Fremennik Province",
        "Karamja", "Lunar Isle", "Oo'glog", "Prifddinas", "Seers' Village", "Tirannwn",
        "Yanille", "Menaphos", "Anachronia",
    };

    int fail(const std::string &message)
    {
        std::printf("f2p: FAIL %s\n", message.c_str());
        return 1;
    }

    int expect(bool isOk, const std::string &message)
    {
        if (isOk)
        {
            return 0;
        }
        return fail(message);
    }

    F2pBoxRecord box(int32_t minX, int32_t minY, int32_t maxX, int32_t maxY, uint8_t planeMin,
                     uint8_t planeMax)
    {
        F2pBoxRecord b{};
        b.minX = minX;
        b.minY = minY;
        b.maxX = maxX;
        b.maxY = maxY;
        b.planeMin = planeMin;
        b.planeMax = planeMax;
        return b;
    }

    std::string tileText(int32_t x, int32_t y, int32_t plane)
    {
        return "(" + std::to_string(x) + "," + std::to_string(y) + ",p" + std::to_string(plane) + ")";
    }

    // ---- Land geometry ------------------------------------------------------

    bool isFreeByBrute(std::span<const F2pBoxRecord> zones, std::span<const F2pBoxRecord> holes,
                       int32_t x, int32_t y, int32_t plane)
    {
        const auto inside = [&](const F2pBoxRecord &b)
        {
            return plane >= b.planeMin && plane <= b.planeMax && x >= b.minX && x <= b.maxX
                && y >= b.minY && y <= b.maxY;
        };
        return std::any_of(zones.begin(), zones.end(), inside)
            && std::none_of(holes.begin(), holes.end(), inside);
    }

    // The per-square index must answer every tile exactly as the boxes do.
    int checkLandAgainstBrute(const F2pLand &land)
    {
        std::mt19937 rng(20261007u);
        std::uniform_int_distribution<int32_t> coord(-8, 400);
        std::uniform_int_distribution<int32_t> plane(0, 3);
        int failures = 0;
        for (int i = 0; i < 20000 && failures < 5; ++i)
        {
            const int32_t x = coord(rng);
            const int32_t y = coord(rng);
            const int32_t p = plane(rng);
            if (land.isFreeToPlay(x, y, p) != isFreeByBrute(land.zones(), land.holes(), x, y, p))
            {
                failures += fail("land: index disagrees with the boxes at " + tileText(x, y, p));
            }
        }
        return failures;
    }

    int checkLandGeometry()
    {
        const std::array<F2pBoxRecord, 2> zones = {box(0, 0, 99, 99, 0, 3),
                                                   box(192, 0, 255, 63, 0, 0)};
        const std::array<F2pBoxRecord, 1> holes = {box(10, 10, 19, 19, 0, 0)};
        const F2pLand land(zones, holes);
        int failures = 0;
        failures += expect(land.isFreeToPlay(5, 5, 0), "land: (5,5,0) should be free");
        failures += expect(!land.isFreeToPlay(15, 15, 0), "land: the hole should be members");
        failures += expect(land.isFreeToPlay(15, 15, 1), "land: the hole is plane 0 only");
        failures += expect(!land.isFreeToPlay(150, 50, 0), "land: between zones is members");
        failures += expect(land.isFreeToPlay(255, 63, 0), "land: a zone's max corner is inside");
        failures += expect(!land.isFreeToPlay(256, 63, 0), "land: one past the max is outside");
        failures += expect(!land.isFreeToPlay(192, 0, 1), "land: a plane-0 zone is not plane 1");
        failures += expect(!land.isFreeToPlay(-1, 5, 0), "land: a negative tile is members");
        failures += expect(land.classify(192, 0, 255, 63, 0) == LandClass::FreeToPlay,
                           "land: a square one zone covers is FreeToPlay");
        failures += expect(land.classify(0, 0, 63, 63, 0) == LandClass::Mixed,
                           "land: a square holding a hole is Mixed");
        failures += expect(land.classify(20, 20, 30, 30, 1) == LandClass::FreeToPlay,
                           "land: plane 1 has no hole");
        failures += expect(land.classify(128, 128, 191, 191, 0) == LandClass::Members,
                           "land: a square no zone touches is Members");
        failures += expect(land.classify(64, 0, 127, 63, 1) == LandClass::Mixed,
                           "land: a square a zone edge crosses is Mixed");
        failures += checkLandAgainstBrute(land);
        const F2pLand none;
        failures += expect(!none.isFreeToPlay(5, 5, 0), "land: no zones means no free land");
        std::printf("f2p: land geometry %s\n", failures == 0 ? "PASS" : "FAIL");
        return failures;
    }

    // ---- The members rule ---------------------------------------------------

    ww::format::TransitionRecord transition(int32_t ox, int32_t oy, int32_t dx, int32_t dy,
                                            bool isGlobal)
    {
        ww::format::TransitionRecord t{};
        t.flags = isGlobal ? ww::format::kTransitionFlagGlobalOrigin : 0u;
        t.originX = ox;
        t.originY = oy;
        t.destX = dx;
        t.destY = dy;
        return t;
    }

    int checkMembersRule()
    {
        const std::array<F2pBoxRecord, 1> zones = {box(0, 0, 99, 99, 0, 3)};
        const F2pLand land(zones, {});
        using ww::format::isMembersOnly;
        const auto inside = transition(10, 10, 20, 20, false);
        const auto toOutside = transition(10, 10, 500, 20, false);
        const auto fromOutside = transition(500, 10, 20, 20, false);
        const auto globalIn = transition(500, 500, 20, 20, true);
        int failures = 0;
        failures += expect(!isMembersOnly(inside, MoveCategory::Transports, -1, &land),
                           "rule: free land both ends is free");
        failures += expect(isMembersOnly(inside, MoveCategory::Charters, -1, &land),
                           "rule: a charter is members anywhere");
        failures += expect(isMembersOnly(inside, MoveCategory::FairyRings, -1, nullptr),
                           "rule: a fairy ring is members with no land");
        failures += expect(!isMembersOnly(inside, MoveCategory::Charters, 0, &land),
                           "rule: \"members\": false beats the network rule");
        failures += expect(isMembersOnly(inside, MoveCategory::Doors, 1, &land),
                           "rule: \"members\": true beats geography");
        failures += expect(isMembersOnly(toOutside, MoveCategory::Doors, -1, &land),
                           "rule: a members destination is members");
        failures += expect(isMembersOnly(fromOutside, MoveCategory::Doors, -1, &land),
                           "rule: a members origin is members");
        failures += expect(!isMembersOnly(globalIn, MoveCategory::Teleports, -1, &land),
                           "rule: a global teleport's origin is not tested");
        failures += expect(!isMembersOnly(toOutside, MoveCategory::Doors, -1, nullptr),
                           "rule: no land, no geography");
        std::printf("f2p: members rule %s\n", failures == 0 ? "PASS" : "FAIL");
        return failures;
    }

    // ---- The bit in a snapshot ----------------------------------------------

    int checkSnapshotBit()
    {
        const std::array<uint8_t, 3> categories = {
            static_cast<uint8_t>(MoveCategory::Transports),
            static_cast<uint8_t>(MoveCategory::Charters),
            static_cast<uint8_t>(MoveCategory::Doors)};
        const std::array<uint8_t, 3> membersOnly = {0u, 1u, 1u};
        ww::runtime::CapabilitySnapshot s;
        int failures = 0;
        s.disableMoves(0u, categories, membersOnly);
        failures += expect(!s.isTransitionExcluded(1) && !s.isRestrictedToFreeToPlay(),
                           "snapshot: mask 0 refuses nothing");
        s.disableMoves(ww::format::kRestrictFreeToPlay, categories, membersOnly);
        failures += expect(s.isRestrictedToFreeToPlay() && !s.isTransitionExcluded(0)
                               && s.isTransitionExcluded(1) && s.isTransitionExcluded(2),
                           "snapshot: the bit refuses exactly the members-only transitions");
        s.disableMoves(1u << static_cast<uint32_t>(MoveCategory::Doors), categories, membersOnly);
        failures += expect(!s.isTransitionExcluded(1) && s.isTransitionExcluded(2),
                           "snapshot: a category bit alone is unchanged by membersOnly");
        failures += expect(WW_RESTRICT_FREE_TO_PLAY == ww::format::kRestrictFreeToPlay
                               && (WW_RESTRICT_FREE_TO_PLAY >> WW_MOVE_COUNT) != 0u,
                           "snapshot: the bit sits clear of every WW_MOVE_* category");
        std::printf("f2p: snapshot bit %s\n", failures == 0 ? "PASS" : "FAIL");
        return failures;
    }

    // ---- The loader -----------------------------------------------------------

    void writeFile(const std::filesystem::path &path, std::string_view text)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }

    constexpr std::string_view kSpellFixture = R"({"teleports": [
      {"name": "a", "members": true,  "dest_x": 1, "dest_y": 1, "dest_plane": 0, "chain": [{"wait": 1}]},
      {"name": "b", "members": false, "dest_x": 2, "dest_y": 2, "dest_plane": 0, "chain": [{"wait": 1}]},
      {"name": "c",                   "dest_x": 3, "dest_y": 3, "dest_plane": 0, "chain": [{"wait": 1}]},
      {"name": "d", "members": "yes", "dest_x": 4, "dest_y": 4, "dest_plane": 0, "chain": [{"wait": 1}]}
    ]})";

    constexpr std::string_view kLodestoneFixture = R"({"lodestones": {
      "config": {"open_interface": 1465, "open_component": 34, "select_interface": 1092},
      "destinations": [{"name": "L", "members": true, "x": 5, "y": 5, "plane": 0, "component": 9,
                        "routes": [{"chain": [{"wait": 1}]}]}]}})";

    int checkLoaderFlags(const std::filesystem::path &dir)
    {
        writeFile(dir / "spell_teleports.json", kSpellFixture);
        writeFile(dir / "item_teleports.json", kLodestoneFixture);
        int failures = 0;
        bool isThrown = false;
        try
        {
            (void)ww::data::loadGlobalTeleports(dir.string(), ww::data::RowFaultPolicy::Throw);
        }
        catch (const std::exception &)
        {
            isThrown = true;
        }
        failures += expect(isThrown, "loader: a non-boolean \"members\" fails a Throw load");
        const ww::data::LoadedDatasets loaded =
            ww::data::loadGlobalTeleports(dir.string(), ww::data::RowFaultPolicy::ExcludeRow);
        const auto &t = loaded.model.transitions;
        // Spells a, b, c, then the lodestone's route and its map chain.
        const bool isShaped = t.size() == 5 && loaded.excludedRows.size() == 1;
        failures += expect(isShaped, "loader: expected 5 transitions and 1 excluded row");
        if (isShaped)
        {
            failures += expect(t[0].membersOverride == 1 && t[1].membersOverride == 0
                                   && t[2].membersOverride == -1,
                               "loader: true / false / absent read as 1 / 0 / -1");
            failures += expect(t[3].membersOverride == 1 && t[4].membersOverride == 1,
                               "loader: a lodestone's routes inherit its flag");
        }
        return failures;
    }

    int checkZonesLoader(const std::filesystem::path &dir)
    {
        std::filesystem::remove(dir / "spell_teleports.json");
        std::filesystem::remove(dir / "item_teleports.json");
        writeFile(dir / "f2p_zones.json",
                  R"({"zones": [{"name": "z", "source": "s", "min_x": 1, "min_y": 2,
                     "max_x": 3, "max_y": 4, "plane_min": 0, "plane_max": 3}],
                     "members_holes": [{"name": "h", "source": "s", "min_x": 2, "min_y": 2,
                     "max_x": 2, "max_y": 2}]})");
        const ww::data::LoadedDatasets loaded = ww::data::loadDatasets(dir.string());
        int failures = expect(loaded.f2pZones.zones.size() == 1 && loaded.f2pZones.holes.size() == 1
                                  && loaded.f2pZones.zones[0].planeMax == 3,
                              "loader: f2p_zones.json zones and holes");
        writeFile(dir / "f2p_zones.json",
                  R"({"zones": [{"name": "z", "min_x": 1, "min_y": 2, "max_x": 3, "max_y": 4}]})");
        bool isThrown = false;
        try
        {
            (void)ww::data::loadDatasets(dir.string());
        }
        catch (const std::exception &)
        {
            isThrown = true;
        }
        failures += expect(isThrown, "loader: a zone box without a source is refused");
        return failures;
    }

    int checkLoader()
    {
        std::error_code ec;
        const std::filesystem::path dir = std::filesystem::temp_directory_path(ec)
            / ("wwcli-f2p-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(dir, ec);
        if (ec)
        {
            return fail("loader: cannot create a fixture directory");
        }
        int failures = 0;
        try
        {
            failures += checkLoaderFlags(dir);
            failures += checkZonesLoader(dir);
        }
        catch (const std::exception &e)
        {
            failures += fail(std::string("loader: unexpected exception: ") + e.what());
        }
        std::filesystem::remove_all(dir, ec);
        std::printf("f2p: loader %s\n", failures == 0 ? "PASS" : "FAIL");
        return failures;
    }

    // ---- The shipped datasets -------------------------------------------------

    std::filesystem::path findShippedDatasets()
    {
        std::error_code ec;
        std::filesystem::path at = std::filesystem::current_path(ec);
        while (!ec && !at.empty())
        {
            if (std::filesystem::exists(at / "datasets" / "f2p_zones.json", ec))
            {
                return at / "datasets";
            }
            if (at == at.parent_path())
            {
                break;
            }
            at = at.parent_path();
        }
        return {};
    }

    F2pLand landOf(const ww::data::F2pZonesModel &model)
    {
        const auto encode = [](const ww::data::F2pBox &b)
        {
            return box(b.minX, b.minY, b.maxX, b.maxY, b.planeMin, b.planeMax);
        };
        std::vector<F2pBoxRecord> zones;
        std::vector<F2pBoxRecord> holes;
        std::transform(model.zones.begin(), model.zones.end(), std::back_inserter(zones), encode);
        std::transform(model.holes.begin(), model.holes.end(), std::back_inserter(holes), encode);
        return F2pLand(zones, holes);
    }

    struct TestTile
    {
        const char *name;
        int32_t x;
        int32_t y;
        int32_t plane;
        bool isFree;
    };

    // The brief's tiles, and a few the routes it names must cross.
    constexpr std::array<TestTile, 25> kTestTiles = {{
        {"Lumbridge", 3222, 3218, 0, true},
        {"Varrock", 3212, 3428, 0, true},
        {"Draynor", 3093, 3245, 0, true},
        {"Edgeville", 3094, 3492, 0, true},
        {"Falador", 2965, 3380, 0, true},
        {"Taverley", 2895, 3450, 0, true},
        {"Taverley Dungeon entrance", 2879, 3459, 0, true},
        {"Burthorpe", 2899, 3544, 0, true},
        {"Port Sarim", 3010, 3220, 0, true},
        {"Wilderness", 3100, 3680, 0, true},
        {"Shantay Pass north", 3303, 3120, 0, true},
        {"Musa Point", 2918, 3176, 0, true},
        {"south of Shantay Pass", 3304, 3110, 0, false},
        {"Digsite (free since Archaeology, 2020)", 3360, 3420, 0, true},
        {"Fort Forinthry courtyard", 3305, 3553, 0, true},
        {"Fort Forinthry lodestone", 3298, 3526, 0, true},
        {"Lumbridge Swamp Caves", 3170, 9570, 0, false},
        {"Entrana", 2838, 3360, 0, false},
        {"Brimhaven", 2760, 3238, 0, false},
        {"Taverley Dungeon", 2875, 9880, 0, false},
        {"Catherby", 2810, 3440, 0, false},
        {"Death Plateau", 2865, 3590, 0, false},
        {"Canifis", 3500, 3490, 0, false},
        {"Ardougne", 2660, 3305, 0, false},
        {"White Wolf Mountain", 2848, 3498, 0, false},
    }};

    // Tiles whose class does not come from the table: cache enum 16857
    // TRAIL_COMPASS_COORDINATES_F2P_ONLY (the clue tiles a free player can be
    // sent to), landings of crossings into places the wiki lists as free, and
    // the members ground next to them (docs/f2p-zones.md).
    constexpr std::array<TestTile, 42> kIndependentTiles = {{
        {"free clue tile, Fort Forinthry", 3289, 3530, 0, true},
        {"free clue tile, Fort Forinthry north", 3292, 3574, 0, true},
        {"free clue tile, Fort Forinthry north-east", 3339, 3572, 0, true},
        {"free clue tile, Woodcutters' Grove", 3365, 3571, 0, true},
        {"free clue tile, east of Paterdomus", 3420, 3479, 0, true},
        {"free clue tile, beside the agility course", 2990, 3948, 0, true},
        {"foot of White Wolf Mountain", 2856, 3455, 0, true},
        {"Freda's hut", 2821, 3555, 0, true},
        {"path below Death Plateau", 2830, 3590, 0, true},
        {"Grotworm Lair, first level", 1206, 6371, 0, true},
        {"Grotworm Lair, first level exit", 1207, 6370, 0, true},
        {"Mystic's Camp", 2954, 9675, 0, true},
        {"Clan Wars free-for-all", 3007, 5511, 0, true},
        {"Clan Wars free-for-all, up a ladder", 2836, 5584, 1, true},
        {"Stronghold of Security, first floor", 1859, 5243, 0, true},
        {"Stronghold of Security, second floor", 2042, 5245, 0, true},
        {"Stronghold of Security, third floor", 2123, 5252, 0, true},
        {"Stronghold of Security, fourth floor", 2357, 5216, 0, true},
        {"Melzar's Maze", 2924, 9584, 0, true},
        {"Melzar's Maze basement", 2924, 9649, 0, true},
        {"Burthorpe Slayer Cave", 2219, 4532, 0, true},
        {"Burthorpe Games Room upstairs", 2207, 4934, 1, true},
        {"Rift under Varrock", 3297, 9824, 0, true},
        {"Al Kharid resource dungeon", 1182, 4515, 0, true},
        {"Death's office", 406, 676, 0, true},
        {"passage to the Holy barrier", 3432, 9897, 0, true},
        {"Havenhythe, Hollow Hill", 3631, 1649, 0, true},
        {"Havenhythe, Highweald Forest", 3506, 1658, 0, true},
        {"Havenhythe, west end of the bridge", 3653, 1589, 0, true},
        {"Havenhythe, east end of the bridge", 3659, 1589, 0, false},
        {"Havenhythe, Amberfell", 3738, 1574, 0, false},
        {"Wendlewick fish farm", 3370, 1502, 0, false},
        {"Grotworm Lair, second level", 1207, 6506, 0, false},
        {"Holy barrier", 3440, 9884, 0, false},
        {"Death Plateau, the plateau", 2864, 3589, 0, false},
        {"Asgarnian Ice Dungeon resource dungeon", 1296, 4510, 0, false},
        {"Wilderness Agility Course", 2998, 3955, 0, false},
        {"Chaos Temple upper level", 3240, 3608, 1, false},
        {"Chaos Temple", 3240, 3608, 0, true},
        {"Love Story house, upper floor", 3140, 3304, 1, false},
        {"Heroes' Guild", 2910, 3513, 0, false},
        {"Mage Training Arena", 3363, 3309, 0, false},
    }};

    // Both sides of edges that are easy to get wrong by a few tiles.
    constexpr std::array<TestTile, 15> kEdgeTiles = {{
        {"Karamja Volcano", 2856, 3167, 0, true},
        {"Crandor", 2834, 3258, 0, true},
        {"Crandor, south end", 2851, 3240, 0, true},
        {"Edgeville resource dungeon, east part", 1121, 4570, 0, true},
        {"path below Death Plateau, the way up from Burthorpe", 2833, 3580, 0, true},
        {"path below Death Plateau, east bend", 2847, 3579, 0, true},
        {"Hollow Hill, north end", 3470, 1727, 0, true},
        {"Paterdomus, temple east side", 3425, 3485, 0, true},
        {"Death Plateau, above the path (west)", 2833, 3594, 0, false},
        {"Death Plateau, above the path (east)", 2847, 3583, 0, false},
        {"Hollow Hill cave", 3470, 1728, 0, false},
        {"Catherby side of White Wolf Mountain", 2862, 3431, 0, false},
        {"Morytania side of Paterdomus", 3428, 3485, 0, false},
        {"White Wolf Mountain, north end of the top", 2826, 3522, 1, false},
        {"White Wolf Mountain, by the rock slide", 2839, 3521, 1, false},
    }};

    // One standable tile in every other listed box, so that a box that is dropped
    // or moved away is noticed even where no crossing of the map leads. These are
    // tiles the wiki gives on the page of a place it lists as free.
    constexpr std::array<TestTile, 68> kWikiPlaceTiles = {{
        {"Paterdomus and Silvarea east end", 3406, 3483, 2, true},
        {"Asgarnia and Misthalin south coast", 2994, 3116, 0, true},
        {"Lumbridge Swamp east / Al Kharid west", 3228, 3148, 0, true},
        {"Taverley west (south)", 2876, 3417, 0, true},
        {"Daemonheim peninsula", 3449, 3714, 0, true},
        {"Crandor", 2838, 3266, 0, true},
        {"Dwarven Mine", 2984, 9807, 0, true},
        {"Hammerspike's hangout", 2967, 9811, 0, true},
        {"Mining Guild", 3019, 9739, 0, true},
        {"Edgeville Dungeon", 3082, 9916, 0, true},
        {"Varrock Sewers", 3226, 9903, 0, true},
        {"Varrock Sewers (moss giants and red spiders)", 3157, 9905, 0, true},
        {"Phoenix Gang Hideout", 3237, 9769, 0, true},
        {"Varrock Sewers (south-west tunnel)", 3220, 9865, 0, true},
        {"Draynor Sewers", 3083, 9673, 0, true},
        {"Forinthry Dungeon (north)", 3020, 10140, 0, true},
        {"Forinthry Dungeon (south)", 3077, 10059, 0, true},
        {"Lava Maze Dungeon (east part)", 3067, 10255, 0, true},
        {"Paterdomus mausoleum (to the Holy barrier)", 3405, 9904, 0, true},
        {"War's Retreat", 3292, 10126, 0, true},
        {"King Black Dragon's Lair", 2272, 4696, 0, true},
        {"City of Um troll cave", 1185, 2021, 0, true},
        {"Christmas Village", 5203, 9798, 0, true},
        {"Dwarven Mine resource dungeon", 1041, 4575, 0, true},
        {"Edgeville Dungeon resource dungeon", 1106, 4577, 0, true},
        {"Karamja Volcano resource dungeon", 1164, 4569, 0, true},
        {"Mining Guild resource dungeon", 1055, 4515, 0, true},
        {"Rune Essence mine", 2911, 4831, 0, true},
        {"Falador Mole Lair", 1737, 5236, 0, true},
        {"Runecrafting Guild", 1697, 5469, 0, true},
        {"Ashdale Caves", 3903, 6795, 0, true},
        {"Hetty's basement", 3168, 4519, 0, true},
        {"Doric's cave", 1558, 5984, 0, true},
        {"Old Tower (library side)", 1697, 6174, 0, true},
        {"Old Tower (last chamber)", 1633, 6242, 0, true},
        {"Troll cave (Taverley)", 1433, 4451, 0, true},
        {"Asylum (Broken Home)", 2975, 6175, 0, true},
        {"Deep Wilderness Dungeon", 3020, 10322, 0, true},
        {"Asgarnian Ice Dungeon golden egg cave", 3933, 5080, 0, true},
        {"Fort Forinthry Grove Cave", 3873, 5094, 0, true},
        {"Highweald Ruins", 3488, 8092, 0, true},
        {"Heist Lobby", 2597, 1065, 0, true},
        {"Fist of Guthix (bank)", 1705, 5599, 0, true},
        {"Fist of Guthix (waiting area)", 1632, 5600, 0, true},
        {"Fist of Guthix (arena)", 1664, 5696, 0, true},
        {"Cabbage Facepunch Bonanza", 3168, 9695, 0, true},
        {"Tutorial Island", 3811, 4251, 0, true},
        {"Tutorial Island (underground)", 3679, 4321, 0, true},
        {"Sunken Tutorial Island", 5217, 794, 0, true},
        {"Central Bank (Behind the Scenes)", 1049, 5482, 0, true},
        {"Christmas tree farm", 4984, 9867, 0, true},
        {"Empyrean Citadel", 3776, 4410, 0, true},
        {"Blooming Burrow (Land of Glades)", 3827, 4930, 0, true},
        {"Harvest Hollow (Land of Harvest)", 647, 1740, 0, true},
        {"Clan Wars arena (north)", 2912, 5664, 0, true},
        {"Clan Wars arena (west)", 2720, 5568, 0, true},
        {"Clan Wars arena (far north)", 2880, 5920, 0, true},
        {"Clan Wars arena (north-west)", 2784, 5952, 0, true},
        {"Clan Wars arena (east)", 2912, 5536, 0, true},
        {"Water altar", 3487, 4831, 0, true},
        {"Earth altar", 2655, 4831, 0, true},
        {"Mind altar", 2783, 4831, 0, true},
        {"Yeti Town (Land of Snow)", 5024, 9626, 0, true},
        {"Ashdale", 2494, 2688, 0, true},
        {"City of Um", 1065, 1725, 1, true},
        {"Havenhythe west (south)", 3489, 1468, 0, true},
        {"Havenhythe west (Wendlewick)", 3480, 1553, 0, true},
        {"Havenhythe west (Hollow Hill)", 3517, 1693, 0, true},
    }};

    // The same for boxes the wiki gives no tile for: the tile nearest the middle
    // of the box. They notice a lost box, they are no proof that it is free.
    constexpr std::array<TestTile, 63> kBoxTiles = {{
        {"Misthalin east bank strip (Kharid-et)", 3425, 3181, 0, true},
        {"Misthalin east bank strip (Al Kharid to Exam Centre)", 3406, 3273, 0, true},
        {"Misthalin east bank strip (river edge)", 3414, 3299, 0, true},
        {"Misthalin east bank strip (north)", 3402, 3515, 0, true},
        {"Kharid-et south approach", 3405, 3151, 0, true},
        {"Al Kharid south-west corner", 3280, 3134, 0, true},
        {"Al Kharid south rows", 3317, 3135, 0, true},
        {"Al Kharid south-east corner", 3331, 3150, 0, true},
        {"Al Kharid south-east corner (lower)", 3329, 3141, 0, true},
        {"Het's Oasis south (west edge)", 3357, 3151, 0, true},
        {"Het's Oasis south", 3373, 3142, 0, true},
        {"Het's Oasis south (tip)", 3372, 3136, 0, true},
        {"Kharid-et south strip", 3411, 3144, 0, true},
        {"Kharid-et south strip (lower)", 3404, 3142, 0, true},
        {"Citharede Abbey east side", 3458, 3166, 0, true},
        {"Al Kharid south strip", 3284, 3146, 0, true},
        {"Taverley west (middle)", 2869, 3442, 0, true},
        {"Taverley upstairs (house by the lake)", 2875, 3417, 1, true},
        {"Taverley west (lake side)", 2860, 3409, 0, true},
        {"Burthorpe west slope", 2824, 3570, 0, true},
        {"Path below Death Plateau (middle)", 2836, 3584, 0, true},
        {"Path below Death Plateau (east)", 2843, 3580, 0, true},
        {"Path below Death Plateau (south-east)", 2849, 3578, 0, true},
        {"Elvarg's lair (Crandor and Karamja Dungeon)", 2843, 9609, 0, true},
        {"Blue Moon Inn cellar", 3235, 9801, 0, true},
        {"Varrock west bank vault", 3191, 9826, 0, true},
        {"Lumbridge Castle cellar", 3213, 9620, 0, true},
        {"Draynor Manor basements", 3097, 9766, 0, true},
        {"Asgarnian Ice Dungeon (west)", 2998, 9569, 0, true},
        {"Asgarnian Ice Dungeon (east)", 3042, 9579, 0, true},
        {"Lumbridge Catacombs", 3942, 5512, 0, true},
        {"Mage Arena bank", 2538, 4716, 0, true},
        {"Burthorpe mine", 2276, 4512, 0, true},
        {"Burthorpe Troll Cave", 2209, 4384, 0, true},
        {"Melzar's Maze", 2902, 9585, 0, true},
        {"Crafting Guild Mine", 2915, 6426, 0, true},
        {"Iron Enclave", 2274, 2657, 0, true},
        {"Betty's basement", 3229, 4511, 0, true},
        {"Old Tower (spellcasting chamber)", 1632, 6177, 0, true},
        {"Old Tower (shrine room)", 1694, 6112, 0, true},
        {"Old Tower (stairwell)", 1629, 6110, 0, true},
        {"The Skullery", 1441, 4704, 0, true},
        {"Witch's House basement", 2777, 9750, 0, true},
        {"Zamorakian Crypt", 2653, 5983, 0, true},
        {"Silverlight Crypt", 2593, 5982, 1, true},
        {"Blighted Cave", 3423, 7893, 0, true},
        {"Sunken Tutorial Island cavern", 5471, 740, 0, true},
        {"Violet's house", 5151, 9953, 0, true},
        {"Sunlight Sands (Land of Sunlight)", 606, 5212, 1, true},
        {"Runespan (lower level)", 3967, 6079, 1, true},
        {"Runespan (middle level, island 1)", 4155, 6101, 1, true},
        {"Runespan (middle level, island 2)", 4179, 6092, 1, true},
        {"Runespan (middle level, island 3)", 4173, 6066, 1, true},
        {"Runespan (middle level, island 4)", 4142, 6058, 1, true},
        {"Runespan (middle level, island 5)", 4136, 6080, 1, true},
        {"Runespan (middle level, island 6)", 4127, 6101, 1, true},
        {"Runespan (middle level, island 15)", 4173, 6110, 1, true},
        {"Runespan (middle level, island 29)", 4196, 6047, 1, true},
        {"Runespan (middle level, island 33)", 4176, 6040, 1, true},
        {"Runespan (middle level, island 44)", 4119, 6062, 1, true},
        {"Air altar", 2844, 4831, 0, true},
        {"Fire altar", 2587, 4837, 0, true},
        {"Body altar", 2520, 4839, 0, true},
    }};

    int checkTiles(const F2pLand &land, std::span<const TestTile> tiles)
    {
        int failures = 0;
        for (const TestTile &t : tiles)
        {
            const bool isFree = land.isFreeToPlay(t.x, t.y, t.plane);
            failures += expect(isFree == t.isFree, std::string("shipped zones: ") + t.name + " "
                                                       + tileText(t.x, t.y, t.plane) + " should be "
                                                       + (t.isFree ? "free" : "members"));
        }
        return failures;
    }

    // Objects only members can use although both ends are free land: geography
    // calls them free, so each of their rows needs the flag.
    struct MembersObject
    {
        const char *name;
        int32_t objectId;
        std::size_t rows;  // how many transport_links.json has at least
    };

    constexpr std::array<MembersObject, 14> kMembersObjects = {{
        {"Wilderness obelisk (level 13)", 65619, 5},
        {"Wilderness obelisk (level 18)", 65620, 5},
        {"Wilderness obelisk (level 35)", 65618, 5},
        {"Wilderness obelisk (level 44)", 2854, 5},
        {"Wilderness obelisk (level 50)", 2855, 5},
        {"balloon, Entrana", 19133, 5},
        {"balloon, Taverley", 19135, 5},
        {"balloon, Castle Wars", 19137, 5},
        {"balloon, Grand Tree", 19139, 5},
        {"balloon, Crafting Guild", 19141, 5},
        {"balloon, Varrock", 19143, 5},
        {"Grand Exchange tunnel (outside)", 9311, 1},
        {"Grand Exchange tunnel (inside)", 9312, 1},
        {"Broken railing, Draynor Manor", 37703, 2},
    }};

    int checkShippedMembersObjects(const ww::data::LoadedDatasets &bake)
    {
        int failures = 0;
        for (const MembersObject &o : kMembersObjects)
        {
            std::size_t rows = 0;
            for (const ww::data::Transition &t : bake.model.transitions)
            {
                if (t.objectId != o.objectId)
                {
                    continue;
                }
                ++rows;
                failures += expect(t.membersOverride == 1,
                                   std::string("shipped: ") + o.name + " from "
                                       + tileText(t.originX, t.originY, t.originPlane)
                                       + " must be flagged members");
            }
            failures += expect(rows >= o.rows, std::string("shipped: ") + o.name + " has "
                                                   + std::to_string(rows) + " rows, expected "
                                                   + std::to_string(o.rows));
        }
        return failures;
    }

    // Single crossings only members can take, of objects that are free elsewhere
    // or that stand on members land too: named by object and tile.
    struct MembersCrossing
    {
        const char *name;
        int32_t objectId;
        int32_t x;
        int32_t y;
    };

    constexpr std::array<MembersCrossing, 28> kMembersCrossings = {{
        {"Falador wall, grapple", 213, 3006, 3394},
        {"Falador wall, grapple", 213, 3006, 3395},
        {"Falador wall, grapple", 214, 3005, 3392},
        {"Falador wall, grapple", 214, 3005, 3393},
        {"Lava Maze centre gate", 1596, 3071, 3861},
        {"Lava Maze centre gate", 1596, 3072, 3861},
        {"Lava Maze centre gate", 1597, 3071, 3860},
        {"Lava Maze centre gate", 1597, 3072, 3860},
        {"magic axe hut door", 2557, 3190, 3957},
        {"magic axe hut door", 2557, 3190, 3958},
        {"magic axe hut door", 2557, 3191, 3962},
        {"magic axe hut door", 2557, 3191, 3963},
        {"Elite Dungeons chest", 5992, 3505, 3688},
        {"fence south of Varrock", 9300, 3230, 3330},
        {"fence south of Varrock", 9300, 3230, 3331},
        {"Varrock Museum gate", 24536, 3261, 3446},
        {"Varrock Museum gate", 24536, 3261, 3447},
        {"Pirates' Hideout door", 65717, 3037, 3956},
        {"Pirates' Hideout door", 65717, 3038, 3956},
        {"Pirates' Hideout door", 65717, 3041, 3959},
        {"Pirates' Hideout door", 65717, 3041, 3960},
        {"Pirates' Hideout door", 65717, 3044, 3956},
        {"Pirates' Hideout door", 65717, 3045, 3956},
        {"Taverley stepping stones", 96784, 2883, 3402},
        {"Taverley stepping stones", 96784, 2883, 3410},
        {"Zanaris shed door", 118019, 3201, 3169},
        {"Zanaris shed door", 118019, 3202, 3168},
        {"Zanaris shed door", 118019, 3202, 3169},
    }};

    int checkShippedMembersCrossings(const ww::data::LoadedDatasets &bake)
    {
        const auto &rows = bake.model.transitions;
        int failures = 0;
        for (const MembersCrossing &c : kMembersCrossings)
        {
            const auto isIt = [&](const ww::data::Transition &t)
            { return t.objectId == c.objectId && t.originX == c.x && t.originY == c.y && t.originPlane == 0; };
            const bool isThere = std::any_of(rows.begin(), rows.end(), isIt);
            const bool isFlagged = std::all_of(rows.begin(), rows.end(), [&](const ww::data::Transition &t)
                                               { return !isIt(t) || t.membersOverride == 1; });
            failures += expect(isThere && isFlagged, std::string("shipped: ") + c.name + " from "
                                                         + tileText(c.x, c.y, 0)
                                                         + (isThere ? " must be flagged members" : " has no row"));
        }
        return failures;
    }

    // The Falador grapple wall (213, 214): members, with levels and a worn
    // mithril grapple. The map derives the crossing from the object and gives
    // it no gate of its own, in the city and in two copies of it.
    constexpr std::size_t kGrappleWallRows = 12;
    constexpr int32_t kMithrilGrapple = 9419;
    constexpr std::array<std::pair<int32_t, int32_t>, 3> kGrappleWallLevels = {{{16, 11}, {4, 19}, {2, 37}}};

    // Whether an account passes every gate of `t`. `missing` is the index of
    // the one level it is a level short of, or none; `isWearing` the grapple.
    bool isPassing(const ww::data::Transition &t, std::size_t missing, bool isWearing)
    {
        ww::runtime::CapabilitySnapshot s;
        for (std::size_t i = 0; i < kGrappleWallLevels.size(); ++i)
        {
            const auto &[skill, level] = kGrappleWallLevels[i];
            s.setSkillLevel(skill, i == missing ? level - 1 : level);
        }
        s.setItemCount(kMithrilGrapple, 1);
        s.setItemWorn(kMithrilGrapple, isWearing);
        return std::all_of(t.requirements.begin(), t.requirements.end(), [&](const ww::data::Requirement &r)
                           {
                               ww::format::RequirementRecord rec{};
                               rec.kind = static_cast<uint8_t>(r.kind);
                               rec.id = r.id;
                               rec.amount = r.amount;
                               return s.meets(rec);
                           });
    }

    int checkShippedGrappleWall(const ww::data::LoadedDatasets &bake)
    {
        constexpr std::size_t kNone = kGrappleWallLevels.size();
        std::size_t rows = 0;
        int failures = 0;
        for (const ww::data::Transition &t : bake.model.transitions)
        {
            if (t.objectId != 213 && t.objectId != 214)
            {
                continue;
            }
            ++rows;
            const std::string where = "shipped: grapple wall from " + tileText(t.originX, t.originY, t.originPlane);
            failures += expect(t.membersOverride == 1, where + " must be flagged members");
            failures += expect(isPassing(t, kNone, true), where + " must let the levels and a worn grapple pass");
            failures += expect(!isPassing(t, kNone, false), where + " must refuse a grapple that is not worn");
            for (std::size_t i = 0; i < kNone; ++i)
            {
                failures += expect(!isPassing(t, i, true),
                                   where + " must refuse one level less in skill "
                                       + std::to_string(kGrappleWallLevels[i].first));
            }
        }
        return failures + expect(rows == kGrappleWallRows, "shipped: the grapple wall has " + std::to_string(rows)
                                                               + " rows, expected " + std::to_string(kGrappleWallRows));
    }

    // Lodestones carry the cache enums' verdict, and a free one lands on
    // free land. Spells the cache marks members carry the flag even where
    // they land on free land (the generator's whole reason to exist).
    int checkShippedTeleports(const ww::data::LoadedDatasets &globals, const F2pLand &land)
    {
        int failures = 0;
        std::size_t freeLodestones = 0;
        const std::set<std::string> membersSpells = {"Lassar Teleport", "Dareeyak Teleport",
                                                     "Ghorrock Teleport", "House Teleport",
                                                     "Anachronia Teleport"};
        const std::set<std::string> freeSpells = {"Varrock Teleport", "Lumbridge Teleport",
                                                  "Falador Teleport"};
        for (const ww::data::Transition &t : globals.model.transitions)
        {
            const bool isLodestone = t.kind == ww::data::TransitionKind::Lodestone;
            if (isLodestone && kFreeLodestones.contains(t.label))
            {
                ++freeLodestones;
                failures += expect(t.membersOverride == 0 && land.isFreeToPlay(t.destX, t.destY, t.destPlane),
                                   "shipped: free lodestone " + t.label + " must be flagged free and land free");
            }
            else if (isLodestone)
            {
                failures += expect(t.membersOverride >= 0, "shipped: lodestone " + t.label + " needs a flag");
                failures += expect(!kMembersLodestones.contains(t.label) || t.membersOverride == 1,
                                   "shipped: members lodestone " + t.label + " must be flagged members");
            }
            failures += expect(!membersSpells.contains(t.label) || t.membersOverride == 1,
                               "shipped: " + t.label + " is a members spell");
            failures += expect(!freeSpells.contains(t.label) || t.membersOverride < 0,
                               "shipped: " + t.label + " is a free spell and carries no flag");
        }
        failures += expect(freeLodestones >= kFreeLodestones.size(),
                           "shipped: every free lodestone is in item_teleports.json");
        return failures;
    }

    int checkShippedDatasets(const std::filesystem::path &dir)
    {
        if (dir.empty())
        {
            return fail("shipped: datasets/f2p_zones.json not found above the working directory");
        }
        int failures = 0;
        try
        {
            const ww::data::LoadedDatasets bake = ww::data::loadDatasets(dir.string());
            const F2pLand land = landOf(bake.f2pZones);
            failures += checkTiles(land, kTestTiles);
            failures += checkTiles(land, kIndependentTiles);
            failures += checkTiles(land, kEdgeTiles);
            failures += checkTiles(land, kWikiPlaceTiles);
            failures += checkTiles(land, kBoxTiles);
            failures += checkShippedMembersObjects(bake);
            failures += checkShippedMembersCrossings(bake);
            failures += checkShippedGrappleWall(bake);
            failures += checkShippedTeleports(ww::data::loadGlobalTeleports(dir.string()), land);
            std::printf("f2p: shipped datasets %zu zones, %zu holes\n", bake.f2pZones.zones.size(),
                        bake.f2pZones.holes.size());
        }
        catch (const std::exception &e)
        {
            failures += fail(std::string("shipped: ") + e.what());
        }
        std::printf("f2p: shipped datasets %s\n", failures == 0 ? "PASS" : "FAIL");
        return failures;
    }
}

int runF2pTests(const char *wwaPath, const char *datasetDir)
{
    int failures = 0;
    failures += checkLandGeometry();
    failures += checkMembersRule();
    failures += checkSnapshotBit();
    failures += checkLoader();
    const std::filesystem::path dir =
        datasetDir != nullptr ? std::filesystem::path(datasetDir) : findShippedDatasets();
    failures += checkShippedDatasets(dir);
    if (wwaPath == nullptr)
    {
        std::printf("f2p: planner SKIP (no artifact given)\n");
    }
    else
    {
        failures += runF2pPlannerTests(wwaPath, dir);
    }
    std::printf("f2p: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
