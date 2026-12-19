	# Sdtrig execute trigger: arming one makes a bundle trap to mtvec.
	#
	# This is the FIRST trap the ISS can take, and deliberately so.  Writes
	# apply immediately in this port (commitRegFiles is a no-op by design),
	# so a trap raised from the execute path would leave earlier syllables'
	# writes standing, which ADR 0010's bundle atomicity forbids: a handler
	# returning to mepc re-executes the bundle and `add $r1 = $r1, 1' adds
	# twice.  An EXECUTE trigger fires on the address, before any syllable of
	# the bundle has run, so it needs no write buffer -- which is why the
	# hand-off note says to write this test before any other.
	#
	# What it proves, end to end: tselect/tdata1/tdata2 window onto a bank of
	# eight triggers; tdata1's WARL keeps TYPE legal and ACTION 0; an armed
	# mcontrol6 execute trigger matches an address; and Event: trap -- the
	# description's own statement of trap entry, compiled -- records mepc and
	# mcause and redirects to mtvec.
	#
	# Exit codes say which half failed:
	#   0  the handler ran and mepc/mcause were both right
	#   1  the trigger never fired: .target executed instead
	#   2  the handler ran but mcause was not 3 (breakpoint)
	#   3  the handler ran but mepc was not .target
	.section .text
	.global _start

_start:
	# mtvec = handler.  Direct mode, so the low two bits stay clear.
	maked $r1 = handler
	;;
	csrrw $r1 = 0x305		# mtvec
	;;

	# Select trigger 0 and point it at .target.
	maked $r1 = 0
	;;
	csrrw $r1 = 0x7a0		# tselect
	;;
	maked $r1 = .target
	;;
	csrrw $r1 = 0x7a2		# tdata2 -- the address to match
	;;

	# tdata1 = type 6 (mcontrol6) in [63:59], execute in bit 2.
	# 6 << 59 = 0x3000000000000000, plus 0x4.
	maked $r1 = 0x3000000000000004
	;;
	csrrw $r1 = 0x7a1		# tdata1 -- arms it
	;;

	# Bundles between the arming and the target must still run: the trigger
	# matches ONE address, not everything after it.  Three of them rather than
	# one because a check that fires on the first bundle after arming would
	# pass with only one.
	maked $r2 = 0
	;;
	maked $r2 = 1
	;;
	maked $r2 = 2
	;;
	maked $r2 = 3
	;;

.target:
	# Never reached.  If the trigger did not fire this writes 1 and exits.
	maked $r0 = 1
	;;
	scall 1
	;;

handler:
	# mcause must be 3, breakpoint.
	maked $r3 = 0
	;;
	csrrw $r3 = 0x342		# mcause, read by swapping 0 in
	;;
	addd $r4 = $r3, -3
	;;
	cb.dnez $r4? .bad_cause
	;;
	# mepc must be .target: the bundle that did NOT execute.
	maked $r5 = 0
	;;
	csrrw $r5 = 0x341		# mepc
	;;
	maked $r6 = .target
	;;
	sbfd $r7 = $r6, $r5
	;;
	cb.dnez $r7? .bad_mepc
	;;
	maked $r0 = 0
	;;
	scall 1
	;;
.bad_cause:
	maked $r0 = 2
	;;
	scall 1
	;;
.bad_mepc:
	maked $r0 = 3
	;;
	scall 1
	;;
1:	goto 1b
	;;
