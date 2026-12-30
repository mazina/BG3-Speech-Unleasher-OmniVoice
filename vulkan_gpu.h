#pragma once
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <vector>
#include <string>
#include <memory>
#include <algorithm>
#include <cwchar>

#include "speech_gpu.h"
#include "native_diagnostics.h"
#include <string_view>
#include <stdexcept>
#include <cstdint>
#include <cstring>
namespace SpeechGpu {
using Microsoft::WRL::ComPtr;

struct Candidate {
    Choice choice;
    LUID luid{};
    bool valid = false;
    UINT64 local = 0;
    UINT64 render = 0;
};

inline void Attribute(std::vector<Candidate>& list, DWORD pid, const wchar_t* name, UINT64 time) {
    DWORD process, hi, lo;
    UINT physical, engine;
    wchar_t type[16]{};
    if (!name || !time || swscanf_s(name, L"pid_%lu_luid_0x%lx_0x%lx_phys_%u_eng_%u_engtype_%15ls",
            &process, &hi, &lo, &physical, &engine, type, unsigned(std::size(type))) != 6 ||
            process != pid || _wcsicmp(type, L"3D") != 0) return;
    for (auto& c : list) {
        LUID id = c.luid;
        if (c.valid && DWORD(id.HighPart) == hi && id.LowPart == lo) c.render += time;
    }
}

// The raw cumulative 3D time needs a single sample. Ignore copy, display and compute engines.
inline void Read3D(std::vector<Candidate>& list, DWORD pid) {
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> lib(
        LoadLibraryExW(L"pdh.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), FreeLibrary);
    if (!lib) return;
    auto proc = [&](const char* name) { return GetProcAddress(lib.get(), name); };
    auto open = reinterpret_cast<decltype(&PdhOpenQueryW)>(proc("PdhOpenQueryW"));
    auto close = reinterpret_cast<decltype(&PdhCloseQuery)>(proc("PdhCloseQuery"));
    auto add = reinterpret_cast<decltype(&PdhAddEnglishCounterW)>(proc("PdhAddEnglishCounterW"));
    auto sample = reinterpret_cast<decltype(&PdhCollectQueryData)>(proc("PdhCollectQueryData"));
    auto get = reinterpret_cast<decltype(&PdhGetRawCounterArrayW)>(proc("PdhGetRawCounterArrayW"));
    if (!open || !close || !add || !sample || !get) return;
    PDH_HQUERY q{};
    if (open(nullptr, 0, &q) != ERROR_SUCCESS) return;
    std::unique_ptr<void, decltype(close)> guard(q, close);
    PDH_HCOUNTER counter{};
    if (add(q, L"\\GPU Engine(*)\\Running Time", 0, &counter) != ERROR_SUCCESS ||
        sample(q) != ERROR_SUCCESS) return;
    DWORD bytes=0, count=0;
    if (get(counter,&bytes,&count,nullptr) != PDH_MORE_DATA || !bytes || bytes > 16*1024*1024) return;
    std::vector<BYTE> data(bytes);
    auto items = reinterpret_cast<PDH_RAW_COUNTER_ITEM_W*>(data.data());
    if (get(counter,&bytes,&count,items) != ERROR_SUCCESS) return;
    for (DWORD i=0; i<count; ++i) {
        const auto& v = items[i].RawValue;
        if ((v.CStatus == PDH_CSTATUS_VALID_DATA || v.CStatus == PDH_CSTATUS_NEW_DATA) && v.FirstValue > 0)
            Attribute(list,pid,items[i].szName,UINT64(v.FirstValue));
    }
}

// The indices here are GGML Vulkan indices, never DXGI ordinals.
using DeviceInfo = int (*)(int, uint8_t*, char*);
inline bool Same(LUID a, LUID b) {
    return a.HighPart == b.HighPart && a.LowPart == b.LowPart;
}

inline Choice Decide(const std::vector<Candidate>& list, LUID preferred) {
    if (list.empty()) throw std::runtime_error("No compatible Vulkan GPU is available");
    auto pick = [](Choice choice, const char* source) {
        choice.source = source;
        return choice;
    };
    if (list.size() == 1) return pick(list.front().choice, "single_gpu");
    const Candidate *renderer=nullptr, *largest=nullptr, *high=nullptr;
    for (const auto& c : list) {
        if (!c.valid) continue;
        if (c.render && (!renderer || c.render > renderer->render ||
            (c.render == renderer->render && c.local > renderer->local))) renderer=&c;
        if (c.local >= 64ull*1024*1024 && (!largest || c.local > largest->local)) largest=&c;
        if (Same(c.luid, preferred)) high=&c;
    }
    if (renderer) return pick(renderer->choice, "bg3_3d_time");
    if (largest) return pick(largest->choice, "process_memory");
    if (high) return pick(high->choice, "high_performance");
    return pick(list.front().choice, "vulkan_default");
}

inline LUID ReadDxgi(std::vector<Candidate>& list) {
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> lib(
        LoadLibraryExW(L"dxgi.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32), FreeLibrary);
    if (!lib) return {};
    auto create = reinterpret_cast<decltype(&CreateDXGIFactory2)>(GetProcAddress(lib.get(),"CreateDXGIFactory2"));
    ComPtr<IDXGIFactory4> factory;
    if (!create || FAILED(create(0,IID_PPV_ARGS(&factory)))) return {};
    for (auto& gpu : list) {
        ComPtr<IDXGIAdapter3> adapter;
        DXGI_QUERY_VIDEO_MEMORY_INFO mem{};
        if (gpu.valid && SUCCEEDED(factory->EnumAdapterByLuid(gpu.luid,IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(adapter->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&mem)))
            gpu.local = mem.CurrentUsage;
    }
    ComPtr<IDXGIFactory6> ranked;
    if (FAILED(factory.As(&ranked))) return {};
    for (UINT i=0;;++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(ranked->EnumAdapterByGpuPreference(i,DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                     IID_PPV_ARGS(&adapter)))) return {};
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) continue;
        for (auto& c : list)
            if (c.valid && Same(desc.AdapterLuid,c.luid)) return c.luid;
    }
}

inline Choice Select(DeviceInfo info) {
    if (!info) return {0, "", "legacy_runtime"};
    const int count=info(-1,nullptr,nullptr);
    if (count < 1) throw std::runtime_error("No compatible Vulkan GPU is available");
    std::vector<Candidate> list(count);
    for (int i=0; i<count; ++i) {
        auto& c=list[i];
        c.choice.index=i;
        static_assert(sizeof(LUID)==8);
        int result=info(i,reinterpret_cast<uint8_t*>(&c.luid),c.choice.name);
        if (result < 0) throw std::runtime_error("Could not inspect Vulkan device " + std::to_string(i));
        c.valid=result==1 && (c.luid.HighPart || c.luid.LowPart);
        if (c.valid) memcpy(&c.choice.id,&c.luid,sizeof(c.luid));
    }
    LUID preferred{};
    if (list.size()>1) {
        Read3D(list,GetCurrentProcessId());
        preferred=ReadDxgi(list);
    }
    return Decide(list,preferred);
}


// The worker owns the per-thread failure slot in its own GGML runtime.
using TakeFailure = int (*)(size_t*, char*);
inline thread_local TakeFailure takeFailure = nullptr;
inline void BeginJob() {
    if (takeFailure) takeFailure(nullptr,nullptr);
}

struct Memory {
    UINT64 used=0, budget=0, commitFree=0;
    bool commitKnown=false;
    bool tight() const { return budget && used >= budget-budget/20; }
};

inline Memory Snapshot(const Choice& choice) {
    Memory result;
    MEMORYSTATUSEX ram{sizeof ram};
    if (GlobalMemoryStatusEx(&ram)) {
        result.commitFree=ram.ullAvailPageFile;
        result.commitKnown=true;
    }
    if (!choice.id) return result;
    LUID luid{};
    memcpy(&luid,&choice.id,sizeof(luid));
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> lib(
        LoadLibraryExW(L"dxgi.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32), FreeLibrary);
    if (!lib) return result;
    auto create=reinterpret_cast<decltype(&CreateDXGIFactory2)>(GetProcAddress(lib.get(),"CreateDXGIFactory2"));
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter3> gpu;
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (create && SUCCEEDED(create(0,IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByLuid(luid,IID_PPV_ARGS(&gpu))) &&
        SUCCEEDED(gpu->QueryVideoMemoryInfo(0,DXGI_MEMORY_SEGMENT_GROUP_LOCAL,&info))) {
        result.used=info.CurrentUsage;
        result.budget=info.Budget;
    }
    return result;
}

enum class Kind { Other, Device, Host, Lost, Limit, Allocation, UnknownMemory };
inline Kind Classify(std::string text, int code, bool badAlloc) {
    for (char& c:text) if(c>='A' && c<='Z') c+='a'-'A';
    auto has=[&](const char* s){return text.find(s)!=std::string::npos;};
    // GGML also constructs OutOfDeviceMemoryError for these constraints.
    if (has("exceeds device buffer size limit") || has("no suitable memory type")) return Kind::Limit;
    if (code==-4 || has("errordevicelost") || has("vk_error_device_lost") || has("vulkan device lost")) return Kind::Lost;
    if (code==-1 || has("erroroutofhostmemory") || has("vk_error_out_of_host_memory")) return Kind::Host;
    if (code==-2 || has("erroroutofdevicememory") || has("vk_error_out_of_device_memory")) return Kind::Device;
    if (badAlloc || has("bad allocation") || has("bad_alloc")) return Kind::Host;
    if (has("out of memory")) return Kind::UnknownMemory;
    if (code || has("failed to allocate") || has("cannot allocate") || has("allocation failed") ||
        has("could not allocate") || has("device memory allocation")) return Kind::Allocation;
    return Kind::Other;
}

inline std::string Diagnosis(Kind k, const Memory& mem) {
    switch(k) {
    case Kind::Device: return "Vulkan device memory allocation failed (VK_ERROR_OUT_OF_DEVICE_MEMORY).";
    case Kind::Host: return "Host memory allocation failed.";
    case Kind::UnknownMemory: return "Out of memory. The allocation may involve system or GPU memory.";
    case Kind::Limit: return "Vulkan buffer size or memory type is unsupported.";
    case Kind::Lost: return mem.tight()
        ? "Vulkan device lost. GPU memory pressure is a likely contributor."
        : "Vulkan device lost. Cause unknown.";
    case Kind::Allocation: return mem.tight()
        ? "Allocation failed. GPU memory pressure is a likely contributor."
        : "Allocation failed. Cause unknown.";
    default: return {};
    }
}

inline NativeDiagnostics::Failure Evidence(Kind kind, const char* stage, std::string_view text) {
    switch (kind) {
    case Kind::Device: return {stage,"DEVICE_ALLOCATION"};
    case Kind::Host: return {stage,"HOST_ALLOCATION"};
    case Kind::Lost: return {stage,"DEVICE_LOST"};
    case Kind::Limit: return {stage,"BUFFER_LIMIT"};
    case Kind::Allocation: return {stage,"ALLOCATION"};
    case Kind::UnknownMemory: return {stage,"OUT_OF_MEMORY"};
    default: break;
    }
    if (text.starts_with("No compatible Vulkan")) return {stage,"NO_GPU"};
    if (text.starts_with("Incompatible audio.cpp")) return {stage,"RUNTIME_VERSION","audiocpp.dll"};
    if (text.starts_with("Could not load OmniVoice runtime")) return {stage,"RUNTIME_LOAD","audiocpp.dll"};
    if (text.starts_with("Windows audio error") || text.starts_with("Native audio"))
        return {"playback","AUDIO_DEVICE"};
    // Model weights can contain "reference" in their names before a WAV is ever opened.
    if (text.starts_with("Invalid Turbo reference filter "))
        return {stage,"INVALID_ASSET","chatterbox-s3gen.gguf"};
    if (text.starts_with("Cannot load Turbo decoder reference weights"))
        return {stage,"MODEL","chatterbox-s3gen.gguf"};
    if (text.starts_with("Incompatible Chatterbox Turbo language model") ||
        text.starts_with("Missing Turbo voice encoder weights"))
        return {stage,"INVALID_ASSET","chatterbox-t3-turbo.gguf"};
    if (text.starts_with("Unable to load the reference transcriber"))
        return {stage,"MODEL","ggml-base.en.bin"};
    if (std::string_view(stage) == "model_load") return {stage,"MODEL"};
    if (std::string_view(stage) == "voice_prepare") return {stage,"REFERENCE"};
    if (text.starts_with("Cannot load") || text.starts_with("Unable to load")) return {stage,"MODEL"};
    return {stage,"SPEECH"};
}

inline std::string Failure(const std::exception& e, bool lost=false,
                           const char* stage="synthesis", bool cancelled=false) {
    // Preserve the engine exception even if memory for diagnostics is limited.
    try {
        char original[384]{};
        size_t size=0;
        int code=takeFailure ? takeFailure(&size,original) : 0;
        std::string text=e.what();
        if (text=="cancelled") return text;
        const bool host=dynamic_cast<const std::bad_alloc*>(&e)!=nullptr;
        Kind kind=lost ? Kind::Lost : Classify(text,0,host);
        if (code && (kind==Kind::Other || kind==Kind::Allocation || kind==Kind::UnknownMemory)) {
            const auto bufferKind=Classify(original,code,false);
            kind=bufferKind;
            if (text!=original) text+="\nVulkan buffer error: "+std::string(original);
            if (code==-1) text+=" (VK_ERROR_OUT_OF_HOST_MEMORY)";
            text+="\nBuffer request: "+std::to_string(size)+" bytes";
        }
        const auto& gpu=*selected.load();
        auto mem=kind==Kind::Other ? Memory{} : Snapshot(gpu);
        if (!cancelled || kind==Kind::Lost) {
            auto f=Evidence(kind,stage,text);
            // OmniVoice caches the library handle (including a failed load) for the process.
            const std::string_view failureCode(f.code);
            f.restart=kind==Kind::Lost || failureCode=="RUNTIME_LOAD" || failureCode=="RUNTIME_VERSION";
            f.used=mem.used;
            f.budget=mem.budget;
            f.commitKnown=mem.commitKnown;
            f.commitFree=mem.commitFree;
            f.request=size;
            f.vkResult=code;
            NativeDiagnostics::worker.record(f);
        }
        if (kind==Kind::Other) return text;
        std::string detail=Diagnosis(kind,mem);
        detail+="\nVulkan device "+std::to_string(gpu.index)+" "+gpu.name+" ("+gpu.source+")";
        detail+="\nGPU local usage/budget (process): ";
        detail+=mem.budget ? std::to_string(mem.used>>20)+"/"+std::to_string(mem.budget>>20)+" MiB" : "unavailable";
        if(mem.commitKnown) detail+=" | available commit: "+std::to_string(mem.commitFree>>20)+" MiB";
        detail+="\n"+text;
        if (logger) logger(detail);
        return detail;
    } catch (...) {
        return e.what();
    }
}

// Only the synthesis worker performs discovery. Keep the mapping with the
// process-lifetime GGML device registry across model unloads and Lua resets.
inline int Index(DeviceInfo info, TakeFailure take=nullptr) {
    takeFailure=take;
    static const Choice choice=Select(info);
    if (selected.exchange(&choice)==&pending && logger)
        logger("Vulkan device " + std::to_string(choice.index) + " " + choice.name +
               " (" + choice.source + ")");
    return choice.index;
}
}
