#pragma once
#include <filesystem>
#include <memory>
#include "vendor/json.hpp"
using Json=nlohmann::json;
class SpeechService {
 struct Impl; std::unique_ptr<Impl> impl;
public:
 explicit SpeechService(std::filesystem::path assets, std::filesystem::path data = {}, std::filesystem::path gameData = {});
 ~SpeechService();
 uint64_t speak(Json const& request);
 Json poll(uint64_t id, uint64_t afterRevision = 0);
 struct Clock { double position; std::string state; bool starved; };
 Clock clock(uint64_t id);
 void configure(bool streaming);
 void unload();
 void prepare_voices(Json const& request);
 Json status();
 Json diagnostics();
 Json timeline(uint64_t id);
 void release(uint64_t id);
 void cancel(uint64_t id);
 void pause(uint64_t id,bool value);
 void reset();
};
