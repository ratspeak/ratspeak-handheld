#ifdef ARDUINO
#include "voice/VoiceWorker.h"
#include "voice/VoiceProfile.h"
#include "voice/AudioDevice.h"
#include "voice/AudioCoordinator.h"
#include "runtime/ResourceBudget.h"
#include "storage/CaptureQuiet.h"
#include "ratspeak_protocol.h"
#include "config/Config.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <new>
#include <cstring>
#include <algorithm>

namespace handheld::voice {
namespace {
constexpr uint32_t StackBytes=24576, DriverAllowance=8192, StackReserve=6144, PcmBytes=640;
constexpr uint8_t MemoProfile=0x10; // LXST ULBW selects native 700C; LXMF audio mode remains 0x03.
#ifdef RSCARDPUTER
constexpr size_t FreeFloor=ResourceBudget::CardInternalFree, LargestFloor=ResourceBudget::CardLargestBlock;
#else
constexpr size_t FreeFloor=ResourceBudget::LargeInternalFree, LargestFloor=ResourceBudget::LargeLargestBlock;
#endif
portMUX_TYPE memoryMux=portMUX_INITIALIZER_UNLOCKED;
VoiceWorker::MemoryStatus memoryReport;
Code memoryFailure(VoiceWorker::MemoryStage stage,size_t requiredFree,size_t requiredBlock) {
    VoiceWorker::MemoryStatus report;
    report.stage=stage;
    report.internalFree=heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
    report.largest=heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
    report.requiredFree=requiredFree;report.requiredBlock=requiredBlock;
    report.codecBytes=rs_handheld_voice_codec_size();
    portENTER_CRITICAL(&memoryMux);memoryReport=report;portEXIT_CRITICAL(&memoryMux);
    return Code::NoMemory;
}
bool memorySafe() {
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)>=FreeFloor &&
           heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)>=LargestFloor;
}

uint64_t nowMs() { return uint64_t(esp_timer_get_time())/1000; }
void clear(void* p,size_t n) { if(!p)return;volatile uint8_t* b=static_cast<uint8_t*>(p);while(n--) *b++=0; }
}
struct VoiceWorker::Impl {
    portMUX_TYPE mux=portMUX_INITIALIZER_UNLOCKED;
    std::atomic<bool> stop{false}, done{false}, talk{false}, finish{false};
    std::atomic<uint32_t> talkEpoch{0}, flushEpoch{0};
    std::atomic<uint8_t> volume{70};
    AudioDevice device;
    AudioStatus status;
    Encoded rx[3], tx[3];
    uint8_t rxHead=0,rxCount=0,txHead=0,txCount=0;
    uint8_t profile=0;
    AudioUse use=AudioUse::Call;
    uint16_t frameLimit=0, inputFrames=0, resumeFrame=0;
    uint32_t memoEpoch=0;
    uint32_t generation=0;
    uint8_t* codec=nullptr;
    // Encoded-only retention survives microphone teardown until storage drains.
    uint8_t* memo=nullptr;
    uint16_t memoLength=0, memoOffset=0;
    int16_t* pcm=nullptr;
    TaskHandle_t task=nullptr;
    Code allocate() {
        // The notification owner has now stopped its task and DMA. Admission
        // accounts for the already allocated worker stack, then reserves the
        // actual active-direction driver without double-counting notifications.
#ifdef RSCARDPUTER
        const uint32_t caps=MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT;
#else
        const uint32_t caps=(use==AudioUse::Call?MALLOC_CAP_SPIRAM:MALLOC_CAP_INTERNAL)|MALLOC_CAP_8BIT;
#endif
        const auto bytes=rs_handheld_voice_codec_size();
        const size_t memoBytes=use==AudioUse::MemoRecord?size_t(frameLimit)*4:0;
        const auto retained=bytes+PcmBytes+memoBytes;
        if(StackBytes+DriverAllowance+sizeof(Impl)+(caps&MALLOC_CAP_INTERNAL?retained:0)>65536 ||
            heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)<FreeFloor+DriverAllowance+(caps&MALLOC_CAP_INTERNAL?retained:0) ||
            heap_caps_get_largest_free_block(caps)<bytes ||
            (!(caps&MALLOC_CAP_INTERNAL) && heap_caps_get_free_size(caps)<retained+ResourceBudget::PsramFree)) return memoryFailure(MemoryStage::CodecBudget,FreeFloor+DriverAllowance+(caps&MALLOC_CAP_INTERNAL?retained:0),caps&MALLOC_CAP_INTERNAL?bytes:LargestFloor);
        codec=static_cast<uint8_t*>(heap_caps_calloc(1,bytes,caps));
        pcm=static_cast<int16_t*>(heap_caps_calloc(320,sizeof(int16_t),caps));
        if(memoBytes) memo=static_cast<uint8_t*>(heap_caps_calloc(1,memoBytes,caps));
        if(!codec || !pcm || (memoBytes && !memo) || reinterpret_cast<uintptr_t>(codec)%rs_handheld_voice_codec_align() ||
            !memorySafe() || heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)<FreeFloor+DriverAllowance)
            return memoryFailure(MemoryStage::Buffers,FreeFloor+DriverAllowance,LargestFloor);
        return rs_handheld_voice_codec_init(codec,bytes,profile)==RS_HANDHELD_OK?Code::Ok:Code::AudioUnavailable;
    }
    void releaseBuffers() {
        if(codec)rs_handheld_voice_codec_clear(codec);
        clear(pcm,PcmBytes);heap_caps_free(codec);heap_caps_free(pcm);codec=nullptr;pcm=nullptr;
    }
    void releaseMemo() {
        clear(memo,size_t(frameLimit)*4);heap_caps_free(memo);memo=nullptr;memoLength=memoOffset=0;
    }
    bool transmitting() const {
        if(talk.load() && uint32_t(nowMs())-VoiceWorker::_inputHeartbeat.load()>250) VoiceWorker::emergencyStop();
        return talk.load() && talkEpoch.load()==VoiceWorker::_stopEpoch.load() && talkEpoch.load()!=UINT32_MAX && !stop.load(); }
    void update(bool ready, bool capturing, bool receiving, Code error=Code::Ok) {
        const auto stackFree=uxTaskGetStackHighWaterMark(nullptr);
        portENTER_CRITICAL(&mux);
        status.ready=ready; status.capturing=capturing;status.receiving=receiving;status.error=error;
        status.stackFree=stackFree;
        portEXIT_CRITICAL(&mux);
    }
    void queues() {
        portENTER_CRITICAL(&mux);
        clear(rx,sizeof rx);clear(tx,sizeof tx);rxHead=rxCount=txHead=txCount=0;
        portEXIT_CRITICAL(&mux);
    }
};
VoiceWorker::MemoryStatus VoiceWorker::memoryStatus() {
    portENTER_CRITICAL(&memoryMux);const auto result=memoryReport;portEXIT_CRITICAL(&memoryMux);return result;
}
void VoiceWorker::keepInputAlive() { _inputHeartbeat=uint32_t(nowMs()); }
uint8_t VoiceWorker::capabilities() const {
#if defined(RSDECK) || defined(RATPAGER) || defined(RSCARDPUTER)
    return 3;
#else
    return 0;
#endif
}
Code VoiceWorker::prepare(uint32_t generation,uint8_t profile,uint8_t volumeValue) {
    return prepareUse(generation,profile,volumeValue,AudioUse::Call,0,0);
}
Code VoiceWorker::prepareMemo(uint32_t generation,AudioUse use,uint16_t frames,uint8_t volume,uint32_t epoch) {
    if (use==AudioUse::Call || !frames || frames>(use==AudioUse::MemoRecord?375:750) ||
        epoch==UINT32_MAX || epoch!=stopEpoch()) return Code::Invalid;
    if (!(capabilities() & (use==AudioUse::MemoRecord?1:2))) return Code::AudioUnavailable;
    return prepareUse(generation,MemoProfile,volume,use,frames,epoch);
}
Code VoiceWorker::prepareMemoPlayback(uint32_t generation,uint16_t frames,uint8_t volume,uint32_t epoch,uint16_t resumeFrame) {
    if(!frames || frames>750 || resumeFrame>=frames || epoch==UINT32_MAX || epoch!=stopEpoch()) return Code::Invalid;
    if(!(capabilities()&2)) return Code::AudioUnavailable;
    return prepareUse(generation,MemoProfile,volume,AudioUse::MemoPlayback,frames,epoch,resumeFrame);
}
Code VoiceWorker::prepareUse(uint32_t generation,uint8_t profile,uint8_t volumeValue,
    AudioUse use,uint16_t frames,uint32_t epoch,uint16_t resumeFrame) {
    if (!capabilities()) return Code::AudioUnavailable;
    if (!generation || !profileInfo(profile).native_samples) return Code::ProfileUnsupported;
    if (_impl && !_impl->stop.load() && !_impl->done.load() && _impl->generation==generation && _impl->profile==profile &&
        _impl->use==use && _impl->frameLimit==frames && _impl->memoEpoch==epoch && _impl->resumeFrame==resumeFrame) return Code::Ok;
    if (_impl) { stop(); if(!drained()) return Code::Busy; }
    portENTER_CRITICAL(&memoryMux);memoryReport={};portEXIT_CRITICAL(&memoryMux);
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)<StackBytes+sizeof(Impl)+FreeFloor ||
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)<StackBytes+1024)
        return memoryFailure(MemoryStage::Initial,StackBytes+sizeof(Impl)+FreeFloor,StackBytes+1024);
    auto* memory=heap_caps_malloc(sizeof(Impl),MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
    if (!memory) return memoryFailure(MemoryStage::Owner,sizeof(Impl)+FreeFloor,sizeof(Impl));
    auto* i=new(memory) Impl;
    i->generation=generation;i->status.generation=generation;i->profile=profile;i->volume=volumeValue;
    i->use=use;i->frameLimit=frames;i->memoEpoch=epoch;i->resumeFrame=resumeFrame;i->status.frames=resumeFrame;
    if (!AudioCoordinator::instance().request(use==AudioUse::MemoPlayback)) {
        i->~Impl();heap_caps_free(i);return Code::Busy;
    }
    _impl=i;
    // The owner must reclaim the suspended task on its affinity core. An
    // unpinned floating-point task can acquire a different affinity in IDF.
    if (xTaskCreatePinnedToCore(run,"voice-audio",StackBytes,i,2,&i->task,xPortGetCoreID())!=pdPASS) {
        i->stop=true;i->done=true;
        // UI may be between suspend and publication. drained() waits for its handoff.
        const auto code=memoryFailure(MemoryStage::Task,StackBytes+FreeFloor,StackBytes);
        drained();return code;
    }
    return Code::Ok;
}
void VoiceWorker::stop() { if (_impl) { _impl->talk=false;_impl->stop=true; } }
void VoiceWorker::finishMemo() { if(_impl && _impl->use!=AudioUse::Call) _impl->finish=true; }
bool VoiceWorker::drained() {
    auto* i=_impl;
    if (!i) return true;
    if (!i->done.load()) return false;
    if (i->task) {
        // Completion is published before the worker leaves its stack. IDF
        // checks both running cores; only a suspended task on this core can
        // be deleted with immediate stack/TCB/TLS reclamation. Self-deletion
        // defers that memory to idle and can make the next preview fail.
        if (eTaskGetState(i->task)!=eSuspended || xTaskGetAffinity(i->task)!=xPortGetCoreID()) return false;
        vTaskDelete(i->task);i->task=nullptr;
    }
    if (!AudioCoordinator::instance().release()) return false;
    i->releaseBuffers();i->releaseMemo();
    i->~Impl();clear(i,sizeof(Impl));heap_caps_free(i);_impl=nullptr;return true;
}
AudioStatus VoiceWorker::status() const {
    if (!_impl) return {};
    portENTER_CRITICAL(&_impl->mux);const auto result=_impl->status;portEXIT_CRITICAL(&_impl->mux);return result;
}
void VoiceWorker::capture(bool value,uint32_t epoch) {
    if (!_impl) return;
    _impl->talkEpoch=epoch;_impl->talk=value;
}
void VoiceWorker::flush() { if(_impl) { ++_impl->flushEpoch;_impl->queues(); } }
void VoiceWorker::volume(uint8_t v) { if(_impl) _impl->volume=v>100?100:v; }
bool VoiceWorker::receive(const Encoded& packet) {
    auto* i=_impl;
    if(!i || packet.generation!=i->generation || packet.length>81 || i->transmitting() || i->stop) return false;
    if(i->use==AudioUse::MemoRecord) return false;
    portENTER_CRITICAL(&i->mux);
    if(i->use==AudioUse::MemoPlayback) {
        if(!packet.length || packet.length>80 || packet.length%4 || i->rxCount==3 ||
            i->inputFrames+packet.length/4>i->frameLimit || i->done.load()) {
            portEXIT_CRITICAL(&i->mux);return false;
        }
        i->inputFrames+=packet.length/4;
    }
    if(i->rxCount==3) { i->rxHead=(i->rxHead+1)%3;--i->rxCount;++i->status.dropped; }
    i->rx[(i->rxHead+i->rxCount)%3]=packet;++i->rxCount;
    portEXIT_CRITICAL(&i->mux);return true;
}
size_t VoiceWorker::pendingMemo(const uint8_t*& bytes) {
    bytes=nullptr;auto* i=_impl;if(!i) return 0;
    size_t length=0;
    portENTER_CRITICAL(&i->mux);
    // The finished worker no longer writes the buffer; only drained() frees it.
    if(i->use==AudioUse::MemoRecord && i->status.finished && i->status.error==Code::Ok && !i->stop &&
        i->memo && i->memoOffset<i->memoLength) {bytes=i->memo+i->memoOffset;length=i->memoLength-i->memoOffset;}
    portEXIT_CRITICAL(&i->mux);return length;
}
void VoiceWorker::consumeMemo(size_t length) {
    auto* i=_impl;if(!i) return;
    portENTER_CRITICAL(&i->mux);
    if(i->memo && length<=size_t(i->memoLength-i->memoOffset)) {clear(i->memo+i->memoOffset,length);i->memoOffset+=length;}
    portEXIT_CRITICAL(&i->mux);
}
bool VoiceWorker::take(Encoded& packet) {
    auto* i=_impl;if(!i || i->use==AudioUse::MemoRecord) return false;
    portENTER_CRITICAL(&i->mux);
    const bool have=i->txCount;
    if(have) {packet=i->tx[i->txHead];clear(&i->tx[i->txHead],sizeof packet);i->txHead=(i->txHead+1)%3;--i->txCount;}
    portEXIT_CRITICAL(&i->mux);return have;
}
void VoiceWorker::run(void* pointer) {
    auto& i=*static_cast<Impl*>(pointer);
    if(i.use!=AudioUse::Call) {runMemo(i);return;}
    bool owned=false, ready=false, capture=false;
    size_t used=0, frames=0;
    const auto shape=profileInfo(i.profile);
    const size_t nativeSamples=shape.native_samples, nativeBytes=shape.native_bytes;
    const size_t packetFrames=shape.packet_frames;
    const uint8_t mode=uint8_t(shape.mode);
    const uint32_t MediaAge=mediaAge(shape);
    uint32_t flush=i.flushEpoch;
    unsigned overruns=0;
    Encoded encoded;encoded.generation=i.generation;encoded.bytes[0]=mode;
    Code failure=Code::Ok;
    const uint64_t start=nowMs();
    auto timing=[&](int64_t started,bool encode) {
        const uint32_t elapsed=uint32_t(esp_timer_get_time()-started);
        portENTER_CRITICAL(&i.mux);
        auto& maximum=encode?i.status.encodeUs:i.status.decodeUs;
        if(elapsed>maximum) maximum=elapsed;
        portEXIT_CRITICAL(&i.mux);
        overruns=elapsed>nativeSamples*125/2?overruns+1:0;
        return elapsed<=nativeSamples*125 && overruns<3;
    };
    while(!i.stop && !owned) {
        owned=AudioCoordinator::instance().claim();
        if(!owned && nowMs()-start>=2000) {failure=Code::AudioUnavailable;break;}
        if(!owned) vTaskDelay(1);
    }
    if(owned && !i.stop) {
        failure=i.allocate();
        if(failure==Code::Ok) {ready=i.device.prepare(i.volume);if(!ready)failure=Code::AudioUnavailable;}
    }
    if(ready && !memorySafe()) {ready=false;failure=memoryFailure(MemoryStage::Driver,FreeFloor,LargestFloor);}
    i.update(ready,false,false,failure);
    while(ready && !i.stop) {
        if(!memorySafe()) {failure=memoryFailure(MemoryStage::RunningHeap,FreeFloor,LargestFloor);break;}
        if(uxTaskGetStackHighWaterMark(nullptr)<StackReserve) {failure=memoryFailure(MemoryStage::RunningStack,FreeFloor,LargestFloor);break;}
        const auto epoch=i.flushEpoch.load();
        if(epoch!=flush) {flush=epoch;used=frames=0;clear(i.pcm,PcmBytes);clear(encoded.bytes+1,80);i.device.flush();}
        const bool talk=i.transmitting();
        if(talk!=capture) {
            if(!i.device.capture(talk)) {failure=Code::AudioUnavailable;break;}
            if(!memorySafe()) {failure=memoryFailure(MemoryStage::Driver,FreeFloor,LargestFloor);break;}
            capture=talk;used=frames=0;clear(i.pcm,PcmBytes);clear(encoded.bytes+1,80);i.update(true,capture,false);
        }
        i.device.volume(i.volume);
        if(capture) {
            if(!used && !frames) encoded.bornMs=nowMs();
            const size_t got=i.device.read(i.pcm+used,160);
            if(got!=160) {failure=Code::AudioUnavailable;break;}
            if(!i.transmitting() || flush!=i.flushEpoch) {used=frames=0;clear(i.pcm,PcmBytes);continue;}
            used+=got;
            if(used==nativeSamples) {
                const auto started=esp_timer_get_time();
                const auto code=rs_handheld_voice_codec_encode_frame(i.codec,i.pcm,nativeSamples,encoded.bytes+1+nativeBytes*frames,nativeBytes);
                const bool timely=timing(started,true);
                used=0;clear(i.pcm,PcmBytes);
                if(code!=RS_HANDHELD_OK || !timely) {failure=timely?Code::AudioUnavailable:Code::SlowCodec;break;}
                ++frames;
                if(frames==packetFrames) {
                    encoded.length=uint16_t(1+nativeBytes*frames);frames=0;
                    if(i.transmitting() && flush==i.flushEpoch && nowMs()-encoded.bornMs<MediaAge) {
                        portENTER_CRITICAL(&i.mux);
                        if(i.txCount==3) {i.txHead=(i.txHead+1)%3;--i.txCount;++i.status.dropped;}
                        i.tx[(i.txHead+i.txCount)%3]=encoded;++i.txCount;
                        portEXIT_CRITICAL(&i.mux);
                    } else {
                        portENTER_CRITICAL(&i.mux);++i.status.dropped;portEXIT_CRITICAL(&i.mux);
                    }
                    clear(encoded.bytes+1,80);
                }
            }
        } else {
            Encoded packet;bool have=false;
            portENTER_CRITICAL(&i.mux);
            if(i.rxCount) {packet=i.rx[i.rxHead];clear(&i.rx[i.rxHead],sizeof packet);i.rxHead=(i.rxHead+1)%3;--i.rxCount;have=true;}
            portEXIT_CRITICAL(&i.mux);
            if(!have) {i.update(true,false,false);vTaskDelay(1);continue;}
            if(packet.generation!=i.generation || packet.length!=1+packetFrames*nativeBytes || packet.bytes[0]!=mode ||
                nowMs()<packet.bornMs || nowMs()-packet.bornMs>=MediaAge) {clear(&packet,sizeof packet);continue;}
            i.update(true,false,true);
            for(size_t frame=0;frame<packetFrames && !i.stop && !i.transmitting() && flush==i.flushEpoch; ++frame) {
                const auto started=esp_timer_get_time();
                const auto code=rs_handheld_voice_codec_decode_frame(i.codec,packet.bytes+1+frame*nativeBytes,nativeBytes,i.pcm,320);
                const bool timely=timing(started,false);
                if(code!=RS_HANDHELD_OK || !timely) {failure=timely?Code::AudioUnavailable:Code::SlowCodec;break;}
                for(size_t offset=0;offset<nativeSamples && !i.stop && !i.transmitting() && flush==i.flushEpoch && nowMs()-packet.bornMs<MediaAge;offset+=160) {
                    if(i.device.write(i.pcm+offset,160)!=160) {failure=Code::AudioUnavailable;break;}
                }
                clear(i.pcm,PcmBytes);
                if(failure!=Code::Ok || nowMs()-packet.bornMs>=MediaAge) break;
            }
            clear(i.pcm,PcmBytes);clear(&packet,sizeof packet);
            if(failure!=Code::Ok) break;
        }
    }
    // Hardware and sensitive buffers retire before readiness/completion is published.
    if(owned) i.device.end();
    i.queues();clear(&encoded,sizeof encoded);i.releaseBuffers();
    i.update(false,false,false,failure);
    i.done.store(true);
    // No Impl access after publication. The owner confirms kernel suspension
    // and reclaims this task before restoring notifications or admitting replay.
    for(;;) vTaskSuspend(nullptr);
}

void VoiceWorker::runMemo(Impl& i) {
    const bool record=i.use==AudioUse::MemoRecord;
    bool owned=false,ready=false,normalStop=false,quiet=false;
    Code failure=Code::Ok;
    size_t used=0,total=0;
    Encoded packet;packet.generation=i.generation;
    const uint64_t started=nowMs();uint64_t waiting=started;
    auto inputAge=[&] {return uint32_t(nowMs())-VoiceWorker::_inputHeartbeat.load();};
    auto alive=[&] {return inputAge()<=1000;};
    auto cancelled=[&] {return i.finish.load() || i.memoEpoch!=VoiceWorker::_stopEpoch.load();};
    auto foreground=[&] {
        // A bounded clip has no open microphone. A slow UI-owned DMA handoff
        // or redraw can miss the recording watchdog without losing the view.
        // Pause before decoding/writing more PCM, then require a fresh UI
        // heartbeat to resume. Actual abandonment still has a finite timeout;
        // explicit Pause/Close/lock cancellation does not wait for recovery.
        while(!alive()) {
            if(i.stop || cancelled()) return false;
            if(record || inputAge()>=3000) {failure=Code::InputLost;return false;}
            if(!owned && nowMs()-started>=2000) {failure=Code::AudioUnavailable;return false;}
            i.update(ready,false,false);vTaskDelay(1);
        }
        return true;
    };
    uint32_t lagUs=0;
    auto timing=[&](int64_t before,bool encoding) {
        const uint32_t elapsed=uint32_t(esp_timer_get_time()-before);
        // Capture owns 80 ms of bounded buffering. A scheduling/flash stall
        // longer than one 40 ms frame is not proof of missing samples; actual
        // RX exhaustion/overflow is checked by the adapter on the next read.
        // Playback is judged by the audio it owes, not by single decodes: each
        // frame adds 40 ms of output and costs its decode; the deficit is heard
        // only once it outgrows the 40 ms queued in DMA. Live-call policy is separate.
        if(!encoding) lagUs=elapsed>40000u?lagUs+(elapsed-40000u):lagUs>40000u-elapsed?lagUs-(40000u-elapsed):0;
        portENTER_CRITICAL(&i.mux);
        auto& maximum=encoding?i.status.encodeUs:i.status.decodeUs;
        if(elapsed>maximum) maximum=elapsed;
        if(!encoding) {
            if(elapsed>40000u) ++i.status.lateDecodes;
            if(lagUs>i.status.decodeLagUs) i.status.decodeLagUs=lagUs;
        }
        portEXIT_CRITICAL(&i.mux);
        return encoding?elapsed<=80000u:lagUs<=40000u;
    };
    auto frames=[&] {
        const size_t completed=record?total:std::min(total,size_t(i.resumeFrame)+i.device.playedSamples()/320);
        portENTER_CRITICAL(&i.mux);i.status.frames=std::max(completed,size_t(i.resumeFrame));portEXIT_CRITICAL(&i.mux);
    };
    auto encode=[&](bool captureRunning=true) {
        const auto before=esp_timer_get_time();
        const auto code=rs_handheld_voice_codec_encode_frame(i.codec,i.pcm,320,i.memo+total*4,4);
        const bool withinBudget=timing(before,true);
        // A padded tail is processed after capture ends. Stop also makes any
        // further capture deadline irrelevant: retain the accepted PCM.
        const bool timely=withinBudget || !captureRunning || cancelled();
        clear(i.pcm,PcmBytes);used=0;
        if(code!=RS_HANDHELD_OK || !timely) {failure=timely?Code::AudioUnavailable:Code::SlowCodec;return false;}
        ++total;frames();return true;
    };
    while(!i.stop && !cancelled() && !owned) {
        if(!foreground()) break;
        owned=AudioCoordinator::instance().claim();
        if(!owned && nowMs()-started>=2000) {failure=Code::AudioUnavailable;break;}
        if(!owned) vTaskDelay(1);
    }
    if(owned && !i.stop && !cancelled() && failure==Code::Ok) {
        failure=i.allocate();
        if(record && failure==Code::Ok && !i.stop && !cancelled()) {
            quiet=storage::CaptureQuiet::request();
            if(!quiet) failure=Code::Busy;
            const auto waitStart=nowMs();
            while(quiet && !storage::CaptureQuiet::ready() && !i.stop && !cancelled()) {
                if(!alive()) {failure=Code::InputLost;break;}
                if(nowMs()-waitStart>=3000) {failure=Code::Busy;break;}
                vTaskDelay(1);
            }
        }
        if(failure==Code::Ok && !i.stop && !cancelled()) {
            if(foreground() && !i.stop && !cancelled()) {ready=i.device.prepare(i.volume,record);if(!ready) failure=i.device.error();}
        }
    }
    if(ready && !memorySafe()) {ready=false;failure=memoryFailure(MemoryStage::Driver,FreeFloor,LargestFloor);}
    i.update(ready,ready&&record,false,failure);
    while(ready && !i.stop) {
        if(!foreground()) break;
        if(cancelled() || total==i.frameLimit) {normalStop=true;break;}
        if(!memorySafe()) {failure=memoryFailure(MemoryStage::RunningHeap,FreeFloor,LargestFloor);break;}
        if(uxTaskGetStackHighWaterMark(nullptr)<StackReserve) {failure=memoryFailure(MemoryStage::RunningStack,FreeFloor,LargestFloor);break;}
        i.device.volume(i.volume);
        if(record) {
            const auto got=i.device.read(i.pcm+used,160);
            // An in-flight read may span Stop. Only PCM already accepted before
            // that stop belongs to the draft; never append post-stop samples.
            if(cancelled()) {normalStop=true;break;}
            if(got!=160) {failure=i.device.error();break;}
            used+=got;
            if(used==320 && !encode()) break;
        } else {
            bool have=false;
            portENTER_CRITICAL(&i.mux);
            if(i.rxCount) {packet=i.rx[i.rxHead];clear(&i.rx[i.rxHead],sizeof packet);i.rxHead=(i.rxHead+1)%3;--i.rxCount;have=true;}
            portEXIT_CRITICAL(&i.mux);
            if(!have) {
                if(nowMs()-waiting>=3000) {failure=Code::Backpressure;break;}
                i.update(true,false,false);vTaskDelay(1);continue;
            }
            waiting=nowMs();i.update(true,false,true);
            for(size_t at=0;at<packet.length && !i.stop && !cancelled();at+=4) {
                if(!foreground()) break;
                const auto before=esp_timer_get_time();
                const auto code=rs_handheld_voice_codec_decode_frame(i.codec,packet.bytes+at,4,i.pcm,320);
                const bool timely=timing(before,false);
                if(code!=RS_HANDHELD_OK || !timely) {failure=timely?Code::AudioUnavailable:Code::SlowCodec;break;}
                size_t offset=0;
                for(;total>=i.resumeFrame && offset<320 && !i.stop && !cancelled();offset+=160)
                    if(i.device.write(i.pcm+offset,160)!=160) {failure=Code::AudioUnavailable;break;}
                clear(i.pcm,PcmBytes);
                if(failure!=Code::Ok) break;
                // A frame whose last half reached the driver counts even if Pause arrived during that write.
                if(total<i.resumeFrame || offset==320) {++total;frames();}
                if(i.stop || cancelled()) break;
            }
            waiting=nowMs();clear(&packet,sizeof packet);packet.generation=i.generation;
            if(failure!=Code::Ok) break;
        }
    }
    if(!record && ready && total==i.frameLimit && !i.stop && !cancelled() && failure==Code::Ok) {
        const auto interrupted=[](void* context) {
            const auto& owner=*static_cast<Impl*>(context);
            return owner.stop.load() || owner.finish.load() || owner.memoEpoch!=VoiceWorker::_stopEpoch.load();
        };
        if(!i.device.drain(interrupted,&i) && !i.stop && !cancelled()) failure=Code::AudioUnavailable;
    }
    if(!record) frames(); // Pause retains only a fully played frame boundary.
    // Stop DMA/microphone before the tail is encoded. Only a final partial
    // native frame is padded (less than 40 ms), never another packet/read.
    if(owned) i.device.end();
    if(quiet) storage::CaptureQuiet::resume();
    if(record && normalStop && !i.stop && failure==Code::Ok) {
        if(used) {std::memset(i.pcm+used,0,PcmBytes-used*sizeof(int16_t));encode(false);}
    }
    if(i.stop || failure!=Code::Ok || !record) {i.queues();i.releaseMemo();}
    else i.memoLength=uint16_t(total*4);
    clear(&packet,sizeof packet);i.releaseBuffers();
    i.update(false,false,false,failure);
    portENTER_CRITICAL(&i.mux);i.status.finished=true;portEXIT_CRITICAL(&i.mux);
    i.done.store(true);
    for(;;) vTaskSuspend(nullptr);
}
}

#endif
