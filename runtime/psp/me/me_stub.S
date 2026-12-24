# The Media Engine's first code after its reset (copied to 0xBFC00000 and 0xBFC00040 by me.c): the
# address of a counter (uncached, in main RAM) is at 0xBFC00080; the loop adds one to it forever.
	.set noreorder
	.set noat
	.global me_stub
	.global me_stub_end
me_stub:
	lui   $8, 0xbfc0
	lw    $8, 0x80($8)
1:	lw    $9, 0($8)
	addiu $9, $9, 1
	sw    $9, 0($8)
	b     1b
	nop
me_stub_end:
