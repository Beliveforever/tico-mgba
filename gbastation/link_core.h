#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
struct LinkMachineGroup;
struct LinkMachineGroup* linkCreate(unsigned count,const void* rom,size_t size);
void linkDestroy(struct LinkMachineGroup*);
bool linkRestore(struct LinkMachineGroup*,unsigned seat,const void*,size_t);
size_t linkSave(struct LinkMachineGroup*,unsigned seat,void** out);
bool linkFrame(struct LinkMachineGroup*,const uint16_t keys[4]);
const uint16_t* linkVideo(struct LinkMachineGroup*,unsigned seat);
size_t linkAudio(struct LinkMachineGroup*,unsigned seat,int16_t* stereo,size_t frames);
unsigned linkAudioRate(struct LinkMachineGroup*);
#ifdef __cplusplus
}
#endif
