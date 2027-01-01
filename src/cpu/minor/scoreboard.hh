/*
 * Copyright (c) 2013-2014, 2016-2017 ARM Limited
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

/**
 * @file
 *
 *  A simple instruction scoreboard for tracking dependencies in Execute.
 */

#ifndef __CPU_MINOR_SCOREBOARD_HH__
#define __CPU_MINOR_SCOREBOARD_HH__

#include <vector>

#include "base/named.hh"
#include "base/types.hh"
#include "cpu/minor/cpu.hh"
#include "cpu/minor/dyn_inst.hh"
#include "cpu/minor/trace.hh"
#include "cpu/reg_class.hh"

namespace gem5
{

namespace minor
{

/** A scoreboard of register dependencies including, for each register:
 *  The number of in-flight instructions which will generate a result for
 *  this register */
class Scoreboard : public Named
{
  public:
    const BaseISA::RegClasses regClasses;

    const unsigned intRegOffset;
    const unsigned floatRegOffset;
    const unsigned ccRegOffset;
    const unsigned vecRegOffset;
    const unsigned vecRegElemOffset;
    const unsigned vecPredRegOffset;
    const unsigned matRegOffset;

    /** The number of registers in the Scoreboard.  These
     *  are just the integer, CC and float registers packed
     *  together with integer regs in the range [0,NumIntRegs-1],
     *  CC regs in the range [NumIntRegs, NumIntRegs+NumCCRegs-1]
     *  and float regs in the range
     *  [NumIntRegs+NumCCRegs, NumFloatRegs+NumIntRegs+NumCCRegs-1] */
    const unsigned numRegs;

    /** Type to use when indexing numResults */
    typedef unsigned short int Index;

    /** Count of the number of in-flight instructions that
     *  have results for each register */
    std::vector<Index> numResults;

    /** Count of the number of results which can't be predicted */
    std::vector<Index> numUnpredictableResults;

    /** Index of the FU generating this result */
    std::vector<int> fuIndices;
    static constexpr int invalidFUIndex = -1;

    /** The estimated cycle number that the result will be presented.
     *  This can be offset from to allow forwarding to be simulated as
     *  long as instruction completion is *strictly* in order with
     *  respect to instructions with unpredictable result timing */
    std::vector<Cycles> returnCycle;

    /** The execute sequence number of the most recent inst to generate this
     *  register value */
    std::vector<InstSeqNum> writingInst;

  public:
    /** Keep a register's returnCycle when its last writer commits.
     *  Normally an instruction commits no earlier than the cycle its
     *  results were promised for, so clearing is harmless; under
     *  Execute's executeMemRefAddressLat a memory reference may commit
     *  before its fixed result latency has elapsed, and a consumer must
     *  still wait for it.  A returnCycle in the past constrains nothing. */
    bool keepReturnCycle = false;

    Scoreboard(const std::string &name,
            const BaseISA::RegClasses& reg_classes) :
        Named(name),
        regClasses(reg_classes),
        intRegOffset(0),
        floatRegOffset(intRegOffset + reg_classes.at(IntRegClass)->numRegs()),
        ccRegOffset(floatRegOffset + reg_classes.at(FloatRegClass)->numRegs()),
        vecRegOffset(ccRegOffset + reg_classes.at(CCRegClass)->numRegs()),
        vecRegElemOffset(vecRegOffset + reg_classes.at(VecRegClass)->numRegs()),
        vecPredRegOffset(vecRegElemOffset +
                reg_classes.at(VecElemClass)->numRegs()),
        matRegOffset(vecPredRegOffset +
                reg_classes.at(VecPredRegClass)->numRegs()),
        numRegs(matRegOffset + reg_classes.at(MatRegClass)->numRegs()),
        numResults(numRegs, 0),
        numUnpredictableResults(numRegs, 0),
        fuIndices(numRegs, invalidFUIndex),
        returnCycle(numRegs, Cycles(0)),
        writingInst(numRegs, 0)
    { }

  public:
    /** Sets scoreboard_index to the index into numResults of the
     *  given register index.  Returns true if the given register
     *  is in the scoreboard and false if it isn't */
    bool findIndex(const RegId& reg, Index &scoreboard_index);

    /** Mark up an instruction's effects by incrementing
     *  numResults counts.  If mark_unpredictable is true, the inst's
     *  destination registers are marked as being unpredictable without
     *  an estimated retire time */
    /** Mark this instruction's destinations busy until retire_time, or
     *  until retire_time minus that destination's entry in
     *  dest_relative_latencies where the ISA supplies one (see
     *  StaticInst::destRegsRelativeLats): an instruction that writes several
     *  results need not write them all at once. */
    void markupInstDests(MinorDynInstPtr inst, Cycles retire_time,
        ThreadContext *thread_context, bool mark_unpredictable,
        const std::vector<Cycles> *dest_relative_latencies = nullptr);

    /** Clear down the dependencies for this instruction.  clear_unpredictable
     *  must match mark_unpredictable for the same inst. */
    void clearInstDests(MinorDynInstPtr inst, bool clear_unpredictable);

    /** Make inst's destinations unpredictable after the fact: no consumer may
     *  issue until they are written, whatever cycle markupInstDests promised.
     *  For a memory reference retired ahead of its response
     *  (executeMaxRetiredMemRefs) under a FIXED assumed latency, whose
     *  promise has turned out to be optimistic.  Balanced by the
     *  clear_unpredictable arm of clearInstDests. */
    void markUnpredictableDests(MinorDynInstPtr inst);

    /** Does inst read any register that writer is going to write?  Asked
     *  before retiring writer ahead of its response: an instruction that has
     *  ALREADY issued is past the scoreboard, so making the destination
     *  unpredictable would not hold it. */
    bool instReadsDestsOf(MinorDynInstPtr inst, MinorDynInstPtr writer,
        ThreadContext *thread_context);

    /** Does inst WRITE a register that a retired memory reference has still
     *  to write?  canInstIssue examines sources only -- correct for an
     *  in-order machine, where writes land in commit order, and exactly what
     *  retiring a load ahead of its response breaks: the load's write arrives
     *  AFTER a younger one and clobbers it.  This is that missing
     *  write-after-write interlock, asked only when executeMaxRetiredMemRefs
     *  is on, so a configuration without retirement keeps in-order writes and
     *  needs no WAW check at all. */
    bool destsAwaitUnpredictableWrite(MinorDynInstPtr inst,
        ThreadContext *thread_context);

    /** Do inst and writer have a destination in common?  Asked before
     *  retiring writer ahead of its response: an instruction that has already
     *  issued will commit and write before the response lands, and the
     *  retired load's own write would then clobber it.  The issue-stage
     *  interlock stops younger writers from starting; this covers one already
     *  under way. */
    bool instWritesDestsOf(MinorDynInstPtr inst, MinorDynInstPtr writer,
        ThreadContext *thread_context);

    /** Returns the exec sequence number of the most recent inst on
     *  which the given inst depends.  Useful for determining which
     *  inst must actually be committed before a dependent inst
     *  can call initiateAcc */
    InstSeqNum execSeqNumToWaitFor(MinorDynInstPtr inst,
        ThreadContext *thread_context);

    /** Can this instruction be issued.  Are any of its source registers
     *  due to be written by other marked-up instructions in flight */
    bool canInstIssue(MinorDynInstPtr inst,
        const std::vector<Cycles> *src_reg_relative_latencies,
        const std::vector<bool> *cant_forward_from_fu_indices,
        Cycles now, ThreadContext *thread_context);

    /** MinorTraceIF interface */
    void minorTrace() const;
};

} // namespace minor
} // namespace gem5

#endif /* __CPU_MINOR_SCOREBOARD_HH__ */
