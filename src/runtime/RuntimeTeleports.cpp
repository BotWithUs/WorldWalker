#include "runtime/RuntimeTeleports.h"

#include "data/DatasetLoader.h"
#include "data/TransitionCost.h"
#include "data/Transitions.h"
#include "format/Artifact.h"
#include "runtime/TileScan.h"
#include "runtime/WorldView.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ww::runtime
{
    namespace
    {
        // Snap a teleport dest to the nearest standable tile within `radius`. A
        // lodestone's teleport tile usually sits on the (blocked) lodestone
        // object footprint, so its raw dest is off-area; the bake snaps dests
        // through the same findNearestTile with the same radius
        // (TransitionBuilder kSnapRadius=5), so a runtime-loaded teleport lands
        // on the tile the baked one would have. Without this the dest area is
        // -1 and frontier seeding skips it. Leaves the tile unchanged (returns
        // false) if nothing standable is in range — it then simply never seeds,
        // which is the safe failure.
        constexpr int32_t kDestSnapRadius = 5;

        bool snapDestToStandable(WorldView &view, int32_t &x, int32_t &y, int32_t plane)
        {
            const auto standable = [&](int32_t tx, int32_t ty)
            {
                return view.isStandable(tx, ty, plane);
            };
            return findNearestTile(x, y, kDestSnapRadius, true, standable, x, y);
        }

        // Flatten one build-time Transition into the serialized POD shape, with
        // requirement / chain ranges offset by the pools' current base lengths.
        // Mirrors ArtifactWriter::encodeTransition (build-side) — the runtime
        // path must produce byte-identical records to the baked ones.
        format::TransitionRecord encode(const data::Transition &t,
                                        std::size_t reqBase, std::size_t chainBase,
                                        std::vector<format::RequirementRecord> &reqPool,
                                        std::vector<format::ChainStepRecord> &chainPool)
        {
            format::TransitionRecord r{};
            r.kind = static_cast<uint8_t>(t.kind);
            r.flags = t.isGlobalOrigin ? format::kTransitionFlagGlobalOrigin
                                       : static_cast<uint8_t>(0);
            r.originPlane = t.originPlane;
            r.destPlane = t.destPlane;
            r.originX = t.originX;
            r.originY = t.originY;
            r.destX = t.destX;
            r.destY = t.destY;
            r.objectId = t.objectId;
            r.shape = t.shape;
            r.rotation = t.rotation;
            r.optionIndex = t.optionIndex;
            std::memcpy(r.code, t.code, sizeof(r.code));
            r.cost = data::computeCost(t);  // loadGlobalTeleports yields raw (pre-cost) records
            r.costQuick = t.costQuick;

            r.requirementStart = static_cast<uint32_t>(reqBase + reqPool.size());
            r.requirementCount = static_cast<uint32_t>(t.requirements.size());
            for (const data::Requirement &req : t.requirements)
            {
                format::RequirementRecord rr{};
                rr.kind = static_cast<uint8_t>(req.kind);
                rr.id = req.id;
                rr.amount = req.amount;
                reqPool.push_back(rr);
            }

            r.chainStart = static_cast<uint32_t>(chainBase + chainPool.size());
            r.chainCount = static_cast<uint32_t>(t.chain.size());
            for (const data::ChainStep &cs : t.chain)
            {
                format::ChainStepRecord cr{};
                cr.kind = static_cast<uint8_t>(cs.kind);
                cr.a = cs.a;
                cr.b = cs.b;
                cr.c = cs.c;
                cr.d = cs.d;
                cr.e = cs.e;
                cr.f = cs.f;
                cr.g = cs.g;
                cr.h = cs.h;
                cr.i = cs.i;
                chainPool.push_back(cr);
            }
            return r;
        }
    }

    std::size_t loadGlobalTeleportsInto(format::ArtifactReader &reader,
                                        const std::string &directory,
                                        std::vector<data::ExcludedRow> *outExcluded,
                                        std::vector<std::string> *outNames,
                                        std::vector<std::string> *outMissingFiles)
    {
        // ExcludeRow: on a user's machine a row with an unparseable gate is
        // left out (never planned) and named on stderr, rather than failing the
        // load. Both hosts treat a failed load as "no teleports at all", so one
        // bad row would otherwise cost every user every teleport. wwbuild and
        // the wwcli suites load the same files under Throw.
        const data::LoadedDatasets loaded =
            data::loadGlobalTeleports(directory, data::RowFaultPolicy::ExcludeRow);

        // Drop any previously appended set first so a reload is idempotent, then
        // build records whose pool offsets are relative to the (now baked-only)
        // pool sizes.
        reader.truncateToBaked();
        const std::size_t reqBase = reader.requirements().size();
        const std::size_t chainBase = reader.chainSteps().size();

        // Snap dests to standable tiles (matches the bake). WorldView reads the
        // baked collision grids — appending transitions later does not affect it.
        WorldView view(reader);

        std::vector<format::TransitionRecord> txRecords;
        std::vector<format::RequirementRecord> reqPool;
        std::vector<format::ChainStepRecord> chainPool;
        std::vector<int8_t> membersOverrides;
        std::vector<std::string> names;
        txRecords.reserve(loaded.model.transitions.size());
        membersOverrides.reserve(loaded.model.transitions.size());
        names.reserve(loaded.model.transitions.size());
        for (const data::Transition &source : loaded.model.transitions)
        {
            data::Transition t = source;
            snapDestToStandable(view, t.destX, t.destY, static_cast<int32_t>(t.destPlane));
            txRecords.push_back(encode(t, reqBase, chainBase, reqPool, chainPool));
            membersOverrides.push_back(t.membersOverride);
            names.push_back(t.label);
        }

        reader.appendTransitions(txRecords, reqPool, chainPool, membersOverrides);
        // Only once the load has succeeded: a throw above leaves the caller's
        // lists as they were rather than describing rows of a load that failed.
        if (outExcluded != nullptr)
        {
            *outExcluded = loaded.excludedRows;
        }
        if (outNames != nullptr)
        {
            *outNames = std::move(names);
        }
        if (outMissingFiles != nullptr)
        {
            *outMissingFiles = loaded.missingFiles;
        }
        return txRecords.size();
    }

    std::string describeExcludedRows(const std::vector<data::ExcludedRow> &rows)
    {
        if (rows.empty())
        {
            return {};
        }
        std::string text = std::to_string(rows.size()) + " teleport row(s) excluded: ";
        const std::size_t described =
            rows.size() < kMaxDescribedExcludedRows ? rows.size() : kMaxDescribedExcludedRows;
        for (std::size_t i = 0; i < described; ++i)
        {
            const data::ExcludedRow &row = rows[i];
            text += (i == 0 ? "" : "; ") + row.file + " " + row.row + ": " + row.reason;
        }
        if (described < rows.size())
        {
            text += "; ... and " + std::to_string(rows.size() - described) + " more";
        }
        return text;
    }

    std::string describeMissingFiles(const std::vector<std::string> &files)
    {
        if (files.empty())
        {
            return {};
        }
        std::string text = std::to_string(files.size()) + " teleport file(s) could not be opened: ";
        for (std::size_t i = 0; i < files.size(); ++i)
        {
            text += (i == 0 ? "" : ", ") + files[i];
        }
        return text;
    }
}
