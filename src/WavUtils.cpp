#include "WavUtils.h"
#include <windows.h>
#include <mmsystem.h>
#include <fstream>
#include <cmath>
#include <cstring>
#include <algorithm>

#pragma comment(lib, "winmm.lib")

namespace wd {

std::vector<float> WavUtils::ResampleMono(const float* src, size_t frameCount, uint32_t srcRate, uint32_t dstRate) {
    if (!src || frameCount == 0 || srcRate == 0 || dstRate == 0) {
        return {};
    }
    if (srcRate == dstRate) {
        return std::vector<float>(src, src + frameCount);
    }

    const double ratio = static_cast<double>(srcRate) / static_cast<double>(dstRate);
    const size_t outCount = static_cast<size_t>(std::max<double>(1.0, std::floor(static_cast<double>(frameCount) / ratio)));
    std::vector<float> out(outCount, 0.0f);

    // Anti-aliased windowed-sinc kernel (Hann-windowed 12-tap sinc lowpass)
    constexpr int kHalfTaps = 6;
    const double cutoff = (dstRate < srcRate) ? (static_cast<double>(dstRate) / static_cast<double>(srcRate)) : 1.0;
    constexpr double kPi = 3.14159265358979323846;

    for (size_t i = 0; i < outCount; ++i) {
        const double center = static_cast<double>(i) * ratio;
        const int64_t icenter = static_cast<int64_t>(std::floor(center));
        double acc = 0.0;
        double weightSum = 0.0;

        for (int tap = -kHalfTaps + 1; tap <= kHalfTaps; ++tap) {
            const int64_t idx = icenter + tap;
            if (idx < 0 || idx >= static_cast<int64_t>(frameCount)) continue;

            const double x = (static_cast<double>(idx) - center) * cutoff;
            double sinc = 1.0;
            if (std::abs(x) > 1e-7) {
                const double pix = kPi * x;
                sinc = std::sin(pix) / pix;
            }
            const double winPos = (static_cast<double>(idx) - center) / static_cast<double>(kHalfTaps);
            if (std::abs(winPos) >= 1.0) continue;
            const double hann = 0.5 * (1.0 + std::cos(kPi * winPos));
            const double w = sinc * hann;

            acc += static_cast<double>(src[idx]) * w;
            weightSum += w;
        }

        if (std::abs(weightSum) > 1e-8) {
            out[i] = static_cast<float>(std::clamp(acc / weightSum, -1.0, 1.0));
        }
    }
    return out;
}

bool WavUtils::LoadWav16kMono(const std::wstring& filePath, std::vector<float>& outSamples, std::wstring* outError) {
    outSamples.clear();
    std::ifstream f(filePath, std::ios::binary);
    if (!f.is_open()) {
        if (outError) *outError = L"Cannot open WAV file.";
        return false;
    }

    char riffHeader[12] = {};
    if (!f.read(riffHeader, 12) ||
        std::memcmp(riffHeader, "RIFF", 4) != 0 ||
        std::memcmp(riffHeader + 8, "WAVE", 4) != 0) {
        if (outError) *outError = L"File is not a valid RIFF WAVE audio file.";
        return false;
    }

    uint16_t audioFormat = 0;
    uint16_t numChannels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;
    std::vector<uint8_t> rawData;
    bool gotFmt = false;
    bool gotData = false;

    while (f.good() && (!gotFmt || !gotData)) {
        char chunkId[4] = {};
        uint32_t chunkSize = 0;
        if (!f.read(chunkId, 4) || !f.read(reinterpret_cast<char*>(&chunkSize), 4)) {
            break;
        }

        if (std::memcmp(chunkId, "fmt ", 4) == 0) {
            if (chunkSize < 16) {
                if (outError) *outError = L"Malformed WAV fmt chunk.";
                return false;
            }
            std::vector<uint8_t> fmtBuf(chunkSize);
            if (!f.read(reinterpret_cast<char*>(fmtBuf.data()), chunkSize)) break;

            std::memcpy(&audioFormat, fmtBuf.data() + 0, 2);
            std::memcpy(&numChannels, fmtBuf.data() + 2, 2);
            std::memcpy(&sampleRate, fmtBuf.data() + 4, 4);
            std::memcpy(&bitsPerSample, fmtBuf.data() + 14, 2);

            // Handle WAVE_FORMAT_EXTENSIBLE (0xFFFE)
            if (audioFormat == 0xFFFE && chunkSize >= 40) {
                uint16_t subFormat = 0;
                std::memcpy(&subFormat, fmtBuf.data() + 24, 2);
                audioFormat = subFormat;
            }
            gotFmt = true;
        } else if (std::memcmp(chunkId, "data", 4) == 0) {
            rawData.resize(chunkSize);
            if (!f.read(reinterpret_cast<char*>(rawData.data()), chunkSize)) {
                rawData.resize(static_cast<size_t>(f.gcount()));
            }
            gotData = true;
        } else {
            f.seekg(chunkSize, std::ios::cur);
        }

        if (chunkSize & 1) {
            f.seekg(1, std::ios::cur);
        }
    }

    if (!gotFmt || !gotData || numChannels == 0 || sampleRate == 0 || rawData.empty()) {
        if (outError) *outError = L"WAV file missing format or audio data.";
        return false;
    }

    if ((audioFormat != 1 && audioFormat != 3) ||
        (bitsPerSample != 16 && bitsPerSample != 24 && bitsPerSample != 32 && bitsPerSample != 8)) {
        if (outError) *outError = L"Unsupported WAV encoding (expected PCM 8/16/24/32-bit or IEEE Float32).";
        return false;
    }

    const size_t bytesPerSample = bitsPerSample / 8;
    const size_t bytesPerFrame = bytesPerSample * numChannels;
    const size_t frameCount = rawData.size() / bytesPerFrame;
    if (frameCount == 0) {
        if (outError) *outError = L"WAV file contains zero audio frames.";
        return false;
    }

    std::vector<float> mono(frameCount, 0.0f);
    const uint8_t* ptr = rawData.data();

    for (size_t i = 0; i < frameCount; ++i) {
        double sum = 0.0;
        for (uint16_t ch = 0; ch < numChannels; ++ch) {
            const uint8_t* s = ptr + (i * numChannels + ch) * bytesPerSample;
            float val = 0.0f;
            if (audioFormat == 3 && bitsPerSample == 32) {
                std::memcpy(&val, s, 4);
            } else if (audioFormat == 1 && bitsPerSample == 16) {
                int16_t v = 0;
                std::memcpy(&v, s, 2);
                val = static_cast<float>(v) / 32768.0f;
            } else if (audioFormat == 1 && bitsPerSample == 24) {
                int32_t v = (static_cast<int32_t>(s[0]) << 8) |
                            (static_cast<int32_t>(s[1]) << 16) |
                            (static_cast<int32_t>(s[2]) << 24);
                val = static_cast<float>(v >> 8) / 8388608.0f;
            } else if (audioFormat == 1 && bitsPerSample == 32) {
                int32_t v = 0;
                std::memcpy(&v, s, 4);
                val = static_cast<float>(static_cast<double>(v) / 2147483648.0);
            } else if (audioFormat == 1 && bitsPerSample == 8) {
                val = (static_cast<float>(s[0]) - 128.0f) / 128.0f;
            }
            sum += std::clamp(val, -1.0f, 1.0f);
        }
        mono[i] = static_cast<float>(sum / static_cast<double>(numChannels));
    }

    outSamples = ResampleMono(mono.data(), mono.size(), sampleRate, 16000);
    return !outSamples.empty();
}

void WavUtils::PlayDictationChime(bool starting) {
    // Synthesize a gentle 75ms two-tone glass chime in a static memory buffer for PlaySoundW(SND_MEMORY | SND_ASYNC)
    static std::vector<uint8_t> startWav;
    static std::vector<uint8_t> stopWav;

    auto buildChime = [](double freqA, double freqB) -> std::vector<uint8_t> {
        constexpr uint32_t kRate = 44100;
        constexpr uint32_t kFrames = kRate * 85 / 1000; // 85 ms
        constexpr double kPi = 3.14159265358979323846;

        const uint32_t dataBytes = kFrames * sizeof(int16_t);
        std::vector<uint8_t> wav(44 + dataBytes, 0);

        auto write32 = [&](size_t off, uint32_t v) { std::memcpy(wav.data() + off, &v, 4); };
        auto write16 = [&](size_t off, uint16_t v) { std::memcpy(wav.data() + off, &v, 2); };

        std::memcpy(wav.data() + 0, "RIFF", 4);
        write32(4, 36 + dataBytes);
        std::memcpy(wav.data() + 8, "WAVEfmt ", 8);
        write32(16, 16);
        write16(20, 1); // PCM
        write16(22, 1); // Mono
        write32(24, kRate);
        write32(28, kRate * 2);
        write16(32, 2);
        write16(34, 16);
        std::memcpy(wav.data() + 36, "data", 4);
        write32(40, dataBytes);

        int16_t* pcm = reinterpret_cast<int16_t*>(wav.data() + 44);
        for (uint32_t i = 0; i < kFrames; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(kRate);
            const double prog = static_cast<double>(i) / static_cast<double>(kFrames);
            const double freq = (prog < 0.45) ? freqA : freqB;
            // Smooth attack and exponential glass decay
            const double env = std::sin(kPi * std::min(1.0, prog * 8.0)) * std::exp(-prog * 3.8);
            const double sample = (0.78 * std::sin(2.0 * kPi * freq * t) +
                                   0.22 * std::sin(2.0 * kPi * (freq * 2.0) * t)) * env * 0.13;
            pcm[i] = static_cast<int16_t>(std::clamp(sample, -1.0, 1.0) * 32767.0);
        }
        return wav;
    };

    if (startWav.empty()) {
        startWav = buildChime(587.33, 880.00); // D5 -> A5 ascending chime
        stopWav  = buildChime(783.99, 587.33); // G5 -> D5 descending chime
    }

    const auto& buf = starting ? startWav : stopWav;
    PlaySoundW(reinterpret_cast<LPCWSTR>(buf.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

} // namespace wd
