#include <stdio.h>

#include "m_argv.h"

#include "doomgeneric.h"
#include "doom_psram.h"

pixel_t* DG_ScreenBuffer = NULL;

void M_FindResponseFile(void);
void D_DoomMain (void);
extern void W_Shutdown(void);
extern void I_ShutdownZone(void);
void doomgeneric_Destroy(void);


void doomgeneric_Destroy(void)
{
    W_Shutdown();
    I_ShutdownZone();
    R_FreePSRAM();
    WI_FreePSRAM();
    G_GameFreePSRAM();
    P_SwitchFreePSRAM();
    P_SpecFreePSRAM();
    P_MobjFreePSRAM();
    P_MapUtlFreePSRAM();
    D_EventFreePSRAM();
    M_ConfigFreePSRAM();
    Sounds_FreePSRAM();
    Info_FreePSRAM();
    if (DG_ScreenBuffer != NULL)
    {
        Doom_FreePSRAM(DG_ScreenBuffer);
        DG_ScreenBuffer = NULL;
    }
}

void doomgeneric_Create(int argc, char **argv)
{
	// save arguments
    myargc = argc;
    myargv = argv;

	M_FindResponseFile();
    doomgeneric_Destroy();

    Info_AllocPSRAM();
    Sounds_AllocPSRAM();
    M_ConfigAllocPSRAM();
    D_EventAllocPSRAM();
    P_MapUtlAllocPSRAM();
    P_MobjAllocPSRAM();
    P_SpecAllocPSRAM();
    P_SwitchAllocPSRAM();
    G_GameAllocPSRAM();
    WI_AllocPSRAM();

	DG_ScreenBuffer = (pixel_t*)Doom_MallocPSRAM(
        DOOMGENERIC_RESX * DOOMGENERIC_RESY * sizeof(*DG_ScreenBuffer));

	DG_Init();

	D_DoomMain ();
}
