# LVX ISA support for gem5.
# SPDX-License-Identifier: BSD-3-Clause

from m5.objects.BaseISA import BaseISA
from m5.params import Param, Tick


class LvxISA(BaseISA):
    type = "LvxISA"
    cxx_class = "gem5::LvxISA::ISA"
    cxx_header = "arch/lvx/isa.hh"

    # The machine interrupt input pins, raised at a tick.
    #
    # ON THE ISA AND NOT ON LvxInterrupts, where they belong, because
    # BaseCPU::checkInterrupts is `FullSystem && interrupts[tid]->
    # checkInterrupts()': gem5 never polls an interrupt controller in SE mode,
    # so a pin raised there is never seen.  The ISS asks ISA::pendingInterrupt
    # for itself at each bundle, so that is where a pin has to arrive.
    #
    # They exist only to make interrupt delivery testable before a platform
    # exists -- there is no CLINT, and mtime is platform rather than core
    # (ADR 0011).  post_pins is a mask in mip's own bit positions (MSI 3, MTI 7,
    # MEI 11); post_tick is when, 0 meaning never.
    post_pins = Param.UInt64(0, "interrupt pins to raise at post_tick")
    post_tick = Param.Tick(0, "tick at which to raise post_pins; 0 = never")
