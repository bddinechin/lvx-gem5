	# Streaming twin of twoload.s: the SAME 8 bundles x 2 loads, but the
	# address advances 128 bytes a trip, so every trip takes two COLD line
	# fills and nothing is ever reused.
	#
	# 8 bundles a trip and 2 fills a trip.  What a trip costs says how many
	# fills the machine overlaps: with the ~90-cycle fill this configuration
	# has, a trip near 90 cycles means the two fills of ONE bundle-pair
	# overlap and nothing else does, while a trip near the 10 cycles DDR3's
	# 12.8 B/cycle allows for 128 bytes means the machine is running the
	# memory system at its bandwidth instead of its latency.
	#
	# No reuse at all, so capacity never enters it: every access is a
	# compulsory miss in both arms and the difference between TRIPS and
	# 2*TRIPS is exactly 1000 extra trips of two fresh lines.
	.ifdef DOUBLE
	.equ TRIPS, 2000
	.else
	.equ TRIPS, 1000
	.endif
	.section .bss
	.align 64
buf:	.space 1048576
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
	addd $r3 = $r3, 128
	;;
.Lend:
	maked $r0 = 0
	;;
	scall 1
	;;
1:	goto 1b
	;;
