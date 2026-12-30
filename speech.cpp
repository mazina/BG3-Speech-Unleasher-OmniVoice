#include <windows.h>
#include <fstream>
#include <xaudio2.h>
#include <wrl/client.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <set>
#include <mutex>
#include <thread>
#include <cmath>
#include "speech.h"
#include "native_diagnostics.h"
#include <string_view>
#include "vulkan_gpu.h"
#include "native_audio.h"
#include "cancel.h"
#include "omni_tts.h"
using Microsoft::WRL::ComPtr;
namespace {
constexpr char BackendName[] = "omnivoice-audiocpp-vulkan";
using SynthesisEngine = mazzle::OmniTTS;
using VoiceConditioning = mazzle::OmniTTS::Voice;

std::string CheckCapability(const std::filesystem::path& assets) {
    return mazzle::OmniCapability(assets);
}

void CheckDecoderAssets(const std::filesystem::path&, bool) {}
void Check(HRESULT hr){if(FAILED(hr))throw std::runtime_error("Windows audio error: "+std::to_string(uint32_t(hr)));}
struct FullAudio : IXAudio2VoiceCallback {
 std::vector<float> pcm;IXAudio2SourceVoice* source=nullptr;bool started=false;
 std::atomic_bool ended=false;std::atomic<HRESULT> error=S_OK;
 std::atomic_bool* wake;std::condition_variable* cv;
 FullAudio(std::atomic_bool& w,std::condition_variable& c):wake(&w),cv(&c){}
 ~FullAudio(){if(source)source->DestroyVoice();}
 void signal(){*wake=true;cv->notify_all();}
 void __stdcall OnBufferEnd(void*) override {ended=true;signal();}
 void __stdcall OnVoiceError(void*,HRESULT code) override {error=code;signal();}
 void __stdcall OnVoiceProcessingPassStart(UINT32) override {}
 void __stdcall OnVoiceProcessingPassEnd() override {}
 void __stdcall OnStreamEnd() override {}
 void __stdcall OnBufferStart(void*) override {}
 void __stdcall OnLoopEnd(void*) override {}
};
struct Job {
 bool streaming=false,finished=false,starved=false;uint64_t revision=0;double firstAudioMs=0;Json cues=Json::array();std::vector<size_t> cueEnds;
 bool background=false; uint64_t backgroundEpoch=0; double voicePrepareMs=0; std::string voiceCache;
 uint64_t id; Json request; std::atomic_bool cancelled=false; bool paused=false;
 std::filesystem::path audioPath; Json visemes;std::unique_ptr<FullAudio> full;
 ~Job(){if(!audioPath.empty()){std::error_code ec;std::filesystem::remove(audioPath,ec);auto header=audioPath;header+=".json";std::filesystem::remove(header,ec);header+=".tmp";std::filesystem::remove(header,ec);}}
 std::string state="queued",error; double position=0,duration=0,generationMs=0; uint64_t samples=0;
};
std::string VoiceKey(const std::filesystem::path& path, uintmax_t size) {
 return path.string()+":"+std::to_string(size)+":"+std::to_string(std::filesystem::last_write_time(path).time_since_epoch().count());
}
bool Terminal(std::string const&s){return s=="completed"||s=="cancelled"||s=="failed";}
}
struct SpeechService::Impl {
 std::filesystem::path assets,data,gameData;
 std::mutex mutex; std::condition_variable cv;
 std::deque<std::shared_ptr<Job>> queue;
 std::map<uint64_t,std::shared_ptr<Job>> jobs;
 std::deque<std::string> voiceQueue;
 std::set<std::filesystem::path> residentPaths;
 std::shared_ptr<Job> backgroundJob;
 uint64_t backgroundEpoch=0,voicePrepared=0,voiceFailed=0,voiceDiskHits=0;
 std::string voiceError;
 bool canPrepareVoice() const {
  if(voiceQueue.empty())return false;
  for(auto& entry:jobs)if(!Terminal(entry.second->state))return false;
  return true;
 }
 ComPtr<IXAudio2> fullEngine;IXAudio2MasteringVoice* fullMaster=nullptr;uint64_t playbackOwner=0;bool fullEngineRunning=false;std::atomic_bool audioWake=false;
 std::thread worker; bool unloadPending=false,stopping=false,warmupPending=false,preferredStream=false; uint64_t next=1;
 static NativeDiagnostics::Failure capabilityFailure(std::string_view reason) {
    constexpr std::string_view prefix = "Missing OmniVoice asset: ";
    if (reason.starts_with(prefix)) {
        auto path = reason.substr(prefix.size());
        if (path.starts_with("model/")) path.remove_prefix(6);
        for (auto file : {"audiocpp.dll","omnivoice-f16.gguf","ggml-base.en.bin","default_voice.wav","packed_codebooks.bin"})
            if (path == file) return {"startup","MISSING_ASSET",file};
        return {"startup","MISSING_ASSET"};
    }
    return {"startup","RUNTIME_LOAD"};
 }
 const std::string capabilityReason;
 bool deviceLost=false;
 void requireAvailable() const {
  if(!capabilityReason.empty())throw std::runtime_error(capabilityReason);
  if(deviceLost)throw std::runtime_error(detail);
 }
 Json startupStages=Json::object();
 bool referenceCached=false;
 std::string state="idle",detail,modelVariant,warmupPhase; double warmupMs=0,modelLoadMs=0,decoderPrepareMs=0;std::string decoderMode; std::atomic_bool warmupCancelled=false;
 Impl(std::filesystem::path path,std::filesystem::path d,std::filesystem::path root):assets(std::move(path)),data(std::move(d)),gameData(std::move(root)),capabilityReason(CheckCapability(assets)){
  if(!capabilityReason.empty()){
      state="unavailable";detail=capabilityReason;
      auto failure=capabilityFailure(capabilityReason);
      failure.restart=true;
      NativeDiagnostics::worker.record(failure);
  }
  if(data.empty())data=std::filesystem::temp_directory_path()/"MazzleOmniVoice";std::filesystem::create_directories(data/"audio");{std::ifstream settings(data/"runtime.json");if(settings){auto config=Json::parse(settings,nullptr,false);if(config.is_object()&&config.contains("stream")&&config["stream"].is_boolean())preferredStream=config["stream"].get<bool>();}}if(capabilityReason.empty())worker=std::thread([this]{run();});}
 ~Impl(){ {std::lock_guard lock(mutex);stopping=true;warmupCancelled=true;if(backgroundJob)backgroundJob->cancelled=true;for(auto&[id,j]:jobs)j->cancelled=true;refreshFull();}cv.notify_all();if(worker.joinable())worker.join();jobs.clear();queue.clear();if(fullMaster)fullMaster->DestroyVoice();fullEngine.Reset();}
 #include "full_audio.inl"
 #include "streaming.inl"
 void run(){
  HRESULT com=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
  std::unique_ptr<SynthesisEngine> tts;
  std::map<std::string,VoiceConditioning> voices;
  VoiceConditioning defaultConditioning;
  std::string defaultVoiceKey;
  std::deque<std::string> voiceLru;
  std::map<std::string,std::filesystem::path> voicePaths;
  auto rememberVoice = [&](const std::string& key,const std::filesystem::path& path,VoiceConditioning& prepared) {
   if(voices.size()>=64){
    std::set<std::filesystem::path> pinned;
    {std::lock_guard lock(mutex);pinned=residentPaths;}
    auto evict=std::find_if(voiceLru.begin(),voiceLru.end(),[&](const auto& k){return !pinned.count(voicePaths.at(k));});
    if(evict==voiceLru.end())return false;
    voices.erase(*evict);voicePaths.erase(*evict);voiceLru.erase(evict);
   }
   voices.emplace(key,std::move(prepared));voicePaths[key]=path;voiceLru.push_back(key);return true;
  };
  auto clearVoiceMemory = [&] {
   voices.clear();
   voiceLru.clear();voicePaths.clear();
  };
  const auto defaultVoice = assets / "model/default_voice.wav";
  ULONGLONG phaseStart=0;
  auto progress = [&](const std::string& phase) {
      std::lock_guard lock(mutex);
      const auto mark=GetTickCount64();
      startupStages[warmupPhase]=mark-phaseStart;
      phaseStart=mark;
      warmupPhase=phase;
  };
  for(;;){
   std::shared_ptr<Job> job;bool stream=false;
   {std::unique_lock lock(mutex);cv.wait(lock,[&]{return stopping||unloadPending||warmupPending||!queue.empty()||audioWake.load()||canPrepareVoice();});if(stopping)break;audioWake=false;refreshFull();
    // Only this worker owns the engine. Finish accepted synthesis first.
    // Playback and held WAVs own their PCM independently of the model.
    if(unloadPending && queue.empty()){
     state="unloading";
     lock.unlock();
     tts.reset();
     clearVoiceMemory();
     defaultConditioning=VoiceConditioning{};defaultVoiceKey.clear();
     lock.lock();
     unloadPending=false;
     if(!deviceLost){state="idle";detail.clear();warmupPhase.clear();decoderMode.clear();modelVariant.clear();}
     continue;
    }
    if(warmupPending){warmupPending=false;job=std::make_shared<Job>();job->id=0;}
    else if(!queue.empty()){job=queue.front();queue.pop_front();}
    else if(canPrepareVoice()){
     job=std::make_shared<Job>();job->id=0;job->background=true;job->backgroundEpoch=backgroundEpoch;
     job->request={{"voice",voiceQueue.front()}};voiceQueue.pop_front();backgroundJob=job;
    }else continue;
    if(job->cancelled)continue;job->state="preparing";stream=job->id==0?preferredStream:job->streaming;}
   SpeechGpu::BeginJob();
   const char* stage="model_load";
   synthesisCancelled=&job->cancelled;
   try {
    if(!tts){
     {std::lock_guard lock(mutex);state="loading";detail.clear();
      startupStages=Json::object();warmupMs=modelLoadMs=decoderPrepareMs=0;
      referenceCached=false;warmupPhase="runtime and registry";}
     synthesisCancelled=&warmupCancelled;
     auto start=GetTickCount64();phaseStart=start;
     CheckDecoderAssets(assets,stream);
     tts=std::make_unique<SynthesisEngine>(assets,data/"transcripts-base-en-v1",progress);

     {std::lock_guard lock(mutex);modelLoadMs=double(GetTickCount64()-start);modelVariant="omnivoice-f16";state="warming";}
     progress("reference voice");
     stage="voice_prepare";
     defaultConditioning=tts->prepare_voice(defaultVoice);
     defaultVoiceKey=VoiceKey(defaultVoice,std::filesystem::file_size(defaultVoice));
     {std::lock_guard lock(mutex);referenceCached=defaultConditioning.diskHit;}
     stage="warmup";
     tts->warmup(defaultConditioning,stream,progress);
     CheckSynthesisCancelled();
     progress("complete");
     {std::lock_guard lock(mutex);state="ready";warmupPhase="complete";warmupMs=double(GetTickCount64()-start);decoderMode=stream?"stream":"full";}
     synthesisCancelled=&job->cancelled;
    }
    const std::string mode=stream?"stream":"full";
    // Streaming only splits text. Both modes use the same offline session.
    {std::lock_guard lock(mutex);decoderMode=mode;}
    if(job->id==0&&!job->background){synthesisCancelled=nullptr;continue;}
    CheckSynthesisCancelled();
    stage="voice_prepare";
    const auto voiceStart=GetTickCount64();
    auto voice=job->request.value("voice",std::string{});
    auto voicePath=voice.empty()?defaultVoice:std::filesystem::u8path(voice);
    if(!voicePath.is_absolute())throw std::runtime_error("voice must be an absolute WAV path");
    std::error_code ec;auto size=std::filesystem::file_size(voicePath,ec);
    if(ec||size>16*1024*1024)throw std::runtime_error("Reference WAV is missing or exceeds 16 MiB");
    auto voiceKey=VoiceKey(voicePath,size);
    auto cached=voices.find(voiceKey);
    VoiceConditioning preparedVoice;
    const VoiceConditioning* conditioning = &defaultConditioning;
    std::string cacheKind="memory";
    if (voicePath == defaultVoice) {
        if (voiceKey != defaultVoiceKey) {
            defaultConditioning = tts->prepare_voice(defaultVoice);
            defaultVoiceKey = voiceKey;
            cacheKind=defaultConditioning.diskHit?"disk":"transcribed";
        }
    } else {
        if (cached == voices.end()) {
            preparedVoice=tts->prepare_voice(voicePath);
            cacheKind=preparedVoice.diskHit?"disk":"transcribed";
            // Remove obsolete versions of this path before pinning its new data.
            for(auto it=voicePaths.begin();it!=voicePaths.end();){
             if(it->second==voicePath){voices.erase(it->first);std::erase(voiceLru,it->first);it=voicePaths.erase(it);}else ++it;
            }
            if(rememberVoice(voiceKey,voicePath,preparedVoice))cached=voices.find(voiceKey);
        }
        if(cached!=voices.end()){
         conditioning=&cached->second;std::erase(voiceLru,voiceKey);voiceLru.push_back(voiceKey);
        }else conditioning=&preparedVoice;
    }
    {std::lock_guard lock(mutex);job->voicePrepareMs=double(GetTickCount64()-voiceStart);job->voiceCache=cacheKind;if(cacheKind=="disk")++voiceDiskHits;}
    if(job->background){
     std::lock_guard lock(mutex);++voicePrepared;voiceError.clear();backgroundJob.reset();synthesisCancelled=nullptr;continue;
    }
    auto generate = [&](const std::string& text, const chatterbox::GenerationOptions& options) {
        return tts->generate(text, options, *conditioning);
    };

    CheckSynthesisCancelled();
    stage="synthesis";
    {std::lock_guard lock(mutex);job->state="synthesizing";}
    chatterbox::GenerationOptions options;
    options.seed=job->request.value("seed",uint64_t(0));
    if(job->request.value("stream",false)){
     CheckSynthesisCancelled();runStreaming(job,generate,options);synthesisCancelled=nullptr;continue;
    }
    auto start=GetTickCount64();auto audio=generate(job->request.at("text").get<std::string>(),options);
    CheckSynthesisCancelled();
    if(audio.samples.empty()||audio.samples.size()>size_t(audio.sample_rate)*60)throw std::runtime_error("Invalid generated audio duration");
    for(auto sample:audio.samples)if(!std::isfinite(sample))throw std::runtime_error("Non-finite generated audio");
    {std::lock_guard lock(mutex);job->generationMs=double(GetTickCount64()-start);job->samples=audio.samples.size();job->duration=double(job->samples)/audio.sample_rate;job->finished=true;}
    if(job->request.value("await_start",false)){
     auto path=data/"audio"/(std::to_string(GetCurrentProcessId())+"-"+std::to_string(job->id)+".wav");
     job->audioPath=path;WriteWave(path,audio.samples,audio.sample_rate,gameData,job->request.value("cinematic_slot",0));
     if(job->request.value("lip_sync",std::string{})=="OVR2Viseme")job->visemes=AnalyzeVisemes(audio.samples,audio.sample_rate,assets);
    }
    prepareFull(job,std::move(audio.samples),audio.sample_rate);
   }catch(std::exception const&e){
    // A released utterance does not cancel the service's own model warmup.
    const bool cancelled=synthesisCancelled && synthesisCancelled->load();
    const auto error=SpeechGpu::Failure(e,false,stage,cancelled);
    if(job->background){
     std::lock_guard lock(mutex);
     if(job->cancelled){if(job->backgroundEpoch==backgroundEpoch&&!stopping)voiceQueue.push_front(job->request.at("voice").get<std::string>());}
     else {++voiceFailed;voiceError=error;}
     backgroundJob.reset();synthesisCancelled=nullptr;
     if(state!="ready"){tts.reset();clearVoiceMemory();decoderMode.clear();state="failed";detail=error;voiceQueue.clear();}
     continue;
    }
    std::lock_guard lock(mutex);job->state=job->cancelled?"cancelled":"failed";if(!job->cancelled)job->error=error;if(state!="ready"){tts.reset();clearVoiceMemory();decoderMode.clear();state="failed";detail=error;}}
   synthesisCancelled=nullptr;
  }
  tts.reset();if(SUCCEEDED(com))CoUninitialize();
 }
};
SpeechService::SpeechService(std::filesystem::path assets,std::filesystem::path data,std::filesystem::path gameData):impl(std::make_unique<Impl>(std::move(assets),std::move(data),std::move(gameData))){}
SpeechService::~SpeechService()=default;
uint64_t SpeechService::speak(Json const&r){
 if(!r.is_object()||!r.contains("text")||!r["text"].is_string())throw std::runtime_error("text string required");
 auto text=r["text"].get<std::string>();if(text.empty()||text.size()>2000||text.find('\0')!=std::string::npos)throw std::runtime_error("text must contain 1-2000 UTF-8 bytes without NUL");
 for(auto const&[key,value]:r.items())if(key!="text"&&key!="voice"&&key!="volume"&&key!="seed"&&key!="await_start"&&key!="lip_sync"&&key!="stream"&&key!="stream_audio_file"&&key!="cinematic_slot")throw std::runtime_error("Unknown option: "+key);
 if(r.contains("voice")&&(!r["voice"].is_string()||r["voice"].get<std::string>().find('\0')!=std::string::npos))throw std::runtime_error("voice must be a WAV path string");
 auto number=[&](char const*k,double low,double high){if(r.contains(k)&&(!r[k].is_number()||!std::isfinite(r[k].get<double>())||r[k].get<double>()<low||r[k].get<double>()>high))throw std::runtime_error(std::string("Invalid ")+k);};
 number("volume",0,1);number("seed",0,4294967295.0);
 for(auto k:{"seed"})if(r.contains(k)&&!r[k].is_number_integer())throw std::runtime_error(std::string(k)+" must be an integer");
 if(r.contains("stream")&&!r["stream"].is_boolean())throw std::runtime_error("stream must be boolean");
 if(r.contains("stream_audio_file")&&!r["stream_audio_file"].is_boolean())throw std::runtime_error("stream_audio_file must be boolean");
 if(r.contains("await_start")&&!r["await_start"].is_boolean())throw std::runtime_error("await_start must be boolean");
 if(r.contains("cinematic_slot")){
  auto const& slot=r["cinematic_slot"];
  if(impl->gameData.empty()||!r.value("await_start",false)||r.value("stream",false)
     ||!slot.is_number_integer()||slot<1||slot>130)
   throw std::runtime_error("cinematic_slot requires held full audio and an integer slot from 1 to 130");
 }
 if(r.contains("lip_sync")&&(!r["lip_sync"].is_string()||(r["lip_sync"]!="Audio2Face"&&r["lip_sync"]!="OVR2Viseme")))throw std::runtime_error("Invalid lip_sync");
 std::lock_guard lock(impl->mutex);
 impl->requireAvailable();
 CheckDecoderAssets(impl->assets,r.value("stream",false));
 impl->refreshFull();size_t active=0;for(auto const&[id,j]:impl->jobs)if(!Terminal(j->state))++active;
 if(active>=4)throw std::runtime_error("Speech queue full (four outstanding requests)");
 while(impl->jobs.size()>=32){auto it=std::find_if(impl->jobs.begin(),impl->jobs.end(),[](auto const&p){return Terminal(p.second->state);});if(it==impl->jobs.end())break;impl->jobs.erase(it);}
 auto job=std::make_shared<Job>();job->id=impl->next++;job->request=r;job->streaming=r.value("stream",false);job->paused=r.value("await_start",false);impl->jobs[job->id]=job;impl->queue.push_back(job);if(impl->backgroundJob) {
  // Finish useful conditioning for this reference; preempt unrelated work.
  auto requested=std::filesystem::u8path(r.value("voice",std::string{}));
  auto preparing=std::filesystem::u8path(impl->backgroundJob->request.at("voice").get<std::string>());
  if(requested!=preparing)impl->backgroundJob->cancelled=true;
 }impl->cv.notify_all();return job->id;
}
Json SpeechService::poll(uint64_t id,uint64_t afterRevision){
 std::lock_guard lock(impl->mutex);impl->refreshFull();auto it=impl->jobs.find(id);if(it==impl->jobs.end())return {{"id",id},{"state","missing"}};
 auto&j=*it->second;
 if(afterRevision>j.revision)throw std::runtime_error("Poll revision exceeds request revision");
 Json cues=Json::array();
 size_t offset=afterRevision?j.cueEnds.at(size_t(afterRevision-1)):0;
 for(size_t i=offset;i<j.cues.size();++i)cues.push_back(j.cues[i]);
 return {{"id",id},{"state",j.state},{"detail",j.error},{"position",j.position},{"duration",j.duration},{"samples",j.samples},{"voice_prepare_ms",j.voicePrepareMs},{"voice_cache",j.voiceCache},{"generation_ms",j.generationMs},{"streaming",j.streaming},{"lip_sync",j.request.value("lip_sync",std::string{})},{"stream_identity",std::to_string(GetCurrentProcessId())+":"+std::to_string(j.id)},{"finished",j.finished},{"starved",j.starved},{"revision",j.revision},{"first_audio_ms",j.firstAudioMs},{"cue_count",j.cues.size()},{"cues",std::move(cues)},{"cinematic_file",j.state=="ready" && j.request.contains("cinematic_slot")?CinematicFile(j.request.at("cinematic_slot").get<int>()):std::string{}},{"audio_path",j.state=="ready"||j.state=="playing"||j.state=="paused"||j.state=="completed"?j.audioPath.string():std::string{}}};
}
SpeechService::Clock SpeechService::clock(uint64_t id){
 std::lock_guard lock(impl->mutex);impl->refreshFull();auto it=impl->jobs.find(id);if(it==impl->jobs.end())throw std::runtime_error("Speech request was released");
 auto&j=*it->second;return {j.position,j.state,j.starved};
}
void SpeechService::unload(){
 std::lock_guard lock(impl->mutex);
 if(!impl->worker.joinable() || impl->deviceLost || impl->stopping)return;
 ++impl->backgroundEpoch;
 impl->voiceQueue.clear();impl->residentPaths.clear();
 if(impl->backgroundJob)impl->backgroundJob->cancelled=true;
 impl->warmupPending=false;
 impl->unloadPending=true;
 impl->cv.notify_all();
}
void SpeechService::configure(bool stream){
 std::lock_guard lock(impl->mutex);
 impl->requireAvailable();
 CheckDecoderAssets(impl->assets,stream);
 // A re-selection can overtake a pending unload. If destruction already
 // started, the worker will load a fresh engine on its next iteration.
 if(impl->state!="unloading")impl->unloadPending=false;
 if(impl->preferredStream==stream){
  if(impl->state=="idle"||impl->state=="unloading"||impl->state=="failed"){impl->warmupPending=true;impl->cv.notify_all();}
  return;
 }
 auto temporary=impl->data/"runtime.json.tmp",target=impl->data/"runtime.json";
 {std::ofstream out(temporary);out<<Json{{"stream",stream}}.dump();out.close();if(!out)throw std::runtime_error("Cannot save decoder preference");}
 if(!MoveFileExW(temporary.c_str(),target.c_str(),MOVEFILE_REPLACE_EXISTING))throw std::runtime_error("Cannot replace decoder preference");
 impl->preferredStream=stream;impl->warmupPending=true;impl->cv.notify_all();
}
// Status() also services playback. A diagnostic read must never advance it.
Json SpeechService::diagnostics() {
    Json result;
    {
        std::lock_guard lock(impl->mutex);
        result = {{"state",impl->state},{"capable",impl->capabilityReason.empty() && !impl->deviceLost}};
    }
    auto const& gpu = *SpeechGpu::selected.load();
    NativeDiagnostics::adapter(result,gpu.index,gpu.name,gpu.source,gpu.id);
    return result;
}
Json SpeechService::status(){std::lock_guard lock(impl->mutex);impl->refreshFull();size_t outstanding=0;for(auto const&[id,j]:impl->jobs)if(!Terminal(j->state))++outstanding;
 const auto& gpu=*SpeechGpu::selected.load();
 return {{"gpu_index",gpu.index},{"gpu_name",gpu.name},{"gpu_selection",gpu.source},{"api_version",4},{"unload_pending",impl->unloadPending},{"capable",impl->capabilityReason.empty() && !impl->deviceLost},{"reason",impl->deviceLost ? impl->detail : impl->capabilityReason},{"full_line_lookahead",true},{"optional_stream_audio_file",true},{"cinematic_wem",!impl->gameData.empty()},{"state",impl->state},{"detail",impl->detail},{"backend",BackendName},{"variant",impl->modelVariant},{"threads",2},{"startup_ms",impl->startupStages},{"reference_cached",impl->referenceCached},{"warmup_ms",impl->warmupMs},{"model_load_ms",impl->modelLoadMs},{"warmup_phase",impl->warmupPhase},{"decoder_mode",impl->decoderMode},{"preferred_stream",impl->preferredStream},{"decoder_prepare_ms",impl->decoderPrepareMs},{"outstanding",outstanding},{"voice_preparation",{
 {"supported",true},
 {"pending",impl->voiceQueue.size()},{"active",bool(impl->backgroundJob)},{"completed",impl->voicePrepared},{"failed",impl->voiceFailed},{"disk_hits",impl->voiceDiskHits},{"detail",impl->voiceError}}}};}
void SpeechService::cancel(uint64_t id){std::lock_guard lock(impl->mutex);impl->refreshFull();auto it=impl->jobs.find(id);if(it!=impl->jobs.end()&&!Terminal(it->second->state)){it->second->cancelled=true;if(it->second->state=="queued")it->second->state="cancelled";}impl->queue.erase(std::remove_if(impl->queue.begin(),impl->queue.end(),[](auto const&j){return j->cancelled.load();}),impl->queue.end());impl->refreshFull();impl->cv.notify_all();}
void SpeechService::pause(uint64_t id,bool value){std::lock_guard lock(impl->mutex);impl->refreshFull();auto it=impl->jobs.find(id);if(it==impl->jobs.end()||Terminal(it->second->state))throw std::runtime_error("No active speech request");it->second->paused=value;impl->refreshFull();impl->cv.notify_all();}
void SpeechService::reset(){std::lock_guard lock(impl->mutex);++impl->backgroundEpoch;impl->voiceQueue.clear();impl->residentPaths.clear();if(impl->backgroundJob)impl->backgroundJob->cancelled=true;for(auto&[id,j]:impl->jobs)j->cancelled=true;impl->refreshFull();impl->queue.clear();impl->jobs.clear();impl->cv.notify_all();}

Json SpeechService::timeline(uint64_t id){std::lock_guard lock(impl->mutex);impl->refreshFull();auto it=impl->jobs.find(id);if(it==impl->jobs.end()||(it->second->state!="ready"&&it->second->state!="playing"&&it->second->state!="paused"&&it->second->state!="completed")||it->second->visemes.is_null())throw std::runtime_error("Viseme timing is not ready");return it->second->visemes;}
void SpeechService::release(uint64_t id){cancel(id);std::lock_guard lock(impl->mutex);impl->jobs.erase(id);}

void SpeechService::prepare_voices(Json const& request){
 if(!request.is_object()||!request.contains("voices")||!request["voices"].is_array()||request["voices"].size()>256)
  throw std::runtime_error("voices must be an array of at most 256 absolute WAV paths");
 auto residents=request.value("resident",Json::array());
 if(!residents.is_array()||residents.size()>64)throw std::runtime_error("resident must contain at most 64 paths");
 auto validate=[](const Json& x){
  if(!x.is_string())throw std::runtime_error("Voice path must be a string");
  auto value=x.get<std::string>();
  if(value.empty()||value.size()>32768||value.find('\0')!=std::string::npos||!std::filesystem::u8path(value).is_absolute())throw std::runtime_error("Absolute voice path required");
  return value;
 };
 std::deque<std::string> pending;std::set<std::string> unique;std::set<std::filesystem::path> pinned;
 for(auto& x:residents){auto value=validate(x);pinned.insert(std::filesystem::u8path(value));}
 for(auto& x:request["voices"]){auto value=validate(x);if(unique.insert(value).second)pending.push_back(value);}
 for(auto& x:residents)if(!unique.count(x.get<std::string>()))throw std::runtime_error("Resident voice must also appear in voices");
 std::lock_guard lock(impl->mutex);
 impl->requireAvailable();
 ++impl->backgroundEpoch;
 if(impl->backgroundJob){
  auto active=impl->backgroundJob->request.at("voice").get<std::string>();
  auto found=std::find(pending.begin(),pending.end(),active);
  if(found!=pending.end()&&!impl->backgroundJob->cancelled){
   // Incremental reference imports must not restart an included active voice.
   pending.erase(found);impl->backgroundJob->backgroundEpoch=impl->backgroundEpoch;
  }else impl->backgroundJob->cancelled=true;
 }
 impl->voiceQueue=std::move(pending);impl->residentPaths=std::move(pinned);
 impl->cv.notify_all();
}
