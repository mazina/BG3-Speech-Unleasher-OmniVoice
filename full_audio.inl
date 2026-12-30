// Full waveforms use the existing XAudio2 callback thread. The synthesis worker
// returns immediately after preparation, so one held line can overlap playback.
// All methods run under mutex except prepareFull's private construction work.
void refreshFull() {
 for(auto& [id,job]:jobs) {
  auto& j=*job;if(!j.full)continue;auto& a=*j.full;
  XAUDIO2_VOICE_STATE snapshot{};a.source->GetState(&snapshot);
  j.position=std::min(j.duration,double(snapshot.SamplesPlayed)*j.duration/double(j.samples));
  if(j.cancelled){a.source->Stop();j.state="cancelled";}
  else if(FAILED(a.error.load())){a.source->Stop();j.state="failed";NativeDiagnostics::worker.record({"playback","AUDIO_DEVICE"});j.error="Native audio device failed";}
  else if(a.started&&a.ended){j.state="completed";j.position=j.duration;}
  else if(a.started) {
   if(j.paused&&j.state=="playing"){a.source->Stop();j.state="paused";}
   else if(!j.paused&&j.state=="paused") {
    auto hr=a.source->Start();if(FAILED(hr)){j.state="failed";NativeDiagnostics::worker.record({"playback","AUDIO_DEVICE"});j.error="Cannot resume native audio";}else j.state="playing";
   }
  }
  if(Terminal(j.state)){
   j.full.reset();
   if(playbackOwner==id)playbackOwner=0;
  }
 }
 if(playbackOwner||stopping)return;
 for(auto& [id,job]:jobs) {
  if(!job->full||job->full->started||job->paused||job->cancelled||Terminal(job->state))continue;
  if(!fullEngineRunning){auto hr=fullEngine->StartEngine();if(FAILED(hr)){job->state="failed";NativeDiagnostics::worker.record({"playback","AUDIO_DEVICE"});job->error="Cannot start native audio engine";continue;}fullEngineRunning=true;}
  auto hr=job->full->source->Start();
  if(FAILED(hr)){job->state="failed";NativeDiagnostics::worker.record({"playback","AUDIO_DEVICE"});job->error="Cannot start native audio";continue;}
  job->full->started=true;job->state="playing";playbackOwner=id;break;
 }
 if(!playbackOwner&&fullEngineRunning){fullEngine->StopEngine();fullEngineRunning=false;}
}
void prepareFull(std::shared_ptr<Job> const& job,std::vector<float> pcm,int rate) {
 auto audio=std::make_unique<FullAudio>(audioWake,cv);audio->pcm=std::move(pcm);
 std::lock_guard lock(mutex);
 if(stopping||job->cancelled)throw std::runtime_error("Speech cancelled before playback");
 if(!fullEngine){Check(XAudio2Create(&fullEngine,0,XAUDIO2_DEFAULT_PROCESSOR));fullEngineRunning=true;}
 if(!fullMaster)Check(fullEngine->CreateMasteringVoice(&fullMaster));
 WAVEFORMATEX format{};format.wFormatTag=WAVE_FORMAT_IEEE_FLOAT;format.nChannels=1;format.nSamplesPerSec=rate;
 format.wBitsPerSample=32;format.nBlockAlign=4;format.nAvgBytesPerSec=rate*4;
 Check(fullEngine->CreateSourceVoice(&audio->source,&format,0,XAUDIO2_DEFAULT_FREQ_RATIO,audio.get()));
 Check(audio->source->SetVolume(job->request.value("volume",1.0f)));
 XAUDIO2_BUFFER buffer{};buffer.Flags=XAUDIO2_END_OF_STREAM;buffer.AudioBytes=UINT32(audio->pcm.size()*sizeof(float));
 buffer.pAudioData=reinterpret_cast<BYTE const*>(audio->pcm.data());Check(audio->source->SubmitSourceBuffer(&buffer));
 job->full=std::move(audio);job->state="ready";refreshFull();
}
