/*
 * LVX ISA support for gem5 — the bundling rule, applied by the ISS.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * THE RULE IS ONE SENTENCE: for every resource, the sum of what a bundle's
 * instructions reserve must be at most its availability.  gas applies it
 * (lvx_check_resource_usage) and both compilers' bundlers apply their own
 * copies.  The ISS applied NONE of it until now -- it checked only that a
 * bundle fitted its syllable buffer, so over-subscription decoded and ran.
 *
 * Shown rather than argued, 2026-12-21: a spliced bundle of four main syllables
 * and EIGHT IMMX -- structurally well formed, extensions contiguous per
 * ADR 0009, twice over the IMMX availability of six -- linked and ran to exit 0
 * on a freshly built lvx_2 ISS.
 *
 * WHY THE ISS IS WORTH HAVING AS THE THIRD OPINION.  gas is not on every path:
 * lvx-gcc bundles from scheduling.md and lvx-llvm from LVXBundler.cpp's
 * counting model, and nothing cross-checks those two against the description on
 * real code.  A bundle both compiler tables accept and the hardware would not is
 * invisible to every other tool in the tree.  The ISS is the only one of the
 * three that reads the description itself.
 *
 * WHERE IT COSTS NOTHING.  This runs from the LvxStaticInst constructor, which
 * is the decode-cache MISS path (GenericISA::BasicDecodeCache keyed on the
 * bundle's bytes), so a bundle is checked once per distinct encoding and never
 * again -- a hot loop body is checked on its first trip, not its millionth.
 *
 * WARN, DO NOT PANIC, BY DEFAULT.  Over-subscription is not undecodable: the
 * syllables steer, the extensions attribute, and the bundle executes.  What it
 * means is that some bundler produced something the hardware would not accept,
 * which is a bug worth reporting and not a reason to abandon a simulation --
 * unlike MaxBundleSyllables overflow, where the fetched words are not a bundle
 * at all and nothing sensible can follow.  Set LVX_STRICT_BUNDLES=1 to make it
 * fatal; the gates do, so a regression fails a test rather than printing into a
 * log nobody reads.
 */
#ifndef __ARCH_LVX_BUNDLE_RESOURCES_HH__
#define __ARCH_LVX_BUNDLE_RESOURCES_HH__

#include <cstdlib>
#include <cstring>
#include <string>

#include "arch/lvx/generated/lvx_enums.h"
#include "arch/lvx/generated/lvx_reservations.h"
#include "arch/lvx/operands.hh"
#include "arch/lvx/static_inst.hh"
#include "base/logging.hh"

namespace gem5
{
namespace LvxISA
{

// Opcode -> its Scheduling, read straight out of Opcode.def's SCHEDULING
// field.  That field has been in the table all along and both existing X-macro
// expansions discard it; with the generated enum it is a table index, so there
// is no second opcode->class map to keep in step.  Token-pasting is what does
// the lookup, which is why the generated enum keeps Opcode.def's own spelling
// (LVX_SCHED_lvx_2_ALU_LITE_X) rather than a stripped one.
//
// A SCHEDULING IS NOT A RESERVATION, which is the trap here: a Scheduling pairs
// a Bundling class with a Reservation and the names differ --
// Scheduling-lvx_2-BCU0_BRRP2 resolves to Reservation-lvx_2-BCU_BRRP2.  The
// generator resolves that indirection, so this table is already in terms of
// resources; indexing a reservation table with a scheduling name would be
// silently wrong wherever the two names happened to coincide.
extern "C" {
// Defined in operands.c, which is compiled as C because Opcode.def's rows are
// sparse designated initializers -- legal in C, rejected by C++.
extern const unsigned char lvx_opcode_scheduling[Opcode__NUM];
}

// Checked once per process, not per bundle: the decode path is hot enough that
// a getenv per miss would be visible in a long run, and the setting cannot
// change under a running simulation.
inline bool
lvxStrictBundles()
{
    static const bool strict = [] {
        const char *e = std::getenv("LVX_STRICT_BUNDLES");
        return e && e[0] && std::strcmp(e, "0") != 0;
    }();
    return strict;
}

// Sum the bundle's reservations and compare each with its availability.
//
// Reports the FIRST resource that is over, not all of them, and names it --
// "IMMX 8 used, 6 available" rather than two integers -- because the first one
// is the one a bundler author has to fix and the rest are usually consequences
// of the same mistake.  The message deliberately echoes gas' wording
// ("resource %s over-used in bundle"), so the same bundle produces
// recognisably the same complaint from either tool.
inline void
lvxCheckBundleResources(const SubInst *subInsts, unsigned numSubInsts)
{
    unsigned used[LVX_RESOURCE__NUM] = {};

    for (unsigned i = 0; i < numSubInsts; ++i) {
        const unsigned opcode = subInsts[i].opcode;
        if (opcode >= Opcode__NUM)
            continue;               // decode already complained; not ours
        const unsigned sched = lvx_opcode_scheduling[opcode];
        if (sched >= LVX_SCHED__NUM)
            continue;
        for (unsigned r = 0; r < LVX_RESOURCE__NUM; ++r)
            used[r] += lvx_scheduling_requires[sched][r];
    }

    for (unsigned r = 0; r < LVX_RESOURCE__NUM; ++r) {
        const unsigned have = lvx_resource_availability[r];
        if (used[r] <= have)
            continue;
        // Which instructions made it up is the next question a bundler author
        // asks, and is the bundle's identity here, so spell them out: the
        // mnemonic and the scheduling class it resolved to, per syllable.  The
        // mnemonic is what makes the line actionable -- there is no PC to
        // report (this runs on the decode-cache miss path, which is
        // address-independent by construction), so the instructions are all
        // there is to name the bundle by.
        std::string classes;
        for (unsigned i = 0; i < numSubInsts; ++i) {
            const unsigned opcode = subInsts[i].opcode;
            if (opcode >= Opcode__NUM)
                continue;
            const unsigned sched = lvx_opcode_scheduling[opcode];
            if (sched >= LVX_SCHED__NUM)
                continue;
            if (!classes.empty())
                classes += ' ';
            const char *mn = lvx_opcode_mnemonic[opcode];
            if (mn) {
                classes += mn;
                classes += ':';
            }
            classes += lvx_scheduling_name[sched];
        }
        if (lvxStrictBundles()) {
            panic("LVX bundle over-uses %s: %u used, %u available [%s]",
                  lvx_resource_name[r], used[r], have, classes);
        } else {
            warn("LVX bundle over-uses %s: %u used, %u available [%s] "
                 "(LVX_STRICT_BUNDLES=1 makes this fatal)",
                 lvx_resource_name[r], used[r], have, classes);
        }
        return;
    }
}

} // namespace LvxISA
} // namespace gem5

#endif // __ARCH_LVX_BUNDLE_RESOURCES_HH__
