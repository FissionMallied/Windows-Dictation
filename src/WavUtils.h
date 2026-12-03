#pragma once

#include <string>
#include <vector>
#include <cstdint>

namespace wd {

class WavUtils {
public:
    // Reads a WAV file (16/24/32-bit PCM or 32-bit IEEE float, any channel count & sample rate)
    // and returns 16000 Hz mono float32 samples in [-1.0f, 1.0f].
    static bool LoadWav16kMono(const std::wstring& filePath, std::vector<float>& outSamples, std::wstring* outError = nullptr);

    // Resamples mono float32 audio from srcRate to dstRate using anti-aliased sinc-windowed interpolation.
    static std::vector<float> ResampleMono(const float* src, size_t frameCount, uint32_t srcRate, uint32_t dstRate);

    // Plays a subtle, warm macOS-style glass chime asynchronously in memory (zero external audio files).
    static void PlayDictationChime(bool starting);
};

} // namespace wd
