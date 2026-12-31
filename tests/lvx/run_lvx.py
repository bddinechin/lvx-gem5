# Minimal LVX SE-mode run config for gem5.
# Usage: build/LVX/gem5.opt run_lvx.py <elf>
#
# CPU model is chosen by the LVX_CPU env var: "atomic" (default, functional and
# fast -- what the differential validation harness uses), "timing" (functional +
# memory-system timing), or "minor" (in-order pipeline; consumes the instruction
# register-dependency lists to produce cycle-accurate-ish timing -- much slower).
#
# LVX_WAIT_GDB=1 makes the ISS stop before the first instruction and wait for
# lvx-mbr-gdb to attach on gem5's --remote-gdb-port (default 7000).  The stub
# itself is always built and always listening; this only decides whether the
# simulation waits for a connection, which is what you want when the bug is in
# the first few bundles.  See validation/dejagnu/lvx-iss-gdb.exp and
# validation/gdb-iss.sh.
#
# LVX_TAKEN_BUBBLE overrides the taken-branch penalty of the "minor" model,
# whose default is the architectural LVX_MIN_TAKEN (Processor@minTaken, via the
# generated lvx_stages.py).  It exists to *measure* that penalty: running the
# same binary at 0 and at the real value isolates it exactly, which is how
# tests/lvx/diff/check_timing.sh pins it.  Do not set it for a performance run.
import os
import sys

import m5
from m5.objects import *

elf = sys.argv[1]
cpu_kind = os.environ.get("LVX_CPU", "atomic").lower()

system = System()
# 1 GHz is the LVX core clock, and lvx-newlib's _LVX_CPU_FREQ
# (newlib/libc/sys/mbr/include/mbr/lvx/cpu.h) must equal it: that constant is
# what clock(), times(), gettimeofday() and nanosleep() divide the cycle
# counter by, so a disagreement makes every guest-visible elapsed time wrong by
# the ratio -- silently, because all four divide by the same constant and so
# agree with each other. It was 800 MHz (inherited from KVX) against this
# 1 GHz until 2026-10-09, i.e. 1.25x too large. Change one, change both.
system.clk_domain = SrcClockDomain(clock="1GHz",
                                   voltage_domain=VoltageDomain())
# Atomic memory for the functional CPUs; timing memory for the pipeline model.
system.mem_mode = "atomic" if cpu_kind == "atomic" else "timing"

# Interrupt input pins, for the trap tests.
#
# SE mode has nothing to drive them -- no CLINT, and mtime is a platform
# register rather than a core one (ADR 0011) -- so a test raises them through
# the LvxInterrupts parameters rather than from guest code.  LVX_POST_PINS is a
# mask in mip's own bit positions (MSI 3, MTI 7, MEI 11) and LVX_POST_TICK is
# when; both default to off, so every other test is unaffected.
_post_pins = int(os.environ.get("LVX_POST_PINS", "0"), 0)
_post_tick = int(os.environ.get("LVX_POST_TICK", "0"), 0)
system.mem_ranges = [AddrRange("512MB")]

if cpu_kind == "minor":
    cpu = LvxMinorCPU()
    bubble = os.environ.get("LVX_TAKEN_BUBBLE")
    if bubble is not None:
        cpu.takenBranchBubble = int(bubble)
    # LVX_MINOR_PARAMS="name=value,..." overrides any other minor parameter,
    # for attributing a cycle count to one of them. Integers and the two bool
    # spellings; anything else is a typo and should fail loudly rather than be
    # set to a string. Like LVX_TAKEN_BUBBLE, this is for measurement -- do
    # not set it for a performance run.
    extra = os.environ.get("LVX_MINOR_PARAMS")
    if extra:
        for item in extra.split(","):
            name, _, value = item.partition("=")
            name, value = name.strip(), value.strip()
            if value in ("True", "False"):
                setattr(cpu, name, value == "True")
            else:
                setattr(cpu, name, int(value))
elif cpu_kind == "timing":
    cpu = LvxTimingSimpleCPU()
else:
    cpu = LvxAtomicSimpleCPU()
system.cpu = cpu

system.membus = SystemXBar()


# Minimal L1 caches on the timing path so a MinorCPU cycle count reflects the
# core pipeline (dependency stalls + FU latencies -- what the register lists
# drive) rather than being dominated by uncached instruction-fetch DRAM latency.
# The atomic CPU needs none (atomic memory has no timing).
class _L1(Cache):
    # 8-way, so 32kB of 64-byte lines is 64 sets. Replacement is gem5's
    # default LRU; there is no prefetcher.
    assoc = 8
    tag_latency = 1
    data_latency = 1
    response_latency = 1
    mshrs = 4
    # 16 and not gem5's inherited 8: a 64-byte line holds EIGHT doubles and the
    # core issues two accesses a cycle, so eight references to one line in
    # flight is reached by any loop that walks an array -- at which point the
    # MSHR's target list is full and the cache blocks every other access,
    # including the first touch of the NEXT line.  On
    # tests/lvx/diff/issue_period_stream.s that was 130.7 blocked cycles a
    # trip out of 136.7, holding concurrent fills at 1.00 and serialising two
    # fills that have nothing to do with each other.  At 16 the blocking
    # disappears, the trip costs 44.3 and 3.26 fills overlap.  Invisible until
    # executeMaxRetiredMemRefs stopped commit from blocking first, which is
    # why raising this on its own changed nothing when it was tried.
    tgts_per_mshr = 16
    # Honour Request::NO_ALLOCATE, which the shim sets on a `.u'/`.us' load:
    # the line is not installed here, but one already here is still read. Only
    # this level honours it -- the L2 below must not, or the access would fall
    # through the whole hierarchy to DRAM, which is UNCACHEABLE and three
    # times the cost the description gives a MemoryLevel=2 access.
    honour_no_allocate = True


# A second level, because the description says there is one. The `variant'
# modifier's `.u' carries MemoryLevel=2: the load goes to the next level
# without touching L1, and pays for that by committing at SR -- 15 cycles
# against 3. Two numbers, two levels. Until 2026-10-21 the configuration had
# an L1 and then DRAM, so an L1 miss cost about 48 cycles where the
# architecture has something at 15, and the ISS asserted the 15 from the
# description instead of producing it.
#
# The latencies are calibrated so that the architectural numbers fall out: an
# L1 hit near 3 cycles (CR - RR) and an L1 miss that hits here near 15
# (SR - RR). They are a modelling choice; what is not a choice is that there
# are two levels and roughly what each costs, which the description fixes.
#
# Calibrated against a *behaviour* rather than a derived latency, because the
# derived one misled once already. The target is that a load sourced from this
# level costs what the flat 15-cycle functional unit of a `.u' load charges:
# on check_hierarchy.sh's loop (7 bundles, the value used 4 bundles later)
# `ld.u' hitting L1 is charged its 15 and costs 20.92 cycles a trip, so an
# `ld' sourced from here should cost the same. Measured: 11/11/3 gave 22.07
# and 10/10/2 gives 20.93.
#
# The 1.15 a trip that 11/11/3 cost above the flat 15 was briefly read as the
# price of a `.u' load bypassing L1 -- it was this residual. Keeping the two
# in agreement is what makes that misreading impossible: a load from level 2
# and a `.u' load now cost the same thing, which is what the description says
# they are.
class _L2(Cache):
    assoc = 16
    tag_latency = 10
    data_latency = 10
    response_latency = 2
    mshrs = 16
    tgts_per_mshr = 8


if cpu_kind == "atomic":
    cpu.icache_port = system.membus.cpu_side_ports
    cpu.dcache_port = system.membus.cpu_side_ports
else:
    cpu.icache = _L1(size="32kB")
    # 32 MSHRs on the data side, matching the 32-deep load return queue
    # (LvxCPU.py's LSQ sizing): with the default 4, no more than four misses
    # could be outstanding however deep the core's queue.
    cpu.dcache = _L1(size="32kB", mshrs=32)
    # The two loads of one bundle hit in the same cycle, and the cache's
    # response queue otherwise answers them a tick apart, so the Minor LSQ
    # (which looks on clock edges) saw the second a cycle late: +1 cycle per
    # two-load bundle, an ISS artefact.  LVX_SAME_TICK=0 restores the old
    # timing for an A/B comparison.  An ISS built before the parameter
    # existed rejects the assignment, and keeps its old timing.
    if os.environ.get("LVX_SAME_TICK", "1") != "0":
        try:
            cpu.dcache.same_tick_responses = True
        except AttributeError:
            pass
    cpu.icache.cpu_side = cpu.icache_port
    cpu.dcache.cpu_side = cpu.dcache_port
    system.l2bus = L2XBar()
    cpu.icache.mem_side = system.l2bus.cpu_side_ports
    cpu.dcache.mem_side = system.l2bus.cpu_side_ports
    system.l2cache = _L2(size="256kB")
    system.l2cache.cpu_side = system.l2bus.mem_side_ports
    system.l2cache.mem_side = system.membus.cpu_side_ports
cpu.createInterruptController()

system.mem_ctrl = MemCtrl()
system.mem_ctrl.dram = DDR3_1600_8x8(range=system.mem_ranges[0])
system.mem_ctrl.port = system.membus.mem_side_ports
system.system_port = system.membus.cpu_side_ports

system.workload = SEWorkload.init_compatible(elf)
# The debugger port, and whether to wait for a connection.  Both live on the
# Workload, not the CPU: Workload::startup() is what blocks on gdb->connect().
#
# gem5's own --remote-gdb-port only sets m5.options; nothing reads it unless a
# config does, so honour it here rather than leaving the flag silently inert
# (it looks like it works, and the stub listens on the param's 7000 instead).
# The socket also needs --listener-mode=on when gem5 is not interactive, which
# is every scripted run: "auto" disables listeners and the stub then panics in
# hostSocket() rather than waiting.
if getattr(m5.options, "remote_gdb_port", None):
    system.workload.remote_gdb_port = m5.options.remote_gdb_port
if os.environ.get("LVX_WAIT_GDB", "0") not in ("0", "", "no"):
    system.workload.wait_for_remote_gdb = True
process = Process()
# argv[0] is the ELF, and anything after the script's own argument is the
# guest's.  The stack block that carries them is built by
# LvxISA::Process::argsInit.
process.cmd = [elf] + sys.argv[2:]
cpu.workload = process
cpu.createThreads()

# AFTER createThreads(): the interrupts objects do not exist before it, so
# setting these earlier wrote nothing and config.ini showed post_tick=0.
if _post_tick:
    for t in cpu.isa:
        t.post_pins = _post_pins
        t.post_tick = _post_tick

root = Root(full_system=False, system=system)
m5.instantiate()
print("== LVX gem5 (%s): beginning execution of %s ==" % (cpu_kind, elf))
exit_event = m5.simulate()
ticks = m5.curTick()
cycles = ticks // 1000  # 1 GHz clock, gem5 default 1 ps/tick => 1000 ticks/cycle
print("== Exiting @ tick %d (%d cycles): %s (code=%d) =="
      % (ticks, cycles, exit_event.getCause(), exit_event.getCode()))
