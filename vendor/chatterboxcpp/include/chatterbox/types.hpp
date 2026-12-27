#pragma once

#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace chatterbox {

constexpr int kSampleRate = 24000;
constexpr int kS3SampleRate = 16000;
constexpr int kS3Hop = 160;
constexpr int kS3TokenHop = 640;
constexpr int kS3TokenRate = 25;
constexpr int kSamplesPerS3Token = kSampleRate / kS3TokenRate;
constexpr int64_t kSpeechVocabSize = 6561;
constexpr int64_t kSilenceToken = 4299;
constexpr int64_t kStartSpeechToken = 6561;
constexpr int64_t kStopSpeechToken = 6562;

// Upstream Python constant aliases.
constexpr int S3GEN_SR = kSampleRate;
constexpr int64_t S3GEN_SIL = kSilenceToken;
constexpr int S3_SR = kS3SampleRate;
constexpr int S3_HOP = kS3Hop;
constexpr int S3_TOKEN_HOP = kS3TokenHop;
constexpr int S3_TOKEN_RATE = kS3TokenRate;
constexpr int64_t SPEECH_VOCAB_SIZE = kSpeechVocabSize;
constexpr int64_t SOS = kStartSpeechToken;
constexpr int64_t EOS = kStopSpeechToken;

enum class Variant {
  EnglishOnnx,
  OriginalPython,
  MultilingualPython,
  TurboPython,
  VoiceConversion,
};

enum class PunctuationMode {
  English,
  Turbo,
  Multilingual,
};

struct Audio {
  int sample_rate = kSampleRate;
  std::vector<float> samples;
};

struct EncodedText {
  std::vector<int64_t> input_ids;
  std::vector<int64_t> attention_mask;
};

struct GenerationOptions {
  std::function<void(const Audio&, bool)> stream_audio;
  int64_t max_new_tokens = 1000;
  float exaggeration = 0.5f;
  float temperature = 0.8f;
  float repetition_penalty = 1.2f;
  float min_p = 0.05f;
  float top_p = 1.0f;
  float cfg_weight = 0.5f;
  int64_t top_k = 0;
  bool do_sample = true;
  std::string language_id;
  uint64_t seed = 0;
};

struct GenerationTrace {
  Audio audio;
  std::vector<int64_t> generated_ids;
  std::vector<int64_t> speech_tokens;
};

struct TTSGenerationTrace {
  Audio audio;
  std::string prepared_text;
  std::vector<int64_t> input_ids;
  std::vector<int64_t> generated_ids;
  std::vector<int64_t> speech_tokens;
};

struct VCConversionTrace {
  Audio audio;
  std::vector<int64_t> source_audio_tokens;
  std::vector<int64_t> speech_tokens;
};

std::vector<int64_t> drop_invalid_speech_tokens(const std::vector<int64_t>& tokens);
std::vector<int64_t> drop_invalid_tokens(const std::vector<int64_t>& tokens);
std::vector<int64_t> slice_speech_tokens(const std::vector<int64_t>& tokens);

class Error : public std::runtime_error {
 public:
  explicit Error(const std::string& message) : std::runtime_error(message) {}
};

}  // namespace chatterbox
