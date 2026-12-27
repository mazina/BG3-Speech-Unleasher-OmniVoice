#pragma once
#include <filesystem>
#include <vector>
#include <span>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <stdexcept>
#include "speech.h"
struct AudioData { int rate=0; std::vector<float> samples; };
AudioData DecodeAudio(std::span<uint8_t const>,std::filesystem::path const&,const std::atomic_bool* cancelled=nullptr);
std::vector<float> Resample16k(AudioData const&);
std::string CinematicFile(int slot);
void WriteWave(std::filesystem::path const&,std::span<float const>,int,std::filesystem::path const& gameData={},int slot=0);
Json AnalyzeVisemes(std::span<float const>,int,std::filesystem::path const&);
