#include "aux_audio/aux_audio_mixer.h"
#include "aux_audio/aux_audio_ring.h"
#include "aux_audio/aux_audio_source.h"

#include <cmath>
#include <cstdint>
#include <cstdio>

namespace {

bool near(float actual, float expected, float tolerance = 1e-5f)
{
    if (std::fabs(actual - expected) <= tolerance)
        return true;
    std::fprintf(stderr, "expected %.6f, got %.6f\n", expected, actual);
    return false;
}

bool testRingWraparound()
{
    hexcaster::AuxAudioRing ring;
    if (!ring.configure(8) || ring.capacity() != 8)
        return false;

    const float first[] = {0, 1, 2, 3, 4, 5};
    if (ring.write(first, 6) != 6)
        return false;

    float out[8]{};
    if (ring.read(out, 4) != 4)
        return false;
    for (int i = 0; i < 4; ++i)
        if (!near(out[i], static_cast<float>(i))) return false;

    const float second[] = {6, 7, 8, 9, 10, 11};
    if (ring.write(second, 6) != 6 || ring.occupancy() != 8)
        return false;
    if (ring.write(second, 1) != 0)
        return false;
    if (ring.read(out, 8) != 8)
        return false;

    const float expected[] = {4, 5, 6, 7, 8, 9, 10, 11};
    for (int i = 0; i < 8; ++i)
        if (!near(out[i], expected[i])) return false;
    return true;
}

hexcaster::AuxAudioMixer::Config mixerConfig()
{
    hexcaster::AuxAudioMixer::Config config;
    config.sampleRate = 1000;
    config.maxBlockFrames = 4;
    config.capacityFrames = 16;
    config.targetFrames = 8;
    config.lowWaterFrames = 4;
    config.highWaterFrames = 12;
    config.smoothingMs = 0.f;
    return config;
}

bool testPrimingMixAndUnderrun()
{
    hexcaster::AuxAudioMixer mixer;
    if (!mixer.configure(mixerConfig()))
        return false;
    mixer.setTargetGainLinear(0.5f);
    mixer.beginStream();

    const float mono[] = {1, 1, 1, 1, 1, 1, 1, 1};
    mixer.producerWrite(mono, 4);
    float guitar[4] = {0.25f, 0.25f, 0.25f, 0.25f};
    mixer.mixInto(guitar, 4); // still priming
    for (float sample : guitar)
        if (!near(sample, 0.25f)) return false;

    mixer.producerWrite(mono + 4, 4);
    mixer.mixInto(guitar, 4);
    for (float sample : guitar)
        if (!near(sample, 0.75f)) return false;

    float second[4]{};
    mixer.mixInto(second, 4);
    for (float sample : second)
        if (!near(sample, 0.5f)) return false;

    float missing[4]{};
    mixer.mixInto(missing, 4);
    const auto metrics = mixer.metrics().snapshot();
    return metrics.underruns == 1 && metrics.insertedSilenceFrames >= 8;
}

bool testHighWaterResetAndClipCounter()
{
    hexcaster::AuxAudioMixer mixer;
    if (!mixer.configure(mixerConfig()))
        return false;
    mixer.setTargetGainLinear(1.f);
    mixer.beginStream();

    float mono[14];
    for (float& sample : mono) sample = 1.f;
    mixer.producerWrite(mono, 14);
    float guitar[4]{};
    mixer.mixInto(guitar, 4);
    mixer.recordPostMasterClips(guitar, 4);

    const auto metrics = mixer.metrics().snapshot();
    return metrics.resets == 1 && metrics.discardedFrames == 6 &&
           mixer.occupancy() == 4 && metrics.clippedSamples == 0;
}

bool testInactiveAndReconnectIsolation()
{
    hexcaster::AuxAudioMixer mixer;
    if (!mixer.configure(mixerConfig()))
        return false;
    mixer.setTargetGainLinear(1.f);

    float guitar[4] = {0.1f, -0.2f, 0.3f, -0.4f};
    mixer.mixInto(guitar, 4);
    const float unchanged[4] = {0.1f, -0.2f, 0.3f, -0.4f};
    for (int i = 0; i < 4; ++i)
        if (!near(guitar[i], unchanged[i])) return false;

    const float stale[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    mixer.beginStream();
    mixer.producerWrite(stale, 8);
    mixer.endStream();
    mixer.beginStream();

    float afterReconnect[4]{};
    mixer.mixInto(afterReconnect, 4);
    for (float sample : afterReconnect)
        if (!near(sample, 0.f)) return false;

    return mixer.occupancy() == 0 &&
           mixer.metrics().snapshot().discardedFrames >= 8;
}

bool testDownmix()
{
    const int16_t stereo[] = {
        32767, 32767,
        32767, -32768,
        0, 16384,
    };
    float mono[3]{};
    hexcaster::AuxAudioSource::downmixS16Stereo(stereo, mono, 3);
    return near(mono[0], 32767.f / 32768.f, 1e-4f) &&
           near(mono[1], -0.5f / 32768.f, 1e-5f) &&
           near(mono[2], 0.25f, 1e-5f);
}

} // namespace

int main()
{
    bool ok = true;
    ok &= testRingWraparound();
    ok &= testPrimingMixAndUnderrun();
    ok &= testHighWaterResetAndClipCounter();
    ok &= testInactiveAndReconnectIsolation();
    ok &= testDownmix();
    if (!ok) {
        std::fprintf(stderr, "aux audio tests failed\n");
        return 1;
    }
    std::printf("aux audio tests passed\n");
    return 0;
}
