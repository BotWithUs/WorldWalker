#ifndef WORLDWALKER_DATA_TRANSITIONS_H
#define WORLDWALKER_DATA_TRANSITIONS_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// In-memory transition model used while building the artifact. This is the
// build-time shape (std containers, variable-length); the serialized on-disk
// shape lives in format/Artifact.h. Only wwbuild touches these types — the
// runtime reads the baked records, never this model.
namespace ww::data
{
    // Chebyshev radius around a local transition's origin tile within which the
    // player may stand to use it. ONE answer to "where do you stand to use
    // this", shared by the three stages that each used to have their own:
    //
    //   data/TransitionBuilder.cpp   keeps a local-origin transition only when
    //                                a standable tile lies within this radius
    //   build/AreaGraph.cpp          resolves the from-area(s) from the tiles
    //                                within this radius whose approach to the
    //                                origin is not wall-sealed
    //   runtime/PathAssembler.cpp    resolves the interact-from tile within
    //                                this radius at query time
    //
    // They used 5, 1 and 2. A transition the builder kept on the strength of a
    // tile four tiles away could then be dropped by the graph as
    // unresolvedOrigin, and the runtime could fail to find a tile the graph had
    // used.
    //
    // CHOSEN FROM DATA, not from taste. Baked against the live cache at 1 and
    // at 2 and diffed against the previous artifact by transition identity (not
    // by index, since the transition count moves):
    //
    //   radius 1: 14362/14615 kept, dangling 232, unresolvedOrigin 183,
    //             13127 linked, 13242 edges
    //             -> 0 linked transitions lost, 0 area edges lost, +28 linked
    //   radius 2: 14565/14615 kept, dangling  29, unresolvedOrigin 386,
    //             13149 linked, 13447 edges
    //             -> 0 linked transitions lost, 6 area edges lost, +50 linked
    //
    // 1 is the smallest that loses nothing, so 1 it is. Note that widening to 2
    // is not free: it collects more approach sides, which makes the vertical
    // stair/ladder pinning in AreaGraph fire on cases it previously left alone,
    // and that costs 6 edges the narrower scan keeps.
    //
    // The jump in `dangling` at radius 1 (15 -> 232) is not a loss. Those are
    // transitions with a standable tile within 5 but none within 1: the graph
    // could never resolve an origin for them either, so they used to be kept by
    // the builder and then silently dropped as unresolvedOrigin (which falls
    // 422 -> 183 by the same amount). They are now dropped once, where the
    // reason is known, instead of twice under two different names.
    //
    // This also matches what PathAssembler's comment already claimed its
    // radius-2 constant did: "the origin itself plus the surrounding ring" is a
    // radius of 1.
    inline constexpr int32_t kTransitionApproachRadius = 1;

    // How a transition is executed, and what its origin means. The planner and
    // (later) the executor dispatch on this.
    enum class TransitionKind : uint8_t
    {
        Transport     = 0,  // object link (ladder/stair/door/lever): local origin, interact to dest
        FairyRing     = 1,  // teleport_chains type=fairy_ring: stand at ring, dial code
        TeleportChain = 2,  // teleport_chains, any other type
        Spell         = 3,  // spell_teleports: global, cast chain + requirements
        Lodestone     = 4,  // item_teleports lodestones: global, config-built chain
        ItemTeleport  = 5,  // item_teleports `teleports[]`: global, item-click chain
    };

    enum class RequirementKind : uint8_t
    {
        Skill         = 0,  // amount = required level
        Item          = 1,  // amount = required count
        Varbit        = 2,  // amount = required value, matched exactly
        Varp          = 3,  // amount = required value, matched exactly
        VarbitAtLeast = 4,  // amount = minimum value
        // amount = minimum value. Quest progress that the game keeps only in a
        // varp (Tree Gnome Village, Cabin Fever, Regicide) has no varbit to
        // gate on. The executor reads varps solely from the host's
        // readCapability, so a host that supplies none denies these gates.
        VarpAtLeast   = 5,
        // amount = bit index (0..31) that must be set in the varp. For a varp
        // the game packs as a bitfield with no varbit over the bit, such as
        // the key ring's stored keys (varp 2673, one bit per key). Read from
        // readCapability like the other varp gates; a reader older than this
        // kind denies it (CapabilitySnapshot::meets).
        VarpBit       = 6,
        // id = item that must be WORN (amount = 1). Unlike Item, which counts
        // worn + carried and on an item teleport is one of several
        // alternatives, every ItemWorn gate on a row must pass: a row lists
        // one per piece of a set the teleport needs worn together (the master
        // archaeologist's outfit). The executor reads each through the host's
        // isItemWorn primitive; a reader older than this kind denies it.
        ItemWorn      = 7,
    };

    // One structured predicate filtered against a per-query capability snapshot.
    struct Requirement
    {
        RequirementKind kind{};
        int32_t id{};
        int32_t amount{};
    };

    enum class ChainStepKind : uint8_t
    {
        // A queued game action dispatched verbatim by the host:
        //   a=actionId, b=param1, c=param2, d=param3.
        // For a component click that is (COMPONENT, option, sub_component,
        // (iface<<16)|comp); the executor derives the interface-open gate from
        // param3>>16 when actionId==COMPONENT.
        Click = 0,
        Wait  = 1,  // a=ticks to wait
        // Block until interface `a` is open (engine poll, host-side); used between
        // the click that opens a teleport dialog and the selection inside it.
        WaitInterface = 2,
        // Select option `b` in dialogue interface `a`. c=per_page, d=next_comp,
        // e=wait_ticks — the host resolves the option component against the live
        // dialogue (paging) since it depends on engine state, not the artifact.
        // f..i may carry an option text instead (kDialogueSelectTextBytes): a
        // host that knows the contract picks the first option whose text
        // contains it (case-insensitive) and selects nothing on a miss; all-zero f..i,
        // or an older host, picks `b` by index.
        DialogueSelect = 3,
        // Click a teleport item that may be worn OR carried. The host checks the
        // live worn/backpack containers for the transition's required item and
        // dispatches the matching variant:
        //   a..d = worn   (iface, comp, option, sub_component)
        //   e..h = backpack(iface, comp, option, sub_component)
        //   i    = flags: kClickItemBackpackSpecial, kClickItemWornDirect.
        ClickItem = 4,
        // Pick the first option in the open option list (1188) whose text
        // contains the answer; do nothing when none does. Never baked into a
        // chain: the executor sends it itself, and only inside a dialog zone
        // (data/DialogZones.h). a..i = the answer's UTF-8 bytes, four per
        // slot, little-endian, zero-padded (format::DialogAnswerRecord).
        DialogueAnswer = 5,
        // Click an NPC: the origin of a transition that has no loc (a charter
        // ship's Trader Crewmember). NPC actions target a live server index,
        // which no baked Click can carry, so the host resolves it: the
        // nearest NPC whose type id lies in [f, g] on plane d within
        // Chebyshev e of (b, c), clicked with option a (0-based, as a loc
        // interact's option index). Finding none, the host does nothing; the
        // chain's next WaitInterface then times out and the executor treats
        // the origin as missing. Only ever a chain's first step.
        ClickNpc = 6,
        // Dial a fairy-ring code on the open dial interface (784) and teleport:
        // a, b, c = the face (0..3) each of the three dials must show, the
        // value its varbit (12072..12074) reads when it does. The executor
        // turns each dial with its rotate buttons until the varbit matches,
        // then clicks Teleport; it expands into Click steps, so the host never
        // receives this kind. A reader older than it forwards it to a host that
        // ignores it, the ring never fires, and the walk re-plans.
        DialFairyRing = 7,
    };

    // The fairy-ring dial interface and the varbits its three dials read.
    inline constexpr int32_t kFairyRingInterface = 784;
    inline constexpr int32_t kFairyRingDialVarbits[3] = {12072, 12073, 12074};
    // The letter each dial shows at varbit value 0..3, the code's three
    // letters (V1 nav FAIRY_RING_LETTERS; clientscript 964 turns the wheel
    // 0/270/180/90 degrees for those values).
    inline constexpr const char *kFairyRingDialLetters[3] = {"adcb", "ilkj", "psrq"};

    // A DialogueSelect's optional option text: at most this many printable
    // ASCII bytes, carried in slots f..i four bytes per slot little-endian
    // (f first), zero-padded -- the same byte packing as a DialogueAnswer's
    // answer (format::DialogAnswerRecord), four slots wide instead of nine.
    // A chooser may list only the destinations that have charges, so a fixed
    // index can land on the wrong teleport; the text is what the host picks
    // on when it is present. All four slots zero means no text.
    inline constexpr std::size_t kDialogueSelectTextBytes = 16;

    // ClickItem `i` flags. The backpack variant uses the COMPONENT_SPECIAL
    // action (bit 0, the value the slot held when it was a plain bool).
    inline constexpr int32_t kClickItemBackpackSpecial = 1 << 0;
    // The worn variant's op teleports straight to the destination (worn
    // jewellery lists each destination as its own op), so the dialog the
    // carried item opens never appears: after a worn click the executor skips
    // the chain's WaitInterface and DialogueSelect steps.
    inline constexpr int32_t kClickItemWornDirect = 1 << 1;

    // One step of an execution chain, passed through to the executor verbatim.
    // The nine generic slots cover every kind above (see ChainStepKind for the
    // per-kind field mapping); unused slots are zero.
    struct ChainStep
    {
        ChainStepKind kind{};
        int32_t a{};
        int32_t b{};
        int32_t c{};
        int32_t d{};
        int32_t e{};
        int32_t f{};
        int32_t g{};
        int32_t h{};
        int32_t i{};
    };

    // A single movement/interaction edge. Origin is meaningful only when
    // !isGlobalOrigin; global teleports work from anywhere so only dest is used.
    struct Transition
    {
        TransitionKind kind{};
        bool isGlobalOrigin{};

        int32_t originX{};
        int32_t originY{};
        uint8_t originPlane{};

        int32_t destX{};
        int32_t destY{};
        uint8_t destPlane{};

        int32_t objectId{-1};
        uint8_t shape{};
        uint8_t rotation{};
        uint8_t optionIndex{};
        char code[4]{};  // fairy-ring code (e.g. "aip"), null-padded; empty otherwise

        float cost{};        // tick cost (chain waits + per-kind default + extraCost)
        float costQuick{-1.0f};  // reserved: quick-teleport cost, -1 when n/a
        // A dataset surcharge on top of the time a transition takes: what it
        // costs the player that no wait expresses, such as a charter's fare.
        // A chain wait would say the same to the planner but make the bot
        // actually stand still for it.
        float extraCost{};

        // The dataset row's `"members"` flag: -1 when it has none, 0 for
        // `false` (free to play whatever its geography says), 1 for `true`.
        // Baked as a MembersOverrideRecord; see format::isMembersOnly.
        int8_t membersOverride{-1};

        std::vector<Requirement> requirements;
        std::vector<ChainStep> chain;

        // The dataset row's `name` (its family, e.g. "Magic carpet network"),
        // for bake reports only. Never baked.
        std::string label;
    };

    struct TransitionModel
    {
        std::vector<Transition> transitions;
    };
}

#endif  // WORLDWALKER_DATA_TRANSITIONS_H
