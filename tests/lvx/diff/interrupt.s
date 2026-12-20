	# Interrupt acceptance: a pending, enabled machine interrupt traps to
	# mtvec with mcause's interrupt bit set.
	#
	# Gate B's third test.  The interrupt event differs from trap entry in
	# four ways ADR 0010 forces rather than chooses -- mepc is the NEXT
	# bundle's PC (an interrupt is taken BETWEEN bundles, so the interrupted
	# bundle retired), mcause sets bit 63 and the code in [5:0], mtval is 0,
	# and $mlvxtsp is not written because no syllable faulted.  Taken between
	# bundles is also why this needs no bundle undo.
	#
	# Nothing in SE mode drives the pins: there is no CLINT and mtime is a
	# platform register, not a core one (ADR 0011).  The harness raises the
	# machine timer pin through the LvxInterrupts parameters -- run with
	# LVX_POST_PINS=0x80 (MTI, bit 7) and LVX_POST_TICK set.
	#
	# Exit codes:
	#   0  the interrupt was taken, with the interrupt bit set and cause 7
	#   1  it was never taken: the spin loop ran to its limit
	#   2  taken, but mcause's interrupt bit (63) was clear
	#   3  taken, but the cause code was not 7 (machine timer)
	.section .text
	.global _start

_start:
	maked $r1 = handler
	;;
	csrrw $r1 = 0x305		# mtvec
	;;

	# Enable the machine timer interrupt: mie bit 7.
	maked $r1 = 0x80
	;;
	csrrw $r1 = 0x304		# mie
	;;

	# mstatus.MIE, bit 3.  We run in M (PRV resets to M), so without this the
	# interrupt is masked and the test would spin to its limit -- which is
	# the point of exit 1.
	maked $r1 = 8
	;;
	csrrw $r1 = 0x300		# mstatus
	;;

	# Spin until the pin is raised.  Bounded, so a failure terminates.
	maked $r2 = 200000
	;;
.spin:
	addd $r2 = $r2, -1
	;;
	cb.dnez $r2? .spin
	;;

	maked $r0 = 1			# never taken
	;;
	scall 1
	;;

handler:
	# mcause must have bit 63 set and code 7.
	maked $r3 = 0
	;;
	csrrw $r3 = 0x342		# mcause
	;;
	srld $r4 = $r3, 63
	;;
	cb.deqz $r4? .notinterrupt
	;;
	andd $r5 = $r3, 63
	;;
	addd $r6 = $r5, -7
	;;
	cb.dnez $r6? .wrongcause
	;;
	maked $r0 = 0
	;;
	scall 1
	;;
.notinterrupt:
	maked $r0 = 2
	;;
	scall 1
	;;
.wrongcause:
	maked $r0 = 3
	;;
	scall 1
	;;
