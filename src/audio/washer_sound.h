#pragma once
// The windshield washer, heard: the pump's motor, the hiss of the spray and the drops on the glass. Made here (no sound file),
// played once per press from memory. The volume is applied to the samples: no volume call of the system is ever made.

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace rr {

class WasherSound {
public:
    WasherSound() = default;
    ~WasherSound() { Stop(); } // the player must let go of the buffer before it goes
    WasherSound(const WasherSound&) = delete;
    WasherSound& operator=(const WasherSound&) = delete;

    // spraySeconds: how long the water comes; volume 0..1.
    void Play(double spraySeconds, float volume) {
        Stop();
        if (!(volume > 0.001f)) return;
        Make(spraySeconds, std::min(volume, 1.0f));
        PlaySoundA(reinterpret_cast<LPCSTR>(wav_.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
        playing_ = true;
    }
    void Stop() {
        if (playing_) PlaySoundA(nullptr, nullptr, 0);
        playing_ = false;
    }

private:
    void Make(double dur, float volume) {
        constexpr int kRate = 48000;
        const int n = static_cast<int>((dur + 0.35) * kRate);
        std::vector<float> x(static_cast<size_t>(n), 0.0f);
        std::uint32_t state = 0x9E3779B9u;
        auto uniform = [&state] { // 0..1
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return static_cast<float>(state >> 8) / 16777216.0f;
        };
        auto ramp = [](double t, double a, double b) { return static_cast<float>(std::clamp((t - a) / (b - a), 0.0, 1.0)); };
        auto pole = [](double hz) { return static_cast<float>(1.0 - std::exp(-6.283185307 * hz / kRate)); };
        const float aMotor = pole(1500.0), aHigh = pole(7500.0), aLow = pole(1400.0), aSlow = pole(25.0);
        double phase = 0.0;
        float motorLp = 0.0f, high = 0.0f, low = 0.0f, slow = 0.0f;
        for (int i = 0; i < n; ++i) {
            const double t = static_cast<double>(i) / kRate;
            // the pump's motor: spins up, hums under load, winds down
            const double f = 95.0 + 120.0 * ramp(t, 0.0, 0.10) - 90.0 * ramp(t, dur, dur + 0.18);
            phase += 6.283185307 * f / kRate;
            float motor = 0.0f;
            for (int k = 1; k < 9; ++k) motor += static_cast<float>(std::sin(k * phase)) / std::pow(static_cast<float>(k), 1.15f);
            motor *= 1.0f + 0.12f * static_cast<float>(std::sin(6.283185307 * 31.0 * t));
            motorLp += aMotor * (motor - motorLp);
            // the water: the hiss comes a moment after the pump
            const float white = (uniform() + uniform() + uniform() - 1.5f) * 2.0f;
            high += aHigh * (white - high);
            low += aLow * (white - low);
            slow += aSlow * ((uniform() - 0.5f) * 3.46f - slow);
            const float hiss = (high - low) * ramp(t, 0.09, 0.20) * (1.0f - ramp(t, dur - 0.05, dur + 0.12)) * (0.8f + 1.6f * slow);
            x[static_cast<size_t>(i)] = 0.11f * motorLp * ramp(t, 0.0, 0.04) * (1.0f - ramp(t, dur, dur + 0.18)) + 0.20f * hiss;
        }
        const int drops = static_cast<int>(275.0 * dur);
        for (int d = 0; d < drops; ++d) {
            const int at = static_cast<int>((0.16 + uniform() * (dur + 0.09)) * kRate);
            const int len = static_cast<int>((0.002f + 0.005f * uniform()) * kRate);
            const double f = 900.0 + 2300.0 * uniform();
            const float a = 0.07f * (0.2f + 0.8f * uniform());
            for (int i = 0; i < len && at + i < n; ++i) {
                const double t = static_cast<double>(i) / kRate;
                x[static_cast<size_t>(at + i)] += a * static_cast<float>(std::sin(6.283185307 * f * t) * std::exp(-700.0 * t));
            }
        }
        const std::uint32_t bytes = static_cast<std::uint32_t>(n) * 2u;
        wav_.assign(44u + bytes, 0);
        auto text = [this](size_t at, const char* s) { std::memcpy(wav_.data() + at, s, 4); };
        auto u32 = [this](size_t at, std::uint32_t v) { std::memcpy(wav_.data() + at, &v, 4); };
        auto u16 = [this](size_t at, std::uint16_t v) { std::memcpy(wav_.data() + at, &v, 2); };
        text(0, "RIFF"), u32(4, 36u + bytes), text(8, "WAVE"), text(12, "fmt "), u32(16, 16u), u16(20, 1), u16(22, 1);
        u32(24, kRate), u32(28, kRate * 2), u16(32, 2), u16(34, 16), text(36, "data"), u32(40, bytes);
        for (int i = 0; i < n; ++i) {
            const float v = std::clamp(x[static_cast<size_t>(i)] * volume, -1.0f, 1.0f);
            u16(44u + 2u * static_cast<size_t>(i), static_cast<std::uint16_t>(static_cast<std::int16_t>(v * 32767.0f)));
        }
    }

    std::vector<std::uint8_t> wav_;
    bool playing_ = false;
};

} // namespace rr
