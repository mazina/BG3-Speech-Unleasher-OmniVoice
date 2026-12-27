#include "chatterbox/audio.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef CHATTERBOXCPP_WITH_SOXR
#include <soxr.h>
#elif defined(CHATTERBOXCPP_WITH_LIBSAMPLERATE)
#include <samplerate.h>
#endif

namespace chatterbox {
namespace {

uint16_t read_u16(std::istream& in) {
  unsigned char b[2];
  in.read(reinterpret_cast<char*>(b), 2);
  return static_cast<uint16_t>(b[0] | (b[1] << 8));
}

uint32_t read_u32(std::istream& in) {
  unsigned char b[4];
  in.read(reinterpret_cast<char*>(b), 4);
  return static_cast<uint32_t>(b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24));
}

void write_u16(std::ostream& out, uint16_t value) {
  const unsigned char b[2] = {
      static_cast<unsigned char>(value & 0xff),
      static_cast<unsigned char>((value >> 8) & 0xff),
  };
  out.write(reinterpret_cast<const char*>(b), 2);
}

void write_u32(std::ostream& out, uint32_t value) {
  const unsigned char b[4] = {
      static_cast<unsigned char>(value & 0xff),
      static_cast<unsigned char>((value >> 8) & 0xff),
      static_cast<unsigned char>((value >> 16) & 0xff),
      static_cast<unsigned char>((value >> 24) & 0xff),
  };
  out.write(reinterpret_cast<const char*>(b), 4);
}

int32_t sign_extend(uint32_t value, int bits) {
  const uint32_t shift = 32u - static_cast<uint32_t>(bits);
  return static_cast<int32_t>(value << shift) >> shift;
}

struct Biquad {
  double b0 = 1.0;
  double b1 = 0.0;
  double b2 = 0.0;
  double a1 = 0.0;
  double a2 = 0.0;
  double z1 = 0.0;
  double z2 = 0.0;

  double process(double x) {
    const double y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
};

Biquad make_high_shelf(double sample_rate, double gain_db, double q, double frequency) {
  constexpr double pi = 3.14159265358979323846264338327950288;
  const double a = std::pow(10.0, gain_db / 40.0);
  const double w0 = 2.0 * pi * frequency / sample_rate;
  const double cos_w0 = std::cos(w0);
  const double alpha = std::sin(w0) / (2.0 * q);
  const double two_sqrt_a_alpha = 2.0 * std::sqrt(a) * alpha;

  const double b0 = a * ((a + 1.0) + (a - 1.0) * cos_w0 + two_sqrt_a_alpha);
  const double b1 = -2.0 * a * ((a - 1.0) + (a + 1.0) * cos_w0);
  const double b2 = a * ((a + 1.0) + (a - 1.0) * cos_w0 - two_sqrt_a_alpha);
  const double a0 = (a + 1.0) - (a - 1.0) * cos_w0 + two_sqrt_a_alpha;
  const double a1 = 2.0 * ((a - 1.0) - (a + 1.0) * cos_w0);
  const double a2 = (a + 1.0) - (a - 1.0) * cos_w0 - two_sqrt_a_alpha;
  return Biquad{b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
}

Biquad make_high_pass(double sample_rate, double q, double frequency) {
  constexpr double pi = 3.14159265358979323846264338327950288;
  const double w0 = 2.0 * pi * frequency / sample_rate;
  const double cos_w0 = std::cos(w0);
  const double alpha = std::sin(w0) / (2.0 * q);
  const double b0 = (1.0 + cos_w0) / 2.0;
  const double b1 = -(1.0 + cos_w0);
  const double b2 = (1.0 + cos_w0) / 2.0;
  const double a0 = 1.0 + alpha;
  const double a1 = -2.0 * cos_w0;
  const double a2 = 1.0 - alpha;
  return Biquad{b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
}

std::vector<double> k_weighted_samples(const Audio& audio) {
  Biquad shelf = make_high_shelf(audio.sample_rate, 4.0, 1.0 / std::sqrt(2.0), 1500.0);
  Biquad high_pass = make_high_pass(audio.sample_rate, 0.5, 38.0);
  std::vector<double> out;
  out.reserve(audio.samples.size());
  for (float sample : audio.samples) {
    out.push_back(high_pass.process(shelf.process(sample)));
  }
  return out;
}

double block_mean_square(const std::vector<double>& samples, size_t offset, size_t length) {
  double sum = 0.0;
  for (size_t i = 0; i < length; ++i) {
    const double sample = samples[offset + i];
    sum += sample * sample;
  }
  return sum / static_cast<double>(length);
}

double loudness_from_mean_square(double mean_square) {
  if (mean_square <= 0.0) {
    return -std::numeric_limits<double>::infinity();
  }
  return -0.691 + 10.0 * std::log10(mean_square);
}

}  // namespace

Audio read_wav_mono(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw Error("failed to open wav: " + path);
  }

  char riff[4];
  in.read(riff, 4);
  if (std::strncmp(riff, "RIFF", 4) != 0) {
    throw Error("not a RIFF wav: " + path);
  }
  (void)read_u32(in);
  char wave[4];
  in.read(wave, 4);
  if (std::strncmp(wave, "WAVE", 4) != 0) {
    throw Error("not a WAVE file: " + path);
  }

  uint16_t audio_format = 0;
  uint16_t channels = 0;
  uint32_t sample_rate = 0;
  uint16_t bits_per_sample = 0;
  std::vector<unsigned char> data;

  while (in && (!sample_rate || data.empty())) {
    char chunk_id[4];
    if (!in.read(chunk_id, 4)) {
      break;
    }
    const uint32_t chunk_size = read_u32(in);
    const std::streampos chunk_start = in.tellg();

    if (std::strncmp(chunk_id, "fmt ", 4) == 0) {
      audio_format = read_u16(in);
      channels = read_u16(in);
      sample_rate = read_u32(in);
      (void)read_u32(in);
      (void)read_u16(in);
      bits_per_sample = read_u16(in);
    } else if (std::strncmp(chunk_id, "data", 4) == 0) {
      data.resize(chunk_size);
      in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }

    in.seekg(chunk_start + static_cast<std::streamoff>(chunk_size + (chunk_size & 1)));
  }

  if (channels == 0 || sample_rate == 0 || data.empty()) {
    throw Error("wav is missing fmt or data chunk: " + path);
  }
  if (audio_format != 1 && audio_format != 3) {
    throw Error("unsupported wav format (only PCM and float are supported): " + path);
  }

  const size_t bytes_per_sample = bits_per_sample / 8;
  if (bytes_per_sample == 0 || data.size() % (bytes_per_sample * channels) != 0) {
    throw Error("invalid wav sample layout: " + path);
  }

  Audio audio;
  audio.sample_rate = static_cast<int>(sample_rate);
  const size_t frame_count = data.size() / (bytes_per_sample * channels);
  audio.samples.reserve(frame_count);

  for (size_t frame = 0; frame < frame_count; ++frame) {
    double sum = 0.0;
    for (size_t ch = 0; ch < channels; ++ch) {
      const size_t offset = (frame * channels + ch) * bytes_per_sample;
      float sample = 0.0f;
      if (audio_format == 3 && bits_per_sample == 32) {
        std::memcpy(&sample, data.data() + offset, sizeof(float));
      } else if (bits_per_sample == 8) {
        sample = (static_cast<int>(data[offset]) - 128) / 128.0f;
      } else if (bits_per_sample == 16) {
        const int16_t v = static_cast<int16_t>(data[offset] | (data[offset + 1] << 8));
        sample = static_cast<float>(v / 32768.0f);
      } else if (bits_per_sample == 24) {
        const uint32_t raw = static_cast<uint32_t>(data[offset]) |
                             (static_cast<uint32_t>(data[offset + 1]) << 8) |
                             (static_cast<uint32_t>(data[offset + 2]) << 16);
        sample = static_cast<float>(sign_extend(raw, 24) / 8388608.0f);
      } else if (bits_per_sample == 32) {
        const uint32_t raw = static_cast<uint32_t>(data[offset]) |
                             (static_cast<uint32_t>(data[offset + 1]) << 8) |
                             (static_cast<uint32_t>(data[offset + 2]) << 16) |
                             (static_cast<uint32_t>(data[offset + 3]) << 24);
        sample = static_cast<float>(static_cast<int32_t>(raw) / 2147483648.0f);
      } else {
        throw Error("unsupported PCM bit depth in wav: " + path);
      }
      sum += sample;
    }
    audio.samples.push_back(static_cast<float>(sum / channels));
  }
  return audio;
}

void write_wav_mono16(const std::string& path, const Audio& audio) {
  std::ofstream out(path, std::ios::binary);
  if (!out) {
    throw Error("failed to write wav: " + path);
  }

  const uint16_t channels = 1;
  const uint16_t bits_per_sample = 16;
  const uint32_t data_size = static_cast<uint32_t>(audio.samples.size() * sizeof(int16_t));

  out.write("RIFF", 4);
  write_u32(out, 36 + data_size);
  out.write("WAVE", 4);
  out.write("fmt ", 4);
  write_u32(out, 16);
  write_u16(out, 1);
  write_u16(out, channels);
  write_u32(out, static_cast<uint32_t>(audio.sample_rate));
  write_u32(out, static_cast<uint32_t>(audio.sample_rate * channels * bits_per_sample / 8));
  write_u16(out, static_cast<uint16_t>(channels * bits_per_sample / 8));
  write_u16(out, bits_per_sample);
  out.write("data", 4);
  write_u32(out, data_size);

  for (float sample : audio.samples) {
    const float clipped = std::max(-1.0f, std::min(1.0f, sample));
    const auto value = static_cast<int16_t>(std::lrint(clipped * 32767.0f));
    write_u16(out, static_cast<uint16_t>(value));
  }
}

Audio resample_linear(const Audio& audio, int target_sample_rate) {
  if (audio.sample_rate == target_sample_rate || audio.samples.empty()) {
    Audio copy = audio;
    copy.sample_rate = target_sample_rate;
    return copy;
  }

  const double ratio = static_cast<double>(target_sample_rate) / audio.sample_rate;
  const size_t out_size =
      std::max<size_t>(1, static_cast<size_t>(std::ceil(audio.samples.size() * ratio)));
  Audio out;
  out.sample_rate = target_sample_rate;
  out.samples.resize(out_size);

#ifdef CHATTERBOXCPP_WITH_SOXR
  size_t input_done = 0;
  size_t output_done = 0;
  soxr_io_spec_t io_spec = soxr_io_spec(SOXR_FLOAT32_I, SOXR_FLOAT32_I);
  soxr_quality_spec_t quality_spec = soxr_quality_spec(SOXR_HQ, 0);
  soxr_runtime_spec_t runtime_spec = soxr_runtime_spec(1);
  const soxr_error_t err =
      soxr_oneshot(static_cast<double>(audio.sample_rate),
                   static_cast<double>(target_sample_rate),
                   1,
                   audio.samples.data(),
                   audio.samples.size(),
                   &input_done,
                   out.samples.data(),
                   out.samples.size(),
                   &output_done,
                   &io_spec,
                   &quality_spec,
                   &runtime_spec);
  if (err != nullptr) {
    throw Error(std::string("libsoxr resampling failed: ") + soxr_strerror(err));
  }
  if (output_done < out.samples.size()) {
    std::fill(out.samples.begin() + static_cast<std::ptrdiff_t>(output_done),
              out.samples.end(),
              0.0f);
  }
  return out;
#elif defined(CHATTERBOXCPP_WITH_LIBSAMPLERATE)
  SRC_DATA data{};
  data.data_in = audio.samples.data();
  data.input_frames = static_cast<long>(audio.samples.size());
  data.data_out = out.samples.data();
  data.output_frames = static_cast<long>(out.samples.size());
  data.src_ratio = ratio;
  data.end_of_input = 1;
  const int err = src_simple(&data, SRC_SINC_BEST_QUALITY, 1);
  if (err != 0) {
    throw Error(std::string("libsamplerate resampling failed: ") + src_strerror(err));
  }
  const size_t output_done = static_cast<size_t>(data.output_frames_gen);
  if (output_done < out.samples.size()) {
    std::fill(out.samples.begin() + static_cast<std::ptrdiff_t>(output_done),
              out.samples.end(),
              0.0f);
  }
  return out;
#else
  constexpr int radius = 16;
  constexpr double pi = 3.14159265358979323846264338327950288;
  auto sinc = [](double x) {
    if (std::abs(x) < 1.0e-8) {
      return 1.0;
    }
    constexpr double pi_value = 3.14159265358979323846264338327950288;
    return std::sin(pi_value * x) / (pi_value * x);
  };

  for (size_t i = 0; i < out_size; ++i) {
    const double src = static_cast<double>(i) / ratio;
    const int center = static_cast<int>(std::floor(src));
    double value = 0.0;
    double weight_sum = 0.0;
    for (int j = center - radius + 1; j <= center + radius; ++j) {
      if (j < 0 || j >= static_cast<int>(audio.samples.size())) {
        continue;
      }
      const double distance = src - static_cast<double>(j);
      const double window_arg = std::abs(distance) / static_cast<double>(radius);
      if (window_arg >= 1.0) {
        continue;
      }
      const double window = 0.5 + 0.5 * std::cos(pi * window_arg);
      const double cutoff = std::min(1.0, ratio);
      const double weight = cutoff * sinc(cutoff * distance) * window;
      value += static_cast<double>(audio.samples[static_cast<size_t>(j)]) * weight;
      weight_sum += weight;
    }
    out.samples[i] = static_cast<float>(weight_sum == 0.0 ? 0.0 : value / weight_sum);
  }
  return out;
#endif
}

double integrated_loudness_lufs(const Audio& audio) {
  if (audio.sample_rate <= 0 || audio.samples.empty()) {
    return -std::numeric_limits<double>::infinity();
  }

  const size_t block_size = static_cast<size_t>(std::lround(0.400 * audio.sample_rate));
  const size_t hop_size = static_cast<size_t>(std::lround(0.100 * audio.sample_rate));
  if (block_size == 0 || hop_size == 0 || audio.samples.size() < block_size) {
    return -std::numeric_limits<double>::infinity();
  }

  const std::vector<double> weighted = k_weighted_samples(audio);
  std::vector<double> block_mean_squares;
  std::vector<double> block_loudness;
  for (size_t offset = 0; offset + block_size <= weighted.size(); offset += hop_size) {
    const double mean_square = block_mean_square(weighted, offset, block_size);
    block_mean_squares.push_back(mean_square);
    block_loudness.push_back(loudness_from_mean_square(mean_square));
  }

  double absolute_sum = 0.0;
  size_t absolute_count = 0;
  for (size_t i = 0; i < block_mean_squares.size(); ++i) {
    if (block_loudness[i] > -70.0) {
      absolute_sum += block_mean_squares[i];
      ++absolute_count;
    }
  }
  if (absolute_count == 0) {
    return -std::numeric_limits<double>::infinity();
  }

  const double absolute_mean = absolute_sum / static_cast<double>(absolute_count);
  const double relative_gate = loudness_from_mean_square(absolute_mean) - 10.0;

  double gated_sum = 0.0;
  size_t gated_count = 0;
  for (size_t i = 0; i < block_mean_squares.size(); ++i) {
    if (block_loudness[i] > -70.0 && block_loudness[i] > relative_gate) {
      gated_sum += block_mean_squares[i];
      ++gated_count;
    }
  }
  if (gated_count == 0) {
    return -std::numeric_limits<double>::infinity();
  }

  return loudness_from_mean_square(gated_sum / static_cast<double>(gated_count));
}

Audio normalize_loudness(const Audio& audio, double target_lufs) {
  Audio out = audio;
  const double loudness = integrated_loudness_lufs(audio);
  if (!std::isfinite(loudness)) {
    return out;
  }
  const double gain = std::pow(10.0, (target_lufs - loudness) / 20.0);
  if (!std::isfinite(gain) || gain <= 0.0) {
    return out;
  }
  for (float& sample : out.samples) {
    sample = static_cast<float>(sample * gain);
  }
  return out;
}

}  // namespace chatterbox
