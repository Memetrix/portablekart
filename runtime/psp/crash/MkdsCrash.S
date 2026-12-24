	.set noreorder

#include "pspstub.s"

	STUB_START "MkdsCrash",0x40090000,0x00010005
	STUB_FUNC  0xF8BDD470,crash_catch
	STUB_END
