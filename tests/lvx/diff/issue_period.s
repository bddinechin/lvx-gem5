	# II-vs-period fixture: a hardware loop whose body is nothing but loads.
	#
	# A VLIW's static schedule IS the machine's behaviour, so a loop of N
	# bundles must cost N cycles a trip.  This pins that for bundles that
	# carry TWO memory accesses -- the two LSU slots -- which no existing
	# timing check covers: check_timing's assertion 2 measures one cycle per
	# bundle on a loop of independent `addd', where nothing reaches the LSQ.
	#
	# The body loads 16 times from a 128-byte buffer whose two lines are
	# resident after the first trip, into 16 distinct registers that nothing
	# in the loop reads.  So there is no dependence, no miss and no WAW
	# within a trip, and the only thing left to measure is issue.
	#
	#   default     8 bundles, two loads each -> 8 cycles a trip
	#   NOPAIR=1   16 bundles, one load each  -> 16 cycles a trip
	#
	# The same 16 accesses either way: if pairing them is not free, the two
	# arms do not differ by the 8 cycles their bundle counts say.
	#
	# Asserted as the difference between TRIPS and 2*TRIPS runs of the same
	# fixture, which cancels the startup and the cold first trip.
	.ifdef DOUBLE
	.equ TRIPS, 2000
	.else
	.equ TRIPS, 1000
	.endif
	.section .data
	.align 64
buf:	.space 128, 0
	.section .text
	.global _start
_start:
	maked $r3 = buf
	;;
	maked $r1 = TRIPS
	;;
	loopdo $r1, .Lend
	;;
.Lstart:
.ifdef NOPAIR
	ld $r32 = 0[$r3]
	;;
	ld $r33 = 8[$r3]
	;;
	ld $r34 = 16[$r3]
	;;
	ld $r35 = 24[$r3]
	;;
	ld $r36 = 32[$r3]
	;;
	ld $r37 = 40[$r3]
	;;
	ld $r38 = 48[$r3]
	;;
	ld $r39 = 56[$r3]
	;;
	ld $r40 = 64[$r3]
	;;
	ld $r41 = 72[$r3]
	;;
	ld $r42 = 80[$r3]
	;;
	ld $r43 = 88[$r3]
	;;
	ld $r44 = 96[$r3]
	;;
	ld $r45 = 104[$r3]
	;;
	ld $r46 = 112[$r3]
	;;
	ld $r47 = 120[$r3]
	;;
.else
	ld $r32 = 0[$r3]
	ld $r33 = 8[$r3]
	;;
	ld $r34 = 16[$r3]
	ld $r35 = 24[$r3]
	;;
	ld $r36 = 32[$r3]
	ld $r37 = 40[$r3]
	;;
	ld $r38 = 48[$r3]
	ld $r39 = 56[$r3]
	;;
	ld $r40 = 64[$r3]
	ld $r41 = 72[$r3]
	;;
	ld $r42 = 80[$r3]
	ld $r43 = 88[$r3]
	;;
	ld $r44 = 96[$r3]
	ld $r45 = 104[$r3]
	;;
	ld $r46 = 112[$r3]
	ld $r47 = 120[$r3]
	;;
.endif
.Lend:
	maked $r0 = 0
	;;
	scall 1
	;;
1:	goto 1b
	;;
