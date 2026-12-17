#ifndef WORLDWALKER_CLI_HARNESSFAILURES_H
#define WORLDWALKER_CLI_HARNESSFAILURES_H

#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

// Names the checks behind the `wwcli <artifact.wwa>` report's failure count.
//
// The count alone said that something failed but not what, and most report
// lines print the measured values without the threshold the check holds them
// to, so a failure could not be found by reading the report. Every section and
// every executor test now passes its failure count through record(), which
// prints one greppable line per failing check and remembers the name for the
// summary. The detail (measured against expected) is in the section's own
// report lines printed just above the FAIL line.
namespace ww::cli
{
    class HarnessFailures
    {
    public:
        // Passes `failed` through unchanged so call sites stay `failures += ...`.
        std::size_t record(std::string_view name, std::size_t failed)
        {
            if (failed > 0)
            {
                std::printf("harness FAIL %.*s: %zu sub-check(s) failed (detail in the lines above)\n",
                            static_cast<int>(name.size()), name.data(), failed);
                names.emplace_back(name);
            }
            return failed;
        }

        // One line naming every failed check, or nothing when all passed.
        void printSummary() const
        {
            if (names.empty())
            {
                return;
            }
            std::printf("harness: failed checks:");
            for (const std::string &name : names)
            {
                std::printf(" %s", name.c_str());
            }
            std::printf("\n");
        }

    private:
        std::vector<std::string> names;
    };
}

#endif  // WORLDWALKER_CLI_HARNESSFAILURES_H
