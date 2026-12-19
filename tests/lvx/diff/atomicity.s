	# Bundle atomicity: a THROW discards the bundle's pending writes.
	#
	# ADR 0010: no architectural write of a bundle takes effect until every
	# fault condition in that bundle has been determined.  The example the
	# ADR gives is this test: if writes applied as they were computed, a
	# fault in a later syllable would leave an earlier syllable's write
	# standing, and a handler returning to mepc would re-execute the bundle
	# -- so `addd $r1 = $r1, 1' in syllable 0 adds TWICE.
	#
	# Writes apply immediately in this ISS, so atomicity is achieved by
	# undoing rather than deferring: BundleWriteLog records each register's
	# pre-bundle value and the throw path restores them.
	#
	# The bundle below pairs an increment with a misaligned atomic.  The
	# atomic raises DMIS (cause 6 -- ALADDD read-modify-writes, so store/AMO
	# address misaligned), the handler counts the visit and resumes PAST the
	# bundle rather than at mepc, so the test terminates.  $r1 must then read
	# 1, not 2: the increment ran once, after the rollback, on re-execution...
	# except we do NOT re-execute.  So $r1 must read 0 -- the increment was
	# undone and never redone.
	#
	# Exit codes:
	#   0  $r1 was rolled back to 0 and the handler saw the trap
	#   1  the trap never fired
	#   2  $r1 kept the pre-trap increment: the bundle was NOT atomic
	#   3  $r1 held something else entirely
	.section .text
	.global _start

_start:
	maked $r1 = handler
	;;
	csrrw $r1 = 0x305		# mtvec
	;;
	maked $r1 = 0			# the register the bundle will write
	;;
	maked $r3 = 0			# handler visit count
	;;
	maked $r4 = 0x10001		# deliberately misaligned for a 64-bit atomic
	;;
	maked $r5 = 1
	;;

	# THE BUNDLE.  Syllable 0 increments $r1; the LSU syllable misaligns.
	# Both are in one bundle -- the `;;' is after both.
.faulting:
	addd $r1 = $r1, 1
	aladdd 1[$r4] = $r5
	;;

	# Only reached if the trap never fired.
	maked $r0 = 1
	;;
	scall 1
	;;

handler:
	# $r1 must be 0: the increment was undone with the rest of the bundle.
	cb.deqz $r1? .ok
	;;
	addd $r6 = $r1, -1
	;;
	cb.deqz $r6? .notatomic
	;;
	maked $r0 = 3
	;;
	scall 1
	;;
.notatomic:
	maked $r0 = 2			# $r1 == 1: the write survived the trap
	;;
	scall 1
	;;
.ok:
	maked $r0 = 0
	;;
	scall 1
	;;
