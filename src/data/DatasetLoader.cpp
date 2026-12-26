#include "data/DatasetLoader.h"

#include "data/Transitions.h"
#include "format/Artifact.h"

#if defined(_MSC_VER)
#  pragma warning(push, 0)
#endif
#include <nlohmann/json.hpp>
#if defined(_MSC_VER)
#  pragma warning(pop)
#endif

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ww::data
{
    namespace
    {
        using json = nlohmann::json;

        bool readFileBytes(const std::string &path, std::string &out)
        {
            std::ifstream stream(path, std::ios::binary);
            if (!stream)
            {
                return false;
            }
            std::ostringstream buffer;
            buffer << stream.rdbuf();
            out = buffer.str();
            return true;
        }

        void fnv1a(uint32_t &hash, const std::string &bytes)
        {
            for (const char ch : bytes)
            {
                hash ^= static_cast<uint8_t>(ch);
                hash *= 16777619u;
            }
        }

        void copyCode(char (&dst)[4], const std::string &code)
        {
            const std::size_t n = code.size() < 3 ? code.size() : 3;
            for (std::size_t i = 0; i < n; ++i)
            {
                dst[i] = code[i];
            }
        }

        // Narrow a validated-integer JSON value to int, failing loud when it
        // does not fit (nlohmann's get<int> silently truncates wider values,
        // which is at odds with the loader's fail-loud philosophy).
        int narrowJsonInt(const json &v, const char *context)
        {
            const int64_t wide = v.get<int64_t>();
            if (wide < std::numeric_limits<int>::min()
                || wide > std::numeric_limits<int>::max())
            {
                throw std::runtime_error(std::string(context)
                                         + ": integer value out of int range");
            }
            return static_cast<int>(wide);
        }

        // Required-field reader. Loudly fails the build on missing or
        // non-integer fields rather than letting `value(key, 0)` quietly
        // invent a transition rooted at tile (0, 0, 0). Missed fields are
        // typos / dataset-format drift; either way the build should surface
        // the bad record by file + key, not bake a broken transition.
        int readRequiredInt(const json &node, const char *key, const char *context)
        {
            if (!node.contains(key))
            {
                throw std::runtime_error(std::string(context)
                                         + ": missing required field '"
                                         + key + "'");
            }
            const json &v = node.at(key);
            if (!v.is_number_integer())
            {
                throw std::runtime_error(std::string(context)
                                         + ": field '" + key
                                         + "' must be an integer");
            }
            return narrowJsonInt(v, context);
        }

        // Plane reader: a required integer that must also be a legal plane
        // (0..3). The value is stored in a uint8_t and later packed into a
        // 4-bit grid key, so an unchecked -1 or 16 would not fail - it would
        // alias onto a real square's plane 0 and bake a transition into the
        // wrong place. Every other malformed field throws; so does this one.
        uint8_t readPlane(const json &node, const char *key, const char *context)
        {
            const int plane = readRequiredInt(node, key, context);
            if (plane < 0 || plane >= format::kClipPlanes)
            {
                throw std::runtime_error(std::string(context) + ": field '" + key
                                         + "' must be a plane in 0.." 
                                         + std::to_string(format::kClipPlanes - 1));
            }
            return static_cast<uint8_t>(plane);
        }

        // Optional-field reader that still enforces integer typing when
        // present. value<int>(key, default) on a JSON float silently
        // truncates in some nlohmann configurations; this helper closes
        // that bug class at a single site.
        int readOptionalInt(const json &node, const char *key, int defaultValue,
                            const char *context)
        {
            if (!node.contains(key))
            {
                return defaultValue;
            }
            const json &v = node.at(key);
            if (!v.is_number_integer())
            {
                throw std::runtime_error(std::string(context)
                                         + ": field '" + key
                                         + "' must be an integer if present");
            }
            return narrowJsonInt(v, context);
        }

        // Read element i of a JSON array as an int, or `dflt` when the array is
        // shorter; throws when the present element is not an integer.
        int arrInt(const json &arr, std::size_t i, int dflt, const char *what)
        {
            if (i >= arr.size())
            {
                return dflt;
            }
            if (!arr[i].is_number_integer())
            {
                throw std::runtime_error(std::string(what) + " must be an integer");
            }
            return narrowJsonInt(arr[i], what);
        }

        // Upper bound for any data-driven wait, in game ticks (~30s of game
        // time). Waits come from scripter-editable JSON; a fat-fingered value
        // should fail the load, not stall the executor mid-run.
        constexpr int kMaxWaitTicks = 50;

        int readWaitTicks(const json &node, const char *key, int defaultValue,
                          const char *context)
        {
            const int ticks = readOptionalInt(node, key, defaultValue, context);
            if (ticks < 0 || ticks > kMaxWaitTicks)
            {
                throw std::runtime_error(std::string(context)
                                         + ": wait ticks out of range [0, "
                                         + std::to_string(kMaxWaitTicks) + "]");
            }
            return ticks;
        }

        // Pack (interface, component) into the COMPONENT action's param3.
        // Validated so a negative component cannot sign-extend over the
        // interface id and an oversized interface cannot overflow the packed
        // int (the executor unpacks the interface as param3 >> 16, so the
        // packed value must stay non-negative).
        int packIfaceComp(int iface, int comp, const char *context)
        {
            if (iface < 0 || iface > 0x7FFF || comp < 0 || comp > 0xFFFF)
            {
                throw std::runtime_error(std::string(context)
                                         + ": interface/component out of packing range");
            }
            return static_cast<int>((static_cast<uint32_t>(iface) << 16)
                                    | static_cast<uint32_t>(comp));
        }

        // Host action id for an interface-component interaction. Must match
        // ActionTypes.COMPONENT on the Java side (the value rides in the baked
        // chain / runtime teleport JSON, so it is part of the wire contract).
        constexpr int kComponentActionId = 57;

        // Validate an option text and pack it into the four int32 slots it
        // travels in (DialogueSelect f..i): printable ASCII only, 1..16 bytes,
        // four bytes per slot little-endian, zero-padded -- the same byte
        // packing as a dialog-zone answer (format::DialogAnswerRecord), which
        // has no reusable packer to call (the writer memcpy's its whole 36
        // bytes straight), so this is the one packer for the short form.
        // Fails loud rather than truncate: a text that reaches the host as a
        // different text picks a different option.
        void packOptionText(const json &node, const char *key, const char *context,
                            int32_t (&out)[4])
        {
            for (int32_t &slot : out)
            {
                slot = 0;
            }
            if (!node.contains(key))
            {
                return;
            }
            const json &v = node.at(key);
            if (!v.is_string())
            {
                throw std::runtime_error(std::string(context) + ": field '" + key
                                         + "' must be a string");
            }
            const std::string text = v.get<std::string>();
            if (text.empty() || text.size() > kDialogueSelectTextBytes)
            {
                throw std::runtime_error(std::string(context) + ": field '" + key + "' must be 1.."
                                         + std::to_string(kDialogueSelectTextBytes) + " bytes");
            }
            for (const char ch : text)
            {
                if (static_cast<unsigned char>(ch) < 0x20 || static_cast<unsigned char>(ch) > 0x7E)
                {
                    throw std::runtime_error(std::string(context) + ": field '" + key
                                             + "' must be printable ASCII");
                }
            }
            char bytes[4 * 4]{};
            std::memcpy(bytes, text.data(), text.size());
            static_assert(sizeof(out) == sizeof(bytes));
            std::memcpy(out, bytes, sizeof(bytes));
        }

        // One var gate kind: its dataset key, the kind it becomes, the field
        // holding its amount, and the amount an entry that omits that field
        // asks for (0 for an exact match, 1 for a minimum, so a bare `{id}`
        // means "set" either way; bit 0 for a bit gate).
        struct VarGateKey
        {
            const char *key;
            RequirementKind kind;
            const char *valueKey;
            int defaultValue;
            const char *context;
        };

        // Refuse any key of `node` outside `allowed`. A gate object with a typo
        // in it (`"vaule": 3`) used to load with the field defaulted, so the
        // row asked for something other than what the dataset said.
        void requireKnownKeys(const json &node, std::initializer_list<const char *> allowed,
                              const char *context)
        {
            if (!node.is_object())
            {
                throw std::runtime_error(std::string(context) + ": must be an object");
            }
            for (const auto &[key, value] : node.items())
            {
                bool isKnown = false;
                for (const char *name : allowed)
                {
                    isKnown = isKnown || key == name;
                }
                if (!isKnown)
                {
                    throw std::runtime_error(std::string(context) + ": unknown key '" + key
                                             + "'");
                }
            }
        }

        // One `{id, value}` (or `{id, bit}`, or a skill's `{id, level}`) gate,
        // appended as `gate.kind`.
        void pushVarRequirement(const json &v, const VarGateKey &gate,
                                std::vector<Requirement> &out)
        {
            requireKnownKeys(v, {"id", gate.valueKey}, gate.context);
            const int32_t amount =
                readOptionalInt(v, gate.valueKey, gate.defaultValue, gate.context);
            // A bit past 31 names nothing in a 32-bit varp; refuse the bake
            // rather than bake a gate no account can ever pass.
            if (gate.kind == RequirementKind::VarpBit && (amount < 0 || amount > 31))
            {
                throw std::runtime_error(std::string(gate.context)
                                         + ": bit must be 0..31");
            }
            out.push_back({gate.kind, readRequiredInt(v, "id", gate.context), amount});
        }

        // Visit `node` as one object, or each element of an array of them: the
        // two spellings every gate key accepts. A scalar throws.
        template <typename Fn>
        void forEachGateEntry(const json &node, const char *context, Fn &&visit)
        {
            if (node.is_object())
            {
                visit(node);
                return;
            }
            if (!node.is_array())
            {
                throw std::runtime_error(std::string(context)
                                         + ": must be an object or an array of objects");
            }
            for (const json &v : node)
            {
                visit(v);
            }
        }

        // Every var gate is either one `{id, value}` object or an array of
        // them, the way `items` has always been an array. The array spelling is
        // what lets one entry demand more than one var — an unlock *and* a
        // setting, say, or the unlocks at both ends of a route — without the
        // parser knowing what those vars mean. Both spellings produce the same
        // flat Requirement list, so nothing downstream can tell them apart.
        void readVarRequirements(const json &req, const VarGateKey &gate,
                                 std::vector<Requirement> &out)
        {
            if (!req.contains(gate.key))
            {
                return;
            }
            // A scalar is a typo (`"varbit": 50990`) that used to be dropped
            // in silence, leaving the transition ungated; it throws.
            forEachGateEntry(req.at(gate.key), gate.context,
                             [&](const json &v) { pushVarRequirement(v, gate, out); });
        }

        // `varbit_at_least` used to be read only when it was an object, so an
        // array of them was dropped and the row baked ungated; it now shares
        // the object-or-array reader with the rest.
        // `skill` used to be read only when it was an object, so an array of
        // them (a door that wants two skills) was dropped and the row baked
        // ungated, as `varbit_at_least` once was; it shares the reader now.
        constexpr VarGateKey kVarGateKeys[] = {
            {"skill", RequirementKind::Skill, "level", 0, "requirements.skill"},
            {"varbit", RequirementKind::Varbit, "value", 0, "requirements.varbit"},
            {"varbit_at_least", RequirementKind::VarbitAtLeast, "value", 1,
             "requirements.varbit_at_least"},
            {"varp", RequirementKind::Varp, "value", 0, "requirements.varp"},
            {"varp_at_least", RequirementKind::VarpAtLeast, "value", 1,
             "requirements.varp_at_least"},
            {"varp_bit", RequirementKind::VarpBit, "bit", 0, "requirements.varp_bit"},
        };

        // One `extra` gate: the older spelling of a minimum-value gate,
        // `{varbit_id, min_value}` or `{varplayer_id, min_value}`, as the
        // lodestone rows for Menaphos, Tirannwn and Prifddinas carry it. These
        // were dropped unread until now, so those lodestones loaded gated on
        // their unlock varbit alone.
        void pushExtraRequirement(const json &v, std::vector<Requirement> &out)
        {
            constexpr const char *kContext = "requirements.extra";
            requireKnownKeys(v, {"varbit_id", "varplayer_id", "min_value"}, kContext);
            const bool isVarbit = v.contains("varbit_id");
            if (isVarbit == v.contains("varplayer_id"))
            {
                throw std::runtime_error(std::string(kContext)
                                         + ": needs exactly one of varbit_id / varplayer_id");
            }
            const RequirementKind kind =
                isVarbit ? RequirementKind::VarbitAtLeast : RequirementKind::VarpAtLeast;
            const char *idKey = isVarbit ? "varbit_id" : "varplayer_id";
            const int32_t id = readRequiredInt(v, idKey, kContext);
            out.push_back({kind, id, readRequiredInt(v, "min_value", kContext)});
        }

        void pushItemRequirement(const json &v, std::vector<Requirement> &out)
        {
            constexpr const char *kContext = "requirements.item";
            requireKnownKeys(v, {"id", "count"}, kContext);
            out.push_back({RequirementKind::Item, readRequiredInt(v, "id", kContext),
                           readOptionalInt(v, "count", 1, kContext)});
        }

        // One `worn` entry: `{id}`, an item that must be worn. Every entry on a
        // row must pass (a set worn together), unlike `items`.
        void pushWornRequirement(const json &v, std::vector<Requirement> &out)
        {
            constexpr const char *kContext = "requirements.worn";
            requireKnownKeys(v, {"id"}, kContext);
            out.push_back({RequirementKind::ItemWorn, readRequiredInt(v, "id", kContext), 1});
        }

        void parseRequirements(const json &node, std::vector<Requirement> &out)
        {
            if (!node.contains("requirements"))
            {
                return;
            }
            // A requirements value of the wrong shape used to fall through this
            // check and leave the entry ungated, which is the worst of both
            // worlds: the dataset says the transition is gated and the artifact
            // admits it to everyone. Refuse the bake instead, so the shape is
            // fixed once rather than silently costing every account that lacks
            // whatever the entry meant to require.
            if (!node.at("requirements").is_object())
            {
                throw std::runtime_error(
                    "requirements must be an object of gate kinds "
                    "(skill / varbit / varbit_at_least / varp / varp_at_least / varp_bit / "
                    "items / worn)");
            }
            // `id` is required on every gate: a requirement without one is
            // meaningless, and the silent -1 default used to flow through to
            // the executor as a varbit / item probe of id -1.
            const json &req = node.at("requirements");
            // Every key a `requirements` object may hold. Anything else is
            // refused: an unread key is a gate the dataset meant and the
            // artifact drops, which is how `extra` went unnoticed.
            requireKnownKeys(req,
                             {"skill", "varbit", "varbit_at_least", "varp", "varp_at_least",
                              "varp_bit", "items", "worn", "extra"},
                             "requirements");
            for (const VarGateKey &gate : kVarGateKeys)
            {
                readVarRequirements(req, gate, out);
            }
            // `items` is an array; anything else used to be skipped in silence.
            if (req.contains("items"))
            {
                if (!req.at("items").is_array())
                {
                    throw std::runtime_error("requirements.items: must be an array");
                }
                for (const json &it : req.at("items"))
                {
                    pushItemRequirement(it, out);
                }
            }
            if (req.contains("worn"))
            {
                if (!req.at("worn").is_array())
                {
                    throw std::runtime_error("requirements.worn: must be an array");
                }
                for (const json &it : req.at("worn"))
                {
                    pushWornRequirement(it, out);
                }
            }
            if (req.contains("extra"))
            {
                forEachGateEntry(req.at("extra"), "requirements.extra",
                                 [&out](const json &v) { pushExtraRequirement(v, out); });
            }
        }

        // Where a row that fails its requirements goes: the whole load fails
        // (Throw) or the row is left out and recorded (ExcludeRow). See
        // RowFaultPolicy.
        struct RowSink
        {
            RowFaultPolicy policy{};
            const char *file{};
            std::vector<ExcludedRow> *excluded{};
        };

        std::string rowPath(const char *section, std::size_t index)
        {
            return std::string(section) + "[" + std::to_string(index) + "]";
        }

        // parseRequirements for one row. True when the row's requirements are
        // in `out`; false when the row must be left out, which only ExcludeRow
        // returns. `out` may then hold a partial list, so the caller discards
        // the row rather than keep it with fewer gates than it asked for.
        bool parseRowRequirements(const json &node, const RowSink &sink, const std::string &row,
                                  std::vector<Requirement> &out)
        {
            try
            {
                parseRequirements(node, out);
                return true;
            }
            catch (const std::exception &e)
            {
                if (sink.policy == RowFaultPolicy::Throw)
                {
                    throw std::runtime_error(std::string(sink.file) + " " + row + ": "
                                             + e.what());
                }
                sink.excluded->push_back({sink.file, row, e.what()});
                std::fprintf(stderr, "worldwalker: excluded %s %s: %s\n", sink.file,
                             row.c_str(), e.what());
                return false;
            }
        }

        // A row's optional `"members": true | false` (-1 when absent). Anything
        // but a boolean is a fault scoped to the row like a bad requirement: a
        // flag nobody can read must not decide for the whole file. True when
        // `out` holds the flag; false when the row must be left out, which only
        // ExcludeRow returns.
        bool parseRowMembers(const json &node, const RowSink &sink, const std::string &row,
                             int8_t &out)
        {
            out = -1;
            if (!node.contains("members"))
            {
                return true;
            }
            const json &flag = node.at("members");
            if (flag.is_boolean())
            {
                out = flag.get<bool>() ? 1 : 0;
                return true;
            }
            const std::string reason = "'members' must be true or false";
            if (sink.policy == RowFaultPolicy::Throw)
            {
                throw std::runtime_error(std::string(sink.file) + " " + row + ": " + reason);
            }
            sink.excluded->push_back({sink.file, row, reason});
            std::fprintf(stderr, "worldwalker: excluded %s %s: %s\n", sink.file, row.c_str(),
                         reason.c_str());
            return false;
        }

        // One parser per chain-step shape. Each recognises its own key, appends
        // exactly one ChainStep and returns true, or returns false untouched so
        // the next parser gets a look. Splitting the old else-if ladder this way
        // keeps each step kind's field mapping (see ChainStepKind) beside the
        // validation that shape needs, instead of a hundred lines deep in one
        // function.

        // Component-click shorthand [interface, component, option, sub?] ->
        // generic COMPONENT action: param1=option, param2=sub (-1 when absent),
        // param3=(iface<<16)|comp. The first two elements are required — a
        // short array used to default them to 0 and bake a chain that clicks
        // interface 0.
        bool parseClickStep(const json &step, std::vector<ChainStep> &out)
        {
            if (!step.contains("click") || !step.at("click").is_array())
            {
                return false;
            }
            const json &c = step.at("click");
            if (c.size() < 2)
            {
                throw std::runtime_error("chain.click needs at least [interface, component]");
            }
            const int iface  = arrInt(c, 0, 0,  "chain.click[0]");
            const int comp   = arrInt(c, 1, 0,  "chain.click[1]");
            const int option = arrInt(c, 2, 0,  "chain.click[2]");
            const int sub    = arrInt(c, 3, -1, "chain.click[3]");
            out.push_back({ChainStepKind::Click, kComponentActionId, option, sub,
                           packIfaceComp(iface, comp, "chain.click")});
            return true;
        }

        // Raw queued action [actionId, param1, param2, param3].
        bool parseActionStep(const json &step, std::vector<ChainStep> &out)
        {
            if (!step.contains("action") || !step.at("action").is_array())
            {
                return false;
            }
            const json &a = step.at("action");
            if (a.empty())
            {
                throw std::runtime_error("chain.action needs at least [actionId]");
            }
            out.push_back({ChainStepKind::Click,
                           arrInt(a, 0, 0, "chain.action[0]"),
                           arrInt(a, 1, 0, "chain.action[1]"),
                           arrInt(a, 2, 0, "chain.action[2]"),
                           arrInt(a, 3, 0, "chain.action[3]")});
            return true;
        }

        // Fixed wait. a=ticks.
        bool parseWaitStep(const json &step, std::vector<ChainStep> &out)
        {
            if (!step.contains("wait"))
            {
                return false;
            }
            out.push_back({ChainStepKind::Wait,
                           readWaitTicks(step, "wait", 0, "chain.wait"),
                           0, 0, 0, 0, 0, 0, 0, 0});
            return true;
        }

        // Block until interface N is open (host poll). a=interfaceId.
        bool parseWaitInterfaceStep(const json &step, std::vector<ChainStep> &out)
        {
            if (!step.contains("wait_interface"))
            {
                return false;
            }
            out.push_back({ChainStepKind::WaitInterface,
                           readOptionalInt(step, "wait_interface", 0, "chain.wait_interface"),
                           0, 0, 0, 0, 0, 0, 0, 0});
            return true;
        }

        // Select option `index` in dialogue interface `interface`. a=interface,
        // b=index, c=per_page, d=next_comp, e=wait_ticks. The host resolves the
        // option component against the live dialogue (paging), so only these
        // descriptors are carried. An optional `text` (see packOptionText) rides
        // in f..i; a host that reads it picks the matching option by text and
        // treats `index` as the fallback, so a chooser that lists only part of
        // its destinations -- Dave's spellbook lists only the charged ones --
        // cannot be misread as a fixed position.
        bool parseDialogueSelectStep(const json &step, std::vector<ChainStep> &out)
        {
            if (!step.contains("dialogue_select") || !step.at("dialogue_select").is_object())
            {
                return false;
            }
            const json &ds = step.at("dialogue_select");
            int32_t textSlots[4];
            packOptionText(ds, "text", "chain.dialogue_select", textSlots);
            out.push_back({ChainStepKind::DialogueSelect,
                           readOptionalInt(ds, "interface", 720, "chain.dialogue_select.interface"),
                           readOptionalInt(ds, "index", 0, "chain.dialogue_select.index"),
                           readOptionalInt(ds, "per_page", 9, "chain.dialogue_select.per_page"),
                           readOptionalInt(ds, "next_comp", 44, "chain.dialogue_select.next_comp"),
                           readWaitTicks(ds, "wait_ticks", 3, "chain.dialogue_select.wait_ticks"),
                           textSlots[0], textSlots[1], textSlots[2], textSlots[3]});
            return true;
        }

        // Click a teleport item that may be worn OR carried. The host picks the
        // variant by checking the live worn/backpack containers for the
        // transition's required item.
        //   a..d = worn(iface, comp, option, sub)
        //   e..h = backpack(iface, comp, option, sub)
        //   i    = flags: backpack_special (COMPONENT_SPECIAL) and worn_direct
        //          (the worn op teleports itself; see kClickItemWornDirect)
        bool parseClickItemStep(const json &step, std::vector<ChainStep> &out)
        {
            if (!step.contains("click_item") || !step.at("click_item").is_object())
            {
                return false;
            }
            const json &ci = step.at("click_item");
            const json &w = ci.contains("worn") ? ci.at("worn") : json::array();
            const json &b = ci.contains("backpack") ? ci.at("backpack") : json::array();
            // Absent = "variant not available"; a present-but-short array is a
            // typo that would bake a click on interface 0.
            if ((!w.empty() && w.size() < 2) || (!b.empty() && b.size() < 2))
            {
                throw std::runtime_error(
                    "chain.click_item worn/backpack need at least [interface, component]");
            }
            // worn_direct names the worn variant's behaviour; with no worn variant
            // it is a typo that would skip the dialog of a carried item.
            if (ci.value("worn_direct", false) && w.empty())
            {
                throw std::runtime_error("chain.click_item worn_direct needs a worn variant");
            }
            const int32_t flags =
                (ci.value("backpack_special", false) ? kClickItemBackpackSpecial : 0)
                | (ci.value("worn_direct", false) ? kClickItemWornDirect : 0);
            out.push_back({ChainStepKind::ClickItem,
                           arrInt(w, 0, 0, "chain.click_item.worn[0]"),
                           arrInt(w, 1, 0, "chain.click_item.worn[1]"),
                           arrInt(w, 2, 1, "chain.click_item.worn[2]"),
                           arrInt(w, 3, -1, "chain.click_item.worn[3]"),
                           arrInt(b, 0, 0, "chain.click_item.backpack[0]"),
                           arrInt(b, 1, 0, "chain.click_item.backpack[1]"),
                           arrInt(b, 2, 1, "chain.click_item.backpack[2]"),
                           arrInt(b, 3, -1, "chain.click_item.backpack[3]"),
                           flags});
            return true;
        }

        // `fairy_ring_code: "dis"`: dial that code on the open fairy-ring
        // interface and teleport. Each letter must be one its dial shows
        // (data::kFairyRingDialLetters), case-insensitive; anything else fails
        // the load rather than dial a code nobody wrote.
        bool parseFairyRingCodeStep(const json &step, std::vector<ChainStep> &out)
        {
            if (!step.contains("fairy_ring_code"))
            {
                return false;
            }
            const json &node = step.at("fairy_ring_code");
            const std::string code = node.is_string() ? node.get<std::string>() : std::string{};
            if (code.size() != 3)
            {
                throw std::runtime_error("chain.fairy_ring_code must be three letters");
            }
            int32_t faces[3]{};
            for (std::size_t dial = 0; dial < 3; ++dial)
            {
                const char letter = static_cast<char>(
                    std::tolower(static_cast<unsigned char>(code[dial])));
                const std::string_view letters = kFairyRingDialLetters[dial];
                const std::size_t face = letters.find(letter);
                if (face == std::string_view::npos)
                {
                    throw std::runtime_error("chain.fairy_ring_code '" + code
                                             + "': no such letter on dial "
                                             + std::to_string(dial + 1));
                }
                faces[dial] = static_cast<int32_t>(face);
            }
            out.push_back({ChainStepKind::DialFairyRing, faces[0], faces[1], faces[2]});
            return true;
        }

        void parseChain(const json &node, std::vector<ChainStep> &out)
        {
            if (!node.contains("chain") || !node.at("chain").is_array())
            {
                return;
            }
            // Tried in order; the first parser that recognises the step's shape
            // consumes it. A step matching none is ignored, which is what the
            // else-if ladder this replaces did with an unknown chain key.
            using StepParser = bool (*)(const json &, std::vector<ChainStep> &);
            static constexpr StepParser kStepParsers[] = {
                parseClickStep,
                parseActionStep,
                parseWaitStep,
                parseWaitInterfaceStep,
                parseDialogueSelectStep,
                parseClickItemStep,
                parseFairyRingCodeStep,
            };
            for (const json &step : node.at("chain"))
            {
                for (const StepParser parseStep : kStepParsers)
                {
                    if (parseStep(step, out))
                    {
                        break;
                    }
                }
            }
        }

        // An `npc` origin: `{first_id, last_id?, radius?}`. The transition has no
        // loc, so its chain opens with a ClickNpc the host resolves against the
        // live NPC list, centred on the row's tile with its option_index. A row
        // naming both a loc and an NPC is a mistake the bake refuses: the
        // executor would click neither reliably.
        void parseNpcOrigin(const json &e, Transition &t)
        {
            if (!e.contains("npc"))
            {
                return;
            }
            const json &npc = e.at("npc");
            if (!npc.is_object())
            {
                throw std::runtime_error("transport_links.npc must be an object");
            }
            if (t.objectId > 0)
            {
                throw std::runtime_error("transport_links: a row names an object_id and an npc");
            }
            const int firstId = readRequiredInt(npc, "first_id", "transport_links.npc");
            const int lastId = readOptionalInt(npc, "last_id", firstId, "transport_links.npc");
            if (lastId < firstId)
            {
                throw std::runtime_error("transport_links.npc: last_id below first_id");
            }
            constexpr int kDefaultNpcRadius = 8;
            const int radius =
                readOptionalInt(npc, "radius", kDefaultNpcRadius, "transport_links.npc");
            t.objectId = -1;
            t.chain.insert(t.chain.begin(),
                           ChainStep{ChainStepKind::ClickNpc, t.optionIndex, t.originX,
                                     t.originY, t.originPlane, radius, firstId, lastId});
        }

        // `extra_cost`: an optional surcharge in the planner's units (a tile
        // of walking is about 1). Bounded so a typo cannot hide a row behind
        // a cost no route would ever pay, or make it free.
        float readExtraCost(const json &e)
        {
            constexpr int kMaxExtraCost = 1000;
            const int extra = readOptionalInt(e, "extra_cost", 0, "transport_links");
            if (extra < 0 || extra > kMaxExtraCost)
            {
                throw std::runtime_error("transport_links: extra_cost out of range [0, "
                                         + std::to_string(kMaxExtraCost) + "]");
            }
            return static_cast<float>(extra);
        }

        void parseTransportLinks(const json &j, const RowSink &sink, TransitionModel &model)
        {
            if (!j.is_array())
            {
                return;
            }
            for (std::size_t row = 0; row < j.size(); ++row)
            {
                const json &e = j[row];
                // Kept in the file so the facts gathered for it survive, but
                // not baked: a link that cannot yet be executed is worse than
                // none, since the planner would route through it.
                if (e.value("disabled", false))
                {
                    continue;
                }
                Transition t;
                t.kind = TransitionKind::Transport;
                t.label = e.value("name", std::string{});
                t.originX = readRequiredInt(e, "x", "transport_links");
                t.originY = readRequiredInt(e, "y", "transport_links");
                t.originPlane = readPlane(e, "plane", "transport_links");
                t.destX = readRequiredInt(e, "dest_x", "transport_links");
                t.destY = readRequiredInt(e, "dest_y", "transport_links");
                t.destPlane = readPlane(e, "dest_plane", "transport_links");
                t.objectId = readOptionalInt(e, "object_id", -1, "transport_links");
                t.shape = static_cast<uint8_t>(
                    readOptionalInt(e, "shape", 0, "transport_links"));
                t.rotation = static_cast<uint8_t>(
                    readOptionalInt(e, "rotation", 0, "transport_links"));
                t.optionIndex = static_cast<uint8_t>(
                    readOptionalInt(e, "option_index", 0, "transport_links"));
                t.extraCost = readExtraCost(e);
                if (!parseRowRequirements(e, sink, rowPath("", row), t.requirements)
                    || !parseRowMembers(e, sink, rowPath("", row), t.membersOverride))
                {
                    continue;
                }
                parseChain(e, t.chain);
                parseNpcOrigin(e, t);
                model.transitions.push_back(std::move(t));
            }
        }

        void parseTeleportChains(const json &j, const RowSink &sink, TransitionModel &model)
        {
            if (!j.is_array())
            {
                return;
            }
            for (std::size_t row = 0; row < j.size(); ++row)
            {
                const json &e = j[row];
                Transition t;
                const std::string type = e.value("type", std::string{});
                t.kind = (type == "fairy_ring") ? TransitionKind::FairyRing
                                                : TransitionKind::TeleportChain;
                t.originX = readRequiredInt(e, "origin_x", "teleport_chains");
                t.originY = readRequiredInt(e, "origin_y", "teleport_chains");
                t.originPlane = readPlane(e, "origin_plane", "teleport_chains");
                t.destX = readRequiredInt(e, "dest_x", "teleport_chains");
                t.destY = readRequiredInt(e, "dest_y", "teleport_chains");
                t.destPlane = readPlane(e, "dest_plane", "teleport_chains");
                t.objectId = readOptionalInt(e, "object_id", -1, "teleport_chains");
                copyCode(t.code, e.value("code", std::string{}));
                // Previously omitted: per-entry capability gates and embedded
                // chain step lists were dropped at parse time, so every fairy
                // ring / teleport chain landed in the artifact with empty
                // requirements + empty chain, leaving the executor with
                // nothing to run.
                if (!parseRowRequirements(e, sink, rowPath("", row), t.requirements)
                    || !parseRowMembers(e, sink, rowPath("", row), t.membersOverride))
                {
                    continue;
                }
                parseChain(e, t.chain);
                model.transitions.push_back(std::move(t));
            }
        }

        void parseSpellTeleports(const json &j, const RowSink &sink, TransitionModel &model)
        {
            if (!j.contains("teleports") || !j.at("teleports").is_array())
            {
                return;
            }
            const json &rows = j.at("teleports");
            for (std::size_t row = 0; row < rows.size(); ++row)
            {
                const json &e = rows[row];
                Transition t;
                t.kind = TransitionKind::Spell;
                t.label = e.value("name", std::string{});
                t.isGlobalOrigin = e.value("global", true);
                t.destX = readRequiredInt(e, "dest_x", "spell_teleports");
                t.destY = readRequiredInt(e, "dest_y", "spell_teleports");
                t.destPlane = readPlane(e, "dest_plane", "spell_teleports");
                // Non-global spells require an origin tile — otherwise the
                // build would emit a transition rooted at (0,0,0). Read it
                // strictly when isGlobalOrigin=false; global spells default
                // origin to (0,0,0) which is unused (the executor casts in
                // place from the player's tile).
                if (!t.isGlobalOrigin)
                {
                    t.originX = readRequiredInt(e, "origin_x", "spell_teleports(non-global)");
                    t.originY = readRequiredInt(e, "origin_y", "spell_teleports(non-global)");
                    t.originPlane = readPlane(e, "origin_plane", "spell_teleports(non-global)");
                }
                if (!parseRowRequirements(e, sink, rowPath("teleports", row), t.requirements)
                    || !parseRowMembers(e, sink, rowPath("teleports", row), t.membersOverride))
                {
                    continue;
                }
                parseChain(e, t.chain);
                model.transitions.push_back(std::move(t));
            }
        }

        struct LodestoneConfig
        {
            int openInterface{};
            int openComponent{};
            int openOption{1};
            int selectInterface{};
            int selectOption{1};
            int selectSub{-1};
            int openWait{};
            int teleportWait{};
        };

        LodestoneConfig readLodestoneConfig(const json &cfg)
        {
            // The interfaces/components are required: defaulting them to 0
            // used to bake a network of chains that all click interface 0.
            LodestoneConfig c;
            c.openInterface = readRequiredInt(cfg, "open_interface", "lodestones.config");
            c.openComponent = readRequiredInt(cfg, "open_component", "lodestones.config");
            c.openOption = readOptionalInt(cfg, "open_option", 1, "lodestones.config");
            c.selectInterface = readRequiredInt(cfg, "select_interface", "lodestones.config");
            c.selectOption = readOptionalInt(cfg, "select_option", 1, "lodestones.config");
            c.selectSub = readOptionalInt(cfg, "select_sub_component", -1, "lodestones.config");
            c.openWait = readWaitTicks(cfg, "open_wait", 0, "lodestones.config");
            c.teleportWait = readWaitTicks(cfg, "teleport_wait", 0, "lodestones.config");
            return c;
        }

        void buildLodestoneChain(const LodestoneConfig &c, int component, int selectSub,
                                 std::vector<ChainStep> &out)
        {
            // Open the lodestone map: click the ribbon/HUD component (no sub).
            out.push_back({ChainStepKind::Click, kComponentActionId, c.openOption, -1,
                           packIfaceComp(c.openInterface, c.openComponent, "lodestones.config")});
            out.push_back({ChainStepKind::Wait, c.openWait, 0, 0, 0});
            // Select the destination lodestone in the map. Some chains target a
            // sub-component of the select component (selectSub); -1 = none.
            out.push_back({ChainStepKind::Click, kComponentActionId, c.selectOption, selectSub,
                           packIfaceComp(c.selectInterface, component, "lodestones.destination")});
            out.push_back({ChainStepKind::Wait, c.teleportWait, 0, 0, 0});
        }

        // Alternative ways to reach the same lodestone, each an explicit
        // requirements+chain pair authored in the dataset. The loader knows
        // nothing about what a route does — casting from the Magic ability
        // book, a split-book variant, some future interface — they are all
        // just chains, so a new route is a dataset edit rather than a loader
        // change. A route carries the destination's identity and unlock gate,
        // with its own gates ANDed on top.
        //
        // Collected into `out` rather than straight into the model so a
        // malformed route leaves the model untouched.
        void parseLodestoneRoutes(const json &d, const Transition &base, const RowSink &sink,
                                  const std::string &destRow, std::vector<Transition> &out)
        {
            if (!d.contains("routes"))
            {
                return;
            }
            if (!d.at("routes").is_array())
            {
                throw std::runtime_error("lodestones.destination: 'routes' must be an array");
            }
            const json &routes = d.at("routes");
            for (std::size_t index = 0; index < routes.size(); ++index)
            {
                const json &r = routes[index];
                Transition t = base;
                // A route left out costs only that route: the destination and
                // its map fallback keep their own gates.
                if (!parseRowRequirements(r, sink, destRow + "." + rowPath("routes", index),
                                          t.requirements))
                {
                    continue;
                }
                parseChain(r, t.chain);
                // parseChain ignores a step whose shape it does not recognise,
                // so a typo'd step key would otherwise yield an edge the
                // planner happily takes and the executor completes instantly
                // without teleporting.
                if (t.chain.empty())
                {
                    throw std::runtime_error(
                        "lodestones.destination: a route needs a non-empty 'chain'");
                }
                out.push_back(std::move(t));
            }
        }

        // One destination's transitions: its routes, if any, plus the map.
        // Every field is read before anything is appended, so a malformed
        // destination throws with `model` untouched.
        //
        // The map chain is always emitted, and never gated against the routes.
        // It is the fallback for any player the routes' gates do not *describe*
        // — an unexpected varbit value, an id a client build stops mapping — so
        // a destination never drops out of the graph entirely.
        //
        // It does not rescue a player whose route is admitted but cannot
        // *complete*: a failed transition is terminal in the executor, and the
        // caller's next plan picks the same cheapest edge again. Covering that
        // means a route gated on whatever distinguishes the player (the split
        // magic books, say), which is a dataset edit.
        void parseLodestoneDestination(const LodestoneConfig &cfg, const json &d,
                                       const RowSink &sink, const std::string &row,
                                       TransitionModel &model)
        {
            Transition map;
            map.kind = TransitionKind::Lodestone;
            map.label = d.value("name", std::string{});
            map.isGlobalOrigin = true;
            map.destX = readRequiredInt(d, "x", "lodestones.destination");
            map.destY = readRequiredInt(d, "y", "lodestones.destination");
            map.destPlane = readPlane(d, "plane", "lodestones.destination");
            // Left out whole, routes included: they inherit these gates, and
            // the destination's members flag.
            if (!parseRowRequirements(d, sink, row, map.requirements)
                || !parseRowMembers(d, sink, row, map.membersOverride))
            {
                return;
            }
            // Required: a destination without its map component used to
            // default to component 0 and bake a teleport that clicks the
            // wrong widget while the planner sees a perfectly valid edge.
            const int comp = readRequiredInt(d, "component", "lodestones.destination");
            const int sub =
                readOptionalInt(d, "sub_component", cfg.selectSub, "lodestones.destination");
            // Taken before the map chain is appended: routes share the
            // destination's identity and gates, not its chain.
            std::vector<Transition> built;
            parseLodestoneRoutes(d, map, sink, row, built);
            buildLodestoneChain(cfg, comp, sub, map.chain);
            built.push_back(std::move(map));
            // A destination's transitions differ only in their chain, and
            // TransitionBuilder::finalizeTransitions dedups on (kind, origin,
            // dest, isGlobalOrigin). Global-origin transitions are stripped
            // before that dedup (src/build/main.cpp), so nothing collapses
            // today, but anything that starts baking globals has to key on the
            // chain too.
            for (Transition &t : built)
            {
                model.transitions.push_back(std::move(t));
            }
        }

        void parseLodestones(const json &j, const RowSink &sink, TransitionModel &model)
        {
            if (!j.contains("lodestones") || !j.at("lodestones").is_object())
            {
                return;
            }
            const json &lode = j.at("lodestones");
            if (!lode.contains("destinations") || !lode.at("destinations").is_array())
            {
                return;
            }
            const json cfgNode = lode.contains("config") ? lode.at("config") : json::object();
            const LodestoneConfig cfg = readLodestoneConfig(cfgNode);
            const json &destinations = lode.at("destinations");
            for (std::size_t row = 0; row < destinations.size(); ++row)
            {
                parseLodestoneDestination(cfg, destinations[row], sink,
                                          rowPath("lodestones.destinations", row), model);
            }
        }

        // item_teleports.json `teleports[]`: generic item-click teleports
        // (dungeoneering cape, jewellery, etc.). Distinct from the `lodestones`
        // object in the same file (parseLodestones handles that). Each entry is
        // a global-origin teleport with an explicit dest + a chain that clicks
        // the item and works the resulting dialog.
        void parseItemTeleports(const json &j, const RowSink &sink, TransitionModel &model)
        {
            if (!j.contains("teleports") || !j.at("teleports").is_array())
            {
                return;
            }
            const json &rows = j.at("teleports");
            for (std::size_t row = 0; row < rows.size(); ++row)
            {
                const json &e = rows[row];
                Transition t;
                t.kind = TransitionKind::ItemTeleport;
                t.label = e.value("name", std::string{});
                t.isGlobalOrigin = e.value("global", true);
                t.destX = readRequiredInt(e, "dest_x", "item_teleports.teleport");
                t.destY = readRequiredInt(e, "dest_y", "item_teleports.teleport");
                t.destPlane = readPlane(e, "dest_plane", "item_teleports.teleport");
                if (!parseRowRequirements(e, sink, rowPath("teleports", row), t.requirements)
                    || !parseRowMembers(e, sink, rowPath("teleports", row), t.membersOverride))
                {
                    continue;
                }
                parseChain(e, t.chain);
                model.transitions.push_back(std::move(t));
            }
        }

        // item_teleports.json carries two independent sections — the lodestone
        // network (`lodestones`) and the generic item teleports (`teleports`).
        // Parse both from the one file.
        void parseItemTeleportsFile(const json &j, const RowSink &sink, TransitionModel &model)
        {
            parseLodestones(j, sink, model);
            parseItemTeleports(j, sink, model);
        }

        void fnv1a64(uint64_t &hash, const std::string &bytes)
        {
            for (const char ch : bytes)
            {
                hash ^= static_cast<uint8_t>(ch);
                hash *= 1099511628211ull;
            }
        }

        // Read one dataset file into `result`, folding its bytes into the running
        // datasetHash and recording it in `result.files`. A missing file is
        // warned about and skipped. The found/missing bookkeeping lives here
        // rather than at each call site: it used to be an if/else repeated at
        // every one of the six calls, which is six chances for the counters and
        // the hash to disagree about which files were actually read.
        // Adapters from the transition parsers to LoaderFn, which hands each file
        // the whole result so a non-transition dataset has somewhere to go.
        void loadTransportLinks(const json &j, const RowSink &sink, LoadedDatasets &out)
        {
            parseTransportLinks(j, sink, out.model);
        }

        void loadTeleportChains(const json &j, const RowSink &sink, LoadedDatasets &out)
        {
            parseTeleportChains(j, sink, out.model);
        }

        void loadSpellTeleports(const json &j, const RowSink &sink, LoadedDatasets &out)
        {
            parseSpellTeleports(j, sink, out.model);
        }

        void loadItemTeleports(const json &j, const RowSink &sink, LoadedDatasets &out)
        {
            parseItemTeleportsFile(j, sink, out.model);
        }

        uint8_t readPlane(const json &node, const char *key, int32_t fallback)
        {
            // Shared by dialog_zones.json and f2p_zones.json boxes.
            const int32_t plane = readOptionalInt(node, key, fallback, "zone box");
            if (plane < 0 || plane > 3)
            {
                throw std::runtime_error(std::string("zone box: '") + key + "' must be 0..3");
            }
            return static_cast<uint8_t>(plane);
        }

        // dialog_zones.json: an array of {name, min_x, min_y, max_x, max_y,
        // plane | plane_min + plane_max, answers: [text, ...]}. Every answer
        // must be non-empty and fit the 36 bytes it travels to the host in.
        void loadDialogZones(const json &j, const RowSink &, LoadedDatasets &out)
        {
            if (!j.is_array())
            {
                throw std::runtime_error("dialog_zones: must be an array");
            }
            for (const json &node : j)
            {
                DialogZone zone;
                zone.name = node.value("name", std::string());
                zone.minX = readRequiredInt(node, "min_x", "dialog_zones");
                zone.minY = readRequiredInt(node, "min_y", "dialog_zones");
                zone.maxX = readRequiredInt(node, "max_x", "dialog_zones");
                zone.maxY = readRequiredInt(node, "max_y", "dialog_zones");
                const int32_t plane = readOptionalInt(node, "plane", 0, "dialog_zones");
                zone.planeMin = readPlane(node, "plane_min", plane);
                zone.planeMax = readPlane(node, "plane_max", plane);
                if (!node.contains("answers") || !node.at("answers").is_array()
                    || node.at("answers").empty())
                {
                    throw std::runtime_error("dialog_zones: 'answers' must be a non-empty array");
                }
                for (const json &answer : node.at("answers"))
                {
                    const std::string text = answer.get<std::string>();
                    if (text.empty() || text.size() > kDialogAnswerBytes)
                    {
                        throw std::runtime_error("dialog_zones: answer '" + text
                                                 + "' must be 1..36 bytes");
                    }
                    zone.answers.push_back(text);
                }
                out.dialogZones.zones.push_back(std::move(zone));
            }
        }

        F2pBox readF2pBox(const json &node, const char *context)
        {
            F2pBox box;
            box.name = node.value("name", std::string());
            if (!node.contains("source") || !node.at("source").is_string()
                || node.at("source").get<std::string>().empty())
            {
                throw std::runtime_error(std::string(context) + ": box '" + box.name
                                         + "' needs a 'source' citing where it was drawn from");
            }
            box.source = node.at("source").get<std::string>();
            box.minX = readRequiredInt(node, "min_x", context);
            box.minY = readRequiredInt(node, "min_y", context);
            box.maxX = readRequiredInt(node, "max_x", context);
            box.maxY = readRequiredInt(node, "max_y", context);
            const int32_t plane = readOptionalInt(node, "plane", 0, context);
            box.planeMin = readPlane(node, "plane_min", plane);
            box.planeMax = readPlane(node, "plane_max", plane);
            if (box.minX > box.maxX || box.minY > box.maxY || box.planeMin > box.planeMax)
            {
                throw std::runtime_error(std::string(context) + ": box '" + box.name
                                         + "' has a minimum above its maximum");
            }
            return box;
        }

        void readF2pBoxes(const json &j, const char *key, const char *context,
                          std::vector<F2pBox> &out)
        {
            if (!j.contains(key))
            {
                return;
            }
            if (!j.at(key).is_array())
            {
                throw std::runtime_error(std::string(context) + ": must be an array");
            }
            for (const json &node : j.at(key))
            {
                out.push_back(readF2pBox(node, context));
            }
        }

        // f2p_zones.json: {"zones": [box, ...], "members_holes": [box, ...]},
        // each box {name, source, min_x, min_y, max_x, max_y, plane |
        // plane_min + plane_max}. A file with no zone is refused: it would bake
        // a section that makes every tile members land.
        void loadF2pZones(const json &j, const RowSink &, LoadedDatasets &out)
        {
            if (!j.is_object())
            {
                throw std::runtime_error("f2p_zones: must be an object");
            }
            readF2pBoxes(j, "zones", "f2p_zones.zones", out.f2pZones.zones);
            readF2pBoxes(j, "members_holes", "f2p_zones.members_holes", out.f2pZones.holes);
            if (out.f2pZones.zones.empty())
            {
                throw std::runtime_error("f2p_zones: 'zones' must list at least one box");
            }
        }

        std::string readRequiredText(const json &node, const char *key, const char *context)
        {
            if (!node.contains(key) || !node.at(key).is_string()
                || node.at(key).get<std::string>().empty())
            {
                throw std::runtime_error(std::string(context) + ": '" + key
                                         + "' must be a non-empty string");
            }
            return node.at(key).get<std::string>();
        }

        // held_doors.json: an array of {object_id, name, x, y, plane, reason,
        // release_when}, every field required, no door twice.
        void loadHeldDoors(const json &j, const RowSink &, LoadedDatasets &out)
        {
            if (!j.is_array())
            {
                throw std::runtime_error("held_doors: must be an array");
            }
            for (const json &node : j)
            {
                HeldDoor door;
                door.objectId = readRequiredInt(node, "object_id", "held_doors");
                door.x = readRequiredInt(node, "x", "held_doors");
                door.y = readRequiredInt(node, "y", "held_doors");
                const int plane = readRequiredInt(node, "plane", "held_doors");
                door.name = readRequiredText(node, "name", "held_doors");
                door.reason = readRequiredText(node, "reason", "held_doors");
                door.releaseWhen = readRequiredText(node, "release_when", "held_doors");
                if (plane < 0 || plane > 3)
                {
                    throw std::runtime_error("held_doors: 'plane' must be 0..3");
                }
                door.plane = static_cast<uint8_t>(plane);
                const auto isSameDoor = [&door](const HeldDoor &other)
                {
                    return other.objectId == door.objectId && other.x == door.x
                        && other.y == door.y && other.plane == door.plane;
                };
                if (std::any_of(out.heldDoors.begin(), out.heldDoors.end(), isSameDoor))
                {
                    throw std::runtime_error("held_doors: listed twice: " + describeHeldDoor(door));
                }
                out.heldDoors.push_back(std::move(door));
            }
        }

        using LoaderFn = void (*)(const json &, const RowSink &, LoadedDatasets &);

        void loadOne(const std::string &directory, const char *filename, LoaderFn parser,
                     RowFaultPolicy policy, LoadedDatasets &result)
        {
            std::string text;
            const std::string path = directory + "/" + filename;
            if (!readFileBytes(path, text))
            {
                std::fprintf(stderr, "wwbuild: dataset not found, skipping: %s\n", path.c_str());
                ++result.filesMissing;
                return;
            }
            // Parse before recording anything: a malformed file throws out of
            // here, and `result` should not be left claiming it read a file it
            // could not use.
            const json j = json::parse(text);
            parser(j, RowSink{policy, filename, &result.excludedRows}, result);

            fnv1a(result.datasetHash, text);
            DatasetFileInfo info;
            info.name = filename;
            info.bytes = text.size();
            info.fingerprint = 14695981039346656037ull;
            fnv1a64(info.fingerprint, text);
            result.files.push_back(std::move(info));
            ++result.filesFound;
        }
    }

    LoadedDatasets loadDatasets(const std::string &directory)
    {
        // A bake is read by a human before anything ships: any row fault fails it.
        constexpr RowFaultPolicy kBake = RowFaultPolicy::Throw;
        LoadedDatasets result;
        result.datasetHash = 2166136261u;
        loadOne(directory, "transport_links.json", &loadTransportLinks, kBake, result);
        loadOne(directory, "teleport_chains.json", &loadTeleportChains, kBake, result);
        loadOne(directory, "spell_teleports.json", &loadSpellTeleports, kBake, result);
        loadOne(directory, "item_teleports.json", &loadItemTeleports, kBake, result);
        loadOne(directory, "dialog_zones.json", &loadDialogZones, kBake, result);
        loadOne(directory, "f2p_zones.json", &loadF2pZones, kBake, result);
        loadOne(directory, "held_doors.json", &loadHeldDoors, kBake, result);
        return result;
    }

    LoadedDatasets loadGlobalTeleports(const std::string &directory, RowFaultPolicy policy)
    {
        LoadedDatasets result;
        result.datasetHash = 2166136261u;
        // Only the global-origin teleport datasets. transport_links /
        // teleport_chains are local transitions wired into the baked area graph
        // and cannot be supplied at runtime, so they are deliberately skipped.
        loadOne(directory, "spell_teleports.json", &loadSpellTeleports, policy, result);
        loadOne(directory, "item_teleports.json", &loadItemTeleports, policy, result);

        // Defensive: keep only global-origin transitions. The two files above
        // produce global teleports today, but a non-global spell (origin_x set)
        // would have no area-graph edge baked for it, so it could never be
        // reached — drop it rather than append a dead record.
        std::vector<Transition> kept;
        kept.reserve(result.model.transitions.size());
        for (Transition &t : result.model.transitions)
        {
            if (t.isGlobalOrigin)
            {
                kept.push_back(std::move(t));
            }
        }
        result.model.transitions = std::move(kept);
        return result;
    }
}
