#ifndef BMODOOM_PSRAM_H
#define BMODOOM_PSRAM_H

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#if defined(ESP32) || defined(ARDUINO)
extern void* Doom_MallocPSRAM(size_t size);
extern void Doom_FreePSRAM(void* ptr);
#else
static inline void* Doom_MallocPSRAM(size_t size) {
    return calloc(1, size ? size : 1);
}
static inline void Doom_FreePSRAM(void* ptr) {
    free(ptr);
}
#endif

static inline void* Doom_CallocPSRAM(size_t count, size_t elem_size) {
    const size_t total = count * elem_size;
    void* ptr = Doom_MallocPSRAM(total);
    if (ptr != NULL) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void Info_AllocPSRAM(void);
void Info_FreePSRAM(void);
void Sounds_AllocPSRAM(void);
void Sounds_FreePSRAM(void);
void M_ConfigAllocPSRAM(void);
void M_ConfigFreePSRAM(void);
void D_EventAllocPSRAM(void);
void D_EventFreePSRAM(void);
void P_MapUtlAllocPSRAM(void);
void P_MapUtlFreePSRAM(void);
void P_MobjAllocPSRAM(void);
void P_MobjFreePSRAM(void);
void P_SpecAllocPSRAM(void);
void P_SpecFreePSRAM(void);
void P_SwitchAllocPSRAM(void);
void P_SwitchFreePSRAM(void);
void G_GameAllocPSRAM(void);
void G_GameFreePSRAM(void);
void WI_AllocPSRAM(void);
void WI_FreePSRAM(void);
void R_FreePSRAM(void);

#endif
