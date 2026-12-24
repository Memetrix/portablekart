/* The default exception handler (crash.c). The kernel enters it at exception level with v0 and v1
 * saved in COP0 control registers 4 and 5 and every other register as the faulting code left it.
 * A fault (bad address, bus error, break, reserved instruction, overflow, trap, FPU) in user mode,
 * while the game's buffer is armed and not busy: every register, EPC, Cause, BadVAddr and Status
 * into the buffer, then eret to the game's crash function on its own stack (the thread goes on in
 * user mode there). Anything else goes to the previous default handler with $at untouched. */
	.set noreorder
	.set noat

	.text
	.global crash_exc
	.ent crash_exc
crash_exc:
	nop
	nop
	lui	$v0, %hi(crash_regs)
	lw	$v0, %lo(crash_regs)($v0)
	beqz	$v0, 9f
	nop
	lw	$v1, 0($v0)		/* busy: a fault in the crash function itself */
	bnez	$v1, 9f
	nop
	mfc0	$v1, $12		/* Status: KSU = user (0x10) */
	andi	$v1, $v1, 0x18
	xori	$v1, $v1, 0x10
	bnez	$v1, 9f
	nop
	mfc0	$v1, $13		/* Cause: only the faults (bad address 4/5, bus error 6/7, break 9, */
	srl	$v1, $v1, 2		/* reserved instruction 10, overflow 12, trap 13, FPU 15); the rest, */
	andi	$v1, $v1, 31		/* coprocessor unusable among them, stays with the kernel */
	li	$v0, 0xB6F0
	srlv	$v0, $v0, $v1
	andi	$v0, $v0, 1
	beqz	$v0, 9f
	nop
	lui	$v0, %hi(crash_regs)
	lw	$v0, %lo(crash_regs)($v0)
	sw	$at, 4($v0)
	cfc0	$at, $4
	sw	$at, 8($v0)
	cfc0	$at, $5
	sw	$at, 12($v0)
	sw	$a0, 16($v0)
	sw	$a1, 20($v0)
	sw	$a2, 24($v0)
	sw	$a3, 28($v0)
	sw	$t0, 32($v0)
	sw	$t1, 36($v0)
	sw	$t2, 40($v0)
	sw	$t3, 44($v0)
	sw	$t4, 48($v0)
	sw	$t5, 52($v0)
	sw	$t6, 56($v0)
	sw	$t7, 60($v0)
	sw	$s0, 64($v0)
	sw	$s1, 68($v0)
	sw	$s2, 72($v0)
	sw	$s3, 76($v0)
	sw	$s4, 80($v0)
	sw	$s5, 84($v0)
	sw	$s6, 88($v0)
	sw	$s7, 92($v0)
	sw	$t8, 96($v0)
	sw	$t9, 100($v0)
	sw	$k0, 104($v0)
	sw	$k1, 108($v0)
	sw	$gp, 112($v0)
	sw	$sp, 116($v0)
	sw	$fp, 120($v0)
	sw	$ra, 124($v0)
	mflo	$v1
	sw	$v1, 128($v0)
	mfhi	$v1
	sw	$v1, 132($v0)
	mfc0	$v1, $14		/* EPC */
	sw	$v1, 136($v0)
	mfc0	$v1, $13		/* Cause */
	sw	$v1, 140($v0)
	mfc0	$v1, $8			/* BadVAddr */
	sw	$v1, 144($v0)
	mfc0	$v1, $12		/* Status */
	sw	$v1, 148($v0)
	li	$v1, 1
	sw	$v1, 0($v0)		/* busy from now on */
	lui	$v1, %hi(crash_pc)
	lw	$v1, %lo(crash_pc)($v1)
	mtc0	$v1, $14		/* resume at the game's crash function */
	lui	$v1, %hi(crash_sp)
	lw	$sp, %lo(crash_sp)($v1)	/* on its own stack */
	nop
	nop
	eret
	nop
9:	lui	$v1, %hi(crash_prev)
	lw	$v1, %lo(crash_prev)($v1)
	beqz	$v1, 9b			/* no previous handler: stop here, as a fault did before */
	nop
	jr	$v1
	nop
	.end crash_exc
