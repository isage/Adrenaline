#ifndef _PENTAZEMIN_MODPATCHES_H_
#define _PENTAZEMIN_MODPATCHES_H_

#include <psploadcore.h>
#include <pspsdk.h>

////////////////////////////////////////////////////////////////////////////////
// System Module Patchers
////////////////////////////////////////////////////////////////////////////////

void PatchMemlmd(void);
void PatchSysmem(void);
void PatchIoFileMgr(void);
void PatchLoaderCore(void);
void PatchVolatileMemBug(void);

void PatchPops(SceModule *mod);
void PatchChkreg(SceModule *mod);
void PatchUtility(SceModule *mod);
void PatchMesgLed(SceModule *mod);
void PatchPopsMgr(SceModule *mod);
void PatchSasCore(SceModule *mod);
void PatchLoadExec(SceModule *mod);
void PatchUmdDriver(SceModule *mod);
void PatchUSBCamDriver(SceModule *mod);
void PatchImposeDriver(SceModule *mod);
void PatchLowIODriver2(SceModule *mod);
void PatchPowerService(SceModule *mod);
void PatchPowerService2(SceModule *mod);
void PatchSysconfPlugin(SceModule *mod);
void PatchMeCodecWrapper(SceModule *mod);

void PatchMeVideo(SceModule* mod);
void PatchMpegbase(SceModule* mod);
void MsVideoSetPictureRate(u32 units_in_tick, u32 time_scale);
void PatchVaudio(SceModule* mod);

int AdrenalinePatchInit(int (*module_bootstart)(SceSize, void *), void *argp);

////////////////////////////////////////////////////////////////////////////////
// Other Module Patchers
////////////////////////////////////////////////////////////////////////////////

void PatchMemUnlock(void);
void PatchVlfLib(SceModule *mod);
void PatchCwCheatPlugin(SceModule *mod);

#endif /* _PENTAZEMIN_MODPATCHES_H_ */
