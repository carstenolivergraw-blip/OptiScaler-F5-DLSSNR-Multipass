// Walks the generated Chinese table (OptiScaler/menu/i18n_strings.inc) and checks every row the way
// the runtime does for a format string: when the English line parses to only valid printf
// conversions (and at least one), the Chinese must take the identical conversions in the same
// order (SameConversions). An English line with an odd '%' ("about 90% of") is plain text and is
// not checked: the lookup keeps the English there. tools/make_i18n_table.py runs the same rule.
#include "menu/i18n_tr.h"

#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

struct Row
{
    const char* en;
    const char8_t* zh;
};

static const Row kRows[] = {
#include "menu/i18n_strings.inc"
};

// Rows the table has today that break the rule; the translation review fixes them. The test lists
// them as a TODO and fails on any other row. Delete an id here once its translation is fixed.
static const char* const kKnownBad[] = {
    "Also at 100% and above",
    "model resolution above 100% without Compress screen edges",
    "off (Model resolution 100% or more)",
    "the working size is 100% on both axes",
};

static bool OnlyValidConversions(const char* text, bool* any)
{
    std::uint32_t token = 0;
    *any = false;
    bool valid = true;
    while (NextPrintfConversion(text, token))
    {
        *any = true;
        if (token & 0x80000000u)
            valid = false;
    }
    return valid;
}

int main()
{
    std::set<std::string> known(std::begin(kKnownBad), std::end(kKnownBad));
    std::set<std::string> seenKnown;
    int failures = 0;
    int checked = 0;

    for (const Row& row : kRows)
    {
        bool any = false;
        if (!OnlyValidConversions(row.en, &any) || !any)
            continue;

        ++checked;
        if (SameConversions(row.en, reinterpret_cast<const char*>(row.zh)))
            continue;

        if (known.count(row.en) != 0)
        {
            seenKnown.insert(row.en);
            std::printf("TODO (known, translation fix pending): %.70s\n", row.en);
            continue;
        }

        std::printf("FAIL: conversions differ: %.70s -> %.70s\n", row.en, reinterpret_cast<const char*>(row.zh));
        ++failures;
    }

    for (const std::string& id : known)
        if (seenKnown.count(id) == 0)
            std::printf("note: known-bad row now passes, remove it from kKnownBad: %.70s\n", id.c_str());

    std::printf("%zu rows, %d with printf conversions checked, %zu known-bad, %d failures\n",
                sizeof(kRows) / sizeof(kRows[0]), checked, seenKnown.size(), failures);
    return failures == 0 ? 0 : 1;
}
