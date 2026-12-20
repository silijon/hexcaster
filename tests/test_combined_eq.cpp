#include "standalone_eq.h"
#include "hexcaster/midi_map.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>

namespace {
using namespace hexcaster;
constexpr double pi = 3.14159265358979323846;
int failures = 0;

void check(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

void near(double actual, double expected, double tolerance, const char* message)
{
    if (std::abs(actual - expected) > tolerance) {
        std::fprintf(stderr, "FAIL: %s (got %.6f, expected %.6f)\n", message, actual, expected);
        ++failures;
    }
}

bool finite(float value)
{
    return (std::bit_cast<std::uint32_t>(value) & 0x7f800000u) != 0x7f800000u;
}

// Tone energy after half a second's settling. Integer-Hz test tones span
// whole cycles in the half-second measurement window. No model/hardware needed.
double response(ProcessorStage& stage, float frequency, float amplitude = 0.02f)
{
    constexpr int rate = 48000;
    stage.prepare(rate, 128);
    double inputEnergy = 0, outputEnergy = 0;
    for (int offset = 0; offset < rate;) {
        const int count = std::min(128, rate - offset);
        std::array<float, 128> samples;
        for (int i = 0; i < count; ++i) {
            samples[i] = amplitude * std::sin(2.0 * pi * frequency * (offset + i) / rate);
            if (offset + i >= rate / 2) inputEnergy += samples[i] * samples[i];
        }
        stage.process(samples.data(), count);
        for (int i = 0; i < count; ++i) {
            if (!finite(samples[i])) { check(false, "finite tone response"); return 0; }
            if (offset + i >= rate / 2) outputEnergy += samples[i] * samples[i];
        }
        offset += count;
    }
    return 10.0 * std::log10(outputEnergy / inputEnergy);
}

void configure(ShelfEQ& shelf, MidSweepEQ& mid, const CombinedEQ::Settings& s)
{
    shelf.setLowShelfGainDb(s.lowGainDb);
    shelf.setLowShelfHz(s.lowHz);
    shelf.setLowShelfBw(s.lowBandwidth);
    shelf.setHighShelfGainDb(s.highGainDb);
    shelf.setHighShelfHz(s.highHz);
    shelf.setHighShelfBw(s.highBandwidth);
    mid.setGainDb(s.midGainDb);
    mid.setSweepHz(s.midHz);
    mid.setQ(s.midQ);
}

void testResponses()
{
    CombinedEQ eq;
    CombinedEQ::Settings s;
    for (float hz : {40.f, 100.f, 270.f, 1000.f, 5000.f, 12000.f, 20000.f})
        near(response(eq, hz), 0, 0.002, "neutral combined response");

    s.lowGainDb = -3;
    s.lowHz = 180;
    eq.setParameters(s);
    near(response(eq, 20), -3, 0.1, "bass asymptote");
    near(response(eq, 180), -1.5, 0.02, "bass corner half gain");
    near(response(eq, 12000), 0, 0.01, "bass opposite passband");

    s = {};
    s.highGainDb = 2;
    s.highHz = 2200;
    eq.setParameters(s);
    near(response(eq, 20000), 2, 0.1, "treble asymptote");
    near(response(eq, 2200), 1, 0.02, "treble corner half gain");
    near(response(eq, 20), 0, 0.01, "treble opposite passband");

    s = {};
    s.midGainDb = -4;
    s.midHz = 270;
    s.midQ = 1;
    eq.setParameters(s);
    near(response(eq, 270), -4, 0.02, "mid center gain Q 1");
    const auto broad = response(eq, 540);
    s.midQ = 10;
    eq.setParameters(s);
    near(response(eq, 270), -4, 0.02, "mid center gain Q 10");
    check(std::abs(response(eq, 540)) < std::abs(broad) * 0.1,
          "higher Q narrows mid cut without changing center gain");

    s.lowGainDb = -3;
    s.lowHz = 180;
    s.highGainDb = 2;
    s.highHz = 2200;
    s.midQ = 3;
    eq.setParameters(s);
    ShelfEQ shelf;
    MidSweepEQ mid;
    configure(shelf, mid, s);
    for (float hz : {40.f, 180.f, 270.f, 540.f, 1000.f, 2200.f, 12000.f})
        near(response(eq, hz), response(shelf, hz) + response(mid, hz), 0.025,
             "combined dB response equals sum of existing filters");
}

void testStability()
{
    for (float rate : {8000.f, 44100.f, 48000.f, 96000.f}) {
        // Opposing gains, Q endpoints, shelf bandwidth endpoints, and every
        // corner-frequency extreme. The high shelf is sample-rate-capped.
        for (int mask = 0; mask < 64; ++mask) {
            CombinedEQ::Settings s;
            s.lowGainDb = (mask & 1) ? 12.f : -32.f;
            s.highGainDb = (mask & 1) ? -32.f : 12.f;
            s.midGainDb = (mask & 2) ? 12.f : -12.f;
            s.lowHz = (mask & 4) ? 40.f : 1000.f;
            s.midHz = (mask & 8) ? 100.f : 2500.f;
            s.highHz = (mask & 16) ? 1000.f : 16000.f;
            s.midQ = (mask & 32) ? 0.3f : 10.f;
            s.lowBandwidth = s.highBandwidth = (mask & 32) ? 0.1f : 4.f;
            CombinedEQ eq;
            eq.setParameters(s);
            eq.prepare(rate, 128);
            float tailPeak = 0;
            for (int offset = 0; offset < 4 * static_cast<int>(rate); offset += 128) {
                std::array<float, 128> samples{};
                if (offset == 0) samples[0] = 0.1f;
                eq.process(samples.data(), 128);
                for (float sample : samples) {
                    if (!finite(sample) || std::abs(sample) > 100.f) {
                        std::fprintf(stderr, "Unstable impulse: rate=%g mask=%d\n", rate, mask);
                        check(false, "bounded finite impulse and silence");
                        return;
                    }
                    if (offset >= 3 * rate) tailPeak = std::max(tailPeak, std::abs(sample));
                }
            }
            check(tailPeak < 1.e-4f, "impulse decays to silence");
            eq.reset();
            std::array<float, 128> silence{};
            eq.process(silence.data(), 128);
            for (float sample : silence) check(sample == 0.f, "reset clears filter state");
        }
    }
}

void testControlsAndUpdates()
{
    ParamRegistry params;
    MidiMap midi;
    midi.map(1, ParamId::LowShelfGain_dB);
    midi.map(2, ParamId::EqGain_dB);
    midi.map(3, ParamId::EqSweepHz);
    midi.map(4, ParamId::EqQ);
    midi.map(5, ParamId::HighShelfGain_dB);
    StandaloneEq host(EqMode::Combined);
    host.sync(params);
    host.stage().prepare(48000.f, 128);
    float previous = 0;
    float maximumJump = 0;
    for (int block = 0; block < 3000; ++block) {
        // Alternate gain-zero band bypass and active settings while processing.
        // The small, irregular callback size also crosses smoothing boundaries.
        if (block % 32 == 0) {
            const bool bypass = (block / 32) % 2;
            midi.dispatch(1, bypass ? 64 : 127, params);
            params.set(ParamId::EqGain_dB, bypass ? 0.f : -4.f);
            midi.dispatch(3, bypass ? 127 : 0, params);
            midi.dispatch(4, bypass ? 0 : 127, params);
            midi.dispatch(5, bypass ? 64 : 0, params);
            params.set(ParamId::LowShelfHz, bypass ? 40.f : 1000.f);
            params.set(ParamId::HighShelfHz, bypass ? 16000.f : 1000.f);
            params.set(ParamId::LowShelfBw, bypass ? 0.1f : 4.f);
            params.set(ParamId::HighShelfBw, bypass ? 4.f : 0.1f);
        }
        host.sync(params);
        std::array<float, 37> samples;
        samples.fill(0.01f);
        host.stage().process(samples.data(), samples.size());
        for (float sample : samples) {
            check(finite(sample) && std::abs(sample) < 1.f, "bounded live control updates");
            maximumJump = std::max(maximumJump, std::abs(sample - previous));
            previous = sample;
        }
    }
    check(maximumJump < 0.02f, "live controls avoid large discontinuities on DC");
    params.set(ParamId::LowShelfGain_dB, 0);
    params.set(ParamId::EqGain_dB, 0);
    params.set(ParamId::HighShelfGain_dB, 0);
    host.sync(params);
    for (int block = 0; block < 500; ++block) {
        std::array<float, 128> samples;
        samples.fill(0.01f);
        host.stage().process(samples.data(), samples.size());
        if (block == 499)
            for (float sample : samples) near(sample, 0.01, 1.e-5, "gain-zero bypass settles to unity");
    }

    // A second channel/instance has independent state, without shared buffers.
    StandaloneEq other(EqMode::Combined);
    other.stage().prepare(48000, 128);
    std::array<float, 128> silence{};
    other.stage().process(silence.data(), silence.size());
    for (float sample : silence) check(sample == 0, "independent channel state");
}

void testInvalidAndHeadroom()
{
    CombinedEQ eq;
    CombinedEQ::Settings s;
    s.midGainDb = -4;
    s.midHz = 270;
    eq.setParameters(s);
    const auto validResponse = response(eq, 270);
    s.midGainDb = std::numeric_limits<float>::quiet_NaN();
    s.midHz = std::numeric_limits<float>::infinity();
    s.midQ = -std::numeric_limits<float>::infinity();
    eq.setParameters(s);
    near(response(eq, 270), validResponse, 0.001, "non-finite controls retain valid targets");
    s = {};
    s.midGainDb = 1000;
    s.midHz = 0;
    s.midQ = 100;
    eq.setParameters(s);
    near(response(eq, 100), 12, 0.025, "finite out-of-range controls clamp");
    s = {};
    s.midGainDb = 12;
    s.midHz = 270;
    eq.setParameters(s);
    near(response(eq, 270, 0.5), 12, 0.02, "boost preserves gain above 0 dBFS without clipping");
    near(response(eq, 270, 0.05), 12, 0.02, "boost scaling is independent of amplitude");
}

void testCompatibility()
{
    static_assert(static_cast<int>(ParamId::EqGain_dB) == 60);
    static_assert(static_cast<int>(ParamId::EqSweepHz) == 61);
    static_assert(static_cast<int>(ParamId::EqQ) == 62);
    static_assert(static_cast<int>(ParamId::LowShelfGain_dB) == 84);
    static_assert(static_cast<int>(ParamId::HighShelfGain_dB) == 81);
    ParamRegistry params;
    params.set(ParamId::LowShelfGain_dB, -3);
    params.set(ParamId::HighShelfGain_dB, 2);
    params.set(ParamId::EqGain_dB, -4);
    params.set(ParamId::EqSweepHz, 270);
    params.set(ParamId::EqQ, 3);
    CombinedEQ::Settings s;
    s.lowGainDb = -3; s.highGainDb = 2; s.midGainDb = -4; s.midHz = 270; s.midQ = 3;
    ShelfEQ shelf;
    MidSweepEQ mid;
    configure(shelf, mid, s);
    StandaloneEq shelfHost(EqMode::Shelf), sweepHost(EqMode::Sweep), combined(EqMode::Combined);
    shelfHost.sync(params); sweepHost.sync(params); combined.sync(params);
    for (float hz : {100.f, 270.f, 1000.f, 5000.f}) {
        near(response(shelfHost.stage(), hz), response(shelf, hz), 1.e-5, "legacy shelf unchanged");
        near(response(sweepHost.stage(), hz), response(mid, hz), 1.e-5, "legacy sweep unchanged");
        near(response(combined.stage(), hz), response(shelf, hz) + response(mid, hz), 0.025,
             "host synchronizes all combined parameters");
    }
}
}

int main()
{
    testResponses();
    testStability();
    testControlsAndUpdates();
    testInvalidAndHeadroom();
    testCompatibility();
    if (failures) std::fprintf(stderr, "%d combined EQ check(s) failed\n", failures);
    return failures ? 1 : 0;
}
