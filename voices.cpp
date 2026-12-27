#include <windows.h>
#include <algorithm>
#include "voices.h"
#include "native_audio.h"
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <map>
#include <atomic>
namespace {struct Work {uint64_t id;std::string name,state="queued",error,path;std::vector<uint8_t> bytes;std::atomic_bool cancelled=false;};}
struct VoiceStore::Impl {
 std::filesystem::path root,assets;std::mutex mutex;std::condition_variable cv;std::deque<std::shared_ptr<Work>> queue;std::map<uint64_t,std::shared_ptr<Work>> jobs;bool stop=false;uint64_t next=1;std::thread worker;
 Impl(std::filesystem::path r,std::filesystem::path a):root(std::move(r)),assets(std::move(a)){std::filesystem::create_directories(root);worker=std::thread([this]{run();});}
 ~Impl(){{std::lock_guard l(mutex);stop=true;for(auto&[id,j]:jobs)j->cancelled=true;}cv.notify_all();worker.join();}
 void run(){for(;;){std::shared_ptr<Work> j;{std::unique_lock l(mutex);cv.wait(l,[&]{return stop||!queue.empty();});if(stop)return;j=queue.front();queue.pop_front();j->state="decoding";}
 try {if(j->cancelled)continue;auto audio=DecodeAudio(j->bytes,assets,&j->cancelled);if(j->cancelled)throw std::runtime_error("Reference decode cancelled");if(audio.samples.empty()||audio.samples.size()>size_t(audio.rate)*30)throw std::runtime_error("Reference must contain at most 30 seconds");
 auto path=root/(j->name+".wav"),tmp=root/(j->name+".partial.wav");WriteWave(tmp,audio.samples,audio.rate);
 {std::lock_guard l(mutex);if(j->cancelled){std::filesystem::remove(tmp);j->state="cancelled";}else {if(!MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))throw std::runtime_error("Cannot publish voice reference");j->path=path.string();j->state="ready";}}
 }catch(std::exception const&e){std::lock_guard l(mutex);j->error=e.what();j->state=j->cancelled?"cancelled":"failed";}j->bytes.clear();}}
};
VoiceStore::VoiceStore(std::filesystem::path r,std::filesystem::path a):impl(std::make_unique<Impl>(std::move(r),std::move(a))){}
VoiceStore::~VoiceStore()=default;
uint64_t VoiceStore::install(std::string name,std::span<uint8_t const> bytes){if(name.empty()||name.size()>100||name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_")!=std::string::npos)throw std::runtime_error("Invalid voice id");if(bytes.size()<12||bytes.size()>16*1024*1024)throw std::runtime_error("Reference size must be 12 bytes to 16 MiB");std::lock_guard l(impl->mutex);size_t active=0;for(auto&[id,j]:impl->jobs)if(j->state=="queued"||j->state=="decoding")active++;if(active>=4)throw std::runtime_error("Voice setup queue full");while(impl->jobs.size()>=32){auto it=std::find_if(impl->jobs.begin(),impl->jobs.end(),[](auto const& v){return v.second->state!="queued"&&v.second->state!="decoding";});if(it==impl->jobs.end())break;impl->jobs.erase(it);}auto j=std::make_shared<Work>();j->id=impl->next++;j->name=name;j->bytes.assign(bytes.begin(),bytes.end());impl->jobs[j->id]=j;impl->queue.push_back(j);impl->cv.notify_all();return j->id;}
Json VoiceStore::poll(uint64_t id){std::lock_guard l(impl->mutex);auto it=impl->jobs.find(id);if(it==impl->jobs.end())return {{"state","missing"}};auto&j=*it->second;return {{"id",id},{"state",j.state},{"detail",j.error},{"path",j.path},{"voice",j.name}};}
Json VoiceStore::list(){std::lock_guard l(impl->mutex);Json result=Json::object();for(auto const&e:std::filesystem::directory_iterator(impl->root))if(e.is_regular_file()&&e.path().extension()==".wav"&&e.path().stem().string().find('.')==std::string::npos)result[e.path().stem().string()]=e.path().string();return result;}
void VoiceStore::reset(){std::lock_guard l(impl->mutex);for(auto&[id,j]:impl->jobs)j->cancelled=true;impl->queue.clear();impl->jobs.clear();}
