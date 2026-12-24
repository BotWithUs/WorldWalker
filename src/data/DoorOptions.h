#ifndef WORLDWALKER_DATA_DOOROPTIONS_H
#define WORLDWALKER_DATA_DOOROPTIONS_H

#include "data/OpCheck.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <string_view>

// Which door options let a player through, for the door deriver.
//
// The cache calls a wall loc a door when it has any clickable option at all.
// Many such options never open a way: the counter doors of the Varrock west
// bank only offer `Knock-at`, a broken fence offers `Repair`, a door the map
// already places open offers `Close`. A hop baked through one of them sends the
// player to a wall they click until the walk gives up, so the deriver drops a
// door when every option it has is on the blocked list below.
//
// Header-only so `wwcli walltest` checks the rule without the baker.
namespace ww::data
{
    enum class DoorOption : uint8_t
    {
        Passes,    // reviewed: the click takes the player to the other side
        Blocked,   // reviewed: it does not
        Unlisted,  // nobody has reviewed this text: the door is kept, and reported
    };

    // Texts are compared in lower case with '-' and '_' read as spaces, so
    // `Go-through` and `Go through` are one entry.
    inline std::string normalizedOption(std::string_view text)
    {
        std::string out(text);
        std::transform(out.begin(), out.end(), out.begin(), [](char ch)
        {
            const bool isSeparator = ch == '-' || ch == '_';
            return isSeparator ? ' '
                               : static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        });
        return out;
    }

    // `Pick-lock` counts: whether the player has the level is a requirement, not
    // a reason to drop the door.
    inline constexpr std::string_view kPassingDoorOptions[] = {
        "open", "quick open", "open doors",
        "pass", "pass through", "pass barrier",
        "enter", "enter cloud",
        "exit", "exit through", "exit cave", "exit room",
        "leave", "leave through", "leave tomb",
        "go through", "walk through", "step through", "jump through", "climb through",
        "squeeze through", "crawl through", "crawl under",
        "cross", "traverse", "push", "escape",
        "climb over", "jump", "jump over",
        "pick lock",
    };

    inline constexpr std::string_view kBlockedDoorOptions[] = {
        // The door is placed open. Its leaf stands beside the doorway, so the
        // edge it blocks is not the way through, and the click shuts the door.
        "close",
        // Somebody or something answers, or nothing does; the player stays put.
        "knock", "knock at", "knock on", "bang", "ring bell", "shout through", "talk to",
        // Looking at it.
        "spectate", "peek", "look", "look at", "investigate", "inspect", "search", "study",
        "prospect",
        // Works on the wall itself.
        "repair", "build", "build hidey hole", "mine", "unfurl", "bend", "break",
        "lean against",
        // Turns the lock; the door is then another loc that still has to be opened.
        "unlock", "break lock",
        // Leads to another level rather than to the tile across the wall.
        "climb", "climb up", "climb down", "go downstairs", "grapple",
    };

    struct DoorLocOption
    {
        int32_t locId;
        std::string_view option;
    };

    // Locs whose text is on the blocked list but which do let the player
    // through: a text can be a dead end on one loc and a secret door on another.
    // Each is documented by the RuneScape wiki page named beside it.
    inline constexpr DoorLocOption kPassingDoorLocs[] = {
        {26940, "knock at"},  // odd wall, Carnillean mansion (Hazeel Cult)
        {77067, "search"},    // old wall, Taverley Dungeon (Scorpion Catcher)
        {5052,  "search"},    // wall at the end of the tunnel (In Search of the Myreque)
        {23156, "search"},    // picture wall, once its puzzle is solved (Olaf's Quest)
        {26384, "bang"},      // big door of the Bandos stronghold (God Wars Dungeon)
    };

    // Locs kept as doors because nothing shows whether the click lets the player
    // through, and most are the only link between their two sides somewhere on the
    // map. Dropping a real way through costs a route; keeping a false one leaves
    // the map as it was. Named by loc, so a new door with the same text is not kept too.
    // Move an entry to the list above, or delete it, once tried in the game.
    inline constexpr DoorLocOption kUnprovenDoorLocs[] = {
        {83498, "unlock"},         // Castle Wars side doors: once unlocked they
        {83565, "unlock"},         //   offer only `Lock`, with no `Open`
        {95503, "unlock"},         // cell door
        {61042, "break lock"},     // locked jail door
        {43815, "knock"},          // the door on its other side offers `Exit`
        {118741, "knock"},
        {53685, "knock on"},       // guarded doors
        {53686, "knock on"},
        {26803, "peek"},           // hatch doors
        {26804, "peek"},
        {89306, "break"},          // window
        {24375, "close"},          // placed in the doorway itself in some areas
        {36912, "close"},
        {36914, "close"},
        {41684, "climb"},          // roots
        {61293, "climb"},          // wall
        {10482, "climb up"},       // walls
        {41007, "climb up"},
        {43597, "climb up"},
        {75913, "climb up"},       // brickwork
        {75908, "climb down"},     // rug
        {136586, "go downstairs"},
        {213, "grapple"},          // Falador north wall
        {214, "grapple"},
    };

    inline bool isNamedDoor(std::span<const DoorLocOption> list, int32_t locId,
                            std::string_view option)
    {
        return std::ranges::any_of(list, [&](const DoorLocOption &entry)
        {
            return entry.locId == locId && entry.option == option;
        });
    }

    inline DoorOption classifyDoorOption(int32_t locId, std::string_view text)
    {
        const std::string option = normalizedOption(text);
        const bool isNamedLoc = isNamedDoor(kPassingDoorLocs, locId, option)
                             || isNamedDoor(kUnprovenDoorLocs, locId, option);
        const bool isPassing =
            std::ranges::find(kPassingDoorOptions, option) != std::end(kPassingDoorOptions);
        if (isNamedLoc || isPassing)
        {
            return DoorOption::Passes;
        }
        const bool isBlocked =
            std::ranges::find(kBlockedDoorOptions, option) != std::end(kBlockedDoorOptions);
        return isBlocked ? DoorOption::Blocked : DoorOption::Unlisted;
    }

    enum class DoorVerdict : uint8_t
    {
        Passable,           // `slot` lets the player through
        Unreviewed,         // kept: none is known to, but a text is on neither list
        Impassable,         // every option of the door is on the blocked list
        UnknownDefinition,  // the id is absent from the table (newer than the export)
    };

    struct DoorChoice
    {
        DoorVerdict verdict{DoorVerdict::UnknownDefinition};
        uint8_t slot{};      // the slot to click; the asked-for one unless Passable moved it
        std::string texts;   // Unreviewed and Impassable: the option texts, for the bake log
    };

    namespace detail
    {
        // The options a door can show: its own, or, for a loc that has none and
        // only becomes a door through its morphs, those of every morph. Which
        // morph is showing depends on the player, so any passing one counts.
        template <typename Visit>
        void forEachDoorOption(const OpTable &table, int32_t locId, int depth, const Visit &visit)
        {
            constexpr int kMaxMorphDepth = 2;
            const auto it = table.locs.find(locId);
            if (it == table.locs.end())
            {
                return;
            }
            for (const OptionText &option : it->second.options)
            {
                visit(locId, option);
            }
            if (!it->second.options.empty() || depth >= kMaxMorphDepth)
            {
                return;
            }
            for (const int32_t morph : it->second.morphs)
            {
                if (morph != locId)
                {
                    forEachDoorOption(table, morph, depth + 1, visit);
                }
            }
        }
    }

    // The slot to click on door `locId` to get through it: `clickedSlot`, the
    // cache's choice, when that one passes, else the lowest slot that does. A
    // door with a text nobody has reviewed keeps the cache's slot: dropping it
    // could remove a working route each time the game words an option anew.
    inline DoorChoice chooseDoorOption(const OpTable &table, int32_t locId, uint8_t clickedSlot)
    {
        DoorChoice choice;
        choice.slot = clickedSlot;
        if (!table.locs.contains(locId))
        {
            return choice;
        }
        choice.verdict = DoorVerdict::Impassable;
        bool isUnreviewed = false;
        detail::forEachDoorOption(table, locId, 0, [&](int32_t id, const OptionText &option)
        {
            const DoorOption kind = classifyDoorOption(id, option.text);
            if (kind == DoorOption::Passes)
            {
                const bool isFirst = choice.verdict != DoorVerdict::Passable;
                const bool isBetter = choice.slot != clickedSlot
                                   && (option.slot == clickedSlot || option.slot < choice.slot);
                if (isFirst || isBetter)
                {
                    choice.slot = option.slot;
                }
                choice.verdict = DoorVerdict::Passable;
                return;
            }
            isUnreviewed = isUnreviewed || kind == DoorOption::Unlisted;
            const std::string text = normalizedOption(option.text);
            if (choice.texts.find(text) == std::string::npos)
            {
                choice.texts += choice.texts.empty() ? text : " / " + text;
            }
        });
        if (choice.verdict == DoorVerdict::Passable)
        {
            choice.texts.clear();
        }
        else if (isUnreviewed)
        {
            choice.verdict = DoorVerdict::Unreviewed;
        }
        else if (choice.texts.empty())
        {
            choice.texts = "(no option)";
        }
        return choice;
    }
}

#endif  // WORLDWALKER_DATA_DOOROPTIONS_H
