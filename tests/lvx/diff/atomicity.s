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
	# address misaligned).  The handler sees $r1 == 0, because the rollback
	# undid the increment, REPAIRS the fault by aligning $r4, and returns with
	# rfe.  The bundle then re-executes and the increment runs -- once.
	#
	# That round trip is the whole of ADR 0010's claim, and asserting only the
	# rollback would be half of it: $r1 == 1 at the end proves the increment
	# happened exactly once, where no undo gives 2 and no re-execution gives 0.
	#
	# Exit codes:
	#   0  $r1 == 1: undone, re-executed, added exactly once
	#   1  the trap never fired
	#   2  $r1 == 2: the write survived the trap -- the bundle was NOT atomic
	#   3  $r1 == 0: the bundle did not re-execute after rfe
	#   4  the handler saw $r1 != 0, so the rollback did not happen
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
	maked $r4 = target+1		# target+1+1 == target+2: misaligned for a
	;;				# 64-bit atomic, which needs a multiple of 8
	;;
	maked $r5 = 1
	;;

	# THE BUNDLE.  Syllable 0 increments $r1; the LSU syllable misaligns.
	# Both are in one bundle -- the `;;' is after both.
.faulting:
	addd $r1 = $r1, 1
	aladdd 1[$r4] = $r5
	;;

	# Reached twice in a correct run: once as the fall-through of the
	# re-executed bundle.  The counter in $r3 distinguishes the first arrival
	# (the trap never fired) from the second.
	cb.dnez $r3? .after
	;;
	maked $r0 = 1
	;;
	scall 1
	;;

	# After the return: the bundle ran again, so $r1 must be exactly 1.
.after:
	addd $r6 = $r1, -1
	;;
	cb.dnez $r6? .wrongcount
	;;
	maked $r0 = 0
	;;
	scall 1
	;;
.wrongcount:
	cb.deqz $r1? .noreexec
	;;
	maked $r0 = 2			# 2 or more: the write survived the trap
	;;
	scall 1
	;;
.noreexec:
	maked $r0 = 3			# still 0: rfe did not re-execute the bundle
	;;
	scall 1
	;;

handler:
	# The rollback must already have undone the increment.
	cb.dnez $r1? .norollback
	;;
	# Repair the fault so the re-executed bundle succeeds, then return.
	# The access is `1[$r4]', so $r4 must be 8-aligned MINUS one for the
	# effective address to be aligned -- getting that wrong loops forever,
	# the re-executed bundle faulting again.
	maked $r4 = target-1
	;;
	addd $r3 = $r3, 1
	;;
	rfe
	;;
.norollback:
	maked $r0 = 4
	;;
	scall 1
	;;

	.section .data
	.align 8
target:	.quad 0
	.quad 0
