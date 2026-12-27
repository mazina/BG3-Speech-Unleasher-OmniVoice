template<class Generate>
void runStreaming(std::shared_ptr<Job> const& job, Generate&& generate,
                  chatterbox::GenerationOptions options) {
    struct Chunk { std::vector<int16_t> pcm; };
    std::deque<std::shared_ptr<Chunk>> pending;
    bool generationDone = false;
    std::exception_ptr playbackError;
    const auto started = GetTickCount64();
    const auto path = data / "audio" / (std::to_string(GetCurrentProcessId()) + "-" + std::to_string(job->id) + ".pcm");
    const auto identity = std::to_string(GetCurrentProcessId()) + ":" + std::to_string(job->id);
    std::ofstream output;
    auto publish = [&](uint64_t samples, bool finished) {
        auto temporary = path; temporary += ".json.tmp";
        auto target = path; target += ".json";
        { std::ofstream header(temporary, std::ios::binary | std::ios::trunc);
          header << Json{{"identity",identity},{"samples",samples},{"finished",finished}}.dump();
          header.close(); if (!header) throw std::runtime_error("Cannot publish stream metadata"); }
        for (int attempt = 0; ; ++attempt) {
            if (MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) break;
            if (attempt == 5) throw std::runtime_error("Cannot replace stream metadata");
            Sleep(5u << attempt);
        }
    };
    if (job->request.value("stream_audio_file", true)) {
        { std::lock_guard lock(mutex); job->audioPath = path; }
        output.open(path, std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error("Cannot create streaming analysis audio");
        publish(0, false);
    }
    std::thread playback([&] {
        HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ComPtr<IXAudio2> engine;
        IXAudio2MasteringVoice* master = nullptr;
        IXAudio2SourceVoice* source = nullptr;
        std::deque<std::shared_ptr<Chunk>> retained;
        try {
            Check(XAudio2Create(&engine, 0, XAUDIO2_DEFAULT_PROCESSOR));
            Check(engine->CreateMasteringVoice(&master));
            WAVEFORMATEX format{};
            format.wFormatTag=WAVE_FORMAT_PCM;format.nChannels=1;format.nSamplesPerSec=48000;
            format.wBitsPerSample=16;format.nBlockAlign=2;format.nAvgBytesPerSec=96000;
            Check(engine->CreateSourceVoice(&source,&format));
            Check(source->SetVolume(job->request.value("volume",1.0f)));
            bool playing=false;
            for (;;) {
                std::unique_lock lock(mutex);
                if (stopping || job->cancelled) { job->state="cancelled"; break; }
                if (audioWake.exchange(false)) refreshFull();
                XAUDIO2_VOICE_STATE snapshot{};source->GetState(&snapshot);
                while (retained.size() > snapshot.BuffersQueued) retained.pop_front();
                while (!pending.empty() && retained.size() < 32) {
                    auto chunk=pending.front();pending.pop_front();
                    XAUDIO2_BUFFER buffer{};
                    buffer.AudioBytes=UINT32(chunk->pcm.size()*sizeof(int16_t));
                    buffer.pAudioData=reinterpret_cast<BYTE const*>(chunk->pcm.data());
                    Check(source->SubmitSourceBuffer(&buffer));retained.push_back(chunk);
                }
                if (job->paused && playing) { Check(source->Stop());playing=false; }
                if (!job->paused && !playing && !retained.empty() && job->state!="synthesizing"
                    && (playbackOwner==0 || playbackOwner==job->id)) {
                    Check(source->Start());
                    playbackOwner=job->id;
                    playing=true;
                    if (!job->firstAudioMs) job->firstAudioMs=double(GetTickCount64()-started);
                }
                source->GetState(&snapshot);
                job->position=double(snapshot.SamplesPlayed)/48000;
                job->starved=playing && snapshot.BuffersQueued==0 && !generationDone;
                if (playing) job->state="playing";
                else if (job->firstAudioMs) job->state="paused";
                if (generationDone && pending.empty() && snapshot.BuffersQueued==0) {
                    job->state="completed";job->position=job->duration;break;
                }
                cv.notify_all();
                cv.wait_for(lock,std::chrono::milliseconds(5));
            }
        } catch (...) {
            std::lock_guard lock(mutex);playbackError=std::current_exception();job->cancelled=true;cv.notify_all();
        }
        if (source) source->DestroyVoice();
        if (master) master->DestroyVoice();
        engine.Reset();
        {
            std::lock_guard lock(mutex);
            if (playbackOwner==job->id) playbackOwner=0;
            refreshFull();
        }
        if (SUCCEEDED(com)) CoUninitialize();
    });
    std::exception_ptr generationError;
    bool failedGeneration=false;
    try {
        uint64_t samples=0;
        options.stream_audio=[&](chatterbox::Audio const& audio,bool final) {
            CheckSynthesisCancelled();
            { std::unique_lock lock(mutex);
              cv.wait(lock,[&]{return stopping || job->cancelled || pending.size()<4;}); }
            CheckSynthesisCancelled();
            if (audio.sample_rate!=24000 || audio.samples.empty()) throw std::runtime_error("Invalid streaming decoder output");
            auto chunk=std::make_shared<Chunk>();chunk->pcm.reserve(audio.samples.size()*2);
            for (size_t i=0;i<audio.samples.size();++i) {
                float a=audio.samples[i], b=audio.samples[std::min(i+1,audio.samples.size()-1)];
                if (!std::isfinite(a) || !std::isfinite(b)) throw std::runtime_error("Non-finite streaming audio");
                for (float value : {a,(a+b)*.5f}) chunk->pcm.push_back(int16_t(std::clamp(value,-1.0f,1.0f)*32767));
            }
            Json cues=Json::array();
            if (job->request.value("lip_sync",std::string{})=="OVR2Viseme") {
                auto timing=AnalyzeVisemes(audio.samples,audio.sample_rate,assets);
                for (auto const& cue:timing.at("cues")) cues.push_back({
                    {"label","ovr:"+cue.at("ovr_viseme").get<std::string>()},
                    {"value",cue.at("ovr_viseme")=="sil"?0.0:1.0},
                    {"start_sample",samples+uint64_t(std::llround(cue.at("start_ms").get<double>()*48))},
                    {"end_sample",samples+uint64_t(std::llround(cue.at("end_ms").get<double>()*48))}});
            }
            samples+=chunk->pcm.size();
            if (samples>48000*600) throw std::runtime_error("Streaming speech exceeds ten minutes");
            if (output.is_open()) {
                output.write(reinterpret_cast<char const*>(chunk->pcm.data()),chunk->pcm.size()*sizeof(int16_t));
                output.flush();if (!output) throw std::runtime_error("Streaming analysis write failed");
                publish(samples,final);
            }
            { std::lock_guard lock(mutex);
              job->samples=samples;job->duration=double(samples)/48000;
              for (auto const& cue:cues) job->cues.push_back(cue);
              job->cueEnds.push_back(job->cues.size());++job->revision;pending.push_back(chunk);
              if (job->state=="synthesizing" && (samples>=48000*1.8 || final)) job->state="ready";
              if (final) {generationDone=true;job->finished=true;job->generationMs=double(GetTickCount64()-started);} }
            cv.notify_all();
        };
        generate(job->request.at("text").get<std::string>(),options);
        if (!generationDone) throw std::runtime_error("Streaming decoder omitted the final audio buffer");
    } catch (...) { generationError=std::current_exception();failedGeneration=!job->cancelled;job->cancelled=true;cv.notify_all(); }
    playback.join();
    if (playbackError) {job->cancelled=false;std::rethrow_exception(playbackError);}
    if (generationError) {if(failedGeneration)job->cancelled=false;std::rethrow_exception(generationError);}
}
