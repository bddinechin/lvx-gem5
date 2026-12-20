	# Sdtrig data trigger: a watched address traps on the access that
	# touches it, before the access happens.
	#
	# The other half of ADR 0011's uniform eight: any of the same comparators
	# can watch a DATA address rather than an instruction, which is the whole
	# argument for eight uniform triggers over the inherited 4 breakpoints +
	# 4 watchpoints -- a debugger may take six of one and two of the other.
	#
	# Two things it pins beyond "a watchpoint fires":
	#
	#  - THE ACCESS IS NOT PERFORMED.  The check runs before the store, which
	#    is Sdtrig's "before" timing and the only one implemented.  It has to
	#    be: a trap discards the bundle's PENDING writes, and a store already
	#    in memory is not among them -- memory has no undo.  The handler
	#    checks the watched word still holds its old value.
	#  - THE ADDRESS RANGE.  tdata2 names ONE address and the store covers
	#    eight bytes, so the trigger must fire when tdata2 falls anywhere in
	#    them.  This one watches target+4 and stores to target, which a
	#    base-address comparison would miss.
	#
	# Exit codes:
	#   0  trapped before the store, with mtval naming the access
	#   1  the watchpoint never fired: the store completed
	#   2  it fired, but the store had already been performed
	#   3  it fired, but mtval did not name the accessed address
	.section .text
	.global _start

_start:
	maked $r1 = handler
	;;
	csrrw $r1 = 0x305		# mtvec
	;;
	maked $r1 = 0
	;;
	csrrw $r1 = 0x7a0		# tselect = 0
	;;

	# Watch target+4 -- INSIDE the eight bytes the store writes, not its base.
	maked $r1 = target+4
	;;
	csrrw $r1 = 0x7a2		# tdata2
	;;

	# tdata1 = type 6 (mcontrol6) in [63:59] | STORE (bit 1).
	# 6 << 59 = 0x3000000000000000, plus 0x2.
	maked $r1 = 0x3000000000000002
	;;
	csrrw $r1 = 0x7a1		# arms it
	;;

	# The store that must NOT happen.
	maked $r7 = target
	;;
	maked $r2 = 0x5555
	;;
	sd 0[$r7] = $r2
	;;

	maked $r0 = 1			# the store completed: never trapped
	;;
	scall 1
	;;

handler:
	# The watched word must be untouched: the trap came BEFORE the store.
	ld $r3 = 0[$r7]
	;;
	cb.dnez $r3? .performed
	;;
	# mtval must name the accessed address, which is target (the base).
	maked $r4 = 0
	;;
	csrrw $r4 = 0x343		# mtval
	;;
	sbfd $r5 = $r7, $r4
	;;
	cb.dnez $r5? .badtval
	;;
	maked $r0 = 0
	;;
	scall 1
	;;
.performed:
	maked $r0 = 2
	;;
	scall 1
	;;
.badtval:
	maked $r0 = 3
	;;
	scall 1
	;;

	.section .data
	.align 8
target:	.quad 0
	.quad 0
