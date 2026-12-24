	.set noreorder

#include "pspstub.s"

	STUB_START "MkdsNet",0x00090000,0x00060005
	STUB_FUNC  0x9A64839A,pknet_start
	STUB_FUNC  0x11F1B6E3,pknet_state
	STUB_FUNC  0x610685EE,pknet_send
	STUB_FUNC  0x88B1BBAE,pknet_recv
	STUB_FUNC  0x30DC9E2B,pknet_stop
	STUB_FUNC  0x5FA33E61,pknet_note
	STUB_END
