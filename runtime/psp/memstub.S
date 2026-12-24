# Slow paths of the generated code's memory accesses (I/O, VRAM, mirrors, blocks across pages),
# called from inline asm that tells the compiler only v0, ra, hi and lo change (cpu.h, STUB_R and
# STUB_W). Every other caller-saved register is kept here, so the compiler can hold values in
# t-registers across the many access sites instead of spilling them around each possible call.
	.set noreorder
	.set noat
	.text

	.macro STUB name, target, keepv0
	.globl \name
	.ent \name
\name:
	addiu $sp, $sp, -80
	sw $1, 0($sp)
	sw $3, 4($sp)
	sw $4, 8($sp)
	sw $5, 12($sp)
	sw $6, 16($sp)
	sw $7, 20($sp)
	sw $8, 24($sp)
	sw $9, 28($sp)
	sw $10, 32($sp)
	sw $11, 36($sp)
	sw $12, 40($sp)
	sw $13, 44($sp)
	sw $14, 48($sp)
	sw $15, 52($sp)
	sw $24, 56($sp)
	sw $25, 60($sp)
	sw $31, 64($sp)
	.if \keepv0
	sw $2, 68($sp)
	.endif
	jal \target
	nop
	.if \keepv0
	lw $2, 68($sp)
	.endif
	lw $1, 0($sp)
	lw $3, 4($sp)
	lw $4, 8($sp)
	lw $5, 12($sp)
	lw $6, 16($sp)
	lw $7, 20($sp)
	lw $8, 24($sp)
	lw $9, 28($sp)
	lw $10, 32($sp)
	lw $11, 36($sp)
	lw $12, 40($sp)
	lw $13, 44($sp)
	lw $14, 48($sp)
	lw $15, 52($sp)
	lw $24, 56($sp)
	lw $25, 60($sp)
	lw $31, 64($sp)
	jr $31
	addiu $sp, $sp, 80
	.end \name
	.endm

	STUB io_rd32_stub, io_rd32, 0
	STUB io_rd16_stub, io_rd16, 0
	STUB io_rd8_stub, io_rd8, 0
	STUB io_wr32_stub, io_wr32, 1
	STUB io_wr16_stub, io_wr16, 1
	STUB io_wr8_stub, io_wr8, 1
	STUB blk_load_slow_stub, blk_load_slow, 0
	STUB blk_store_slow_stub, blk_store_slow, 1
	STUB math_div_stub, math_div, 1
	STUB math_sqrt_stub, math_sqrt, 1
	STUB gx_fifo_write_stub, gx_fifo_write, 1
	STUB mem_rd32_stub, mem_rd32, 0
	STUB mem_rd16_stub, mem_rd16, 0
	STUB mem_rd8_stub, mem_rd8, 0
	STUB mem_wr32_stub, mem_wr32, 1
	STUB mem_wr16_stub, mem_wr16, 1
	STUB mem_wr8_stub, mem_wr8, 1
