#include "link_core.h"
#include <mgba/core/core.h>
#include <mgba/core/config.h>
#include <mgba/gba/core.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/sio/lockstep.h>
#include <mgba-util/vfs.h>
#include <mgba-util/audio-buffer.h>

struct Seat {
    struct mLockstepUser user;
    struct mCore* core;
    struct GBASIOLockstepDriver driver;
    unsigned index;
    bool awake, attached;
    mColor video[240*160];
};
struct LinkMachineGroup {
    unsigned count;
    struct GBASIOLockstepCoordinator cable;
    struct Seat seats[4];
};
static int requested(struct mLockstepUser* user){return ((struct Seat*)user)->index;}
static void wake(struct mLockstepUser* user){((struct Seat*)user)->awake=true;}
static void sleepSeat(struct mLockstepUser* user){
    struct Seat* seat=(struct Seat*)user;
    seat->awake=false;
    ((struct GBA*)seat->core->board)->earlyExit=true;
}
void linkDestroy(struct LinkMachineGroup* group){
    if(!group)return;
    for(unsigned i=0;i<group->count;++i){
        struct Seat* seat=&group->seats[i];
        if(seat->attached){
            seat->core->setPeripheral(seat->core,mPERIPH_GBA_LINK_PORT,NULL);
            GBASIOLockstepCoordinatorDetach(&group->cable,&seat->driver);
        }
        if(seat->core){
            mCoreConfigDeinit(&seat->core->config);
            seat->core->deinit(seat->core);
        }
    }
    GBASIOLockstepCoordinatorDeinit(&group->cable);
    free(group);
}
struct LinkMachineGroup* linkCreate(unsigned count,const void* rom,size_t size){
    if(count<2||count>4||!rom||!size)return NULL;
    struct LinkMachineGroup* group=calloc(1,sizeof(*group));
    if(!group)return NULL;
    group->count=count;
    GBASIOLockstepCoordinatorInit(&group->cable);
    for(unsigned i=0;i<count;++i){
        struct Seat* seat=&group->seats[i];
        struct mCore* core=GBACoreCreate();
        if(!core||!core->init(core)){free(core);goto fail;}
        seat->core=core;
        mCoreInitConfig(core,NULL);
        core->setVideoBuffer(core,seat->video,240);
        // At maximum SOUNDBIAS resolution one 59.73 Hz video frame carries
        // about 4389 stereo frames. Leave room for lockstep overshoot.
        core->setAudioBufferSize(core,8192);
        struct VFile* cart=VFileMemChunk(rom,size);
        if(!cart)goto fail;
        if(!core->loadROM(core,cart)){cart->close(cart);goto fail;}
        seat->index=i;
        seat->awake=true;
        seat->user=(struct mLockstepUser){.sleep=sleepSeat,.wake=wake,.requestedId=requested};
        GBASIOLockstepDriverCreate(&seat->driver,&seat->user);
        GBASIOLockstepCoordinatorAttach(&group->cable,&seat->driver);
        core->setPeripheral(core,mPERIPH_GBA_LINK_PORT,&seat->driver.d);
        seat->attached=true;
        core->reset(core);
    }
    return group;
fail:
    linkDestroy(group);
    return NULL;
}
bool linkFrame(struct LinkMachineGroup* group,const uint16_t keys[4]){
    uint32_t start[4];
    for(unsigned i=0;i<group->count;++i){
        struct mCore* core=group->seats[i].core;
        start[i]=core->frameCounter(core);
        core->setKeys(core,keys[i]);
    }
    // A player waiting on a transfer may need another CPU to run past VBlank.
    for(unsigned iteration=0;iteration<1000000;++iteration){
        bool complete=true,advanced=false;
        for(unsigned i=0;i<group->count;++i){
            struct Seat* seat=&group->seats[i];
            if(seat->core->frameCounter(seat->core)==start[i])complete=false;
            if(seat->awake){seat->core->runLoop(seat->core);advanced=true;}
        }
        if(complete)return true;
        if(!advanced)return false;
    }
    return false;
}
bool linkRestore(struct LinkMachineGroup* group,unsigned i,const void* data,size_t size){
    struct mCore* core=group->seats[i].core;
    struct VFile* save=VFileMemChunk(data,size);
    if(!save)return false;
    if(core->loadSave(core,save))return true;
    save->close(save);
    return false;
}
size_t linkSave(struct LinkMachineGroup* group,unsigned i,void** out){
    struct mCore* core=group->seats[i].core;
    return core->savedataClone(core,out);
}
const uint16_t* linkVideo(struct LinkMachineGroup* group,unsigned i){return group->seats[i].video;}
size_t linkAudio(struct LinkMachineGroup* group,unsigned i,int16_t* samples,size_t frames){
    struct mCore* core=group->seats[i].core;
    return mAudioBufferRead(core->getAudioBuffer(core),samples,frames);
}
unsigned linkAudioRate(struct LinkMachineGroup* group){return group->seats[0].core->audioSampleRate(group->seats[0].core);}
