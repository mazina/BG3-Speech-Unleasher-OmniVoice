#include <windows.h>
#include <algorithm>
#include <cmath>
#include "omni_tts.h"
#include "cancel.h"
#include "reference_hash.h"
#include "whisper.h"
#include "vendor/audiocpp.h"
#include "vulkan_gpu.h"

namespace mazzle {
namespace fs=std::filesystem;
static constexpr auto modelFile="model/omnivoice-f16.gguf";
std::string OmniCapability(const fs::path& root) {
    for(auto file:{"audiocpp.dll",modelFile,"model/ggml-base.en.bin","model/default_voice.wav","packed_codebooks.bin"}) {
        std::error_code ec;
        if (!fs::is_regular_file(root/file,ec)) return std::string("Missing OmniVoice asset: ")+file;
    }
    return {};
}

// Resolve only on the worker, after the user actually requests OmniVoice.
struct OmniTTS::Engine {
    HMODULE module;
    fs::path asrModel,cache;
    std::unique_ptr<whisper_context,decltype(&whisper_free)> asr{nullptr,whisper_free};
    std::string transcript(const chatterbox::Audio& ref,bool& hit) {
        auto hash=voice_cache::digest(ref.samples.data(),ref.samples.size()*sizeof(float));
        auto path=cache/(voice_cache::hex(hash)+".txt");
        std::string text;
        if(std::ifstream in(path); in && std::getline(in,text) && !text.empty() && text.size()<=4096) {
            hit=true;
            return text;
        }
        // The shipped transcript is valid only for this exact resampled PCM.
        // Replacements and custom voices still use the normal Whisper cache.
        std::ifstream bundled(asrModel.parent_path()/"default_voice.transcript");
        std::string digest;
        if (std::getline(bundled,digest) && digest==voice_cache::hex(hash) &&
            std::getline(bundled,text) && !text.empty() && text.size()<=4096) {
            hit=true;
            return text;
        }
        text.clear();
        CheckSynthesisCancelled();
        if(!asr) {
            auto cfg=whisper_context_default_params();
            cfg.use_gpu=false;
            asr.reset(whisper_init_from_file_with_params(asrModel.string().c_str(),cfg));
            if(!asr) throw std::runtime_error("Unable to load the reference transcriber");
        }
        auto mono=chatterbox::resample_linear(ref,WHISPER_SAMPLE_RATE);
        auto params=whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
        params.language="en";
        params.n_threads=4;
        params.no_context=true;
        params.no_timestamps=true;
        params.print_progress=params.print_realtime=params.print_timestamps=false;
        params.abort_callback=[](void*){ return synthesisCancelled && synthesisCancelled->load(); };
        if(whisper_full(asr.get(),params,mono.samples.data(),int(mono.samples.size()))!=0)
            throw std::runtime_error("Reference transcription failed");
        CheckSynthesisCancelled();
        for(int i=0;i<whisper_full_n_segments(asr.get());++i)
            text+=whisper_full_get_segment_text(asr.get(),i);
        auto begin=text.find_first_not_of(" \n\r\t");
        if(begin==std::string::npos || text.size()>4096)
            throw std::runtime_error("No usable speech detected in this voice reference");
        text.erase(0,begin);
        fs::create_directories(cache);
        auto temp=path; temp+=".tmp";
        std::ofstream out(temp);out<<text;out.close();
        if(!out || !MoveFileExW(temp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING))
            throw std::runtime_error("Cannot save voice transcript");
        return text;
    }
    template<class F> F symbol(const char* name) {
        auto ptr=GetProcAddress(module,name);
        if (!ptr) throw std::runtime_error(std::string("Incompatible audio.cpp: ")+name);
        return reinterpret_cast<F>(ptr);
    }
#define API(fn) decltype(&audiocpp_##fn) fn = symbol<decltype(&audiocpp_##fn)>("audiocpp_" #fn)
    API(last_error);
    API(registry_create); API(registry_free);
    API(model_load); API(model_free);
    API(options_create); API(options_free); API(options_set);
    API(session_prepare); API(session_create); API(session_free); API(session_run);
    API(request_create); API(request_free); API(request_set_text);
    API(request_set_option); API(request_set_voice_audio);
    API(result_free); API(result_audio);
#undef API
    std::unique_ptr<audiocpp_registry,decltype(registry_free)> registry{nullptr,registry_free};
    std::unique_ptr<audiocpp_model,decltype(model_free)> model{nullptr,model_free};
    std::unique_ptr<audiocpp_session,decltype(session_free)> session{nullptr,session_free};
    void check(audiocpp_status code) {
        if (code!=AUDIOCPP_OK) throw std::runtime_error(std::string("OmniVoice: ")+last_error());
    }
    Engine(HMODULE dll,const fs::path& root,const fs::path& data,const std::function<void(const std::string&)>& progress):module(dll) {
        audiocpp_registry* reg=nullptr;
        check(registry_create(nullptr,&reg)); registry.reset(reg);
        audiocpp_model_config cfg{};
        cfg.family_hint="omnivoice";
        audiocpp_model* weights=nullptr;
        if(progress) progress("reading model");
        check(model_load(reg,(root/modelFile).string().c_str(),&cfg,nullptr,&weights));
        model.reset(weights);
        // Older audio.cpp bundles only support our original default selection.
        auto devices = reinterpret_cast<SpeechGpu::DeviceInfo>(GetProcAddress(module, "MazzleVkDeviceInfo"));
        auto failure = reinterpret_cast<SpeechGpu::TakeFailure>(GetProcAddress(module, "MazzleVkTakeFailure"));
        audiocpp_backend_config backend{"vulkan",SpeechGpu::Index(devices,failure),4};
        audiocpp_session* instance=nullptr;
        std::unique_ptr<audiocpp_options,decltype(options_free)> options(options_create(),options_free);
        if (!options) throw std::bad_alloc();
        check(options_set(options.get(),"omnivoice.perf_mode","flash_attention"));
        // Invalidate on replacement or edits without hashing gigabytes at startup.
        // ChangeTime also catches edits that preserve the last-write timestamp.
        HANDLE file=CreateFileW((root/modelFile).c_str(),FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
        if(file!=INVALID_HANDLE_VALUE) {
            BY_HANDLE_FILE_INFORMATION id{};
            FILE_BASIC_INFO info{};
            bool ok=GetFileInformationByHandle(file,&id) &&
                GetFileInformationByHandleEx(file,FileBasicInfo,&info,sizeof(info));
            CloseHandle(file);
            if(ok && !data.empty()) {
                auto identity=std::to_string(id.dwVolumeSerialNumber)+"-"+std::to_string(id.nFileIndexHigh)+
                    "-"+std::to_string(id.nFileIndexLow)+"-"+std::to_string(info.ChangeTime.QuadPart)+
                    "-"+std::to_string(id.nFileSizeHigh)+"-"+std::to_string(id.nFileSizeLow)+"-vulkan-f16";
                auto dir=(data/"voice-tokens-v1").u8string();
                check(options_set(options.get(),"omnivoice.token_cache_directory",reinterpret_cast<const char*>(dir.c_str())));
                check(options_set(options.get(),"omnivoice.token_cache_identity",identity.c_str()));
            }
        }
        if(progress) progress("Vulkan session and weights");
        check(session_create(weights,"tts","offline",&backend,options.get(),&instance));
        session.reset(instance);
    }
    auto voice_request(const Voice& voice) {
        CheckSynthesisCancelled();
        std::unique_ptr<audiocpp_request,decltype(request_free)> req(request_create(),request_free);
        if (!req) throw std::bad_alloc();
        check(request_set_voice_audio(req.get(),voice.audio.samples.data(),voice.audio.samples.size(),voice.audio.sample_rate,1));
        check(request_set_option(req.get(),"reference_text",voice.transcript.c_str()));
        return req;
    }
    void prepare_tokens(const Voice& voice) {
        auto req=voice_request(voice);
        check(session_prepare(session.get(),req.get()));
        CheckSynthesisCancelled();
    }
    chatterbox::Audio run(const std::string& text,const Voice& voice,uint64_t seed,bool warmup=false) {
        auto req=voice_request(voice);
        check(request_set_text(req.get(),text.c_str(),"en"));
        check(request_set_option(req.get(),"num_inference_steps",warmup ? "2" : "32"));
        if(seed) check(request_set_option(req.get(),"seed",std::to_string(seed).c_str()));
        audiocpp_result* raw=nullptr;
        check(session_run(session.get(),req.get(),&raw));
        std::unique_ptr<audiocpp_result,decltype(result_free)> result(raw,result_free);
        CheckSynthesisCancelled();
        const float* samples=nullptr;
        size_t frames=0;
        int rate=0,channels=0;
        check(result_audio(raw,&samples,&frames,&rate,&channels));
        if (!samples || !frames || rate!=24000 || channels!=1 || frames>60*24000)
            throw std::runtime_error("Invalid OmniVoice waveform");
        chatterbox::Audio pcm{rate,{samples,samples+frames}};
        float peak=0.0f;
        for(float v:pcm.samples) {
            if(!std::isfinite(v)) throw std::runtime_error("Non-finite OmniVoice waveform");
            peak=std::max(peak,std::abs(v));
        }
        // Preserve normal dynamics. Attenuate the entire generated phrase
        // only if a sample would clip during integer PCM conversion.
        if(peak>=1.0f) {
            const float scale=0.99f/peak;
            for(float& v:pcm.samples) v*=scale;
        }
        return pcm;
    }
};

OmniTTS::OmniTTS(const fs::path& root,const fs::path& cache,
                 const std::function<void(const std::string&)>& progress) {
    // Keep the backend module resident for the lifetime of its GPU runtime.
    static HMODULE backend=LoadLibraryExW((root/"audiocpp.dll").c_str(),nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    if(!backend) throw std::runtime_error("Could not load OmniVoice runtime or GPU dependencies");
    engine=std::make_unique<Engine>(backend,root,cache.parent_path(),progress);
    engine->asrModel=root/"model/ggml-base.en.bin";
    engine->cache=cache;
}
OmniTTS::~OmniTTS()=default;
OmniTTS::Voice OmniTTS::prepare_voice(const fs::path& path) {
    auto ref=chatterbox::read_wav_mono(path.string());
    if (ref.sample_rate<8000 || ref.sample_rate>192000 || ref.samples.empty() ||
        ref.samples.size()>30ull*ref.sample_rate ||
        !std::all_of(ref.samples.begin(),ref.samples.end(),[](float s){return std::isfinite(s);}))
        throw std::runtime_error("Invalid OmniVoice reference (maximum 30 seconds)");
    Voice voice;
    voice.audio=chatterbox::resample_linear(ref,24000);
    voice.transcript=engine->transcript(voice.audio,voice.diskHit);
    engine->prepare_tokens(voice);
    return voice;
}
void OmniTTS::warmup(const Voice& ref,bool,const std::function<void(const std::string&)>& progress) {
    progress("OmniVoice Vulkan warmup");
    // Exercise the complete graph and waveform decoder. Discard this audio.
    engine->run("Ready.",ref,42,true);
}
chatterbox::Audio OmniTTS::generate(const std::string& text,const chatterbox::GenerationOptions& opts,const Voice& ref) {
    if(!opts.stream_audio) return engine->run(text,ref,opts.seed);
    // Keep each word intact, prefer sentence boundaries, never split a UTF-8 sequence.
    for(size_t pos=0;pos<text.size();) {
        size_t end=text.size();
        if(end-pos>88) {
            auto cut=text.find_last_of(".!?;:,",pos+79);
            if(cut==std::string::npos || cut<pos+30) cut=text.find_last_of(" \t\n",pos+79);
            if(cut==std::string::npos || cut<=pos) cut=text.find_first_of(" \t\n",pos+80);
            if(cut!=std::string::npos) end=cut+1;
        }
        auto next=text.find_first_not_of(" \t\r\n",end);
        // A dangling word or two costs a full diffusion pass, and the model
        // often mispronounces the join. Read a short tail in the same breath.
        if(next!=std::string::npos && text.size()-next<32) {
            end=text.size();
            next=std::string::npos;
        }
        auto pcm=engine->run(text.substr(pos,end-pos),ref,opts.seed);
        opts.stream_audio(pcm,next==std::string::npos);
        pos=next;
    }
    return {};
}
}
