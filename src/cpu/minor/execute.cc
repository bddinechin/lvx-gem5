/*
 * Copyright (c) 2013-2014,2018-2020 ARM Limited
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

#include "cpu/minor/execute.hh"

#include <functional>

#include "cpu/minor/cpu.hh"
#include "cpu/minor/exec_context.hh"
#include "cpu/minor/fetch1.hh"
#include "cpu/minor/lsq.hh"
#include "cpu/op_class.hh"
#include "debug/Activity.hh"
#include "debug/Branch.hh"
#include "debug/Drain.hh"
#include "debug/ExecFaulting.hh"
#include "debug/MinorExecute.hh"
#include "debug/MinorInterrupt.hh"
#include "debug/MinorMem.hh"
#include "debug/MinorTrace.hh"
#include "debug/PCEvent.hh"

namespace gem5
{

namespace minor
{

Execute::Execute(const std::string &name_, MinorCPU &cpu_,
                 const BaseMinorCPUParams &params,
                 Latch<ForwardInstData>::Output inp_,
                 Latch<BranchData>::Input out_)
    : Named(name_),
      inp(inp_),
      out(out_),
      cpu(cpu_),
      issueLimit(params.executeIssueLimit),
      memoryIssueLimit(params.executeMemoryIssueLimit),
      commitLimit(params.executeCommitLimit),
      memoryCommitLimit(params.executeMemoryCommitLimit),
      processMoreThanOneInput(params.executeCycleInput),
      fuDescriptions(*params.executeFuncUnits),
      numFuncUnits(fuDescriptions.funcUnits.size()),
      setTraceTimeOnCommit(params.executeSetTraceTimeOnCommit),
      setTraceTimeOnIssue(params.executeSetTraceTimeOnIssue),
      allowEarlyMemIssue(params.executeAllowEarlyMemoryIssue),
      bundleMemIssue(params.executeBundleMemoryIssue),
      maxRetiredMemRefs(params.executeMaxRetiredMemRefs),
      memRefAddressLat(params.executeMemRefAddressLat),
      oneMacroopPerCycle(params.executeOneMacroopPerCycle),
      memRefsAssumeFixedLatency(params.executeMemRefsAssumeFixedLatency),
      noCostFUIndex(fuDescriptions.funcUnits.size() + 1),
      takenBranchBubble(params.takenBranchBubble),
      nonBlockingFuncUnits(params.nonBlockingFuncUnits),
      lsq(name_ + ".lsq", name_ + ".dcache_port", cpu_, *this,
          params.executeMaxAccessesInMemory, params.executeMemoryWidth,
          params.executeLSQRequestsQueueSize,
          params.executeLSQTransfersQueueSize,
          params.executeLSQStoreBufferSize,
          params.executeLSQMaxStoreBufferStoresPerCycle),
      executeInfo(params.numThreads,
                  ExecuteThreadInfo(params.executeCommitLimit)),
      interruptPriority(0),
      issuePriority(0),
      commitPriority(0),
      issueStats(&cpu_)
{
    if (commitLimit < 1) {
        fatal("%s: executeCommitLimit must be >= 1 (%d)\n", name_,
            commitLimit);
    }

    if (issueLimit < 1) {
        fatal("%s: executeCommitLimit must be >= 1 (%d)\n", name_,
            issueLimit);
    }

    fatal_if(memRefAddressLat != Cycles(0) &&
             !(params.nonBlockingFuncUnits &&
               params.executeMemRefsAssumeFixedLatency),
        "%s: executeMemRefAddressLat needs nonBlockingFuncUnits and"
        " executeMemRefsAssumeFixedLatency", name_);

    if (memoryIssueLimit < 1) {
        fatal("%s: executeMemoryIssueLimit must be >= 1 (%d)\n", name_,
            memoryIssueLimit);
    }

    if (memoryCommitLimit > commitLimit) {
        fatal("%s: executeMemoryCommitLimit (%d) must be <="
            " executeCommitLimit (%d)\n",
            name_, memoryCommitLimit, commitLimit);
    }

    if (params.executeInputBufferSize < 1) {
        fatal("%s: executeInputBufferSize must be >= 1 (%d)\n", name_,
        params.executeInputBufferSize);
    }

    if (params.executeInputBufferSize < 1) {
        fatal("%s: executeInputBufferSize must be >= 1 (%d)\n", name_,
        params.executeInputBufferSize);
    }

    /* This should be large enough to count all the in-FU instructions
     *  which need to be accounted for in the inFlightInsts
     *  queue */
    unsigned int total_slots = 0;
    Cycles longest_op_lat = Cycles(0);

    /* Make FUPipelines for each MinorFU */
    for (unsigned int i = 0; i < numFuncUnits; i++) {
        std::ostringstream fu_name;
        MinorFU *fu_description = fuDescriptions.funcUnits[i];

        /* Note the total number of instruction slots (for sizing
         *  the inFlightInst queue) and the maximum latency of any FU
         *  (for sizing the activity recorder) */
        total_slots += fu_description->opLat;
        if (fu_description->opLat > longest_op_lat)
            longest_op_lat = fu_description->opLat;

        fu_name << name_ << ".fu." << i;

        FUPipeline *fu = new FUPipeline(fu_name.str(), *fu_description, cpu,
            params.nonBlockingFuncUnits);

        funcUnits.push_back(fu);
    }

    /* A non-blocking FU hands its instructions on rather than holding them,
     *  so they wait in the in-flight queue instead: room for everything that
     *  can issue while the longest operation is outstanding, on top of what
     *  the pipelines themselves hold. */
    if (params.nonBlockingFuncUnits)
        total_slots += longest_op_lat * params.executeIssueLimit;

    /** Check that there is a functional unit for all operation classes */
    for (int op_class = No_OpClass + 1; op_class < Num_OpClasses; op_class++) {
        bool found_fu = false;
        unsigned int fu_index = 0;

        while (fu_index < numFuncUnits && !found_fu)
        {
            if (funcUnits[fu_index]->provides(
                static_cast<OpClass>(op_class)))
            {
                found_fu = true;
            }
            fu_index++;
        }

        if (!found_fu) {
            warn("No functional unit for OpClass %s\n",
                enums::OpClassStrings[op_class]);
        }
    }

    /* Per-thread structures */
    for (ThreadID tid = 0; tid < params.numThreads; tid++) {
        std::string tid_str = std::to_string(tid);

        /* Input Buffers */
        inputBuffer.push_back(
            InputBuffer<ForwardInstData>(
                name_ + ".inputBuffer" + tid_str, "insts",
                params.executeInputBufferSize));

        const auto &regClasses = cpu.threads[tid]->getIsaPtr()->regClasses();

        /* Scoreboards */
        scoreboard.emplace_back(name_ + ".scoreboard" + tid_str, regClasses);
        scoreboard.back().keepReturnCycle = memRefAddressLat != Cycles(0);

        /* In-flight instruction records */
        executeInfo[tid].inFlightInsts =  new Queue<QueuedInst,
            ReportTraitsAdaptor<QueuedInst> >(
            name_ + ".inFlightInsts" + tid_str, "insts", total_slots);

        executeInfo[tid].inFUMemInsts = new Queue<QueuedInst,
            ReportTraitsAdaptor<QueuedInst> >(
            name_ + ".inFUMemInsts" + tid_str, "insts", total_slots);
    }
}

const ForwardInstData *
Execute::getInput(ThreadID tid)
{
    /* Get a line from the inputBuffer to work with */
    if (!inputBuffer[tid].empty()) {
        const ForwardInstData &head = inputBuffer[tid].front();

        return (head.isBubble() ? NULL : &(inputBuffer[tid].front()));
    } else {
        return NULL;
    }
}

void
Execute::popInput(ThreadID tid)
{
    if (!inputBuffer[tid].empty())
        inputBuffer[tid].pop();

    executeInfo[tid].inputIndex = 0;
}

void
Execute::tryToBranch(MinorDynInstPtr inst, Fault fault, BranchData &branch)
{
    ThreadContext *thread = cpu.getContext(inst->id.threadId);
    const std::unique_ptr<PCStateBase> pc_before(inst->pc->clone());
    std::unique_ptr<PCStateBase> target(thread->pcState().clone());

    /* Whether the fetch engine made this redirect for free (a hardware
     * loop's back edge).  Read before advancePC below, which describes the
     * next transition and so clears it. */
    const bool free_redirect = target->freeRedirect();

    /* Cycles this particular redirect costs beyond takenBranchBubble, the ISA
     * saying how late in the pipeline the instruction settled the next PC.
     * Read here for the same reason as free_redirect: advancePC below
     * describes the next transition and clears it. */
    const unsigned redirect_extra = target->redirectExtraCycles();

    /* Force a branch for SerializeAfter/SquashAfter instructions
     * at the end of micro-op sequence when we're not suspended */
    bool force_branch = thread->status() != ThreadContext::Suspended &&
        !inst->isFault() &&
        inst->isLastOpInInst() &&
        (inst->staticInst->isSerializeAfter() ||
         inst->staticInst->isSquashAfter());

    DPRINTF(Branch, "tryToBranch before: %s after: %s%s\n",
        *pc_before, *target, (force_branch ? " (forcing)" : ""));

    /* Will we change the PC to something other than the next instruction? */
    bool must_branch = *pc_before != *target ||
        fault != NoFault ||
        force_branch;

    /* The reason for the branch data we're about to generate, set below */
    BranchData::Reason reason = BranchData::NoBranch;

    if (fault == NoFault) {
        inst->staticInst->advancePC(*target);
        thread->pcState(*target);

        DPRINTF(Branch, "Advancing current PC from: %s to: %s\n",
            *pc_before, *target);
    }

    if (inst->predictedTaken && !force_branch) {
        /* Predicted to branch */
        if (!must_branch) {
            /* No branch was taken, change stream to get us back to the
             *  intended PC value */
            DPRINTF(Branch, "Predicted a branch from 0x%x to 0x%x but"
                " none happened inst: %s\n",
                inst->pc->instAddr(), inst->predictedTarget->instAddr(),
                *inst);

            reason = BranchData::BadlyPredictedBranch;
        } else if (*inst->predictedTarget == *target) {
            /* Branch prediction got the right target, kill the branch and
             *  carry on.
             *  Note that this information to the branch predictor might get
             *  overwritten by a "real" branch during this cycle */
            DPRINTF(Branch, "Predicted a branch from 0x%x to 0x%x correctly"
                " inst: %s\n",
                inst->pc->instAddr(), inst->predictedTarget->instAddr(),
                *inst);

            reason = BranchData::CorrectlyPredictedBranch;
        } else {
            /* Branch prediction got the wrong target */
            DPRINTF(Branch, "Predicted a branch from 0x%x to 0x%x"
                    " but got the wrong target (actual: 0x%x) inst: %s\n",
                    inst->pc->instAddr(), inst->predictedTarget->instAddr(),
                    target->instAddr(), *inst);

            reason = BranchData::BadlyPredictedBranchTarget;
        }
    } else if (must_branch) {
        /* Unpredicted branch */
        DPRINTF(Branch, "Unpredicted branch from 0x%x to 0x%x inst: %s\n",
            inst->pc->instAddr(), target->instAddr(), *inst);

        reason = BranchData::UnpredictedBranch;
    } else {
        /* No branch at all */
        reason = BranchData::NoBranch;
    }

    /* A taken branch costs a fixed number of cycles before its target can
     * issue on a core that resolves branches in the pipeline rather than
     * predicting them (LVX's Processor@minTaken).  Charge it here, where the
     * redirect is known to be real: `must_branch' without a fault and without
     * the forced-branch cases is exactly "this instruction changed the PC".
     *
     * Two things besides must_branch.  freeRedirect() is the PC state saying
     * the fetch engine made this change at no cost -- a hardware loop's back
     * edge -- which must be charged nothing: not the penalty, and not the
     * elapsing of a latency still in flight, because no cycles pass.  The
     * bundle carrying it may well be isControl(), holding a conditional
     * branch that was not taken, so that test does not cover this one.  And
     * isControl() itself still earns its place for everything else.
     *
     * The penalty is measured from the cycle the branch *issued*, not from
     * now: this runs at commit, which in-order commit can push far past issue
     * when something long-latency is ahead in the queue, and the architecture
     * charges the branch where the branch was.  Anchoring it at issue is also
     * what makes the stall elapse a pending latency instead of following it --
     * "ld.u; goto; use" must cost the load's latency and nothing for the
     * branch, where anchoring at commit would charge both, the branch's commit
     * being held behind the load's.  Whence a release cycle rather than a
     * countdown: issue resumes at (branch issue + 1 + penalty), which may
     * already be in the past, and otherwise combines with the scoreboard's own
     * ready cycles as a max.
     *
     * commit() runs before issue() in the same cycle (see Execute::evaluate),
     * so a branch that issues in cycle T and commits in T+1 still holds the
     * target out of T+1 and T+2, releasing it in T+3 for a penalty of 2.
     *
     * redirectExtraCycles() is added on top: the base penalty is what a
     * branch costs when it decides as early as the pipeline allows, and one
     * that waits for a comparison or a register decides later and costs
     * correspondingly more. */
    if (takenBranchBubble != Cycles(0) && must_branch && fault == NoFault &&
        !force_branch && !free_redirect && inst->staticInst->isControl())
    {
        ExecuteThreadInfo &thread_info = executeInfo[inst->id.threadId];
        Cycles until = inst->issueCycle + Cycles(1) + takenBranchBubble +
                       Cycles(redirect_extra);
        if (until > thread_info.issueBubbleUntil)
            thread_info.issueBubbleUntil = until;
        DPRINTF(Branch, "Taken branch issued in cycle %d (penalty %d+%d):"
            " holding issue until cycle %d\n", inst->issueCycle,
            takenBranchBubble, redirect_extra,
            thread_info.issueBubbleUntil);
    }

    updateBranchData(inst->id.threadId, reason, inst, *target, branch);
}

void
Execute::updateBranchData(
    ThreadID tid,
    BranchData::Reason reason,
    MinorDynInstPtr inst, const PCStateBase &target,
    BranchData &branch)
{
    if (reason != BranchData::NoBranch) {
        /* Bump up the stream sequence number on a real branch*/
        if (BranchData::isStreamChange(reason))
            executeInfo[tid].streamSeqNum++;

        /* Branches (even mis-predictions) don't change the predictionSeqNum,
         *  just the streamSeqNum */
        branch = BranchData(reason, tid,
            executeInfo[tid].streamSeqNum,
            /* Maintaining predictionSeqNum if there's no inst is just a
             * courtesy and looks better on minorview */
            (inst->isBubble() ? executeInfo[tid].lastPredictionSeqNum
                : inst->id.predictionSeqNum),
            target, inst);

        DPRINTF(Branch, "Branch data signalled: %s\n", branch);
    }
}

void
Execute::handleMemResponse(MinorDynInstPtr inst,
    LSQ::LSQRequestPtr response, BranchData &branch, Fault &fault,
    bool generate_branch)
{
    ThreadID thread_id = inst->id.threadId;
    ThreadContext *thread = cpu.getContext(thread_id);

    ExecContext context(cpu, *cpu.threads[thread_id], *this, inst);

    PacketPtr packet = response->packet;

    bool is_load = inst->staticInst->isLoad();
    bool is_store = inst->staticInst->isStore();
    bool is_atomic = inst->staticInst->isAtomic();
    bool is_prefetch = inst->staticInst->isDataPrefetch();

    /* If true, the trace's predicate value will be taken from the exec
     *  context predicate, otherwise, it will be set to false */
    bool use_context_predicate = true;

    if (inst->translationFault != NoFault) {
        /* Invoke memory faults. */
        DPRINTF(MinorMem, "Completing fault from DTLB access: %s\n",
            inst->translationFault->name());

        if (inst->staticInst->isPrefetch()) {
            DPRINTF(MinorMem, "Not taking fault on prefetch: %s\n",
                inst->translationFault->name());

            /* Don't assign to fault */
        } else {
            /* Take the fault raised during the TLB/memory access */
            fault = inst->translationFault;

            fault->invoke(thread, inst->staticInst);
        }
    } else if (!packet) {
        DPRINTF(MinorMem, "Completing failed request inst: %s\n",
            *inst);
        use_context_predicate = false;
        if (!context.readMemAccPredicate())
            inst->staticInst->completeAcc(nullptr, &context, inst->traceData);
    } else if (packet->isError()) {
        DPRINTF(MinorMem, "Trying to commit error response: %s\n",
            *inst);

        fatal("Received error response packet for inst: %s\n", *inst);
    } else if (is_store || is_load || is_prefetch || is_atomic) {
        assert(packet);

        DPRINTF(MinorMem, "Memory response inst: %s addr: 0x%x size: %d\n",
            *inst, packet->getAddr(), packet->getSize());

        if (is_load && packet->getSize() > 0) {
            DPRINTF(MinorMem, "Memory data[0]: 0x%x\n",
                static_cast<unsigned int>(packet->getConstPtr<uint8_t>()[0]));
        }

        /* Complete the memory access instruction */
        fault = inst->staticInst->completeAcc(packet, &context,
            inst->traceData);

        if (fault != NoFault) {
            /* Invoke fault created by instruction completion */
            DPRINTF(MinorMem, "Fault in memory completeAcc: %s\n",
                fault->name());
            fault->invoke(thread, inst->staticInst);
        } else {
            /* Stores need to be pushed into the store buffer to finish
             *  them off */
            if (response->needsToBeSentToStoreBuffer())
                lsq.sendStoreToStoreBuffer(response);
        }
    } else {
        fatal("There should only ever be reads, "
            "writes or faults at this point\n");
    }

    lsq.popResponse(response);

    if (inst->traceData) {
        inst->traceData->setPredicate((use_context_predicate ?
            context.readPredicate() : false));
    }

    /* Generate output to account for branches */
    if (generate_branch)
        tryToBranch(inst, fault, branch);
}

bool
Execute::isInterrupted(ThreadID thread_id) const
{
    return cpu.checkInterrupts(thread_id);
}

bool
Execute::takeInterrupt(ThreadID thread_id, BranchData &branch)
{
    DPRINTF(MinorInterrupt, "Considering interrupt status from PC: %s\n",
        cpu.getContext(thread_id)->pcState());

    Fault interrupt = cpu.getInterruptController(thread_id)->getInterrupt();

    if (interrupt != NoFault) {
        /* The interrupt *must* set pcState */
        cpu.getInterruptController(thread_id)->updateIntrInfo();
        interrupt->invoke(cpu.getContext(thread_id));

        assert(!lsq.accessesInFlight());

        DPRINTF(MinorInterrupt, "Invoking interrupt: %s to PC: %s\n",
            interrupt->name(), cpu.getContext(thread_id)->pcState());

        /* Assume that an interrupt *must* cause a branch.  Assert this? */

        updateBranchData(thread_id, BranchData::Interrupt,
            MinorDynInst::bubble(), cpu.getContext(thread_id)->pcState(),
            branch);
    }

    return interrupt != NoFault;
}

bool
Execute::executeMemRefInst(MinorDynInstPtr inst, BranchData &branch,
    bool &passed_predicate, Fault &fault)
{
    bool issued = false;

    /* Set to true if the mem op. is issued and sent to the mem system */
    passed_predicate = false;

    if (!lsq.canRequest()) {
        /* Not acting on instruction yet as the memory
         * queues are full */
        issued = false;
    } else {
        ThreadContext *thread = cpu.getContext(inst->id.threadId);
        std::unique_ptr<PCStateBase> old_pc(thread->pcState().clone());

        ExecContext context(cpu, *cpu.threads[inst->id.threadId], *this, inst);

        DPRINTF(MinorExecute, "Initiating memRef inst: %s\n", *inst);

        Fault init_fault = inst->staticInst->initiateAcc(&context,
            inst->traceData);

        if (inst->inLSQ) {
            if (init_fault != NoFault) {
                assert(inst->translationFault != NoFault);
                // Translation faults are dealt with in handleMemResponse()
                init_fault = NoFault;
            } else {
                // If we have a translation fault then it got suppressed  by
                // initateAcc()
                inst->translationFault = NoFault;
            }
        }

        if (init_fault != NoFault) {
            DPRINTF(MinorExecute, "Fault on memory inst: %s"
                " initiateAcc: %s\n", *inst, init_fault->name());
            fault = init_fault;
        } else {
            /* Only set this if the instruction passed its
             * predicate */
            if (!context.readMemAccPredicate()) {
                DPRINTF(MinorMem, "No memory access for inst: %s\n", *inst);
                assert(context.readPredicate());
            }
            passed_predicate = context.readPredicate();

            /* Set predicate in tracing */
            if (inst->traceData)
                inst->traceData->setPredicate(passed_predicate);

            /* If the instruction didn't pass its predicate
             * or it is a predicated vector instruction and the
             * associated predicate register is all-false (and so will not
             * progress from here)  Try to branch to correct and branch
             * mis-prediction. */
            if (!inst->inLSQ) {
                /* Leave it up to commit to handle the fault */
                lsq.pushFailedRequest(inst);
                inst->inLSQ = true;
            }
        }

        /* Restore thread PC */
        thread->pcState(*old_pc);
        issued = true;
    }

    return issued;
}

/** Increment a cyclic buffer index for indices [0, cycle_size-1] */
inline unsigned int
cyclicIndexInc(unsigned int index, unsigned int cycle_size)
{
    unsigned int ret = index + 1;

    if (ret == cycle_size)
        ret = 0;

    return ret;
}

/** Decrement a cyclic buffer index for indices [0, cycle_size-1] */
inline unsigned int
cyclicIndexDec(unsigned int index, unsigned int cycle_size)
{
    int ret = index - 1;

    if (ret < 0)
        ret = cycle_size - 1;

    return ret;
}

unsigned int
Execute::issue(ThreadID thread_id)
{
    const ForwardInstData *insts_in = getInput(thread_id);
    ExecuteThreadInfo &thread = executeInfo[thread_id];

    /* Early termination if we have no instructions */
    if (!insts_in)
        return 0;

    /* Serving a taken branch's bubble: issue nothing, but keep ticking.  The
     * CPU stays awake because the activity test below (can_issue_next) does
     * not know about this stall, which is what we want -- the bubble is a
     * delay, not an idle period. */
    if (cpu.curCycle() < thread.issueBubbleUntil) {
        DPRINTF(MinorExecute, "Not issuing: taken-branch bubble until"
            " cycle %d\n", thread.issueBubbleUntil);
        return 0;
    }

    /* Start from the first FU */
    unsigned int fu_index = 0;

    /* Remains true while instructions are still being issued.  If any
     *  instruction fails to issue, this is set to false and we exit issue.
     *  This strictly enforces in-order issue.  For other issue behaviours,
     *  a more complicated test in the outer while loop below is needed. */
    bool issued = true;

    /* Number of insts issues this cycle to check for issueLimit */
    unsigned num_insts_issued = 0;

    /* Number of memory ops issues this cycle to check for memoryIssueLimit */
    unsigned num_mem_insts_issued = 0;

    /* Set once a whole macro-op has issued, when the ISA issues at most one
     * of those per cycle. The limit cannot be expressed by issueLimit, which
     * counts instructions and has to be wide enough to admit a whole macro-op
     * in one cycle -- and would then also admit the next one. The front end
     * is deliberately left free to run further ahead than this, since that is
     * what lets it cover a redirect's turnaround. */
    bool macroop_issued = false;

    do {
        MinorDynInstPtr inst = insts_in->insts[thread.inputIndex];
        Fault fault = inst->fault;
        bool discarded = false;
        bool issued_mem_ref = false;

        if (inst->isBubble()) {
            /* Skip */
            issued = true;
        } else if (cpu.getContext(thread_id)->status() ==
            ThreadContext::Suspended)
        {
            DPRINTF(MinorExecute, "Discarding inst: %s from suspended"
                " thread\n", *inst);

            issued = true;
            discarded = true;
        } else if (inst->id.streamSeqNum != thread.streamSeqNum) {
            DPRINTF(MinorExecute, "Discarding inst: %s as its stream"
                " state was unexpected, expected: %d\n",
                *inst, thread.streamSeqNum);
            issued = true;
            discarded = true;
        } else if (!thread.inFlightInsts->canReserve()) {
            /* The in-flight queue is full: wait for commit to free a slot.
             *  With blocking FUs this never fires -- a stalled FU refuses the
             *  issue first, and the queue is sized from the FU depths -- but
             *  nonBlockingFuncUnits lets an instruction leave its FU before
             *  commit takes it, and then nothing else bounds the queue.  A
             *  store-bound loop (crt0's 1 MiB .heap clear, whose stores retire
             *  one every two or more cycles against one bundle issued a cycle)
             *  ran issue hundreds of thousands of instructions ahead of
             *  commit, warned once per push, and grew without limit.  Commit
             *  is the bottleneck whenever this fires, so the stall costs no
             *  cycle that commit would not have cost anyway.  */
            DPRINTF(MinorExecute, "Can't issue inst: %s as the in-flight"
                " queue is full\n", *inst);
            issued = false;
        } else {
            /* Try and issue an instruction into an FU, assume we didn't and
             * fix that in the loop */
            issued = false;

            /* Try FU from 0 each instruction */
            fu_index = 0;

            /* Try and issue a single instruction stepping through the
             *  available FUs */
            do {
                FUPipeline *fu = funcUnits[fu_index];

                DPRINTF(MinorExecute, "Trying to issue inst: %s to FU: %d\n",
                    *inst, fu_index);

                /* Does the examined fu have the OpClass-related capability
                 *  needed to execute this instruction?  Faults can always
                 *  issue to any FU but probably should just 'live' in the
                 *  inFlightInsts queue rather than having an FU. */
                bool fu_is_capable = (!inst->isFault() ?
                    fu->provides(inst->staticInst->opClass()) : true);

                if (inst->isNoCostInst()) {
                    /* Issue free insts. to a fake numbered FU */
                    fu_index = noCostFUIndex;

                    /* And start the countdown on activity to allow
                     *  this instruction to get to the end of its FU */
                    cpu.activityRecorder->activity();

                    /* Mark the destinations for this instruction as
                     *  busy */
                    scoreboard[thread_id].markupInstDests(inst, cpu.curCycle() +
                        Cycles(0), cpu.getContext(thread_id), false);

                    DPRINTF(MinorExecute, "Issuing %s to %d\n", inst->id, noCostFUIndex);
                    inst->fuIndex = noCostFUIndex;
                    inst->issueCycle = cpu.curCycle();
                    inst->extraCommitDelay = Cycles(0);
                    inst->extraCommitDelayExpr = NULL;

                    /* Push the instruction onto the inFlight queue so
                     *  it can be committed in order */
                    QueuedInst fu_inst(inst);
                    thread.inFlightInsts->push(fu_inst);

                    issued = true;

                } else if (!fu_is_capable || fu->alreadyPushed()) {
                    /* Skip */
                    if (!fu_is_capable) {
                        DPRINTF(MinorExecute, "Can't issue as FU: %d isn't"
                            " capable\n", fu_index);
                    } else {
                        DPRINTF(MinorExecute, "Can't issue as FU: %d is"
                            " already busy\n", fu_index);
                    }
                } else if (fu->stalled) {
                    DPRINTF(MinorExecute, "Can't issue inst: %s into FU: %d,"
                        " it's stalled\n",
                        *inst, fu_index);
                } else if (!fu->canInsert()) {
                    DPRINTF(MinorExecute, "Can't issue inst: %s to busy FU"
                        " for another: %d cycles\n",
                        *inst, fu->cyclesBeforeInsert());
                } else {
                    MinorFUTiming *timing = (!inst->isFault() ?
                        fu->findTiming(inst->staticInst) : NULL);

                    /* An ISA that states its per-operand read stages
                     * itself takes precedence over MinorFUTiming, which can
                     * only speak per functional unit. */
                    const std::vector<Cycles> *inst_src_latencies =
                        inst->isFault() ? nullptr
                            : inst->staticInst->srcRegsRelativeLats();
                    const std::vector<Cycles> *src_latencies =
                        inst_src_latencies ? inst_src_latencies
                            : (timing ? &(timing->srcRegsRelativeLats)
                                : NULL);

                    const std::vector<bool> *cant_forward_from_fu_indices =
                        &(fu->cantForwardFromFUIndices);

                    if (timing && timing->suppress) {
                        DPRINTF(MinorExecute, "Can't issue inst: %s as extra"
                            " decoding is suppressing it\n",
                            *inst);
                    } else if (maxRetiredMemRefs != 0 &&
                        scoreboard[thread_id].destsAwaitUnpredictableWrite(
                            inst, cpu.getContext(thread_id)))
                    {
                        /* A retired memory reference has still to write a
                         *  register this instruction writes.  Writes normally
                         *  land in commit order, which is why canInstIssue
                         *  examines sources only; retiring a load ahead of its
                         *  response breaks that, and without this interlock the
                         *  load's late write clobbers this one.  Asked only
                         *  when retirement is enabled, so a configuration
                         *  without it keeps in-order writes and pays nothing.
                         */
                        DPRINTF(MinorExecute, "Can't issue inst: %s yet: a"
                            " retired memory reference still owes one of its"
                            " destinations\n", *inst);
                    } else if (!scoreboard[thread_id].canInstIssue(inst,
                        src_latencies, cant_forward_from_fu_indices,
                        cpu.curCycle(), cpu.getContext(thread_id)))
                    {
                        DPRINTF(MinorExecute, "Can't issue inst: %s yet\n",
                            *inst);
                    } else {
                        /* Can insert the instruction into this FU */
                        DPRINTF(MinorExecute, "Issuing inst: %s"
                            " into FU %d\n", *inst,
                            fu_index);
                        // Update ALU access stats.
                        if (!inst->isFault()) {
                            auto tid = thread_id;
                            if (inst->staticInst->isInteger()) {
                                cpu.executeStats[tid]->numIntAluAccesses++;
                            }
                            if (inst->staticInst->isFloating()) {
                                cpu.executeStats[tid]->numFpAluAccesses++;
                            }
                            if (inst->staticInst->isVector()) {
                                cpu.executeStats[tid]->numVecAluAccesses++;
                            }
                        }
                        Cycles extra_dest_retire_lat = Cycles(0);
                        TimingExpr *extra_dest_retire_lat_expr = NULL;
                        Cycles extra_assumed_lat = Cycles(0);

                        /* Add the extraCommitDelay and extraAssumeLat to
                         *  the FU pipeline timings */
                        if (timing) {
                            extra_dest_retire_lat =
                                timing->extraCommitLat;
                            extra_dest_retire_lat_expr =
                                timing->extraCommitLatExpr;
                            extra_assumed_lat =
                                timing->extraAssumedLat;
                        }

                        issued_mem_ref = inst->isMemRef();

                        /* It is the *early* mem-issue path that reaches
                         * for the instruction at its FU's end (see commit's
                         * early-mem-issue block), and a non-blocking FU has
                         * already let it go. Only that path, though: normal
                         * in-order commit of a memory reference never
                         * consults the FU, so the two are compatible -- which
                         * matters for an ISA that wants both a load shadow
                         * and the LSQ. This condition was the whole of
                         * `issued_mem_ref' until 2026-10-20 and so barred
                         * the combination outright. */
                        fatal_if(issued_mem_ref && nonBlockingFuncUnits &&
                                 allowEarlyMemIssue,
                            "%s: nonBlockingFuncUnits cannot be combined with"
                            " executeAllowEarlyMemoryIssue (inst: %s)",
                            name(), *inst);

                        QueuedInst fu_inst(inst);

                        /* Decorate the inst with FU details */
                        inst->fuIndex = fu_index;
                        inst->issueCycle = cpu.curCycle();
                        inst->extraCommitDelay = extra_dest_retire_lat;
                        inst->extraCommitDelayExpr =
                            extra_dest_retire_lat_expr;

                        if (issued_mem_ref) {
                            /* Remember which instruction this memory op
                             *  depends on so that initiateAcc can be called
                             *  early */
                            if (allowEarlyMemIssue) {
                                inst->instToWaitFor =
                                    scoreboard[thread_id].execSeqNumToWaitFor(inst,
                                        cpu.getContext(thread_id));

                                if (lsq.getLastMemBarrier(thread_id) >
                                    inst->instToWaitFor)
                                {
                                    DPRINTF(MinorExecute, "A barrier will"
                                        " cause a delay in mem ref issue of"
                                        " inst: %s until after inst"
                                        " %d(exec)\n", *inst,
                                        lsq.getLastMemBarrier(thread_id));

                                    inst->instToWaitFor =
                                        lsq.getLastMemBarrier(thread_id);
                                } else {
                                    DPRINTF(MinorExecute, "Memory ref inst:"
                                        " %s must wait for inst %d(exec)"
                                        " before issuing\n",
                                        *inst, inst->instToWaitFor);
                                }

                                inst->canEarlyIssue = true;
                            }
                            /* Also queue this instruction in the memory ref
                             *  queue to ensure in-order issue to the LSQ */
                            DPRINTF(MinorExecute, "Pushing mem inst: %s\n",
                                *inst);
                            thread.inFUMemInsts->push(fu_inst);
                        }

                        /* Update the # of insts. issued per OpClass type */
                        if (!inst->isFault()) {
                            auto opclass = inst->staticInst->opClass();
                            issueStats.issuedInstType[thread_id][opclass]++;
                        }

                        /* Issue to FU */
                        fu->push(fu_inst);
                        /* And start the countdown on activity to allow
                         *  this instruction to get to the end of its FU */
                        cpu.activityRecorder->activity();

                        /* Mark the destinations for this instruction as
                         *  busy */
                        scoreboard[thread_id].markupInstDests(inst, cpu.curCycle() +
                            fu->description.opLat +
                            extra_dest_retire_lat +
                            extra_assumed_lat,
                            cpu.getContext(thread_id),
                            issued_mem_ref && !memRefsAssumeFixedLatency &&
                                extra_assumed_lat == Cycles(0),
                            /* an ISA may write its several results at
                             * different stages; see destRegsRelativeLats */
                            inst->isFault() ? nullptr
                                : inst->staticInst->destRegsRelativeLats());

                        /* Push the instruction onto the inFlight queue so
                         *  it can be committed in order */
                        thread.inFlightInsts->push(fu_inst);

                        issued = true;
                    }
                }

                fu_index++;
            } while (fu_index != numFuncUnits && !issued);

            if (!issued)
                DPRINTF(MinorExecute, "Didn't issue inst: %s\n", *inst);
        }

        if (issued) {
            /* Generate MinorTrace's MinorInst lines.  Do this at commit
             *  to allow better instruction annotation? */
            if (debug::MinorTrace && !inst->isBubble()) {
                inst->minorTraceInst(*this);
            }

            /* Mark up barriers in the LSQ */
            if (!discarded && inst->isInst() &&
                inst->staticInst->isFullMemBarrier())
            {
                DPRINTF(MinorMem, "Issuing memory barrier inst: %s\n", *inst);
                lsq.issuedMemBarrierInst(inst);
            }

            if (inst->traceData && setTraceTimeOnIssue) {
                inst->traceData->setWhen(curTick());
            }

            if (issued_mem_ref)
                num_mem_insts_issued++;

            if (!discarded && !inst->isBubble()) {
                num_insts_issued++;

                if (num_insts_issued == issueLimit)
                    DPRINTF(MinorExecute, "Reached inst issue limit\n");

                if (oneMacroopPerCycle &&
                    (!inst->staticInst->isMicroop() ||
                      inst->staticInst->isLastMicroop()))
                {
                    DPRINTF(MinorExecute, "Issued a whole macroop; no more"
                        " this cycle\n");
                    macroop_issued = true;
                }
            }

            thread.inputIndex++;
            DPRINTF(MinorExecute, "Stepping to next inst inputIndex: %d\n",
                thread.inputIndex);
        }

        /* Got to the end of a line */
        if (thread.inputIndex == insts_in->width()) {
            popInput(thread_id);
            /* Set insts_in to null to force us to leave the surrounding
             *  loop */
            insts_in = NULL;

            if (processMoreThanOneInput) {
                DPRINTF(MinorExecute, "Wrapping\n");
                insts_in = getInput(thread_id);
            }
        }
    } while (insts_in && thread.inputIndex < insts_in->width() &&
        /* We still have instructions */
        fu_index != numFuncUnits && /* Not visited all FUs */
        issued && /* We've not yet failed to issue an instruction */
        num_insts_issued != issueLimit && /* Still allowed to issue */
        num_mem_insts_issued != memoryIssueLimit &&
        !macroop_issued /* One macro-op per cycle, where the ISA says so */);

    return num_insts_issued;
}

bool
Execute::tryPCEvents(ThreadID thread_id)
{
    ThreadContext *thread = cpu.getContext(thread_id);
    unsigned int num_pc_event_checks = 0;

    /* Handle PC events on instructions */
    Addr oldPC;
    do {
        oldPC = thread->pcState().instAddr();
        cpu.threads[thread_id]->pcEventQueue.service(oldPC, thread);
        num_pc_event_checks++;
    } while (oldPC != thread->pcState().instAddr());

    if (num_pc_event_checks > 1) {
        DPRINTF(PCEvent, "Acting on PC Event to PC: %s\n",
            thread->pcState());
    }

    return num_pc_event_checks > 1;
}

void
Execute::doInstCommitAccounting(MinorDynInstPtr inst)
{
    assert(!inst->isFault());
    bool is_nop = inst->staticInst->isNop();
    const ThreadID tid = inst->id.threadId;
    MinorThread *thread = cpu.threads[tid];
    const bool in_user_mode = thread->getIsaPtr()->inUserMode();

    /* Increment the many and various inst and op counts in the
     *  thread and system */
    if (!inst->staticInst->isMicroop() || inst->staticInst->isLastMicroop())
    {
        thread->numInst++;
        thread->threadStats.numInsts++;
        cpu.commitStats[tid]->numInsts++;
        cpu.executeStats[tid]->numInsts++;
        cpu.baseStats.numInsts++;
        if (in_user_mode) {
            cpu.commitStats[tid]->numUserInsts++;
        }

        if (!is_nop) {
            cpu.commitStats[inst->id.threadId]->numInstsNotNOP++;
        }

        /* Act on events related to instruction counts */
        thread->comInstEventQueue.serviceEvents(thread->numInst);
    }

    thread->numOp++;
    thread->threadStats.numOps++;
    if (!is_nop) {
        cpu.commitStats[tid]->numOpsNotNOP++;
    }

    if (inst->staticInst->isMemRef()) {
        cpu.executeStats[tid]->numMemRefs++;
        cpu.commitStats[tid]->numMemRefs++;
        thread->threadStats.numMemRefs++;
    }
    if (inst->staticInst->isLoad()) {
        cpu.executeStats[tid]->numLoadInsts++;
        cpu.commitStats[tid]->numLoadInsts++;
    }

    if (inst->staticInst->isStore() || inst->staticInst->isAtomic()) {
        cpu.commitStats[tid]->numStoreInsts++;
    }
    if (inst->staticInst->isInteger()) {
        cpu.commitStats[tid]->numIntInsts++;
    }

    if (inst->staticInst->isFloating()) {
        cpu.commitStats[tid]->numFpInsts++;
    }

    if (inst->staticInst->isVector()) {
        cpu.commitStats[tid]->numVecInsts++;
    }
    if (inst->staticInst->isControl()) {
        cpu.executeStats[tid]->numBranches++;
    }
    if (inst->staticInst->isCall() || inst->staticInst->isReturn()) {
        cpu.commitStats[tid]->numCallsReturns++;
    }
    if (inst->staticInst->isCall()) {
        cpu.commitStats[tid]->functionCalls++;
    }

    cpu.commitStats[tid]->numOps++;
    cpu.commitStats[tid]
        ->committedInstType[inst->staticInst->opClass()]++;
    cpu.commitStats[tid]->updateComCtrlStats(inst->staticInst);
    if (in_user_mode) {
        cpu.commitStats[tid]->numUserOps++;
    }

    /* Set the CP SeqNum to the numOps commit number */
    if (inst->traceData)
        inst->traceData->setCPSeq(thread->numOp);

    cpu.probeInstCommit(inst->staticInst, inst->pc->instAddr());
}

bool
Execute::commitInst(MinorDynInstPtr inst, bool early_memory_issue,
    BranchData &branch, Fault &fault, bool &committed,
    bool &completed_mem_issue)
{
    ThreadID thread_id = inst->id.threadId;
    ThreadContext *thread = cpu.getContext(thread_id);

    bool completed_inst = true;
    fault = NoFault;

    /* Is the thread for this instruction suspended?  In that case, just
     *  stall as long as there are no pending interrupts */
    if (thread->status() == ThreadContext::Suspended &&
        !isInterrupted(thread_id))
    {
        panic("We should never hit the case where we try to commit from a "
              "suspended thread as the streamSeqNum should not match");
    } else if (inst->isFault()) {
        ExecContext context(cpu, *cpu.threads[thread_id], *this, inst);

        DPRINTF(MinorExecute, "Fault inst reached Execute: %s\n",
            inst->fault->name());

        fault = inst->fault;
        inst->fault->invoke(thread, NULL);

        tryToBranch(inst, fault, branch);
    } else if (inst->staticInst->isMemRef()) {
        /* Memory accesses are executed in two parts:
         *  executeMemRefInst -- calculates the EA and issues the access
         *      to memory.  This is done here.
         *  handleMemResponse -- handles the response packet, done by
         *      Execute::commit
         *
         *  While the memory access is in its FU, the EA is being
         *  calculated.  At the end of the FU, when it is ready to
         *  'commit' (in this function), the access is presented to the
         *  memory queues.  When a response comes back from memory,
         *  Execute::commit will commit it.
         */
        bool predicate_passed = false;
        bool completed_mem_inst = executeMemRefInst(inst, branch,
            predicate_passed, fault);

        if (completed_mem_inst && fault != NoFault) {
            if (early_memory_issue) {
                DPRINTF(MinorExecute, "Fault in early executing inst: %s\n",
                    fault->name());
                /* Don't execute the fault, just stall the instruction
                 *  until it gets to the head of inFlightInsts */
                inst->canEarlyIssue = false;
                /* Not completed as we'll come here again to pick up
                 * the fault when we get to the end of the FU */
                completed_inst = false;
            } else {
                DPRINTF(MinorExecute, "Fault in execute: %s\n",
                    fault->name());
                fault->invoke(thread, NULL);

                tryToBranch(inst, fault, branch);
                completed_inst = true;
            }
        } else {
            completed_inst = completed_mem_inst;
        }
        completed_mem_issue = completed_inst;
    } else if (inst->isInst() && inst->staticInst->isFullMemBarrier() &&
        !lsq.canPushIntoStoreBuffer())
    {
        DPRINTF(MinorExecute, "Can't commit data barrier inst: %s yet as"
            " there isn't space in the store buffer\n", *inst);

        completed_inst = false;
    } else if (inst->isInst() && inst->staticInst->isFullMemBarrier() &&
        !lsq.isDrained())
    {
        /* A barrier that is not a memory reference may still access memory
         *  when it executes -- an LVX atomic does, functionally, beside the
         *  LSQ -- so it waits until every older access has left the LSQ and
         *  the store buffer.  Nothing younger can be in there: the barrier
         *  has held younger references back since it issued.  */
        DPRINTF(MinorExecute, "Can't commit barrier inst: %s yet as the"
            " LSQ has not drained\n", *inst);

        completed_inst = false;
    } else if (inst->isInst() && inst->staticInst->isQuiesce()
            && !branch.isBubble()){
        /* This instruction can suspend, need to be able to communicate
         * backwards, so no other branches may evaluate this cycle*/
        completed_inst = false;
    } else {
        ExecContext context(cpu, *cpu.threads[thread_id], *this, inst);

        DPRINTF(MinorExecute, "Committing inst: %s\n", *inst);

        fault = inst->staticInst->execute(&context,
            inst->traceData);

        /* Set the predicate for tracing and dump */
        if (inst->traceData)
            inst->traceData->setPredicate(context.readPredicate());

        committed = true;

        if (fault != NoFault) {
            if (inst->traceData) {
                if (debug::ExecFaulting) {
                    inst->traceData->setFaulting(true);
                } else {
                    delete inst->traceData;
                    inst->traceData = NULL;
                }
            }

            DPRINTF(MinorExecute, "Fault in execute of inst: %s fault: %s\n",
                *inst, fault->name());
            fault->invoke(thread, inst->staticInst);
        }

        tryToBranch(inst, fault, branch);
    }

    if (completed_inst) {
        /* Keep a copy of this instruction's predictionSeqNum just in case
         * we need to issue a branch without an instruction (such as an
         * interrupt) */
        executeInfo[thread_id].lastPredictionSeqNum = inst->id.predictionSeqNum;

        /* Check to see if this instruction suspended the current thread. */
        if (!inst->isFault() &&
            thread->status() == ThreadContext::Suspended &&
            branch.isBubble() && /* It didn't branch too */
            !isInterrupted(thread_id)) /* Don't suspend if we have
                interrupts */
        {
            auto &resume_pc = cpu.getContext(thread_id)->pcState();

            assert(resume_pc.microPC() == 0);

            DPRINTF(MinorInterrupt, "Suspending thread: %d from Execute"
                " inst: %s\n", thread_id, *inst);

            cpu.fetchStats[thread_id]->numFetchSuspends++;

            updateBranchData(thread_id, BranchData::SuspendThread, inst,
                resume_pc, branch);
        }
    }

    return completed_inst;
}

void
Execute::commit(ThreadID thread_id, bool only_commit_microops, bool discard,
    BranchData &branch)
{
    Fault fault = NoFault;
    Cycles now = cpu.curCycle();
    ExecuteThreadInfo &ex_info = executeInfo[thread_id];

    /**
     * Try and execute as many instructions from the end of FU pipelines as
     *  possible.  This *doesn't* include actually advancing the pipelines.
     *
     * We do this by looping on the front of the inFlightInsts queue for as
     *  long as we can find the desired instruction at the end of the
     *  functional unit it was issued to without seeing a branch or a fault.
     *  In this function, these terms are used:
     *      complete -- The instruction has finished its passage through
     *          its functional unit and its fate has been decided
     *          (committed, discarded, issued to the memory system)
     *      commit -- The instruction is complete(d), not discarded and has
     *          its effects applied to the CPU state
     *      discard(ed) -- The instruction is complete but not committed
     *          as its streamSeqNum disagrees with the current
     *          Execute::streamSeqNum
     *
     *  Commits are also possible from two other places:
     *
     *  1) Responses returning from the LSQ
     *  2) Mem ops issued to the LSQ ('committed' from the FUs) earlier
     *      than their position in the inFlightInsts queue, but after all
     *      their dependencies are resolved.
     */

    /* Has an instruction been completed?  Once this becomes false, we stop
     *  trying to complete instructions. */
    bool completed_inst = true;

    /* Number of insts committed this cycle to check against commitLimit */
    unsigned int num_insts_committed = 0;

    /* Number of memory access instructions committed to check against
     *  memCommitLimit */
    unsigned int num_mem_refs_committed = 0;

    if (only_commit_microops && !ex_info.inFlightInsts->empty()) {
        DPRINTF(MinorInterrupt, "Only commit microops %s %d\n",
            *(ex_info.inFlightInsts->front().inst),
            ex_info.lastCommitWasEndOfMacroop);
    }

    while (!ex_info.inFlightInsts->empty() && /* Some more instructions to process */
        !branch.isStreamChange() && /* No real branch */
        fault == NoFault && /* No faults */
        completed_inst && /* Still finding instructions to execute */
        num_insts_committed != commitLimit /* Not reached commit limit */
        )
    {
        if (only_commit_microops) {
            DPRINTF(MinorInterrupt, "Committing tail of insts before"
                " interrupt: %s\n",
                *(ex_info.inFlightInsts->front().inst));
        }

        QueuedInst *head_inflight_inst = &(ex_info.inFlightInsts->front());

        InstSeqNum head_exec_seq_num =
            head_inflight_inst->inst->id.execSeqNum;

        /* The instruction we actually process if completed_inst
         *  remains true to the end of the loop body.
         *  Start by considering the the head of the in flight insts queue */
        MinorDynInstPtr inst = head_inflight_inst->inst;

        bool committed_inst = false;
        bool discard_inst = false;
        bool completed_mem_ref = false;
        bool issued_mem_ref = false;
        bool early_memory_issue = false;

        /* Must set this again to go around the loop */
        completed_inst = false;

        /* If we're just completing a macroop before an interrupt or drain,
         *  can we stil commit another microop (rather than a memory response)
         *  without crosing into the next full instruction? */
        bool can_commit_insts = !ex_info.inFlightInsts->empty() &&
            !(only_commit_microops && ex_info.lastCommitWasEndOfMacroop);

        /* Can we find a mem response for this inst */
        LSQ::LSQRequestPtr mem_response =
            (inst->inLSQ ? lsq.findResponse(inst) : NULL);

        DPRINTF(MinorExecute, "Trying to commit canCommitInsts: %d\n",
            can_commit_insts);

        /* Test for PC events after every instruction */
        if (isInbetweenInsts(thread_id) && tryPCEvents(thread_id)) {
            ThreadContext *thread = cpu.getContext(thread_id);

            /* Branch as there was a change in PC */
            updateBranchData(thread_id, BranchData::UnpredictedBranch,
                MinorDynInst::bubble(), thread->pcState(), branch);
        } else if (mem_response &&
            num_mem_refs_committed < memoryCommitLimit)
        {
            /* Try to commit from the memory responses next */
            discard_inst = inst->id.streamSeqNum !=
                           ex_info.streamSeqNum || discard;

            DPRINTF(MinorExecute, "Trying to commit mem response: %s\n",
                *inst);

            /* Complete or discard the response */
            if (discard_inst) {
                DPRINTF(MinorExecute, "Discarding mem inst: %s as its"
                    " stream state was unexpected, expected: %d\n",
                    *inst, ex_info.streamSeqNum);

                lsq.popResponse(mem_response);
            } else {
                handleMemResponse(inst, mem_response, branch, fault);
                committed_inst = true;
            }

            completed_mem_ref = true;
            completed_inst = true;
        } else if (can_commit_insts) {
            /* If true, this instruction will, subject to timing tweaks,
             *  be considered for completion.  try_to_commit flattens
             *  the `if' tree a bit and allows other tests for inst
             *  commit to be inserted here. */
            bool try_to_commit = false;

            /* Try and issue memory ops early if they:
             *  - Can push a request into the LSQ
             *  - Have reached the end of their FUs
             *  - Have had all their dependencies satisfied
             *  - Are from the right stream
             *
             *  For any other case, leave it to the normal instruction
             *  issue below to handle them.
             */
            if (!ex_info.inFUMemInsts->empty() && lsq.canRequest()) {
                DPRINTF(MinorExecute, "Trying to commit from mem FUs\n");

                const MinorDynInstPtr head_mem_ref_inst =
                    ex_info.inFUMemInsts->front().inst;
                FUPipeline *fu = funcUnits[head_mem_ref_inst->fuIndex];
                const MinorDynInstPtr &fu_inst = fu->front().inst;

                /* Use this, possibly out of order, inst as the one
                 *  to 'commit'/send to the LSQ */
                if (!fu_inst->isBubble() &&
                    !fu_inst->inLSQ &&
                    fu_inst->canEarlyIssue &&
                    ex_info.streamSeqNum == fu_inst->id.streamSeqNum &&
                    head_exec_seq_num > fu_inst->instToWaitFor)
                {
                    DPRINTF(MinorExecute, "Issuing mem ref early"
                        " inst: %s instToWaitFor: %d\n",
                        *(fu_inst), fu_inst->instToWaitFor);

                    inst = fu_inst;
                    try_to_commit = true;
                    early_memory_issue = true;
                    completed_inst = true;
                }
            }

            /* Try and commit FU-less insts */
            if (!completed_inst && inst->isNoCostInst()) {
                DPRINTF(MinorExecute, "Committing no cost inst: %s", *inst);

                try_to_commit = true;
                completed_inst = true;
            }

            /* Try to issue from the ends of FUs and the inFlightInsts
             *  queue */
            if (!completed_inst && !inst->inLSQ) {
                DPRINTF(MinorExecute, "Trying to commit from FUs\n");

                if (nonBlockingFuncUnits) {
                    /* The instruction left its FU when its own opLat
                     *  elapsed, stamping the cycle commit may take it from;
                     *  it has been waiting its turn here rather than holding
                     *  the FU against everything behind it. */
                    if (leftFU(inst, cpu.curCycle())) {
                        try_to_commit = true;
                        completed_inst = true;
                    } else {
                        completed_inst = false;
                    }
                } else {
                /* Try to commit from a functional unit */
                /* Is the head inst of the expected inst's FU actually the
                 *  expected inst? */
                QueuedInst &fu_inst =
                    funcUnits[inst->fuIndex]->front();
                InstSeqNum fu_inst_seq_num = fu_inst.inst->id.execSeqNum;

                if (fu_inst.inst->isBubble()) {
                    /* No instruction ready */
                    completed_inst = false;
                } else if (fu_inst_seq_num != head_exec_seq_num) {
                    /* Past instruction: we must have already executed it
                     * in the same cycle and so the head inst isn't
                     * actually at the end of its pipeline
                     * Future instruction: handled above and only for
                     * mem refs on their way to the LSQ */
                } else if (fu_inst.inst->id == inst->id)  {
                    /* All instructions can be committed if they have the
                     *  right execSeqNum and there are no in-flight
                     *  mem insts before us */
                    try_to_commit = true;
                    completed_inst = true;
                }
                }
            }

            if (try_to_commit) {
                discard_inst = inst->id.streamSeqNum !=
                    ex_info.streamSeqNum || discard;

                /* Is this instruction discardable as its streamSeqNum
                 *  doesn't match? */
                if (!discard_inst) {
                    /* Try to commit or discard a non-memory instruction.
                     *  Memory ops are actually 'committed' from this FUs
                     *  and 'issued' into the memory system so we need to
                     *  account for them later (commit_was_mem_issue gets
                     *  set) */
                    if (inst->extraCommitDelayExpr) {
                        DPRINTF(MinorExecute, "Evaluating expression for"
                            " extra commit delay inst: %s\n", *inst);

                        ThreadContext *thread = cpu.getContext(thread_id);

                        TimingExprEvalContext context(inst->staticInst,
                            thread, NULL);

                        uint64_t extra_delay = inst->extraCommitDelayExpr->
                            eval(context);

                        DPRINTF(MinorExecute, "Extra commit delay expr"
                            " result: %d\n", extra_delay);

                        if (extra_delay < 128) {
                            inst->extraCommitDelay += Cycles(extra_delay);
                        } else {
                            DPRINTF(MinorExecute, "Extra commit delay was"
                                " very long: %d\n", extra_delay);
                        }
                        inst->extraCommitDelayExpr = NULL;
                    }

                    /* Move the extraCommitDelay from the instruction
                     *  into the minimumCommitCycle */
                    if (inst->extraCommitDelay != Cycles(0)) {
                        inst->minimumCommitCycle = cpu.curCycle() +
                            inst->extraCommitDelay;
                        inst->extraCommitDelay = Cycles(0);
                    }

                    /* @todo Think about making lastMemBarrier be
                     *  MAX_UINT_64 to avoid using 0 as a marker value */
                    if (!inst->isFault() && inst->isMemRef() &&
                        lsq.getLastMemBarrier(thread_id) <
                            inst->id.execSeqNum &&
                        lsq.getLastMemBarrier(thread_id) != 0)
                    {
                        DPRINTF(MinorExecute, "Not committing inst: %s yet"
                            " as there are incomplete barriers in flight\n",
                            *inst);
                        completed_inst = false;
                    } else if (inst->minimumCommitCycle > now) {
                        DPRINTF(MinorExecute, "Not committing inst: %s yet"
                            " as it wants to be stalled for %d more cycles\n",
                            *inst, inst->minimumCommitCycle - now);
                        completed_inst = false;
                    } else {
                        completed_inst = commitInst(inst,
                            early_memory_issue, branch, fault,
                            committed_inst, issued_mem_ref);
                    }
                } else {
                    /* Discard instruction */
                    completed_inst = true;
                }

                if (completed_inst) {
                    /* Allow the pipeline to advance.  If the FU head
                     *  instruction wasn't the inFlightInsts head
                     *  but had already been committed, it would have
                     *  unstalled the pipeline before here */
                    if (inst->fuIndex != noCostFUIndex &&
                        !nonBlockingFuncUnits)
                    {
                        DPRINTF(MinorExecute, "Unstalling %d for inst %s\n", inst->fuIndex, inst->id);
                        funcUnits[inst->fuIndex]->stalled = false;
                    }
                }
            }
        } else {
            DPRINTF(MinorExecute, "No instructions to commit\n");
            completed_inst = false;
        }

        /* All discardable instructions must also be 'completed' by now */
        assert(!(discard_inst && !completed_inst));

        /* Instruction committed but was discarded due to streamSeqNum
         *  mismatch */
        if (discard_inst) {
            DPRINTF(MinorExecute, "Discarding inst: %s as its stream"
                " state was unexpected, expected: %d\n",
                *inst, ex_info.streamSeqNum);

            if (fault == NoFault) {
                cpu.executeStats[thread_id]->numDiscardedOps++;
            }
        }

        /* Mark the mem inst as being in the LSQ */
        if (issued_mem_ref) {
            inst->fuIndex = 0;
            inst->inLSQ = true;
        }

        /* Pop issued (to LSQ) and discarded mem refs from the inFUMemInsts
         *  as they've *definitely* exited the FUs */
        if (completed_inst && inst->isMemRef()) {
            /* The MemRef could have been discarded from the FU or the memory
             *  queue, so just check an FU instruction */
            if (!ex_info.inFUMemInsts->empty() &&
                ex_info.inFUMemInsts->front().inst == inst)
            {
                ex_info.inFUMemInsts->pop();
            }
        }

        if (completed_inst && !(issued_mem_ref && fault == NoFault)) {
            /* Note that this includes discarded insts */
            DPRINTF(MinorExecute, "Completed inst: %s\n", *inst);

            /* Got to the end of a full instruction? */
            ex_info.lastCommitWasEndOfMacroop = inst->isFault() ||
                inst->isLastOpInInst();

            /* lastPredictionSeqNum is kept as a convenience to prevent its
             *  value from changing too much on the minorview display */
            ex_info.lastPredictionSeqNum = inst->id.predictionSeqNum;

            /* Finished with the inst, remove it from the inst queue and
             *  clear its dependencies */
            ex_info.inFlightInsts->pop();

            /* Complete barriers in the LSQ/move to store buffer */
            if (inst->isInst() && inst->staticInst->isFullMemBarrier()) {
                DPRINTF(MinorMem, "Completing memory barrier"
                    " inst: %s committed: %d\n", *inst, committed_inst);
                lsq.completeMemBarrierInst(inst, committed_inst);
            }

            scoreboard[thread_id].clearInstDests(inst, inst->isMemRef());
        }

        /* Handle per-cycle instruction counting */
        if (committed_inst) {
            bool is_no_cost_inst = inst->isNoCostInst();

            /* Don't show no cost instructions as having taken a commit
             *  slot */
            if (debug::MinorTrace && !is_no_cost_inst)
                ex_info.instsBeingCommitted.insts[num_insts_committed] = inst;

            if (!is_no_cost_inst)
                num_insts_committed++;

            if (num_insts_committed == commitLimit)
                DPRINTF(MinorExecute, "Reached inst commit limit\n");

            /* Re-set the time of the instruction if that's required for
             * tracing */
            if (inst->traceData) {
                if (setTraceTimeOnCommit)
                    inst->traceData->setWhen(curTick());
                inst->traceData->dump();
            }

            if (completed_mem_ref)
                num_mem_refs_committed++;

            if (num_mem_refs_committed == memoryCommitLimit)
                DPRINTF(MinorExecute, "Reached mem ref commit limit\n");

            if (fault == NoFault) {
                doInstCommitAccounting(inst);
            }
        }
    }

    /* Commit has stopped at a head it cannot retire this cycle.  If that
     *  head is part-way through a macro-op, the macro-op's other memory
     *  micro-ops need not wait their turn at the head to be sent. */
    if (bundleMemIssue && !only_commit_microops && !discard &&
        fault == NoFault && !branch.isStreamChange())
    {
        issueBundleMemSiblings(thread_id);
    }

    /* ... and if the head it stopped at is a load whose response has simply
     *  not arrived, commit need not sit behind it at all: nothing that
     *  depends on it can issue anyway (its destination stays marked), and
     *  everything that does not depend on it is being held for no reason. */
    if (!only_commit_microops && !discard && fault == NoFault &&
        !branch.isStreamChange())
    {
        retireSentMemRefs(thread_id, branch);
    }
}

bool
Execute::leftFU(const MinorDynInstPtr &inst, Cycles now) const
{
    if (memRefAddressLat != Cycles(0) && inst->isMemRef())
        return inst->issueCycle + memRefAddressLat <= now;
    return inst->fuCompleted && inst->fuCompleteCycle <= now;
}

void
Execute::issueBundleMemSiblings(ThreadID thread_id)
{
    ExecuteThreadInfo &ex_info = executeInfo[thread_id];
    auto &in_flight = *ex_info.inFlightInsts;

    if (in_flight.empty())
        return;

    const MinorDynInstPtr head = in_flight.front().inst;

    if (head->isBubble() || head->isFault() || !head->isInst() ||
        head->isLastOpInInst() ||
        head->id.streamSeqNum != ex_info.streamSeqNum)
    {
        return;
    }

    /* The macro-op must already be executing: an earlier micro-op of it
     *  has committed, or the head itself has been sent to the LSQ.  That is
     *  what makes every older macro-op committed, and -- for an LVX bundle
     *  -- what has taken the bundle's operand snapshot (LvxStaticInst::
     *  prepareMicro), which the sibling's initiateAcc reads from. */
    if (head->pc->microPC() == 0 && !head->inLSQ)
        return;

    /* Nor may a sibling overtake a head that is itself a memory micro-op
     *  still to be sent.  The LSQ answers in the order it was sent to, and
     *  the head commits first: a younger load sent ahead of it sits at the
     *  front of the transfers queue waiting to commit, the head's response
     *  sits behind it, and neither ever moves.  A bundle of four ALU
     *  syllables and two loads -- the shape the AUX decoupling made legal --
     *  has its loads as micro-ops 4 and 5, so the head is part-way through
     *  the macro-op and the test above lets the scan run. */
    if (head->isMemRef() && !head->inLSQ)
        return;

    const Addr base = head->pc->instAddr();
    const Cycles now = cpu.curCycle();

    for (unsigned int i = 1; i < in_flight.occupiedSpace(); i++) {
        MinorDynInstPtr inst = in_flight.at(i).inst;

        if (inst->isBubble() || inst->isFault() || !inst->isInst() ||
            inst->pc->instAddr() != base ||
            inst->id.streamSeqNum != ex_info.streamSeqNum)
        {
            break;
        }

        if (inst->isMemRef() && !inst->inLSQ) {
            /* Sent in order: the first that cannot go stops the scan, so
             *  the LSQ still sees this macro-op's accesses in micro-op
             *  order. */
            if (inst->bundleIssueFailed ||
                !leftFU(inst, now) ||
                inst->extraCommitDelay != Cycles(0) ||
                inst->extraCommitDelayExpr ||
                inst->minimumCommitCycle > now ||
                !lsq.canRequest())
            {
                break;
            }

            if (lsq.getLastMemBarrier(thread_id) != 0 &&
                lsq.getLastMemBarrier(thread_id) < inst->id.execSeqNum)
            {
                break;
            }

            BranchData no_branch;
            Fault fault = NoFault;
            bool committed = false;
            bool issued = false;

            DPRINTF(MinorExecute, "Issuing bundle sibling mem ref: %s"
                " behind head: %s\n", *inst, *head);

            const bool done = commitInst(inst, true, no_branch, fault,
                committed, issued);

            /* A fault, or anything commitInst would want to act on, is
             *  left for the in-order path to meet when this micro-op is the
             *  head. */
            panic_if(!no_branch.isBubble(),
                "%s: bundle sibling mem ref %s raised a branch",
                name(), *inst);

            if (!done || !issued || fault != NoFault) {
                inst->bundleIssueFailed = true;
                break;
            }

            inst->fuIndex = 0;
            inst->inLSQ = true;

            if (!ex_info.inFUMemInsts->empty() &&
                ex_info.inFUMemInsts->front().inst == inst)
            {
                ex_info.inFUMemInsts->pop();
            }
        }

        if (inst->isLastOpInInst())
            break;
    }
}

bool
Execute::canRetireMemRef(const MinorDynInstPtr &inst, ThreadID thread_id)
{
    ExecuteThreadInfo &ex_info = executeInfo[thread_id];

    if (maxRetiredMemRefs == 0 ||
        ex_info.retiredMemInsts.size() >= maxRetiredMemRefs)
    {
        return false;
    }

    if (inst->isBubble() || inst->isFault() || !inst->isInst())
        return false;

    /* Only something already sent: retirement is about not waiting for a
     *  response, not about issuing one early. */
    if (!inst->isMemRef() || !inst->inLSQ)
        return false;

    /* And inLSQ is NOT "sent": it is set when the request is PUSHED, before
     *  translation.  A request still awaiting translation can be aborted by
     *  tryToSendToTransfers -- completed SKIPPED, carrying the untouched
     *  allocate() buffer -- when its instruction turns out to belong to a
     *  squashed stream.  The in-order path then discards the instruction, so
     *  that unfilled packet is never read; retirement has already COMMITTED
     *  it, so completeRetiredMemRefs reads it as data and writes 32 bytes of
     *  uninitialised heap into a register.
     *
     *  That is measured, not argued: a split (line-crossing) load at
     *  pc=0x1040c was retired between its two fragments' translations, the
     *  stream then advanced 197->198, and the load's destination came back
     *  holding a freed std::string ("pu.execute.lsq").  It is also why the
     *  write-after-write interlock below changed the wrong hash without
     *  fixing it: WAW was never the mechanism.
     *
     *  A split load is what exposes it -- a single request's one translation
     *  finishes in the tick it starts, leaving no window -- but the hole is
     *  the premise, not the fragment count.  See
     *  docs/iss-memory-level-parallelism.md Sec.8. */
    if (!lsq.instPastAbortPoint(inst))
        return false;

    /* Being discarded, or answered already -- the in-order path deals with
     *  both, and in the second case costs nothing anyway. */
    if (inst->id.streamSeqNum != ex_info.streamSeqNum)
        return false;
    if (lsq.findResponse(inst))
        return false;


    /* A fault has to be reported where it is still precise. */
    if (inst->translationFault != NoFault)
        return false;

    /* Loads only.  A store's response is what moves it to the store buffer,
     *  an atomic writes as well as reads, and a barrier exists precisely to
     *  hold the queue up. */
    StaticInstPtr si = inst->staticInst;
    if (!si->isLoad() || si->isStore() || si->isAtomic() ||
        si->isFullMemBarrier())
    {
        return false;
    }

    /* The last micro-op of a macro-op is where it decides what executes next
     *  (for LVX, LvxStaticInst::finishBundle writes the next PC), so that
     *  decision has to be made in program order.  An earlier micro-op may go
     *  regardless -- the rest of the macro-op still commits in order behind
     *  it -- and the last one may go when the ISA can settle the end NOW,
     *  which retireSentMemRefs then asks it to do.  Without that this is the
     *  restriction that matters: on a VLIW whose bundle holds nothing but
     *  loads, the LAST micro-op is a load, so refusing it leaves every bundle
     *  still stalled on its final access. */
    if (inst->isLastOpInInst() && !si->canFinishMacroopEarly())
        return false;

    /* Anything already issued is past the scoreboard, so marking the
     *  destination unpredictable at retirement would not hold it: under a
     *  FIXED assumed latency such a consumer may have issued on the promise
     *  that the data would be ready at the ISA's stated cycle, and would then
     *  commit and read a stale register.  So while that promise is being made,
     *  decline to retire anything an in-flight instruction reads.
     *
     *  This is a real cost, not a formality: in a software-pipelined kernel
     *  the consumer of a load is usually in flight already, and the scan then
     *  declines roughly half the retirements (measured on s452: 2515 declined
     *  against 2793 taken), which is most of what retirement was for.
     *
     *  With executeMemRefsAssumeFixedLatency = False no such promise is made
     *  -- markupInstDests marks a memory destination UNPREDICTABLE at issue,
     *  so no consumer can have issued at all -- and the scan is then provably
     *  unnecessary.  That is the configuration retirement is meant for; the
     *  scan is what keeps it merely conservative rather than wrong under the
     *  other one. */
    if (memRefsAssumeFixedLatency) {
        ThreadContext *thread_context = cpu.getContext(thread_id);
        auto &in_flight = *ex_info.inFlightInsts;  /* Queue::at is not const */

        for (unsigned int i = 0; i < in_flight.occupiedSpace(); i++) {
            MinorDynInstPtr other = in_flight.at(i).inst;

            if (other == inst || other->isBubble() || !other->isInst())
                continue;

            /* A reader that has already issued is past the scoreboard, so
             *  the unpredictable mark would not hold it. */
            if (scoreboard[thread_id].instReadsDestsOf(other, inst,
                    thread_context))
            {
                DPRINTF(MinorExecute, "Not retiring %s: in-flight %s reads"
                    " its destination\n", *inst, *other);
                return false;
            }

            /* And a WRITER that has already issued will commit and write
             *  before the response lands, after which this load's own write
             *  would clobber it.  The issue-stage interlock above stops
             *  younger writers from STARTING; this stops a retirement when one
             *  is already under way.  Missing this half is what made
             *  retirement compute wrong answers on vectorized code, where a
             *  loop writes the same register every iteration. */
            if (scoreboard[thread_id].instWritesDestsOf(other, inst,
                    thread_context))
            {
                DPRINTF(MinorExecute, "Not retiring %s: in-flight %s writes"
                    " its destination\n", *inst, *other);
                return false;
            }
        }
    }

    return true;
}

void
Execute::retireSentMemRefs(ThreadID thread_id, BranchData &branch)
{
    ExecuteThreadInfo &ex_info = executeInfo[thread_id];
    auto &in_flight = *ex_info.inFlightInsts;

    while (!in_flight.empty()) {
        MinorDynInstPtr inst = in_flight.front().inst;

        if (!canRetireMemRef(inst, thread_id))
            break;

        DPRINTF(MinorExecute, "Retiring sent mem ref ahead of its response:"
            " %s\n", *inst);

        /* If this ends its macro-op, the macro-op's end has to be settled
         *  before anything younger commits and sets its own next PC.
         *  canRetireMemRef has already asked whether that is possible. */
        bool ends_macroop = inst->isLastOpInInst();

        /* Whatever per-macro-op state this access's completion will need has
         *  to outlive the macro-op's commit now.  Through the ThreadContext:
         *  building an ExecContext would set the thread's PC to this
         *  instruction's (see minor/exec_context.hh), and for a micro-op that
         *  does NOT end its macro-op nothing here would put it back. */
        inst->staticInst->retainMacroopState(cpu.getContext(thread_id));

        /* If this ends its macro-op, the end has to be settled before anything
         *  younger commits and sets its own next PC.  canRetireMemRef has
         *  already asked whether that is possible.  Here an ExecContext IS
         *  wanted: finishBundle reads the PC it sets and stages the next one
         *  on top of it, and tryToBranch below then advances onto it. */
        if (ends_macroop) {
            ExecContext context(cpu, *cpu.threads[thread_id], *this, inst);

            inst->staticInst->finishMacroopEarly(&context);
            ex_info.lastCommitWasEndOfMacroop = true;
        }

        /* Before it leaves: no consumer may now issue until the data is
         *  actually written.  markupInstDests promised the ISA's fixed
         *  latency at issue (executeMemRefsAssumeFixedLatency), and that
         *  promise has just turned out to be optimistic, so withdraw it.
         *  Balanced by the clearInstDests in completeRetiredMemRefs. */
        scoreboard[thread_id].markUnpredictableDests(inst);

        ex_info.lastPredictionSeqNum = inst->id.predictionSeqNum;
        in_flight.pop();

        ex_info.retiredMemInsts.push_back(inst);

        /* Deliberately NOT clearInstDests here.  The destination is written
         *  when the response arrives, so it must stay marked until then --
         *  that is what keeps a dependent waiting the real latency while
         *  everything independent goes on.  completeRetiredMemRefs clears it.
         */

        /* It has definitely left the FUs. */
        if (!ex_info.inFUMemInsts->empty() &&
            ex_info.inFUMemInsts->front().inst == inst)
        {
            ex_info.inFUMemInsts->pop();
        }

        /* Settle where execution goes after this instruction HERE, while it
         *  is still the oldest thing in the machine.  tryToBranch advances
         *  the thread PC as well as emitting any redirect, so leaving it to
         *  the response would act on a PC that younger bundles have already
         *  moved past -- which is what the panic in completeRetiredMemRefs
         *  caught.  Only for the micro-op that ends a macro-op; the others
         *  leave the PC where it is. */
        if (ends_macroop) {
            tryToBranch(inst, NoFault, branch);

            /* A redirect squashes everything younger, so stop retiring. */
            if (branch.isStreamChange())
                break;
        }
    }
}

void
Execute::completeRetiredMemRefs(ThreadID thread_id, BranchData &branch)
{
    ExecuteThreadInfo &ex_info = executeInfo[thread_id];

    /* In order: the LSQ answers in the order it was given the requests, and
     *  these were retired in that same order. */
    while (!ex_info.retiredMemInsts.empty()) {
        MinorDynInstPtr inst = ex_info.retiredMemInsts.front();
        LSQ::LSQRequestPtr response = lsq.findResponse(inst);

        if (!response)
            break;

        /* canRetireMemRef now retires only a request past its abort point, so
         *  a SKIPPED one cannot reach here.  Before that gate it could, and
         *  the result was a silent wrong answer -- the packet's untouched
         *  allocate() buffer read as data.  Loud, therefore, not defensive. */
        panic_if(response->skippedMemAccess(),
            "%s: retired mem ref %s completed with a skipped request: its"
            " packet was never filled", name(), *inst);

        Fault fault = NoFault;
        BranchData no_branch;

        DPRINTF(MinorExecute, "Completing retired mem ref: %s\n", *inst);

        /* handleMemResponse builds an ExecContext, and that SETS THE THREAD'S
         *  PC to this instruction's.  The ordinary path ends in tryToBranch,
         *  which advances it again; this one settled the macro-op's end back
         *  at retirement and suppresses tryToBranch, so nothing would restore
         *  it and execution would resume from a retired micro-op's address.
         *  Same save/restore executeMemRefInst does around initiateAcc. */
        ThreadContext *thread = cpu.getContext(thread_id);
        std::unique_ptr<PCStateBase> old_pc(thread->pcState().clone());

        /* Pops the response itself.  No branch: this macro-op's end was
         *  settled at retirement (retireSentMemRefs). */
        handleMemResponse(inst, response, no_branch, fault, false);

        /* Neither can be made precise once younger instructions have
         *  committed, so they are a panic rather than a wrong answer.
         *  canRetireMemRef is what has to keep them unreachable: plain loads
         *  only, translation already clean, and never a macro-op's last
         *  micro-op. */
        panic_if(!no_branch.isBubble(),
            "%s: retired mem ref %s raised a branch at completion",
            name(), *inst);
        panic_if(fault != NoFault,
            "%s: retired mem ref %s faulted at completion (%s); younger"
            " instructions have already committed",
            name(), *inst, fault->name());

        thread->pcState(*old_pc);

        /* The state its completion needed may go now. */
        inst->staticInst->releaseMacroopState(thread);

        /* Now the data is written, so dependents may issue. */
        scoreboard[thread_id].clearInstDests(inst, inst->isMemRef());

        ex_info.retiredMemInsts.pop_front();
        doInstCommitAccounting(inst);
    }

    /* `branch' is untouched: a load does not redirect. */
    (void)branch;
}

bool
Execute::isInbetweenInsts(ThreadID thread_id) const
{
    return executeInfo[thread_id].lastCommitWasEndOfMacroop &&
        !lsq.accessesInFlight();
}

void
Execute::evaluate()
{
    if (!inp.outputWire->isBubble())
        inputBuffer[inp.outputWire->threadId].setTail(*inp.outputWire);

    BranchData &branch = *out.inputWire;

    unsigned int num_issued = 0;

    /* Do all the cycle-wise activities for dcachePort here to potentially
     *  free up input spaces in the LSQ's requests queue */
    lsq.step();

    /* Write back any retired load whose response has come in, before commit
     *  runs this cycle: it may be what a stalled instruction is waiting for. */
    for (ThreadID tid = 0; tid < cpu.numThreads; tid++) {
        if (!executeInfo[tid].retiredMemInsts.empty()) {
            BranchData discard_branch;
            completeRetiredMemRefs(tid, discard_branch);
        }
    }

    /* Check interrupts first.  Will halt commit if interrupt found */
    bool interrupted = false;
    ThreadID interrupt_tid = checkInterrupts(branch, interrupted);

    if (interrupt_tid != InvalidThreadID) {
        /* Signalling an interrupt this cycle, not issuing/committing from
         * any other threads */
    } else if (!branch.isBubble()) {
        /* It's important that this is here to carry Fetch1 wakeups to Fetch1
         *  without overwriting them */
        DPRINTF(MinorInterrupt, "Execute skipping a cycle to allow old"
            " branch to complete\n");
    } else {
        ThreadID commit_tid = getCommittingThread();

        if (commit_tid != InvalidThreadID) {
            ExecuteThreadInfo& commit_info = executeInfo[commit_tid];

            DPRINTF(MinorExecute, "Attempting to commit [tid:%d]\n",
                    commit_tid);
            /* commit can set stalled flags observable to issue and so *must* be
             *  called first */
            if (commit_info.drainState != NotDraining) {
                if (commit_info.drainState == DrainCurrentInst) {
                    /* Commit only micro-ops, don't kill anything else */
                    commit(commit_tid, true, false, branch);

                    if (isInbetweenInsts(commit_tid))
                        setDrainState(commit_tid, DrainHaltFetch);

                    /* Discard any generated branch */
                    branch = BranchData::bubble();
                } else if (commit_info.drainState == DrainAllInsts) {
                    /* Kill all instructions */
                    while (getInput(commit_tid))
                        popInput(commit_tid);
                    commit(commit_tid, false, true, branch);
                }
            } else {
                /* Commit micro-ops only if interrupted.  Otherwise, commit
                 *  anything you like */
                DPRINTF(MinorExecute, "Committing micro-ops for interrupt[tid:%d]\n",
                        commit_tid);
                bool only_commit_microops = interrupted &&
                                            hasInterrupt(commit_tid);
                commit(commit_tid, only_commit_microops, false, branch);
            }

            /* Halt fetch, but don't do it until we have the current instruction in
             *  the bag */
            if (commit_info.drainState == DrainHaltFetch) {
                updateBranchData(commit_tid, BranchData::HaltFetch,
                        MinorDynInst::bubble(),
                        cpu.getContext(commit_tid)->pcState(), branch);

                cpu.wakeupOnEvent(Pipeline::ExecuteStageId);
                setDrainState(commit_tid, DrainAllInsts);
            }
        }
        ThreadID issue_tid = getIssuingThread();
        /* This will issue merrily even when interrupted in the sure and
         *  certain knowledge that the interrupt with change the stream */
        if (issue_tid != InvalidThreadID) {
            DPRINTF(MinorExecute, "Attempting to issue [tid:%d]\n",
                    issue_tid);
            num_issued = issue(issue_tid);
        }

    }

    /* Run logic to step functional units + decide if we are active on the next
     * clock cycle */
    std::vector<MinorDynInstPtr> next_issuable_insts;
    bool can_issue_next = false;

    for (ThreadID tid = 0; tid < cpu.numThreads; tid++) {
        /* Find the next issuable instruction for each thread and see if it can
           be issued */
        if (getInput(tid)) {
            unsigned int input_index = executeInfo[tid].inputIndex;
            MinorDynInstPtr inst = getInput(tid)->insts[input_index];
            if (inst->isFault()) {
                can_issue_next = true;
            } else if (!inst->isBubble()) {
                next_issuable_insts.push_back(inst);
            }
        }
    }

    bool becoming_stalled = true;

    /* Advance the pipelines and note whether they still need to be
     * advanced */
    for (unsigned int i = 0; i < numFuncUnits; i++) {
        FUPipeline *fu = funcUnits[i];
        fu->advance();

        /* If we need to tick again, the pipeline will have been left or set
         * to be unstalled */
        if (fu->occupancy !=0 && !fu->stalled)
            becoming_stalled = false;

        /* Could we possibly issue the next instruction from any thread?
         * This is quite an expensive test and is only used to determine
         * if the CPU should remain active, only run it if we aren't sure
         * we are active next cycle yet */
        for (auto inst : next_issuable_insts) {
            if (!fu->stalled && fu->provides(inst->staticInst->opClass()) &&
                scoreboard[inst->id.threadId].canInstIssue(inst,
                    NULL, NULL, cpu.curCycle() + Cycles(1),
                    cpu.getContext(inst->id.threadId))) {
                can_issue_next = true;
                break;
            }
        }
    }

    bool head_inst_might_commit = false;

    /* Could the head in flight insts be committed */
    for (auto const &info : executeInfo) {
        if (!info.inFlightInsts->empty()) {
            const QueuedInst &head_inst = info.inFlightInsts->front();

            if (head_inst.inst->isNoCostInst()) {
                head_inst_might_commit = true;
            } else if (nonBlockingFuncUnits) {
                if (head_inst.inst->fuCompleted ||
                    (memRefAddressLat != Cycles(0) &&
                     head_inst.inst->isMemRef() &&
                     !head_inst.inst->inLSQ) ||
                    lsq.findResponse(head_inst.inst))
                {
                    head_inst_might_commit = true;
                    break;
                }
            } else {
                FUPipeline *fu = funcUnits[head_inst.inst->fuIndex];
                if ((fu->stalled &&
                     fu->front().inst->id == head_inst.inst->id) ||
                     lsq.findResponse(head_inst.inst))
                {
                    head_inst_might_commit = true;
                    break;
                }
            }
        }
    }

    /* Drain the store buffer last, once commit has sent this cycle's loads:
     *  see LSQ::stepStoreBuffer. */
    lsq.stepStoreBuffer();

    /* A taken branch's bubble is itself a reason to tick: issue is held off
     * until a cycle that has to arrive.  Without this the CPU can go to
     * sleep mid-bubble with nothing else pending -- the front end squashed
     * by that very branch, so no input, and the pipeline drained, so nothing
     * in flight -- and then nothing exists to wake it again.  That is a
     * deadlock, not a slow simulation: it froze PolyBench's correlation
     * kernel at a fixed cycle count, reached only when a bubble and a fully
     * drained pipeline coincide, which no micro test did. */
    bool bubble_pending = false;
    for (const auto &info : executeInfo) {
        if (cpu.curCycle() < info.issueBubbleUntil) {
            bubble_pending = true;
            break;
        }
    }

    DPRINTF(Activity, "Need to tick num issued insts: %s%s%s%s%s%s%s\n",
       (num_issued != 0 ? " (issued some insts)" : ""),
       (becoming_stalled ? "(becoming stalled)" : "(not becoming stalled)"),
       (can_issue_next ? " (can issued next inst)" : ""),
       (head_inst_might_commit ? "(head inst might commit)" : ""),
       (lsq.needsToTick() ? " (LSQ needs to tick)" : ""),
       (interrupted ? " (interrupted)" : ""),
       (bubble_pending ? " (taken-branch bubble)" : ""));

    bool need_to_tick =
       bubble_pending || /* Issue is held off until a cycle still to come */
       num_issued != 0 || /* Issued some insts this cycle */
       !becoming_stalled || /* Some FU pipelines can still move */
       can_issue_next || /* Can still issue a new inst */
       head_inst_might_commit || /* Could possible commit the next inst */
       lsq.needsToTick() || /* Must step the dcache port */
       interrupted; /* There are pending interrupts */

    if (!need_to_tick) {
        DPRINTF(Activity, "The next cycle might be skippable as there are no"
            " advanceable FUs\n");
    }

    /* Wake up if we need to tick again */
    if (need_to_tick)
        cpu.wakeupOnEvent(Pipeline::ExecuteStageId);

    /* Note activity of following buffer */
    if (!branch.isBubble())
        cpu.activityRecorder->activity();

    /* Make sure the input (if any left) is pushed */
    if (!inp.outputWire->isBubble())
        inputBuffer[inp.outputWire->threadId].pushTail();
}

ThreadID
Execute::checkInterrupts(BranchData& branch, bool& interrupted)
{
    ThreadID tid = interruptPriority;
    /* Evaluate interrupts in round-robin based upon service */
    do {
        /* Has an interrupt been signalled?  This may not be acted on
         *  straighaway so this is different from took_interrupt */
        bool thread_interrupted = false;

        if (FullSystem && cpu.getInterruptController(tid)) {
            /* This is here because it seems that after drainResume the
             * interrupt controller isn't always set */
            thread_interrupted = executeInfo[tid].drainState == NotDraining &&
                isInterrupted(tid);
            interrupted = interrupted || thread_interrupted;
        } else {
            DPRINTF(MinorInterrupt, "No interrupt controller\n");
        }
        DPRINTF(MinorInterrupt, "[tid:%d] thread_interrupted?=%d isInbetweenInsts?=%d\n",
                tid, thread_interrupted, isInbetweenInsts(tid));
        /* Act on interrupts */
        if (thread_interrupted && isInbetweenInsts(tid)) {
            if (takeInterrupt(tid, branch)) {
                interruptPriority = tid;
                return tid;
            }
        } else {
            tid = (tid + 1) % cpu.numThreads;
        }
    } while (tid != interruptPriority);

    return InvalidThreadID;
}

bool
Execute::hasInterrupt(ThreadID thread_id)
{
    if (FullSystem && cpu.getInterruptController(thread_id)) {
        return executeInfo[thread_id].drainState == NotDraining &&
               isInterrupted(thread_id);
    }

    return false;
}

void
Execute::minorTrace() const
{
    std::ostringstream insts;
    std::ostringstream stalled;

    executeInfo[0].instsBeingCommitted.reportData(insts);
    lsq.minorTrace();
    inputBuffer[0].minorTrace();
    scoreboard[0].minorTrace();

    /* Report functional unit stalling in one string */
    unsigned int i = 0;
    while (i < numFuncUnits)
    {
        stalled << (funcUnits[i]->stalled ? '1' : 'E');
        i++;
        if (i != numFuncUnits)
            stalled << ',';
    }

    minor::minorTrace("insts=%s inputIndex=%d streamSeqNum=%d"
        " stalled=%s drainState=%d isInbetweenInsts=%d\n",
        insts.str(), executeInfo[0].inputIndex, executeInfo[0].streamSeqNum,
        stalled.str(), executeInfo[0].drainState, isInbetweenInsts(0));

    std::for_each(funcUnits.begin(), funcUnits.end(),
        std::mem_fn(&FUPipeline::minorTrace));

    executeInfo[0].inFlightInsts->minorTrace();
    executeInfo[0].inFUMemInsts->minorTrace();
}

inline ThreadID
Execute::getCommittingThread()
{
    std::vector<ThreadID> priority_list;

    switch (cpu.threadPolicy) {
      case enums::SingleThreaded:
          return 0;
      case enums::RoundRobin:
          priority_list = cpu.roundRobinPriority(commitPriority);
          break;
      case enums::Random:
          priority_list = cpu.randomPriority();
          break;
      default:
          panic("Invalid thread policy");
    }

    for (auto tid : priority_list) {
        ExecuteThreadInfo &ex_info = executeInfo[tid];
        bool can_commit_insts = !ex_info.inFlightInsts->empty();
        if (can_commit_insts) {
            QueuedInst *head_inflight_inst = &(ex_info.inFlightInsts->front());
            MinorDynInstPtr inst = head_inflight_inst->inst;

            can_commit_insts = can_commit_insts &&
                (!inst->inLSQ || (lsq.findResponse(inst) != NULL));

            if (!inst->inLSQ) {
                bool can_transfer_mem_inst = false;
                if (!ex_info.inFUMemInsts->empty() && lsq.canRequest()) {
                    const MinorDynInstPtr head_mem_ref_inst =
                        ex_info.inFUMemInsts->front().inst;
                    FUPipeline *fu = funcUnits[head_mem_ref_inst->fuIndex];
                    const MinorDynInstPtr &fu_inst = fu->front().inst;
                    can_transfer_mem_inst =
                        !fu_inst->isBubble() &&
                         fu_inst->id.threadId == tid &&
                         !fu_inst->inLSQ &&
                         fu_inst->canEarlyIssue &&
                         inst->id.execSeqNum > fu_inst->instToWaitFor;
                }

                bool can_execute_fu_inst = inst->fuIndex == noCostFUIndex;
                if (can_commit_insts && !can_transfer_mem_inst &&
                        inst->fuIndex != noCostFUIndex)
                {
                    if (nonBlockingFuncUnits) {
                        /* The instruction is not parked at its FU's end any
                         *  more; it carries the cycle it completed. */
                        can_execute_fu_inst =
                            leftFU(inst, cpu.curCycle());
                    } else {
                        QueuedInst& fu_inst =
                            funcUnits[inst->fuIndex]->front();
                        can_execute_fu_inst = !fu_inst.inst->isBubble() &&
                            fu_inst.inst->id == inst->id;
                    }
                }

                can_commit_insts = can_commit_insts &&
                    (can_transfer_mem_inst || can_execute_fu_inst);
            }
        }


        if (can_commit_insts) {
            commitPriority = tid;
            return tid;
        }
    }

    return InvalidThreadID;
}

inline ThreadID
Execute::getIssuingThread()
{
    std::vector<ThreadID> priority_list;

    switch (cpu.threadPolicy) {
      case enums::SingleThreaded:
          return 0;
      case enums::RoundRobin:
          priority_list = cpu.roundRobinPriority(issuePriority);
          break;
      case enums::Random:
          priority_list = cpu.randomPriority();
          break;
      default:
          panic("Invalid thread scheduling policy.");
    }

    for (auto tid : priority_list) {
        if (getInput(tid)) {
            issuePriority = tid;
            return tid;
        }
    }

    return InvalidThreadID;
}

void
Execute::drainResume()
{
    DPRINTF(Drain, "MinorExecute drainResume\n");

    for (ThreadID tid = 0; tid < cpu.numThreads; tid++) {
        setDrainState(tid, NotDraining);
    }

    cpu.wakeupOnEvent(Pipeline::ExecuteStageId);
}

std::ostream &operator <<(std::ostream &os, Execute::DrainState state)
{
    switch (state)
    {
        case Execute::NotDraining:
          os << "NotDraining";
          break;
        case Execute::DrainCurrentInst:
          os << "DrainCurrentInst";
          break;
        case Execute::DrainHaltFetch:
          os << "DrainHaltFetch";
          break;
        case Execute::DrainAllInsts:
          os << "DrainAllInsts";
          break;
        default:
          os << "Drain-" << static_cast<int>(state);
          break;
    }

    return os;
}

void
Execute::setDrainState(ThreadID thread_id, DrainState state)
{
    DPRINTF(Drain, "setDrainState[%d]: %s\n", thread_id, state);
    executeInfo[thread_id].drainState = state;
}

unsigned int
Execute::drain()
{
    DPRINTF(Drain, "MinorExecute drain\n");

    for (ThreadID tid = 0; tid < cpu.numThreads; tid++) {
        if (executeInfo[tid].drainState == NotDraining) {
            cpu.wakeupOnEvent(Pipeline::ExecuteStageId);

            /* Go to DrainCurrentInst if we're between microops
             * or waiting on an unbufferable memory operation.
             * Otherwise we can go straight to DrainHaltFetch
             */
            if (isInbetweenInsts(tid))
                setDrainState(tid, DrainHaltFetch);
            else
                setDrainState(tid, DrainCurrentInst);
        }
    }
    return (isDrained() ? 0 : 1);
}

bool
Execute::isDrained()
{
    if (!lsq.isDrained())
        return false;

    for (ThreadID tid = 0; tid < cpu.numThreads; tid++) {
        if (!inputBuffer[tid].empty() ||
            !executeInfo[tid].inFlightInsts->empty()) {

            return false;
        }
    }

    return true;
}

Execute::~Execute()
{
    for (unsigned int i = 0; i < numFuncUnits; i++)
        delete funcUnits[i];

    for (ThreadID tid = 0; tid < cpu.numThreads; tid++)
        delete executeInfo[tid].inFlightInsts;
}

bool
Execute::instIsRightStream(MinorDynInstPtr inst)
{
    return inst->id.streamSeqNum == executeInfo[inst->id.threadId].streamSeqNum;
}

bool
Execute::instIsHeadInst(MinorDynInstPtr inst)
{
    bool ret = false;

    if (!executeInfo[inst->id.threadId].inFlightInsts->empty())
        ret = executeInfo[inst->id.threadId].inFlightInsts->front().inst->id == inst->id;

    return ret;
}

MinorCPU::MinorCPUPort &
Execute::getDcachePort()
{
    return lsq.getDcachePort();
}

Execute::IssueStats::IssueStats(MinorCPU *cpu)
    : statistics::Group(cpu),
      ADD_STAT(issuedInstType, statistics::units::Count::get(),
               "Number of instructions issued per FU type, per thread")
{
    issuedInstType.init(cpu->numThreads, enums::Num_OpClass)
        .flags(statistics::total | statistics::pdf | statistics::dist);
    issuedInstType.ysubnames(enums::OpClassStrings);
}

} // namespace minor
} // namespace gem5
