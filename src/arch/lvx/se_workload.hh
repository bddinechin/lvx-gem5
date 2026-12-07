/*
 * LVX ISA support for gem5 — SE-mode workload (Layer D, milestone).
 * SPDX-License-Identifier: BSD-3-Clause
 */
#ifndef __ARCH_LVX_SE_WORKLOAD_HH__
#define __ARCH_LVX_SE_WORKLOAD_HH__

#include "arch/lvx/remote_gdb.hh"
#include "base/loader/object_file.hh"
#include "base/remote_gdb.hh"
#include "params/LvxSEWorkload.hh"
#include "sim/se_workload.hh"

namespace gem5
{
namespace LvxISA
{

class SEWorkload : public gem5::SEWorkload
{
  public:
    /* PARAMS, not a bare "using Params =": the macro also defines params()
     * with the derived type, and without it params().remote_gdb_port does not
     * exist -- _params is a SimObjectParams reference. */
    PARAMS(LvxSEWorkload);

    SEWorkload(const Params &p) : gem5::SEWorkload(p, PageShift) {}

    /* Build the remote GDB stub as soon as the workload has a system, the
     * way every other ISA's SE workload does.  Without this there is nothing
     * listening and --remote-gdb-port does nothing for LVX. */
    void
    setSystem(System *sys) override
    {
        gem5::SEWorkload::setSystem(sys);
        gdb = BaseRemoteGDB::build<RemoteGDB>(
                params().remote_gdb_port, system);
    }

    /* The syscall shim's exit path calls this before ending the simulation,
     * so an attached debugger is told the program exited rather than having
     * the socket closed under it.  Workload::gdb is protected, which is why
     * this lives here rather than in the shim. */
    void
    notifyExit(int status)
    {
        if (gdb)
            static_cast<RemoteGDB *>(gdb)->notifyExit(status);
    }

    loader::Arch getArch() const override { return loader::Lvx64; }
    ByteOrder byteOrder() const override { return ByteOrder::little; }

    // scall is handled inline in the runtime shim (Behavior_syscall) for the
    // milestone, so the workload's syscall entry is currently unused.
    void syscall(ThreadContext *tc) override {}

  private:
    static constexpr Addr PageShift = 12;
};

} // namespace LvxISA
} // namespace gem5

#endif // __ARCH_LVX_SE_WORKLOAD_HH__
