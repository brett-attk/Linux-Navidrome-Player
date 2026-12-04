#pragma once

// Generated WAV files for playback tests, and silent output (fakesink via
// RADIO_AUDIO_SINK) so tests need no sound card.

#include "test_helpers.hpp"

#include <glib.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

namespace radio::test {

inline void silent_output() { g_setenv("RADIO_AUDIO_SINK", "fakesink", TRUE); }

inline void put_le(std::string& out, std::uint32_t value, int bytes) {
  for (int i = 0; i < bytes; ++i) {
    out.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
  }
}

// 16-bit mono PCM WAV with a 110 Hz tone (bass, so the beat meter reacts).
inline std::string make_wav(double seconds) {
  constexpr std::uint32_t kRate = 22050;
  const auto samples = static_cast<std::uint32_t>(seconds * kRate);
  std::string wav = "RIFF";
  put_le(wav, 36 + samples * 2, 4);
  wav += "WAVEfmt ";
  put_le(wav, 16, 4);
  put_le(wav, 1, 2);  // PCM
  put_le(wav, 1, 2);  // mono
  put_le(wav, kRate, 4);
  put_le(wav, kRate * 2, 4);
  put_le(wav, 2, 2);
  put_le(wav, 16, 2);
  wav += "data";
  put_le(wav, samples * 2, 4);
  for (std::uint32_t i = 0; i < samples; ++i) {
    const double v = std::sin(2.0 * M_PI * 110.0 * i / kRate) * 0.8;
    put_le(wav, static_cast<std::uint32_t>(static_cast<std::int16_t>(v * 32767)) & 0xffff, 2);
  }
  return wav;
}

struct WavFile {
  explicit WavFile(double seconds) : dir(make_temp_dir("radio-player-wav")) {
    path = dir / "tone.wav";
    std::ofstream(path, std::ios::binary) << make_wav(seconds);
    gchar* u = g_filename_to_uri(path.c_str(), nullptr, nullptr);
    uri = u;
    g_free(u);
  }
  ~WavFile() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
  std::filesystem::path dir;
  std::filesystem::path path;
  std::string uri;
};

}  // namespace radio::test
