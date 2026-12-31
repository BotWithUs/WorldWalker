#include "cli/ArtifactInfoTests.h"

#include "c_api/worldwalker_c.h"
#include "format/Artifact.h"

#include <windows.h>
#include <psapi.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
    using ww::format::ArtifactHeader;
    using ww::format::ProvenanceSectionHeader;
    using ww::format::SectionEntry;

    constexpr const char *kFingerprintPrefix = "ww_artifact_collision_fingerprint: ";
    constexpr const char *kOpenPrefix = "ww_artifact_open: ";

    // Seeded into the output before every call, so "zeroed on error" and
    // "written on success" are both visible.
    constexpr uint64_t kUntouched = 0xA5A5A5A5A5A5A5A5ull;

    struct Tally
    {
        int checks{};
        int failures{};
    };

    void expect(Tally &tally, bool isOk, const std::string &what)
    {
        ++tally.checks;
        if (!isOk)
        {
            ++tally.failures;
            std::printf("artifactinfo: FAIL %s\n", what.c_str());
        }
    }

    // The message must come from the named function and give the named reason. A
    // refusal for some other reason would otherwise pass as the one under test.
    void expectError(Tally &tally, const std::string &name, std::string_view prefix,
                     std::string_view reason)
    {
        const std::string message = ww_last_error();
        expect(tally, message.starts_with(prefix) && message.find(reason) != std::string::npos,
               name + ": ww_last_error is \"" + message + "\", expected the reason \""
                   + std::string(reason) + "\"");
    }

    // ---- Synthetic artifacts --------------------------------------------------

    // One artifact holding only a provenance section. Tests corrupt the fields
    // before render() writes them out.
    struct Image
    {
        ArtifactHeader header{};
        SectionEntry entry{};
        ProvenanceSectionHeader provenance{};
        std::string json;
    };

    constexpr uint64_t kProvenanceOffset = sizeof(ArtifactHeader) + sizeof(SectionEntry);

    Image makeImage(std::string json)
    {
        Image image;
        image.header.magic = ww::format::kArtifactMagic;
        image.header.formatVersion = ww::format::kArtifactFormatVersion;
        image.header.sectionCount = 1;
        image.entry.id = static_cast<uint32_t>(ww::format::SectionId::Provenance);
        image.entry.offset = kProvenanceOffset;
        image.entry.length = sizeof(ProvenanceSectionHeader) + json.size();
        image.provenance.schema = ww::format::kProvenanceSchema;
        image.provenance.jsonLength = static_cast<uint32_t>(json.size());
        image.json = std::move(json);
        return image;
    }

    template <typename T>
    void appendPod(std::string &ioBytes, const T &value)
    {
        static_assert(std::is_trivially_copyable_v<T>, "appendPod requires a trivially copyable type");
        ioBytes.append(reinterpret_cast<const char *>(&value), sizeof(T));
    }

    std::string render(const Image &image)
    {
        std::string bytes;
        appendPod(bytes, image.header);
        appendPod(bytes, image.entry);
        appendPod(bytes, image.provenance);
        bytes += image.json;
        return bytes;
    }

    // A directory of this run's own, removed with everything in it.
    class TempDir
    {
    public:
        TempDir()
        {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            for (int attempt = 0; attempt < 16; ++attempt)
            {
                root = std::filesystem::temp_directory_path()
                     / ("wwcli-artifactinfo-" + std::to_string(stamp) + "-" + std::to_string(attempt));
                // False when the directory already exists: another run owns it.
                if (std::filesystem::create_directory(root))
                {
                    return;
                }
            }
            throw std::runtime_error("cannot create a temporary directory");
        }

        ~TempDir()
        {
            std::error_code ignored;
            std::filesystem::remove_all(root, ignored);
        }

        TempDir(const TempDir &) = delete;
        TempDir &operator=(const TempDir &) = delete;

        std::string write(const std::string &bytes) const
        {
            const std::filesystem::path path = root / "case.wwa";
            std::ofstream stream(path, std::ios::binary | std::ios::trunc);
            stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            stream.close();
            if (!stream)
            {
                throw std::runtime_error("cannot write a test artifact");
            }
            return path.string();
        }

    private:
        std::filesystem::path root;
    };

    // ---- Fingerprint ----------------------------------------------------------

    struct FingerprintCase
    {
        const char *name;
        Image image;
        ww_result expected;
        uint64_t value;       // on WW_OK
        const char *reason;   // otherwise: what ww_last_error must mention
    };

    std::string documentWith(const std::string &field)
    {
        return R"({"schema":1,"collisionFingerprint":)" + field + R"(,"counts":{"squares":1}})";
    }

    FingerprintCase readable(const char *name, std::string json, uint64_t value)
    {
        return {name, makeImage(std::move(json)), WW_OK, value, ""};
    }

    FingerprintCase unavailable(const char *name, std::string json, const char *reason)
    {
        return {name, makeImage(std::move(json)), WW_ERR_NOT_FOUND, 0, reason};
    }

    std::string nested(const char *open, const char *close, std::size_t depth)
    {
        std::string text;
        for (std::size_t i = 0; i < depth; ++i)
        {
            text += open;
        }
        text += "0";
        for (std::size_t i = 0; i < depth; ++i)
        {
            text += close;
        }
        return text;
    }

    std::vector<FingerprintCase> readableCases()
    {
        // Deep enough that one stack frame per level would overflow the stack.
        constexpr std::size_t kDepth = 200000;
        const std::string deepArray = nested("[", "]", kDepth);
        const std::string deepObject = nested(R"({"a":)", "}", kDepth);
        const std::string tail = R"(,"collisionFingerprint":"0x0000000000000007"})";
        return {
            readable("good value", documentWith(R"("0x0123456789ABCDEF")"), 0x0123456789ABCDEFull),
            readable("stored zero", documentWith(R"("0x0000000000000000")"), 0),
            readable("high bit set", documentWith(R"("0x8000000000000001")"), 0x8000000000000001ull),
            readable("all bits set", documentWith(R"("0xFFFFFFFFFFFFFFFF")"),
                     std::numeric_limits<uint64_t>::max()),
            readable("deeply nested arrays", R"({"a":)" + deepArray + tail, 7),
            readable("deeply nested objects", R"({"a":)" + deepObject + tail, 7),
            readable("lower-case digits", documentWith(R"("0x0123456789abcdef")"),
                     0x0123456789ABCDEFull),
            readable("nested key after the field",
                     R"({"collisionFingerprint":"0x0000000000000007",)"
                     R"("a":{"collisionFingerprint":"0x0000000000000008"},)"
                     R"("b":[{"collisionFingerprint":"0x0000000000000009"}]})", 7),
            readable("duplicate, both good",
                     R"({"collisionFingerprint":"0x0000000000000007",)"
                     R"("collisionFingerprint":"0x0000000000000008"})", 8),
            readable("duplicate, good one last",
                     R"({"collisionFingerprint":null,"collisionFingerprint":"0x0000000000000007"})", 7),
        };
    }

    std::vector<FingerprintCase> badDocumentCases()
    {
        const std::string good = documentWith(R"("0x0123456789ABCDEF")");
        const char *notJson = "not valid JSON";
        const char *nul = "NUL byte";

        FingerprintCase noSection = unavailable("no provenance section", "", "no provenance record");
        noSection.image.header.sectionCount = 0;
        FingerprintCase newerSchema = unavailable("newer schema", good, "schema");
        newerSchema.image.provenance.schema = ww::format::kProvenanceSchema + 1;
        FingerprintCase zeroSchema = unavailable("schema 0", good, "schema");
        zeroSchema.image.provenance.schema = 0;

        std::string nulInValue = good;
        nulInValue[good.find("0x") + 4] = '\0';
        return {
            noSection,
            newerSchema,
            zeroSchema,
            unavailable("empty document", "", notJson),
            unavailable("truncated JSON", good.substr(0, good.size() - 1), notJson),
            unavailable("invalid JSON", "{collisionFingerprint}", notJson),
            unavailable("text after the document", good + "x", notJson),
            unavailable("unclosed deep nesting", std::string(200000, '['), notJson),
            unavailable("JSON array", "[" + good + "]", "not a JSON object"),
            unavailable("JSON string", R"("0x0123456789ABCDEF")", "not a JSON object"),
            unavailable("NUL inside the value", nulInValue, nul),
            unavailable("NUL after the document", good + std::string(1, '\0') + "garbage", nul),
        };
    }

    std::vector<FingerprintCase> badFieldCases()
    {
        const char *noString = "no collisionFingerprint string";
        const char *notHex = "16 hex digits";
        return {
            unavailable("missing field", R"({"schema":1})", noString),
            unavailable("null field", documentWith("null"), noString),
            unavailable("numeric field", documentWith("81985529216486895"), noString),
            unavailable("nested in an object",
                        R"({"a":{"collisionFingerprint":"0x0000000000000007"}})", noString),
            unavailable("nested in an array",
                        R"({"a":[{"collisionFingerprint":"0x0000000000000007"}]})", noString),
            unavailable("array holding a good value", documentWith(R"(["0x0000000000000007"])"),
                        noString),
            unavailable("object holding the field",
                        documentWith(R"({"collisionFingerprint":"0x0000000000000007"})"), noString),
            unavailable("duplicate, null last",
                        R"({"collisionFingerprint":"0x0000000000000007","collisionFingerprint":null})",
                        noString),
            unavailable("duplicate, malformed last",
                        R"({"collisionFingerprint":"0x0000000000000007","collisionFingerprint":"7"})",
                        notHex),
            unavailable("empty string", documentWith(R"("")"), notHex),
            unavailable("too short", documentWith(R"("0x0123456789ABCDE")"), notHex),
            unavailable("too long", documentWith(R"("0x0123456789ABCDEF0")"), notHex),
            unavailable("no prefix", documentWith(R"("0123456789ABCDEF")"), notHex),
            unavailable("no prefix, right length", documentWith(R"("000123456789ABCDEF")"), notHex),
            unavailable("first digit not hex", documentWith(R"("0xG123456789ABCDEF")"), notHex),
            unavailable("last digit not hex", documentWith(R"("0x0123456789ABCDEG")"), notHex),
            unavailable("sign in the digits", documentWith(R"("0x-123456789ABCDEF")"), notHex),
            unavailable("space in the digits", documentWith(R"("0x 123456789ABCDEF")"), notHex),
            unavailable("escaped NUL after the value",
                        documentWith(R"("0x0123456789ABCDEF\u0000")"), notHex),
        };
    }

    void checkFingerprint(const TempDir &dir, const FingerprintCase &test, Tally &tally)
    {
        const std::string name = test.name;
        ww_artifact *artifact = ww_artifact_open(dir.write(render(test.image)).c_str());
        // A provenance record this library cannot read never stops an open.
        expect(tally, artifact != nullptr, name + ": did not open: " + ww_last_error());
        if (artifact == nullptr)
        {
            return;
        }
        expect(tally, ww_artifact_format_version(artifact) == ww::format::kArtifactFormatVersion,
               name + ": wrong format version");

        // Leave another function's error on the thread, so a call that failed
        // to set its own is caught.
        static_cast<void>(ww_artifact_open(nullptr));
        uint64_t value = kUntouched;
        const ww_result result = ww_artifact_collision_fingerprint(artifact, &value);
        expect(tally, result == test.expected,
               name + ": returned " + std::to_string(result) + ", expected "
                   + std::to_string(test.expected));
        expect(tally, value == test.value,
               name + ": value is " + std::to_string(value) + ", expected "
                   + std::to_string(test.value));
        if (test.expected != WW_OK)
        {
            expectError(tally, name, kFingerprintPrefix, test.reason);
        }
        ww_artifact_close(artifact);
    }

    // ---- Memory ---------------------------------------------------------------

    PROCESS_MEMORY_COUNTERS processMemory()
    {
        PROCESS_MEMORY_COUNTERS counters{};
        counters.cb = sizeof(counters);
        if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        {
            throw std::runtime_error("cannot read this process's memory use");
        }
        return counters;
    }

    // Reading the one field must not cost a multiple of whatever else is in the
    // record. A json tree of this one takes over ten times its size.
    //
    // The peak is the process's highest ever, so an earlier, higher one can only
    // fail this check, never pass it. Runs first for that reason.
    void checkMemory(const TempDir &dir, Tally &tally)
    {
        constexpr std::size_t kArrays = 1000000;
        constexpr std::size_t kMaxMultiple = 4;
        std::string json = R"({"a":[[])";
        json.reserve(kArrays * 3 + 128);
        for (std::size_t i = 1; i < kArrays; ++i)
        {
            json += ",[]";
        }
        json += R"(],"collisionFingerprint":"0x0000000000000007"})";
        const std::size_t recordSize = json.size();

        ww_artifact *artifact = ww_artifact_open(dir.write(render(makeImage(std::move(json)))).c_str());
        expect(tally, artifact != nullptr, std::string("large record: did not open: ") + ww_last_error());
        const std::size_t before = processMemory().PagefileUsage;
        uint64_t value = kUntouched;
        const ww_result result = ww_artifact_collision_fingerprint(artifact, &value);
        const std::size_t growth = processMemory().PeakPagefileUsage - before;
        ww_artifact_close(artifact);

        expect(tally, result == WW_OK && value == 7, "large record: the field was not read");
        std::printf("artifactinfo: %zu KB record, peak commit at most %zu KB above the start\n",
                    recordSize / 1024, growth / 1024);
        expect(tally, growth <= recordSize * kMaxMultiple,
               "large record: peak commit grew by more than " + std::to_string(kMaxMultiple)
                   + " times the record");
    }

    // ---- Arguments ------------------------------------------------------------

    void checkArguments(const TempDir &dir, Tally &tally)
    {
        expect(tally, ww_artifact_format_version(nullptr) == 0, "format version of NULL is not 0");

        uint64_t value = kUntouched;
        static_cast<void>(ww_artifact_open(nullptr));
        expect(tally, ww_artifact_collision_fingerprint(nullptr, &value) == WW_ERR_INVALID,
               "NULL artifact: not WW_ERR_INVALID");
        expect(tally, value == 0, "NULL artifact: the output was not zeroed");
        expectError(tally, "NULL artifact", kFingerprintPrefix, "artifact is null");

        const Image image = makeImage(documentWith(R"("0x0123456789ABCDEF")"));
        ww_artifact *artifact = ww_artifact_open(dir.write(render(image)).c_str());
        expect(tally, artifact != nullptr, "arguments: the test artifact did not open");
        static_cast<void>(ww_artifact_open(nullptr));
        expect(tally, ww_artifact_collision_fingerprint(artifact, nullptr) == WW_ERR_INVALID,
               "NULL output: not WW_ERR_INVALID");
        expectError(tally, "NULL output", kFingerprintPrefix, "outFingerprint is null");
        ww_artifact_close(artifact);
    }

    // ---- Open -----------------------------------------------------------------

    struct OpenCase
    {
        const char *name;
        std::string bytes;
        const char *reason;
    };

    // A good artifact with one thing wrong with it.
    std::string corrupted(const std::function<void(Image &)> &corrupt)
    {
        Image image = makeImage(documentWith(R"("0x0123456789ABCDEF")"));
        corrupt(image);
        return render(image);
    }

    std::vector<OpenCase> badHeaderCases()
    {
        const std::string good = corrupted([](Image &) {});
        return {
            {"empty file", "", "header out of bounds"},
            {"short header", good.substr(0, sizeof(ArtifactHeader) - 1), "header out of bounds"},
            {"bad magic", corrupted([](Image &i) { i.header.magic ^= 1u; }), "bad magic"},
            {"newer format version", corrupted([](Image &i) { ++i.header.formatVersion; }),
             "format version"},
            {"older format version", corrupted([](Image &i) { --i.header.formatVersion; }),
             "format version"},
            {"directory cut short", good.substr(0, kProvenanceOffset - 1),
             "section directory out of bounds"},
            {"section count too large",
             corrupted([](Image &i) { i.header.sectionCount = std::numeric_limits<uint32_t>::max(); }),
             "section directory out of bounds"},
        };
    }

    std::vector<OpenCase> badSectionCases()
    {
        constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
        const char *payload = "section payload out of bounds";
        return {
            {"section offset past the end",
             corrupted([](Image &i) { i.entry.offset = render(i).size() + 1; i.entry.length = 0; }),
             payload},
            {"section length past the end", corrupted([](Image &i) { ++i.entry.length; }), payload},
            // offset + length wraps round to a small number.
            {"section range overflows", corrupted([](Image &i) { i.entry.length = kMax; }), payload},
            {"section offset overflows", corrupted([](Image &i) { i.entry.offset = kMax; }), payload},
            {"no room for the provenance header",
             corrupted([](Image &i) { i.entry.offset = render(i).size() - 4; i.entry.length = 4; }),
             "provenance header out of bounds"},
            {"provenance length one past the end",
             corrupted([](Image &i) { ++i.provenance.jsonLength; }),
             "provenance body out of bounds"},
            {"provenance length at its maximum",
             corrupted([](Image &i)
                       { i.provenance.jsonLength = std::numeric_limits<uint32_t>::max(); }),
             "provenance body out of bounds"},
        };
    }

    void checkRefused(const TempDir &dir, const OpenCase &test, Tally &tally)
    {
        const std::string path = dir.write(test.bytes);
        static_cast<void>(ww_artifact_collision_fingerprint(nullptr, nullptr));
        ww_artifact *artifact = ww_artifact_open(path.c_str());
        expect(tally, artifact == nullptr, std::string(test.name) + ": opened");
        expectError(tally, test.name, kOpenPrefix, test.reason);
        ww_artifact_close(artifact);
    }

    // ---- Layers ---------------------------------------------------------------

    int report(const char *layer, const Tally &tally)
    {
        std::printf("artifactinfo: %s %s (%d checks, %d failed)\n", layer,
                    tally.failures == 0 ? "PASS" : "FAIL", tally.checks, tally.failures);
        return tally.failures;
    }

    int runSyntheticLayers()
    {
        const TempDir dir;

        Tally memory;
        checkMemory(dir, memory);

        Tally fingerprint;
        for (const auto &cases : {readableCases(), badDocumentCases(), badFieldCases()})
        {
            for (const FingerprintCase &test : cases)
            {
                checkFingerprint(dir, test, fingerprint);
            }
        }

        Tally arguments;
        checkArguments(dir, arguments);

        Tally open;
        for (const auto &cases : {badHeaderCases(), badSectionCases()})
        {
            for (const OpenCase &test : cases)
            {
                checkRefused(dir, test, open);
            }
        }
        return report("memory", memory) + report("fingerprint", fingerprint)
             + report("arguments", arguments) + report("open", open);
    }

    int describeArtifact(const char *path)
    {
        ww_artifact *artifact = ww_artifact_open(path);
        if (artifact == nullptr)
        {
            std::printf("artifactinfo: FAIL %s: %s\n", path, ww_last_error());
            return 1;
        }
        std::printf("artifactinfo: %s\n  formatVersion=%u\n", path,
                    ww_artifact_format_version(artifact));
        uint64_t value = 0;
        const bool isAvailable = ww_artifact_collision_fingerprint(artifact, &value) == WW_OK;
        if (isAvailable)
        {
            std::printf("  collisionFingerprint=0x%016llX\n", static_cast<unsigned long long>(value));
        }
        else
        {
            std::printf("artifactinfo: FAIL %s\n", ww_last_error());
        }
        ww_artifact_close(artifact);
        return isAvailable ? 0 : 1;
    }
}

int runArtifactInfoTests(const char *artifactPath)
{
    int failures = 0;
    try
    {
        failures += runSyntheticLayers();
    }
    catch (const std::exception &e)
    {
        std::printf("artifactinfo: FAIL unexpected exception: %s\n", e.what());
        ++failures;
    }
    if (artifactPath != nullptr)
    {
        failures += describeArtifact(artifactPath);
    }
    std::printf("artifactinfo: %s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
