#pragma once
#include <atomic>
#include <cstdint>
#include <string>

namespace SpeechGpu {
struct Choice {
    int index = -1;
    char name[256]{};
    const char* source = "uninitialized";
    uint64_t id = 0;
};
inline constexpr Choice pending{};
inline std::atomic<const Choice*> selected{&pending};
inline void (*logger)(const std::string&) = nullptr;
}
