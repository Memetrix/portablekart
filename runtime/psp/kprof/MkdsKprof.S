	.set noreorder

#include "pspstub.s"

	STUB_START "MkdsKprof",0x40090000,0x00020005
	STUB_FUNC  0x95A93736,kprof_enable
	STUB_FUNC  0x1878931D,kprof_read
	STUB_END
