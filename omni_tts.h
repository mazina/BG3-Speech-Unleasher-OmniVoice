#pragma once
#include <memory>
#include <filesystem>
#include "chatterbox/audio.hpp"

namespace mazzle {
std::string OmniCapability(const std::filesystem::path& root);
class OmniTTS {
    struct Engine;
    std::unique_ptr<Engine> engine;
public:
    struct Voice {
        chatterbox::Audio audio;
        std::string transcript;
        bool diskHit=false;
    };
    explicit OmniTTS(const std::filesystem::path& root,const std::filesystem::path& cache,
                     const std::function<void(const std::string&)>& progress = {});
    ~OmniTTS();
    Voice prepare_voice(const std::filesystem::path& path);
    void warmup(const Voice&, bool, const std::function<void(const std::string&)>&);
    chatterbox::Audio generate(const std::string&, const chatterbox::GenerationOptions&, const Voice&);
};
}
