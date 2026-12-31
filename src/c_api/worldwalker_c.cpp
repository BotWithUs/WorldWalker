#include "worldwalker_c.h"

#include "data/Transitions.h"
#include "exec/Callbacks.h"
#include "exec/Executor.h"
#include "format/ArtifactReader.h"
#include "format/MoveCategory.h"
#include "runtime/CapabilitySnapshot.h"
#include "runtime/ContextPool.h"
#include "runtime/PathAssembler.h"
#include "runtime/RuntimeTeleports.h"
#include "runtime/SearchContext.h"

#if defined(_MSC_VER)
#  pragma warning(push, 0)
#endif
#include <nlohmann/json.hpp>
#if defined(_MSC_VER)
#  pragma warning(pop)
#endif

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// WwStep on the wire must be byte-for-byte identical to ww::runtime::Step so
// the query path can memcpy across the FFI boundary without re-packing. The
// enum-class StepKind underlying type is uint8_t (matches WwStep::kind on the
// wire) and the C ABI sentinels are pinned to the C++ enumerators below.
static_assert(sizeof(WwStep) == sizeof(ww::runtime::Step),
              "WwStep and ww::runtime::Step must have identical size");
static_assert(sizeof(WwStep) == 16, "WwStep must be 16 bytes (wire layout)");
static_assert(static_cast<uint8_t>(ww::runtime::StepKind::Walk)       == WW_STEP_KIND_WALK,
              "StepKind::Walk must match WW_STEP_KIND_WALK");
static_assert(static_cast<uint8_t>(ww::runtime::StepKind::Transition) == WW_STEP_KIND_TRANSITION,
              "StepKind::Transition must match WW_STEP_KIND_TRANSITION");

// The WW_MOVE_* bit numbers are format::MoveCategory's values.
static_assert(WW_MOVE_DOORS         == static_cast<uint32_t>(ww::format::MoveCategory::Doors));
static_assert(WW_MOVE_SHORTCUTS     == static_cast<uint32_t>(ww::format::MoveCategory::Shortcuts));
static_assert(WW_MOVE_PLANE         == static_cast<uint32_t>(ww::format::MoveCategory::Plane));
static_assert(WW_MOVE_CLIMBOVERS    == static_cast<uint32_t>(ww::format::MoveCategory::ClimbOvers));
static_assert(WW_MOVE_TRANSPORTS    == static_cast<uint32_t>(ww::format::MoveCategory::Transports));
static_assert(WW_MOVE_TELEPORTS     == static_cast<uint32_t>(ww::format::MoveCategory::Teleports));
static_assert(WW_MOVE_LODESTONES    == static_cast<uint32_t>(ww::format::MoveCategory::Lodestones));
static_assert(WW_MOVE_FAIRY_RINGS   == static_cast<uint32_t>(ww::format::MoveCategory::FairyRings));
static_assert(WW_MOVE_SPIRIT_TREES  == static_cast<uint32_t>(ww::format::MoveCategory::SpiritTrees));
static_assert(WW_MOVE_GLIDERS       == static_cast<uint32_t>(ww::format::MoveCategory::Gliders));
static_assert(WW_MOVE_CHARTERS      == static_cast<uint32_t>(ww::format::MoveCategory::Charters));
static_assert(WW_MOVE_MAGIC_CARPETS == static_cast<uint32_t>(ww::format::MoveCategory::MagicCarpets));
static_assert(WW_MOVE_OTHER_CHAINS  == static_cast<uint32_t>(ww::format::MoveCategory::OtherChains));
static_assert(WW_MOVE_COUNT == ww::format::kMoveCategoryCount);
static_assert(WW_RESTRICT_FREE_TO_PLAY == ww::format::kRestrictFreeToPlay);

// ww_transition_describe hands out the internal enums' values as they are.
static_assert(WW_TRANSITION_KIND_TRANSPORT      == static_cast<int>(ww::data::TransitionKind::Transport));
static_assert(WW_TRANSITION_KIND_FAIRY_RING     == static_cast<int>(ww::data::TransitionKind::FairyRing));
static_assert(WW_TRANSITION_KIND_TELEPORT_CHAIN == static_cast<int>(ww::data::TransitionKind::TeleportChain));
static_assert(WW_TRANSITION_KIND_SPELL          == static_cast<int>(ww::data::TransitionKind::Spell));
static_assert(WW_TRANSITION_KIND_LODESTONE      == static_cast<int>(ww::data::TransitionKind::Lodestone));
static_assert(WW_TRANSITION_KIND_ITEM_TELEPORT  == static_cast<int>(ww::data::TransitionKind::ItemTeleport));
static_assert(WW_REQUIREMENT_SKILL           == static_cast<int>(ww::data::RequirementKind::Skill));
static_assert(WW_REQUIREMENT_ITEM            == static_cast<int>(ww::data::RequirementKind::Item));
static_assert(WW_REQUIREMENT_VARBIT          == static_cast<int>(ww::data::RequirementKind::Varbit));
static_assert(WW_REQUIREMENT_VARP            == static_cast<int>(ww::data::RequirementKind::Varp));
static_assert(WW_REQUIREMENT_VARBIT_AT_LEAST == static_cast<int>(ww::data::RequirementKind::VarbitAtLeast));
static_assert(WW_REQUIREMENT_VARP_AT_LEAST   == static_cast<int>(ww::data::RequirementKind::VarpAtLeast));
static_assert(WW_REQUIREMENT_VARP_BIT        == static_cast<int>(ww::data::RequirementKind::VarpBit));
static_assert(WW_REQUIREMENT_ITEM_WORN       == static_cast<int>(ww::data::RequirementKind::ItemWorn));
static_assert(WW_CHAIN_STEP_CLICK           == static_cast<int>(ww::data::ChainStepKind::Click));
static_assert(WW_CHAIN_STEP_WAIT            == static_cast<int>(ww::data::ChainStepKind::Wait));
static_assert(WW_CHAIN_STEP_WAIT_INTERFACE  == static_cast<int>(ww::data::ChainStepKind::WaitInterface));
static_assert(WW_CHAIN_STEP_DIALOGUE_SELECT == static_cast<int>(ww::data::ChainStepKind::DialogueSelect));
static_assert(WW_CHAIN_STEP_CLICK_ITEM      == static_cast<int>(ww::data::ChainStepKind::ClickItem));
static_assert(WW_CHAIN_STEP_DIALOGUE_ANSWER == static_cast<int>(ww::data::ChainStepKind::DialogueAnswer));
static_assert(WW_CHAIN_STEP_CLICK_NPC       == static_cast<int>(ww::data::ChainStepKind::ClickNpc));
static_assert(WW_CHAIN_STEP_DIAL_FAIRY_RING == static_cast<int>(ww::data::ChainStepKind::DialFairyRing));

// Backs the opaque ww_artifact handle with the loaded, validated artifact.
//
// The reader is immutable except for the runtime-teleport pools, which
// ww_artifact_load_teleports rewrites in place (and every in-flight query or
// executor run reads through spans into). The library protects that itself
// rather than trusting each host to: readers (ww_query, ww_executor_run) hold
// `lifecycle` shared for their whole call, the reload holds it exclusive. A
// reload therefore waits for running walks to finish, which is the only
// moment the spans they borrowed can safely be re-pointed.
struct ww_artifact
{
    explicit ww_artifact(const char *path) : reader(std::string(path))
    {
    }

    ww::format::ArtifactReader reader;
    mutable std::shared_mutex lifecycle;
    // The dataset "name" of each runtime-loaded teleport, element i naming
    // transition reader.bakedTransitions() + i. Rewritten with the pools by
    // ww_artifact_load_teleports under `lifecycle` exclusive, read under it
    // shared (ww_path_links).
    std::vector<std::string> runtimeNames;
};

// Backs the opaque ww_context_pool handle with the bounded search-context pool.
// The pool borrows the artifact's reader, so the caller is responsible for
// destroying the pool before closing its underlying artifact.
struct ww_context_pool
{
    ww_context_pool(const ww::format::ArtifactReader &reader, std::size_t count)
        : pool(reader, count)
    {
    }

    ww::runtime::ContextPool pool;
};

namespace
{
    thread_local std::string g_lastError;

    void setLastError(std::string message)
    {
        g_lastError = std::move(message);
    }

    // Record why ww_artifact_collision_fingerprint failed and hand back its
    // code. noexcept because it also runs while handling a bad_alloc, where
    // building the message can throw again: the caller then gets the code with
    // an empty message.
    ww_result fingerprintError(ww_result code, const char *reason) noexcept
    {
        try
        {
            setLastError(std::string("ww_artifact_collision_fingerprint: ") + reason);
        }
        catch (...)
        {
            g_lastError.clear();
        }
        return code;
    }

    // Exactly "0x" + 16 hex digits, the form wwbuild writes.
    bool parseFingerprint(std::string_view text, uint64_t &outValue)
    {
        constexpr std::string_view kPrefix = "0x";
        constexpr std::size_t kDigits = 16;
        if (text.size() != kPrefix.size() + kDigits || !text.starts_with(kPrefix))
        {
            return false;
        }
        const char *end = text.data() + text.size();
        const auto [stop, error] =
            std::from_chars(text.data() + kPrefix.size(), end, outValue, 16);
        return error == std::errc{} && stop == end;
    }

    // Picks the top-level collisionFingerprint out of the parser's events. A
    // json tree would cost many times the record's size, and its destructor
    // allocates: out of memory there is std::terminate, not an exception.
    // The member names and signatures are the ones nlohmann's sax_parse calls.
    struct FingerprintHandler
    {
        enum class Field
        {
            Missing,    // absent, or not a string
            Malformed,
            Readable,
        };

        std::size_t depth{};
        bool isObject{};
        bool isFieldValueNext{};
        Field field{Field::Missing};
        uint64_t value{};

        bool key(const std::string &name)
        {
            if (depth != 1)
            {
                return true;
            }
            isFieldValueNext = name == "collisionFingerprint";
            if (isFieldValueNext)
            {
                field = Field::Missing;  // the last duplicate wins, readable or not
            }
            return true;
        }

        bool string(const std::string &text)
        {
            if (depth == 1 && isFieldValueNext)
            {
                field = parseFingerprint(text, value) ? Field::Readable : Field::Malformed;
            }
            return true;
        }

        bool start_object(std::size_t)
        {
            isObject = isObject || depth == 0;
            ++depth;
            return true;
        }

        bool start_array(std::size_t)
        {
            ++depth;
            return true;
        }

        bool end_object()
        {
            --depth;
            return true;
        }

        bool end_array()
        {
            --depth;
            return true;
        }

        bool null() { return true; }
        bool boolean(bool) { return true; }
        bool number_integer(nlohmann::json::number_integer_t) { return true; }
        bool number_unsigned(nlohmann::json::number_unsigned_t) { return true; }
        bool number_float(nlohmann::json::number_float_t, const std::string &) { return true; }
        bool binary(nlohmann::json::binary_t &) { return true; }

        bool parse_error(std::size_t, const std::string &, const nlohmann::json::exception &)
        {
            return false;
        }
    };

    // Reads the fingerprint out of the provenance document. `outValue` is only
    // meaningful on WW_OK.
    ww_result readFingerprint(const ww::format::ArtifactReader &reader, uint64_t &outValue)
    {
        if (!reader.hasProvenance())
        {
            return fingerprintError(WW_ERR_NOT_FOUND, "the artifact has no provenance record");
        }
        if (reader.provenanceSchema() != ww::format::kProvenanceSchema)
        {
            return fingerprintError(WW_ERR_NOT_FOUND, "unknown provenance schema");
        }
        const std::string &text = reader.provenanceJson();
        // nlohmann reads a raw NUL as the end of the input, so it would accept
        // a document with anything at all after one. JSON never contains one.
        if (text.find('\0') != std::string::npos)
        {
            return fingerprintError(WW_ERR_NOT_FOUND, "the provenance record contains a NUL byte");
        }
        FingerprintHandler handler;
        if (!nlohmann::json::sax_parse(text, &handler))
        {
            return fingerprintError(WW_ERR_NOT_FOUND, "the provenance record is not valid JSON");
        }
        if (!handler.isObject)
        {
            return fingerprintError(WW_ERR_NOT_FOUND, "the provenance record is not a JSON object");
        }
        if (handler.field == FingerprintHandler::Field::Missing)
        {
            return fingerprintError(WW_ERR_NOT_FOUND,
                                    "the provenance record has no collisionFingerprint string");
        }
        if (handler.field == FingerprintHandler::Field::Malformed)
        {
            return fingerprintError(WW_ERR_NOT_FOUND,
                                    "collisionFingerprint is not \"0x\" and 16 hex digits");
        }
        outValue = handler.value;
        return WW_OK;
    }

    // The artifacts whose lifecycle lock this thread holds shared for a
    // running ww_executor_run, innermost first: a list threaded through the
    // runs' own stack frames, so a callback that starts a nested walk needs no
    // allocation and the list unwinds in order. ww_transition_describe reads
    // it to tell "called from inside a run's callback" (lock already held on
    // this thread; taking it again would be a recursive shared acquire, which
    // deadlocks behind a queued reload) from every other call.
    struct HeldRun
    {
        const ww_artifact *artifact;
        const HeldRun     *outer;
    };

    thread_local const HeldRun *g_heldRuns = nullptr;

    class HeldRunScope
    {
    public:
        explicit HeldRunScope(const ww_artifact *artifact) : node{artifact, g_heldRuns}
        {
            g_heldRuns = &node;
        }

        ~HeldRunScope()
        {
            g_heldRuns = node.outer;
        }

        HeldRunScope(const HeldRunScope &) = delete;
        HeldRunScope &operator=(const HeldRunScope &) = delete;

    private:
        HeldRun node;
    };

    bool isHeldByThisThread(const ww_artifact *artifact)
    {
        for (const HeldRun *run = g_heldRuns; run != nullptr; run = run->outer)
        {
            if (run->artifact == artifact)
            {
                return true;
            }
        }
        return false;
    }

    bool opensWithNpc(const ww::format::TransitionRecord &tx,
                      std::span<const ww::format::ChainStepRecord> chain)
    {
        return tx.chainCount > 0
            && chain[tx.chainStart].kind
                   == static_cast<uint8_t>(ww::data::ChainStepKind::ClickNpc);
    }

    // The origin fields. Everything not set here keeps the -1 / zero that
    // describeInto put there for "does not apply".
    void describeOrigin(const ww::format::TransitionRecord &tx,
                        std::span<const ww::format::ChainStepRecord> chain,
                        WwTransitionInfo &outInfo)
    {
        if ((tx.flags & ww::format::kTransitionFlagGlobalOrigin) != 0u)
        {
            outInfo.origin = WW_TRANSITION_ORIGIN_GLOBAL;
            return;
        }
        outInfo.originTile = WwTile{tx.originX, tx.originY, static_cast<int32_t>(tx.originPlane)};
        if (opensWithNpc(tx, chain))
        {
            // ClickNpc: a=option, b..d=search centre, e=radius, f..g=type range.
            const ww::format::ChainStepRecord &npc = chain[tx.chainStart];
            outInfo.origin          = WW_TRANSITION_ORIGIN_NPC;
            outInfo.npcTypeMin      = npc.f;
            outInfo.npcTypeMax      = npc.g;
            outInfo.npcSearchRadius = npc.e;
            outInfo.optionIndex     = npc.a;
            return;
        }
        outInfo.origin      = WW_TRANSITION_ORIGIN_LOC;
        outInfo.objectId    = tx.objectId;
        outInfo.optionIndex = static_cast<int32_t>(tx.optionIndex);
        outInfo.shape       = tx.shape;
        outInfo.rotation    = tx.rotation;
    }

    // Requirements and chain, copied up to capacity. Entries past the copied
    // ones stay as describeInto zeroed them.
    void describeArrays(const ww::format::TransitionRecord &tx,
                        std::span<const ww::format::RequirementRecord> reqs,
                        std::span<const ww::format::ChainStepRecord> chain,
                        WwTransitionInfo &outInfo)
    {
        outInfo.requirementCount = tx.requirementCount;
        outInfo.chainStepCount   = tx.chainCount;
        const uint32_t reqCopy = std::min<uint32_t>(tx.requirementCount, WW_TRANSITION_MAX_REQUIREMENTS);
        for (uint32_t i = 0; i < reqCopy; ++i)
        {
            const ww::format::RequirementRecord &r = reqs[tx.requirementStart + i];
            outInfo.requirements[i] = WwRequirement{static_cast<int32_t>(r.kind), r.id, r.amount};
        }
        const uint32_t chainCopy = std::min<uint32_t>(tx.chainCount, WW_TRANSITION_MAX_CHAIN_STEPS);
        for (uint32_t i = 0; i < chainCopy; ++i)
        {
            const ww::format::ChainStepRecord &c = chain[tx.chainStart + i];
            outInfo.chain[i] = WwChainStep{static_cast<int32_t>(c.kind),
                                           c.a, c.b, c.c, c.d, c.e, c.f, c.g, c.h, c.i};
        }
    }

    // Caller holds the lifecycle lock shared (or is a run that does) and has
    // zeroed outInfo.
    ww_result describeInto(const ww::format::ArtifactReader &reader, uint32_t transitionIndex,
                           WwTransitionInfo &outInfo)
    {
        const auto txs   = reader.transitions();
        const auto reqs  = reader.requirements();
        const auto chain = reader.chainSteps();
        const auto moves = reader.moveCategories();
        if (transitionIndex >= txs.size())
        {
            setLastError("ww_transition_describe: transition index out of range");
            return WW_ERR_NOT_FOUND;
        }
        const ww::format::TransitionRecord &tx = txs[transitionIndex];
        const bool isInBounds =
            std::size_t{tx.requirementStart} + tx.requirementCount <= reqs.size()
            && std::size_t{tx.chainStart} + tx.chainCount <= chain.size()
            && transitionIndex < moves.size();
        if (!isInBounds)
        {
            setLastError("ww_transition_describe: record points outside its pools");
            return WW_ERR_INTERNAL;
        }

        outInfo.kind            = static_cast<int32_t>(tx.kind);
        outInfo.moveCategory    = static_cast<int32_t>(moves[transitionIndex]);
        outInfo.isRuntimeLoaded = transitionIndex >= reader.bakedTransitions() ? 1 : 0;
        outInfo.destTile        = WwTile{tx.destX, tx.destY, static_cast<int32_t>(tx.destPlane)};
        outInfo.objectId        = -1;
        outInfo.npcTypeMin      = -1;
        outInfo.npcTypeMax      = -1;
        outInfo.npcSearchRadius = -1;
        outInfo.optionIndex     = -1;
        std::memcpy(outInfo.code, tx.code, sizeof(outInfo.code));
        outInfo.cost = tx.cost;
        describeOrigin(tx, chain, outInfo);
        describeArrays(tx, reqs, chain, outInfo);
        return WW_OK;
    }

    // `name` into a zeroed WwRouteLink::name, cut at a UTF-8 character
    // boundary so a truncated multi-byte character never leaves half of
    // itself behind.
    void copyLinkName(const std::string &name, WwRouteLink &outLink)
    {
        std::size_t length = std::min<std::size_t>(name.size(), WW_ROUTE_LINK_NAME_CAP - 1u);
        if (length < name.size())
        {
            // Back off continuation bytes (10xxxxxx) to the start of the
            // character the cut fell inside.
            while (length > 0u && (static_cast<unsigned char>(name[length]) & 0xC0u) == 0x80u)
            {
                --length;
            }
        }
        std::memcpy(outLink.name, name.data(), length);
    }

    // One WwRouteLink for the Transition step at `stepIndex`. Caller holds the
    // lifecycle lock shared (or is a run that does). Error codes as
    // describeInto, whose record it reuses.
    ww_result linkInto(const ww_artifact &artifact, uint32_t stepIndex, const WwStep &step,
                       WwRouteLink &outLink)
    {
        WwTransitionInfo info{};
        const ww_result result = describeInto(artifact.reader, step.transitionIndex, info);
        if (result != WW_OK)
        {
            return result;
        }
        outLink = WwRouteLink{};
        outLink.stepIndex       = stepIndex;
        outLink.transitionIndex = step.transitionIndex;
        outLink.kind            = info.kind;
        outLink.moveCategory    = info.moveCategory;
        outLink.origin          = info.origin;
        outLink.objectId        = info.origin == WW_TRANSITION_ORIGIN_NPC ? info.npcTypeMin : info.objectId;
        outLink.fromTile        = WwTile{step.targetX, step.targetY, static_cast<int32_t>(step.plane)};
        outLink.toTile          = info.destTile;
        std::memcpy(outLink.code, info.code, sizeof(outLink.code));
        const std::size_t baked = artifact.reader.bakedTransitions();
        if (step.transitionIndex >= baked && step.transitionIndex - baked < artifact.runtimeNames.size())
        {
            copyLinkName(artifact.runtimeNames[step.transitionIndex - baked], outLink);
        }
        return WW_OK;
    }

    // Every Transition step of `path` as a link, in step order. Caller holds
    // the lock as for linkInto. On WW_OK `outLinks` holds them.
    ww_result collectLinks(const ww_artifact &artifact, const WwPath &path,
                           std::vector<WwRouteLink> &outLinks)
    {
        outLinks.clear();
        for (std::size_t i = 0; i < path.stepCount; ++i)
        {
            const WwStep &step = path.steps[i];
            if (step.kind != WW_STEP_KIND_TRANSITION)
            {
                continue;
            }
            WwRouteLink link{};
            const ww_result result = linkInto(artifact, static_cast<uint32_t>(i), step, link);
            if (result != WW_OK)
            {
                setLastError("ww_path_links: step " + std::to_string(i) + ": " + g_lastError);
                return result;
            }
            outLinks.push_back(link);
        }
        return WW_OK;
    }
}

extern "C"
{

const char *ww_last_error(void)
{
    return g_lastError.c_str();
}

void ww_free(void *ptr)
{
    std::free(ptr);
}

ww_artifact *ww_artifact_open(const char *path)
{
    if (path == nullptr)
    {
        setLastError("ww_artifact_open: path is null");
        return nullptr;
    }
    try
    {
        return new ww_artifact(path);
    }
    catch (const std::exception &e)
    {
        setLastError(std::string("ww_artifact_open: ") + e.what());
        return nullptr;
    }
}

void ww_artifact_close(ww_artifact *artifact)
{
    delete artifact;
}

// Neither getter takes `lifecycle`: a reload rewrites only the teleport pools,
// and what these read never changes after open.
uint32_t ww_artifact_format_version(const ww_artifact *artifact)
{
    return artifact == nullptr ? 0u : artifact->reader.info().formatVersion;
}

ww_result ww_artifact_collision_fingerprint(const ww_artifact *artifact, uint64_t *outFingerprint)
{
    if (outFingerprint == nullptr)
    {
        return fingerprintError(WW_ERR_INVALID, "outFingerprint is null");
    }
    *outFingerprint = 0;
    if (artifact == nullptr)
    {
        return fingerprintError(WW_ERR_INVALID, "artifact is null");
    }
    try
    {
        uint64_t value = 0;
        const ww_result result = readFingerprint(artifact->reader, value);
        if (result == WW_OK)
        {
            *outFingerprint = value;
        }
        return result;
    }
    catch (const std::exception &e)
    {
        return fingerprintError(WW_ERR_INTERNAL, e.what());
    }
}

ww_result ww_artifact_load_teleports(ww_artifact *artifact, const char *dir)
{
    if (artifact == nullptr || dir == nullptr)
    {
        setLastError("ww_artifact_load_teleports: null artifact or dir");
        return WW_ERR_INVALID;
    }
    try
    {
        // Exclusive: blocks until every in-flight query / run has released
        // its shared hold, and keeps new ones out until the pools are stable.
        const std::unique_lock<std::shared_mutex> exclusive(artifact->lifecycle);
        std::vector<ww::data::ExcludedRow> excluded;
        std::vector<std::string> names;
        // Replaced only when the load succeeds, like the pools: a malformed
        // file throws before the reader drops its old set, and those records
        // keep their names. ww_path_links bounds every name lookup by both
        // the transition count and this list, so a mismatch cannot overrun.
        ww::runtime::loadGlobalTeleportsInto(artifact->reader, std::string(dir), &excluded, &names);
        artifact->runtimeNames = std::move(names);
        // Set on every WW_OK, empty included: an earlier failure's text left
        // on this thread would otherwise read as rows this load excluded.
        const std::string report = ww::runtime::describeExcludedRows(excluded);
        setLastError(report.empty() ? std::string()
                                    : "ww_artifact_load_teleports: " + report);
        return WW_OK;
    }
    catch (const std::exception &e)
    {
        setLastError(std::string("ww_artifact_load_teleports: ") + e.what());
        return WW_ERR_INVALID;
    }
}

ww_context_pool *ww_context_pool_create(ww_artifact *artifact, size_t count)
{
    if (artifact == nullptr)
    {
        setLastError("ww_context_pool_create: artifact is null");
        return nullptr;
    }
    if (count == 0)
    {
        setLastError("ww_context_pool_create: count must be > 0");
        return nullptr;
    }
    try
    {
        return new ww_context_pool(artifact->reader, count);
    }
    catch (const std::exception &e)
    {
        setLastError(std::string("ww_context_pool_create: ") + e.what());
        return nullptr;
    }
}

void ww_context_pool_destroy(ww_context_pool *pool)
{
    delete pool;
}

namespace
{
    // The published sizes of WwPlanOptions. A caller's structSize must be one
    // of them: any other is a header this library does not know (see
    // WwPlanOptions), so it is refused rather than half-read.
    static_assert(WW_PLAN_OPTIONS_SIZE_V2 == sizeof(WwPlanOptions));

    bool isKnownPlanOptionsSize(uint32_t structSize)
    {
        return structSize == WW_PLAN_OPTIONS_SIZE_V1 || structSize == WW_PLAN_OPTIONS_SIZE_V2;
    }

    // A WwPlanOptions after its structural checks, with the index list and the
    // avoid areas copied out of the caller's memory so nothing retains the
    // host pointers. The areas are already the planner's fence boxes.
    struct PlanOptions
    {
        uint32_t                                disabledMoves{0};
        uint32_t                                flags{0};
        std::vector<uint32_t>                   excludedTransitions;
        std::vector<ww::format::WildernessRegion> avoidBoxes;
    };

    // One WwArea as a fence box: its bounds, on its plane or every plane.
    // False (with the last error set, prefixed with `fn`) when it is not one
    // the contract admits.
    bool toAvoidBox(const WwArea &area, std::size_t index, const char *fn,
                    ww::format::WildernessRegion &outBox)
    {
        const bool isPlaneOk = area.plane == WW_AREA_ALL_PLANES || (area.plane >= 0 && area.plane <= 3);
        if (!isPlaneOk || area.minX > area.maxX || area.minY > area.maxY)
        {
            setLastError(std::string(fn) + ": options->avoidAreas[" + std::to_string(index)
                         + "] is invalid (plane " + std::to_string(area.plane)
                         + ", x " + std::to_string(area.minX) + ".." + std::to_string(area.maxX)
                         + ", y " + std::to_string(area.minY) + ".." + std::to_string(area.maxY)
                         + "): the plane must be 0..3 or WW_AREA_ALL_PLANES and min <= max");
            return false;
        }
        outBox = ww::format::WildernessRegion{};
        outBox.minX = area.minX;
        outBox.minY = area.minY;
        outBox.maxX = area.maxX;
        outBox.maxY = area.maxY;
        outBox.planeMin = static_cast<uint8_t>(area.plane == WW_AREA_ALL_PLANES ? 0 : area.plane);
        outBox.planeMax = static_cast<uint8_t>(area.plane == WW_AREA_ALL_PLANES ? 3 : area.plane);
        return true;
    }

    // The V2 tail of WwPlanOptions: the avoid areas. Only read when the
    // caller's structSize says it has them.
    bool readAvoidAreas(const WwPlanOptions &options, const char *fn, PlanOptions &out)
    {
        if (options.structSize < WW_PLAN_OPTIONS_SIZE_V2 || options.avoidAreaCount == 0u)
        {
            return true;
        }
        if (options.avoidAreas == nullptr)
        {
            setLastError(std::string(fn) + ": options->avoidAreas is null with a non-zero count");
            return false;
        }
        if (options.avoidAreaCount > WW_MAX_AVOID_AREAS)
        {
            setLastError(std::string(fn) + ": options->avoidAreaCount "
                         + std::to_string(options.avoidAreaCount) + " is over WW_MAX_AVOID_AREAS ("
                         + std::to_string(WW_MAX_AVOID_AREAS) + ")");
            return false;
        }
        out.avoidBoxes.resize(options.avoidAreaCount);
        for (std::size_t i = 0; i < options.avoidAreaCount; ++i)
        {
            if (!toAvoidBox(options.avoidAreas[i], i, fn, out.avoidBoxes[i]))
            {
                return false;
            }
        }
        return true;
    }

    // The structural half of the WwPlanOptions contract: size, flags, pad and
    // the pointer/count pair. Needs no artifact, so it runs before the lock.
    // NULL options is valid and reads as all-zero. False with the last error set
    // (prefixed with `fn`) on a refusal.
    bool readPlanOptions(const WwPlanOptions *options, const char *fn, PlanOptions &out)
    {
        out = PlanOptions{};
        if (options == nullptr)
        {
            return true;
        }
        if (!isKnownPlanOptionsSize(options->structSize))
        {
            setLastError(std::string(fn) + ": options->structSize " + std::to_string(options->structSize)
                         + " is not one this library knows (expected "
                         + std::to_string(WW_PLAN_OPTIONS_SIZE_V1) + " or "
                         + std::to_string(WW_PLAN_OPTIONS_SIZE_V2) + ")");
            return false;
        }
        if ((options->flags & ~static_cast<uint32_t>(WW_PLAN_KNOWN_FLAGS)) != 0u)
        {
            setLastError(std::string(fn) + ": options->flags has unknown bits "
                         + std::to_string(options->flags & ~static_cast<uint32_t>(WW_PLAN_KNOWN_FLAGS)));
            return false;
        }
        if (options->pad != 0u)
        {
            setLastError(std::string(fn) + ": options->pad must be zero");
            return false;
        }
        if (options->excludedTransitions == nullptr && options->excludedTransitionCount != 0u)
        {
            setLastError(std::string(fn) + ": options->excludedTransitions is null with a non-zero count");
            return false;
        }
        if (!readAvoidAreas(*options, fn, out))
        {
            out = PlanOptions{};
            return false;
        }
        out.disabledMoves = options->disabledMoves;
        out.flags = options->flags;
        if (options->excludedTransitionCount != 0u)
        {
            out.excludedTransitions.assign(options->excludedTransitions,
                                           options->excludedTransitions + options->excludedTransitionCount);
        }
        return true;
    }

    // The artifact half: every index must name a transition of `reader`, and
    // with WW_PLAN_EXCLUDE_LOC_SIBLINGS each local one widens to its loc's
    // rows. MUST run under the artifact's lifecycle lock, the same hold the
    // plan runs under, so a reload cannot move the transition count between
    // this check and the plan. False with the last error set on an index out of
    // range; `io` is then unusable.
    bool resolveExclusions(const ww::format::ArtifactReader &reader, const char *fn, PlanOptions &io)
    {
        const std::span<const ww::format::TransitionRecord> txs = reader.transitions();
        for (const uint32_t transitionIndex : io.excludedTransitions)
        {
            if (transitionIndex >= txs.size())
            {
                setLastError(std::string(fn) + ": excluded transition " + std::to_string(transitionIndex)
                             + " is out of range (the artifact has " + std::to_string(txs.size())
                             + " transitions; runtime-loaded indices change on every teleport reload)");
                return false;
            }
        }
        if ((io.flags & WW_PLAN_EXCLUDE_LOC_SIBLINGS) != 0u)
        {
            const std::size_t listedCount = io.excludedTransitions.size();
            for (std::size_t i = 0; i < listedCount; ++i)
            {
                // By value: the append below may reallocate the vector.
                const uint32_t transitionIndex = io.excludedTransitions[i];
                ww::exec::appendTransitionsOfLoc(txs, txs[transitionIndex], io.excludedTransitions);
            }
        }
        return true;
    }
}

int32_t ww_executor_run(ww_artifact      *artifact,
                         ww_context_pool *pool,
                         WwGoal           goal,
                         const WwCallbacks *callbacks)
{
    return ww_executor_run_ex(artifact, pool, goal, callbacks, 0u);
}

int32_t ww_executor_run_ex(ww_artifact       *artifact,
                            ww_context_pool   *pool,
                            WwGoal             goal,
                            const WwCallbacks *callbacks,
                            uint32_t           disabledMoves)
{
    WwPlanOptions options{};
    options.structSize = sizeof(WwPlanOptions);
    options.disabledMoves = disabledMoves;
    return ww_executor_run_opts(artifact, pool, goal, callbacks, &options);
}

int32_t ww_executor_run_opts(ww_artifact         *artifact,
                              ww_context_pool     *pool,
                              WwGoal               goal,
                              const WwCallbacks   *callbacks,
                              const WwPlanOptions *options)
{
    if (artifact == nullptr)
    {
        setLastError("ww_executor_run: artifact is null");
        return WW_STATUS_FAILED;
    }
    if (pool == nullptr)
    {
        setLastError("ww_executor_run: pool is null");
        return WW_STATUS_FAILED;
    }
    if (callbacks == nullptr)
    {
        setLastError("ww_executor_run: callbacks is null");
        return WW_STATUS_FAILED;
    }
    // Every function pointer the executor actually calls must be provided;
    // onEvent is the lone optional. Keep this list in lock-step with what the
    // Executor dereferences: a pointer it calls but this guard skips is a
    // null-call crash mid-walk instead of a clean status (isItemWorn /
    // readItemCount fire on ClickItem chains). readInstance joined the required
    // set when it claimed the formerly-reserved readVarbit slot — unlike its
    // predecessor it has a call site, at every (re-)plan.
    if (callbacks->readPosition    == nullptr
     || callbacks->readCapability  == nullptr
     || callbacks->readInstance    == nullptr
     || callbacks->readVarbits     == nullptr
     || callbacks->readItemCounts  == nullptr
     || callbacks->readItemCount   == nullptr
     || callbacks->isItemWorn      == nullptr
     || callbacks->isInterfaceOpen == nullptr
     || callbacks->walkTo          == nullptr
     || callbacks->interact        == nullptr
     || callbacks->runChainStep    == nullptr
     || callbacks->sleepTicks      == nullptr
     || callbacks->shouldCancel    == nullptr)
    {
        setLastError("ww_executor_run: callbacks vtable missing a required function pointer");
        return WW_STATUS_FAILED;
    }
    try
    {
        PlanOptions opts;
        if (!readPlanOptions(options, "ww_executor_run", opts))
        {
            return WW_STATUS_FAILED;
        }
        // Shared for the whole walk: the Executor borrows requirement-id spans
        // and transition records from the reader for its entire run.
        const std::shared_lock<std::shared_mutex> shared(artifact->lifecycle);
        if (!resolveExclusions(artifact->reader, "ww_executor_run", opts))
        {
            return WW_STATUS_FAILED;
        }
        // Declared after the lock so it unwinds first: the thread is marked as
        // holding the lock only while it actually does.
        const HeldRunScope held(artifact);
        ww::exec::Executor executor(artifact->reader, pool->pool, *callbacks, std::nullopt,
                                    opts.disabledMoves, std::move(opts.excludedTransitions),
                                    std::move(opts.avoidBoxes));
        return static_cast<int32_t>(executor.run(goal));
    }
    catch (const std::exception &e)
    {
        setLastError(std::string("ww_executor_run: ") + e.what());
        return WW_STATUS_FAILED;
    }
}

ww_result ww_query(ww_artifact                *artifact,
                    ww_context_pool            *pool,
                    WwTile                      start,
                    WwGoal                      goal,
                    const WwCapabilitySnapshot *capabilities,
                    WwPath                     *outPath)
{
    return ww_query_ex(artifact, pool, start, goal, capabilities, nullptr, outPath);
}

ww_result ww_query_ex(ww_artifact                *artifact,
                       ww_context_pool            *pool,
                       WwTile                      start,
                       WwGoal                      goal,
                       const WwCapabilitySnapshot *capabilities,
                       const WwInstanceChunks     *instance,
                       WwPath                     *outPath)
{
    return ww_query_moves(artifact, pool, start, goal, capabilities, instance, outPath, 0u);
}

ww_result ww_query_moves(ww_artifact                *artifact,
                          ww_context_pool            *pool,
                          WwTile                      start,
                          WwGoal                      goal,
                          const WwCapabilitySnapshot *capabilities,
                          const WwInstanceChunks     *instance,
                          WwPath                     *outPath,
                          uint32_t                    disabledMoves)
{
    WwPlanOptions options{};
    options.structSize = sizeof(WwPlanOptions);
    options.disabledMoves = disabledMoves;
    return ww_query_opts(artifact, pool, start, goal, capabilities, instance, &options, outPath);
}

ww_result ww_query_opts(ww_artifact                *artifact,
                         ww_context_pool            *pool,
                         WwTile                      start,
                         WwGoal                      goal,
                         const WwCapabilitySnapshot *capabilities,
                         const WwInstanceChunks     *instance,
                         const WwPlanOptions        *options,
                         WwPath                     *outPath)
{
    if (outPath == nullptr)
    {
        setLastError("ww_query: outPath is null");
        return WW_ERR_INVALID;
    }
    // Always leave outPath in a clean post-call state on any error so a
    // caller that forgets to check the result code still sees a zero-step
    // path rather than uninitialised pointer bytes.
    *outPath = WwPath{};
    if (artifact == nullptr)
    {
        setLastError("ww_query: artifact is null");
        return WW_ERR_INVALID;
    }
    if (pool == nullptr)
    {
        setLastError("ww_query: pool is null");
        return WW_ERR_INVALID;
    }
    try
    {
        PlanOptions opts;
        if (!readPlanOptions(options, "ww_query", opts))
        {
            return WW_ERR_INVALID;
        }
        const std::shared_lock<std::shared_mutex> shared(artifact->lifecycle);
        if (!resolveExclusions(artifact->reader, "ww_query", opts))
        {
            return WW_ERR_INVALID;
        }
        ww::runtime::CapabilitySnapshot snapshot;
        if (capabilities != nullptr)
        {
            ww::exec::copyCapabilities(*capabilities, snapshot);
        }
        // No capabilities admits every gate. With moves disabled, transitions
        // excluded or areas avoided the planner still needs a snapshot to
        // carry them, so it gets one that admits every gate the way a null
        // one would; with none of them the call is exactly the old one.
        const bool hasRefusals = opts.disabledMoves != 0u || !opts.excludedTransitions.empty()
            || !opts.avoidBoxes.empty();
        if (capabilities == nullptr && hasRefusals)
        {
            snapshot.admitEveryRequirement();
        }
        for (const uint32_t transitionIndex : opts.excludedTransitions)
        {
            snapshot.excludeTransition(transitionIndex);
        }
        snapshot.disableMoves(opts.disabledMoves, artifact->reader.moveCategories(),
                              artifact->reader.membersOnly());
        snapshot.setAvoidBoxes(opts.avoidBoxes);
        const bool hasSnapshot = capabilities != nullptr || hasRefusals;
        const ww::runtime::CapabilitySnapshot *snapshotPtr = hasSnapshot ? &snapshot : nullptr;

        // RAII lease — released on scope exit even when assemble() throws. The
        // release path calls SearchContext::recycle(), which drops the instance
        // map, so the grid installed just below cannot leak into whatever query
        // borrows this context next.
        ww::runtime::ContextLease lease = pool->pool.acquire();
        ww::exec::installInstance(lease->instance, instance);
        ww::runtime::Plan plan;
        const bool ok = lease->assembler.assemble(start.x, start.y, start.plane,
                                                  goal.x, goal.y, goal.plane,
                                                  snapshotPtr, plan);

        if (!ok)
        {
            setLastError("ww_query: no route from start to goal");
            return WW_ERR_NOT_FOUND;
        }

        const size_t stepCount = plan.steps.size();
        WwStep *buffer = nullptr;
        if (stepCount > 0)
        {
            // memcpy is sound because static_asserts above pin WwStep and
            // ww::runtime::Step to identical size + layout.
            buffer = static_cast<WwStep *>(std::malloc(stepCount * sizeof(WwStep)));
            if (buffer == nullptr)
            {
                setLastError("ww_query: out of memory allocating path steps");
                return WW_ERR_INTERNAL;
            }
            std::memcpy(buffer, plan.steps.data(), stepCount * sizeof(WwStep));
        }
        outPath->steps     = buffer;
        outPath->stepCount = stepCount;
        outPath->cost      = plan.cost;
        outPath->pad       = 0;
        return WW_OK;
    }
    catch (const std::exception &e)
    {
        setLastError(std::string("ww_query: ") + e.what());
        return WW_ERR_INTERNAL;
    }
}

void ww_path_free(WwPath *path)
{
    if (path == nullptr)
    {
        return;
    }
    std::free(path->steps);
    *path = WwPath{};
}

ww_result ww_transition_describe(const ww_artifact *artifact,
                                 uint32_t           transitionIndex,
                                 WwTransitionInfo  *outInfo)
{
    if (outInfo == nullptr)
    {
        setLastError("ww_transition_describe: outInfo is null");
        return WW_ERR_INVALID;
    }
    // Zeroed up front: every error leaves it zero, and on success every array
    // entry past the copied ones stays zero (a documented guarantee).
    *outInfo = WwTransitionInfo{};
    if (artifact == nullptr)
    {
        setLastError("ww_transition_describe: artifact is null");
        return WW_ERR_INVALID;
    }
    try
    {
        ww_result result = WW_OK;
        if (isHeldByThisThread(artifact))
        {
            // Inside a run's callback: the run holds the lock shared on this
            // thread, so no reload can touch the pools until it returns.
            result = describeInto(artifact->reader, transitionIndex, *outInfo);
        }
        else
        {
            const std::shared_lock<std::shared_mutex> shared(artifact->lifecycle);
            result = describeInto(artifact->reader, transitionIndex, *outInfo);
        }
        if (result != WW_OK)
        {
            *outInfo = WwTransitionInfo{};
        }
        return result;
    }
    catch (const std::exception &e)
    {
        *outInfo = WwTransitionInfo{};
        setLastError(std::string("ww_transition_describe: ") + e.what());
        return WW_ERR_INTERNAL;
    }
}

ww_result ww_path_links(const ww_artifact *artifact,
                        const WwPath      *path,
                        WwRouteLink      **outLinks,
                        size_t            *outCount)
{
    if (outLinks != nullptr)
    {
        *outLinks = nullptr;
    }
    if (outCount != nullptr)
    {
        *outCount = 0;
    }
    if (artifact == nullptr || path == nullptr || outLinks == nullptr || outCount == nullptr)
    {
        setLastError("ww_path_links: artifact, path, outLinks and outCount must not be null");
        return WW_ERR_INVALID;
    }
    if (path->steps == nullptr && path->stepCount != 0u)
    {
        setLastError("ww_path_links: path->steps is null with a non-zero stepCount");
        return WW_ERR_INVALID;
    }
    try
    {
        std::vector<WwRouteLink> links;
        ww_result result = WW_OK;
        if (isHeldByThisThread(artifact))
        {
            // Inside a run's callback: see ww_transition_describe.
            result = collectLinks(*artifact, *path, links);
        }
        else
        {
            const std::shared_lock<std::shared_mutex> shared(artifact->lifecycle);
            result = collectLinks(*artifact, *path, links);
        }
        if (result != WW_OK || links.empty())
        {
            return result;
        }
        auto *buffer = static_cast<WwRouteLink *>(std::malloc(links.size() * sizeof(WwRouteLink)));
        if (buffer == nullptr)
        {
            setLastError("ww_path_links: out of memory allocating route links");
            return WW_ERR_INTERNAL;
        }
        std::memcpy(buffer, links.data(), links.size() * sizeof(WwRouteLink));
        *outLinks = buffer;
        *outCount = links.size();
        return WW_OK;
    }
    catch (const std::exception &e)
    {
        setLastError(std::string("ww_path_links: ") + e.what());
        return WW_ERR_INTERNAL;
    }
}

}  // extern "C"
