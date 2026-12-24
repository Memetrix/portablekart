	.set noreorder

#include "pspstub.s"

	STUB_START "MkdsMe",0x40090000,0x00010005
	STUB_FUNC  0x9CCEE883,me_probe_start
	STUB_END
