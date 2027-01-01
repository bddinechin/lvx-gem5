/*
 * LVX ISA support for gem5.
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The PC state: a bundle-granular PC with a micro-PC for its syllables, plus
 * the three things a fetch unit has to carry that a plain PC does not -- the
 * bundle's byte size, the RISC-V (PS.RV) fetch mode, and how the last redirect
 * is to be charged.
 */

#ifndef __ARCH_LVX_PCSTATE_HH__
#define __ARCH_LVX_PCSTATE_HH__

#include "arch/generic/pcstate.hh"

namespace gem5
{
namespace LvxISA
{

// LVX executes VLIW bundles. Modeling choice (see PORTING-PLAN / Layer C):
//   * a fetched bundle is the macroop; pc() is the bundle base address;
//   * the instructions within the bundle are microops, indexed by upc();
//   * pc advances by the whole bundle's byte size once the last microop ends.
//
// Because LVX is PC-relative on each instruction's *own* first syllable, each
// LvxStaticInst carries its syllable offset within the bundle; the runtime
// shim forms that instruction's PC as pc() + offset for PC-relative behavior.
// (So this PCState tracks the bundle; per-instruction PC is derived, not
// stored here.)
class PCState : public GenericISA::UPCState<4>
{
  protected:
    typedef GenericISA::UPCState<4> Base;

    // Byte size of the current bundle (== total syllables * 4). Populated by
    // the decoder once the bundle's parallel bit terminates it.
    unsigned _bundleSize = 4;

    // RISC-V (PS.RV) fetch mode: instructions are fixed 32-bit, not VLIW
    // bundles. The decoder only sees the PCState, so the mode rides here
    // (ARM-Thumb style). Set from PS.RV at RV-mode entry; preserved on advance.
    bool _rv = false;

    // The PC change this state records was the loop engine's back edge, not
    // a branch: LOOPDO's LE is reached and fetch continues at LS, with no
    // instruction having decided anything and nothing having waited.  A
    // bundle can hold a BCU instruction and still get here -- a conditional
    // branch that was not taken, say -- so "the bundle is a control
    // instruction" is not the question; this is.
    bool _freeRedirect = false;

    // Cycles beyond minTaken that the transferring instruction's own
    // resolution costs: Opcode@timing's `%0: Transfer.<c>', 0 for goto/call/
    // ret (which decide in ID) and 1 for cb/ccb/igoto/icall (which wait for a
    // comparison or a register, and so decide in RR).  Which of a bundle's
    // BCU slots actually took the branch is a run-time fact, so it rides here
    // with the redirect rather than being a property of the decoded bundle.
    uint8_t _redirectExtra = 0;

  public:
    PCState() = default;
    PCState(const PCState &other) : Base(other),
        _bundleSize(other._bundleSize), _rv(other._rv),
        _freeRedirect(other._freeRedirect),
        _redirectExtra(other._redirectExtra) {}
    PCState &operator=(const PCState &other) = default;
    explicit PCState(Addr addr) { set(addr); }

    PCStateBase *clone() const override { return new PCState(*this); }

    void
    update(const PCStateBase &other) override
    {
        Base::update(other);
        _bundleSize = other.as<PCState>()._bundleSize;
        _rv = other.as<PCState>()._rv;
        _freeRedirect = other.as<PCState>()._freeRedirect;
        _redirectExtra = other.as<PCState>()._redirectExtra;
    }

    unsigned bundleSize() const { return _bundleSize; }
    void bundleSize(unsigned s) { _bundleSize = s; }

    bool rv() const { return _rv; }
    void rv(bool v) { _rv = v; }

    bool freeRedirect() const override { return _freeRedirect; }
    void freeRedirect(bool v) { _freeRedirect = v; }

    unsigned redirectExtraCycles() const override { return _redirectExtra; }
    void redirectExtraCycles(unsigned v) { _redirectExtra = (uint8_t)v; }

    // Byte size of the current fetch unit (the bundle).
    Addr size() const { return _bundleSize; }

    void
    set(Addr val) override
    {
        Base::set(val);
        npc(val + _bundleSize);
    }

    // Advance the macro-PC across the whole bundle (used by uEnd()).
    void
    advance() override
    {
        _pc = _npc;
        _npc = _pc + _bundleSize;
        // Describe the transition just taken, not the next one.
        _freeRedirect = false;
        _redirectExtra = 0;
    }

    bool
    branching() const override
    {
        return npc() != pc() + _bundleSize || nupc() != upc() + 1;
    }

    bool
    equals(const PCStateBase &other) const override
    {
        return Base::equals(other) &&
            _bundleSize == other.as<PCState>()._bundleSize &&
            _rv == other.as<PCState>()._rv;
    }

    void
    serialize(CheckpointOut &cp) const override
    {
        Base::serialize(cp);
        SERIALIZE_SCALAR(_bundleSize);
        SERIALIZE_SCALAR(_rv);
    }

    void
    unserialize(CheckpointIn &cp) override
    {
        Base::unserialize(cp);
        UNSERIALIZE_SCALAR(_bundleSize);
        UNSERIALIZE_SCALAR(_rv);
    }
};

} // namespace LvxISA
} // namespace gem5

#endif // __ARCH_LVX_PCSTATE_HH__
