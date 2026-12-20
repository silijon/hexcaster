#include "standalone_eq.h"
#include "hexcaster/midi_map.h"

#include <cmath>
#include <cstdio>

// Measure settled gain at the sweep's center frequency. Exercise the exact
// selection and parameter-sync helper used by the standalone host.
static float measure(hexcaster::StandaloneEq& eq, float frequency = 1000.f)
{
    eq.stage().prepare(48000.f, 128);
    double energy = 0;
    for (int block = 0; block < 100; ++block) {
        float samples[128];
        for (int i = 0; i < 128; ++i)
            samples[i] = 0.1f * std::sin(2.f * 3.14159265358979323846f
                                       * frequency * (block * 128 + i) / 48000.f);
        eq.stage().process(samples, 128);
        if (block >= 50)
            for (float sample : samples) energy += sample * sample;
    }
    return static_cast<float>(std::sqrt(energy / (50 * 128)) / (0.1 / std::sqrt(2.0)));
}

int main()
{
    using namespace hexcaster;
    ParamRegistry params;
    MidSweepEQ qProbe;
    if (params.get(ParamId::EqQ) != 1.f || qProbe.getQ() != 1.f) {
        std::fprintf(stderr, "EQ Q must default to 1\n");
        return 1;
    }
    qProbe.setQ(11.f);
    if (qProbe.getQ() != 10.f) return 1;
    qProbe.setQ(0.2f);
    if (qProbe.getQ() != 0.3f) return 1;

    MidiMap midi;
    midi.map(1, ParamId::EqGain_dB);
    midi.map(2, ParamId::EqSweepHz);
    midi.map(3, ParamId::EqQ);
    midi.dispatch(1, 127, params); // +12 dB
    midi.dispatch(2, 127, params);
    midi.dispatch(3, 127, params);
    if (params.get(ParamId::EqSweepHz) != 2500.f || params.get(ParamId::EqQ) != 10.f) {
        std::fprintf(stderr, "MIDI range: sweep=%f Q=%f\n",
                     params.get(ParamId::EqSweepHz), params.get(ParamId::EqQ));
        return 1;
    }
    params.set(ParamId::EqSweepHz, 1000.f);
    params.set(ParamId::EqQ, 1.f);

    StandaloneEq defaultEq;
    StandaloneEq explicitShelf(EqMode::Shelf);
    StandaloneEq sweep(EqMode::Sweep);
    defaultEq.sync(params);
    explicitShelf.sync(params);
    sweep.sync(params);
    const float flatGain = measure(defaultEq);
    const float shelfGain = measure(explicitShelf);
    const float sweepGain = measure(sweep);
    if (std::fabs(flatGain - 1.f) > 0.01f ||
        std::fabs(shelfGain - flatGain) > 0.001f ||
        std::fabs(sweepGain - std::pow(10.f, 12.f / 20.f)) > 0.02f) {
        std::fprintf(stderr, "Unexpected EQ gains: default=%f shelf=%f sweep=%f\n",
                     flatGain, shelfGain, sweepGain);
        return 1;
    }

    // MIDI Q endpoints agree with the DSP, including processing at Q 10.
    midi.dispatch(3, 127, params);
    sweep.sync(params);
    const float narrowSweepGain = measure(sweep);
    if (std::fabs(narrowSweepGain - std::pow(10.f, 12.f / 20.f)) > 0.02f) {
        std::fprintf(stderr, "Unexpected sweep gain at Q 10: %f\n", narrowSweepGain);
        return 1;
    }
    midi.dispatch(3, 0, params);
    if (params.get(ParamId::EqQ) != 0.3f) return 1;
    params.set(ParamId::EqQ, 1.f);

    // Inactive sweep controls cannot affect shelves, and vice versa.
    params.set(ParamId::HighShelfGain_dB, -12.f);
    params.set(ParamId::LowShelfGain_dB, -12.f);
    explicitShelf.sync(params);
    sweep.sync(params);
    const float cutShelfGain = measure(explicitShelf, 100.f);
    const float unchangedSweepGain = measure(sweep);
    if (cutShelfGain >= 0.5f || std::fabs(unchangedSweepGain - sweepGain) > 0.001f) {
        std::fprintf(stderr, "Inactive EQ isolation: shelf=%f sweep=%f expected=%f\n",
                     cutShelfGain, unchangedSweepGain, sweepGain);
        return 1;
    }

    // A later MIDI change reaches the active stage through block sync.
    midi.dispatch(1, 0, params); // -12 dB
    sweep.sync(params);
    const float cutSweepGain = measure(sweep);
    if (std::fabs(cutSweepGain - std::pow(10.f, -12.f / 20.f)) > 0.01f) {
        std::fprintf(stderr, "Unexpected sweep cut gain: %f\n", cutSweepGain);
        return 1;
    }
    // MIDI CC zero reaches 100 Hz in both the registry and actual DSP.
    midi.dispatch(2, 0, params);
    midi.dispatch(1, 127, params);
    if (params.get(ParamId::EqSweepHz) != 100.f) {
        std::fprintf(stderr, "MIDI sweep minimum must be 100 Hz\n");
        return 1;
    }
    sweep.sync(params);
    const float lowSweepGain = measure(sweep, 100.f);
    if (std::fabs(lowSweepGain - std::pow(10.f, 12.f / 20.f)) > 0.05f) {
        std::fprintf(stderr, "Unexpected sweep gain at 100 Hz: %f\n", lowSweepGain);
        return 1;
    }
    MidSweepEQ clamped;
    clamped.setSweepHz(99.f);
    if (clamped.getSweepHz() != 100.f) {
        std::fprintf(stderr, "DSP sweep minimum must clamp to 100 Hz\n");
        return 1;
    }
    return 0;
}
