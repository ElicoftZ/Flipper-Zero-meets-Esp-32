#include <stdio.h>

#include <furi_hal_memory.h>

#include "m_argv.h"
#include "i_system.h"

#include "doomgeneric.h"

pixel_t* DG_ScreenBuffer = NULL;

void M_FindResponseFile(void);
void D_DoomMain (void);


void doomgeneric_Create(int argc, char **argv)
{
	// save arguments
    myargc = argc;
    myargv = argv;

	M_FindResponseFile();

	if(!DG_ScreenBuffer)
	{
		/* Shared memory gate: PSRAM when present, internal SRAM fallback when not. */
		DG_ScreenBuffer = furi_hal_psram_alloc_prefer(
			(size_t)DOOMGENERIC_RESX * DOOMGENERIC_RESY * 4U, NULL);
		if(!DG_ScreenBuffer)
		{
			I_Error("Not enough RAM for Doom screen buffer");
			return;
		}
	}

	DG_Init();

	D_DoomMain ();
}

