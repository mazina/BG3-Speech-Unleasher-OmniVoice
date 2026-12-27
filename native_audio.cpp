#include <windows.h>
#include <fstream>
#include <algorithm>
#include "native_audio.h"
std::string CinematicFile(int slot){
 if(slot<1||slot>130)throw std::runtime_error("Invalid cinematic slot");
 return "MazzleOmniVoice/line"+std::to_string(slot)+".wem";
}
void WriteWave(std::filesystem::path const& p,std::span<float const> samples,int rate,
               std::filesystem::path const& gameData,int slot){
 if(rate<=0||samples.empty()||samples.size()>size_t(rate)*60)throw std::runtime_error("Invalid waveform duration");
 std::vector<int16_t> pcm;pcm.reserve(samples.size());
 for(float v:samples){
  if(!std::isfinite(v))throw std::runtime_error("Invalid audio sample");
  pcm.push_back(int16_t(std::clamp(std::lround(v*32767),-32768L,32767L)));
 }
 // Wwise and facial inference must consume exactly the same samples.
 auto write=[&](std::filesystem::path const& path,bool wem){
  std::ofstream f(path,std::ios::binary|std::ios::trunc);
  f.exceptions(std::ios::badbit|std::ios::failbit);
  auto u16=[&](uint16_t n){f.write(reinterpret_cast<char*>(&n),2);};
  auto u32=[&](uint32_t n){f.write(reinterpret_cast<char*>(&n),4);};
  auto bytes=uint32_t(pcm.size()*2);
  f.write("RIFF",4);u32(bytes+(wem?44:36));f.write("WAVEfmt ",8);u32(wem?24:16);
  u16(wem?65534:1);u16(1);u32(rate);u32(rate*2);u16(2);u16(16);
  if(wem){u16(6);u16(0);u32(0x4101);}
  f.write("data",4);u32(bytes);f.write(reinterpret_cast<const char*>(pcm.data()),bytes);
  f.close();
 };
 write(p,false);
 if(!slot)return;
 if(rate!=24000||!gameData.is_absolute()||!std::filesystem::is_directory(gameData))
  throw std::runtime_error("Cinematic audio requires 24 kHz PCM and a game Data directory");
 auto dest=gameData/CinematicFile(slot);
 auto dir=dest.parent_path();
 std::filesystem::create_directory(dir);
 if(GetFileAttributesW(dir.c_str())&FILE_ATTRIBUTE_REPARSE_POINT)
  throw std::runtime_error("Cinematic cache must be a local directory");
 // Publish only a complete recording. Do not truncate an in-use Wwise file.
 auto tmp=dest;tmp+=L"."+std::to_wstring(GetCurrentProcessId())+L".tmp";
 auto file=CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
 if(file==INVALID_HANDLE_VALUE)throw std::runtime_error("Cannot create temporary cinematic recording");
 CloseHandle(file);
 try{
  write(tmp,true);
  if(!MoveFileExW(tmp.c_str(),dest.c_str(),MOVEFILE_REPLACE_EXISTING))
   throw std::runtime_error("Cannot publish cinematic audio under Data/MazzleOmniVoice");
 }catch(...){DeleteFileW(tmp.c_str());throw;}
}
namespace {
struct Frame {int number,delay;float* visemes;unsigned length;float laughter;float* categories;unsigned category_count;};
void Check(int n){if(n)throw std::runtime_error("OVRLipSync error "+std::to_string(n));}
}
Json AnalyzeVisemes(std::span<float const> samples,int rate,std::filesystem::path const& assets){
 auto root=assets/"ovrlipsync";
 static auto vendor=LoadLibraryExW((root/"OVRLipSync.dll").c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
 static auto lib=LoadLibraryExW((root/"ovr_probe.dll").c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
 if(!vendor||!lib)throw std::runtime_error("Bundled OVRLipSync runtime is unavailable");
 auto sym=[&](char const* n){auto v=GetProcAddress(lib,n);if(!v)throw std::runtime_error("OVRLipSync entry missing");return v;};
 auto init=reinterpret_cast<int(*)(int,int)>(sym("probe_Initialize"));
 auto create=reinterpret_cast<int(*)(unsigned*,int,int,bool)>(sym("probe_CreateContextEx"));
 auto destroy=reinterpret_cast<int(*)(unsigned)>(sym("probe_DestroyContext"));
 auto signal=reinterpret_cast<int(*)(unsigned,int,int,int)>(sym("probe_SendSignal"));
 auto process=reinterpret_cast<int(*)(unsigned,void*,int,int,Frame*)>(sym("probe_ProcessFrameEx"));
 static bool initialized=false; if(!initialized){Check(init(48000,480));initialized=true;}
 unsigned context=0;Check(create(&context,1,48000,false));
 Json cues=Json::array();constexpr char const* labels[]={"sil","PP","FF","TH","DD","kk","CH","SS","nn","RR","aa","E","ih","oh","ou"};
 try {
 Check(signal(context,3,90,0));size_t count=(samples.size()*48000+rate-1)/rate;
 float weights[15]{};Frame frame{0,0,weights,15,0,nullptr,0};std::vector<int16_t> block(480);
 for(size_t start=0;start<count;start+=480){
  for(size_t i=0;i<480;i++){double pos=double(start+i)*rate/48000;size_t k=size_t(pos);float v=k<samples.size()?samples[k]:0;if(k+1<samples.size())v=float(v+(samples[k+1]-v)*(pos-k));block[i]=int16_t(std::clamp(std::lround(v*32767),-32768L,32767L));}
  Check(process(context,block.data(),480,0,&frame));int best=0;for(int i=0;i<15;i++){if(!std::isfinite(weights[i]))throw std::runtime_error("Invalid OVR weights");if(weights[i]>weights[best])best=i;}
  std::string label=labels[best];double end=double(std::min(start+480,count))/48;
  if(!cues.empty()&&cues.back()["ovr_viseme"]==label)cues.back()["end_ms"]=end;
  else cues.push_back({{"id",0},{"ovr_viseme",label},{"start_ms",double(start)/48},{"end_ms",end}});
 }
 }catch(...){destroy(context);throw;}Check(destroy(context));
 return {{"version",1},{"mapping","sapi-22"},{"status","available"},{"duration_ms",double(samples.size())*1000/rate},{"cues",cues}};
}

