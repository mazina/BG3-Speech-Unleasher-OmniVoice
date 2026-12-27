#pragma once

#include <string>

#include "chatterbox/types.hpp"

namespace chatterbox {

Audio read_wav_mono(const std::string& path);
void write_wav_mono16(const std::string& path, const Audio& audio);
Audio resample_linear(const Audio& audio, int target_sample_rate);
double integrated_loudness_lufs(const Audio& audio);
Audio normalize_loudness(const Audio& audio, double target_lufs = -27.0);

}  // namespace chatterbox
