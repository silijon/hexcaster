# USB Play-Along Audio Design and Implementation

## Implementation status

This design is implemented on the `play-a-long-audio` branch. The document
retains the original phased rationale, but descriptions of runtime behavior
and configuration below reflect the implemented system. Pi hardware validation
and staged rollout remain required before this work is merged to `master`.

## Purpose

Add host-to-HexCaster USB Audio Class 2 (UAC2) playback to the Raspberry Pi 5
USB device-mode port while preserving the existing `usb0` maintenance network
and, above all, the realtime behavior of the guitar DSP path.

The initial feature is playback into HexCaster only:

```text
iPad, iPhone, or computer
        |
        | USB system audio
        v
HexCaster USB UAC2 gadget
        |
        v
isolated auxiliary audio subsystem
        |
        +---------------------------+
                                    |
iRig -> guitar DSP -> NAM -> EQ ----+--> Amp100 -> guitar speaker
```

The HexCaster daemon remains the sole owner of the HiFiBerry Amp100 playback
device. No PipeWire, PulseAudio, external mixer process, continuous resampler,
or second Amp100 writer is introduced.

This plan is based on repository inspection on the `play-a-long-audio` branch.
No USB gadget configuration currently exists in the repository, so the exact
mechanism that presently creates the Ethernet gadget must be inspected on the
Pi before the composite gadget is installed.

## Design priorities

1. Guitar DSP stability.
2. Minimal interference with existing proven code.
3. Simple and understandable realtime behavior.
4. Reliable USB host disconnect/reconnect handling.
5. Acceptable practice-track playback.
6. Perfect auxiliary continuity.
7. Generality for possible future routing features.

## Existing implementation

### Current guitar audio path

`hosts/standalone/main.cpp` constructs this pipeline:

```text
iRig ALSA capture
    | S24_3LE -> mono float
    v
NoiseGate
InputGain
Bloom pre-gain
NAM
Bloom post-gain
ShelfEQ
    |
    +<-- auxiliary mono stream
    |
MasterVolume
    |
    v
mono float -> duplicated L/R -> S16_LE
    |
    v
HiFiBerry Amp100 ALSA playback
```

The relevant symbols and files are:

- `main()` in `hosts/standalone/main.cpp` builds and prepares the six-stage
  guitar-only `hexcaster::Pipeline`, then applies the shared `MasterVolume`
  after the auxiliary sum.
- `hexcaster::AlsaAudioEngine::run()` in
  `hosts/standalone/alsa_audio_engine.cpp` performs the synchronous capture,
  process, and playback loop.
- `hexcaster::AudioEngine::ProcessCallback` receives an in-place mono `float`
  block and is explicitly required to be realtime-safe.
- `AlsaAudioEngine::deinterleaveCapture()` converts the iRig capture stream to
  mono float.
- `AlsaAudioEngine::interleavePlayback()` duplicates the final mono stream to
  selected Amp100 channels and clips integer PCM output to `[-1, +1]`.

The current realtime loop is approximately:

```text
snd_pcm_readi(iRig)
    -> capture format conversion
    -> ProcessCallback
    -> playback format conversion
    -> servicePlaybackFill()
    -> snd_pcm_writei(Amp100)
```

Important behavior that must not regress:

- The iRig and Amp100 remain the timing-critical capture and playback devices.
- The Amp100 is opened once and remains free-running.
- Playback starvation is corrected with `snd_pcm_forward()`.
- Amp100 playback is never dropped, prepared, or restarted after startup.
- The callback uses preallocated buffers and performs no blocking I/O.
- The Pi 5 DMA constraints documented in `docs/PI5_I2S_DMA_FAILURE.md` remain
  fully applicable.

### Pre-implementation USB gadget state

Before this branch, repository searches found no configfs, `usb0`, `g_ether`,
ECM, NCM, RNDIS, or UAC2 setup. This branch adds the composite gadget service,
but the Pi's prior Ethernet gadget owner is still machine configuration that
must be identified before installation. It is likely one of:

- `/boot/firmware/cmdline.txt` module loading;
- `/boot/firmware/config.txt` plus a legacy gadget module;
- an OS image provisioning script;
- an external systemd unit; or
- another network-management setup.

This must be identified before installing a configfs gadget. A legacy
`g_ether` instance and a configfs composite gadget cannot both own the same
USB Device Controller (UDC).

## Linux UAC2 direction and configuration

Linux UAC2 gadget naming is from the gadget implementation's perspective and
is easy to invert. The Raspberry Pi Linux 6.18 source defines:

```text
USB-OUT -> ALSA_Capture
ALSA_Playback -> USB-IN
```

Consequently, audio played by an iPad or computer into HexCaster uses the
UAC2 `c_*` attributes. The initial function should be configured as:

```text
c_chmask = 0x3       # stereo USB host -> Pi ALSA capture
c_srate  = 48000
c_ssize  = 2         # 16-bit PCM
c_sync   = async
p_chmask = 0         # no Pi -> USB host stream in version 1
```

With `c_sync=async`, the current kernel enables an asynchronous feedback
endpoint for the USB-OUT stream. This should keep the host close to the
requested rate but must not be treated as perfect synchronization with the
Amp100 clock.

Primary references:

- [Raspberry Pi Linux 6.18 UAC2 implementation](https://github.com/raspberrypi/linux/blob/rpi-6.18.y/drivers/usb/gadget/function/f_uac2.c)
- [Raspberry Pi Linux 6.18 UAC2 configfs ABI](https://github.com/raspberrypi/linux/blob/rpi-6.18.y/Documentation/ABI/testing/configfs-usb-gadget-uac2)
- [Linux USB gadget configfs documentation](https://docs.kernel.org/usb/gadget_configfs.html)
- [Linux ECM configfs ABI](https://github.com/torvalds/linux/blob/master/Documentation/ABI/testing/configfs-usb-gadget-ecm)

Sixteen-bit PCM is recommended initially because it is widely compatible,
matches the current Amp100 output format, and avoids packed 24-bit conversion.
It is sufficient for a practice-track input.

## Proposed architecture

```text
Existing realtime guitar path                    Auxiliary subsystem
-----------------------------                    -------------------
iRig capture                                     UAC2 ALSA capture
    |                                                  |
    v                                                  v
existing Pipeline::process()                     aux worker thread
    |                                            S16 stereo -> float mono
    |                                            0.5 * (L + R)
    |                                                  |
    |                                                  v
    |                                            bounded SPSC ring
    |                                                  |
    |                                            lock-free consume
    |                                                  |
processed mono guitar ---------------------------------+
                                                       |
                                                       v
                                              late mono summing point
                                                       |
                                                       v
                                             existing PCM saturation
                                                       |
                                                       v
                                                  Amp100 output
```

The only realtime integration is in the standalone callback in
`hosts/standalone/main.cpp`, after the guitar-only pipeline and before the
shared master-volume safety control:

```cpp
pipeline.process(buffer, frameCount);
auxAudio.mixInto(buffer, frameCount);
masterVolume.process(buffer, frameCount);
auxAudio.recordPostMasterClips(buffer, frameCount);
outputMeter.measure(buffer, frameCount);
```

This puts USB audio after guitar input calibration, Bloom, NAM, post-NAM EQ,
and all other guitar-specific processing. `MasterVolume_dB` was moved out of
the guitar-only `Pipeline` and runs immediately after the sum, so it remains a
single physical-speaker safety control for guitar and play-along audio. The aux
stream also has its own conservative, smoothed gain. This is the one deliberate
DSP graph-boundary change required by safe operation; no DSP stage itself was
refactored.

## Change inventory

### Existing code that remains untouched

- `dsp/components/`
- `dsp/pipeline/`
- NAM loading and inference
- Bloom processing
- EQ processing
- calibrated guitar input gain
- the `AudioEngine` interface
- `AlsaAudioEngine` capture/playback and Amp100 starvation handling
- LV2 and CLAP wrappers
- Teensy firmware
- NeuralAudio dependencies
- existing MIDI behavior during the first three phases

USB audio must not be added as another synchronous handle inside
`AlsaAudioEngine::run()`. That would couple a noncritical and hotpluggable
clock domain to the guitar thread.

### Existing files requiring small changes

| File | Change |
| --- | --- |
| `hosts/standalone/main.cpp` | Aux CLI configuration, lifecycle, one late-mix call, and deferred diagnostics |
| `hosts/standalone/CMakeLists.txt` | Build new aux sources and install gadget deployment files |
| `hosts/standalone/deployment/hexcaster.service.in` | Soft ordering after gadget setup |
| `hosts/standalone/deployment/hexcaster.env.example` | Document optional aux arguments |
| `tests/CMakeLists.txt` | Add aux ring/state tests |
| `README.md` | Provisioning, operation, diagnostics, and rollback instructions |

The implementation also adds `AuxGain_dB` to:

- `params/include/hexcaster/param_id.h`;
- `params/src/param_registry.cpp`; and
- the parameter name/display tables in `hosts/standalone/main.cpp`.

No Teensy CC assignment is part of this work.

### New files

Recommended layout:

```text
hosts/standalone/aux_audio/
├── aux_audio_source.h
├── aux_audio_source.cpp
├── aux_audio_ring.h
└── aux_audio_metrics.h

hosts/standalone/deployment/
├── hexcaster-usb-gadget.service.in
└── hexcaster-usb-gadget
```

Most of the implementation should live in these new files.

## Auxiliary audio component

### `AuxAudioSource`

`AuxAudioSource` owns:

- all startup-time allocation;
- the auxiliary ALSA capture handle;
- a dedicated capture/reconnect thread;
- stereo PCM conversion and downmix;
- the bounded mono ring buffer;
- stream priming and reset state;
- gain smoothing;
- disconnect/reconnect policy; and
- auxiliary metrics.

Proposed lifecycle and realtime interface:

```cpp
class AuxAudioSource {
public:
    bool start(const Config& config);
    void stop();

    // Audio-thread method: bounded, noexcept, allocation-free, and nonblocking.
    void mixInto(float* guitar, int frameCount) noexcept;

    bool enabled() const noexcept;
    AuxAudioMetricsSnapshot metrics() const noexcept;
};
```

Failure to open or start auxiliary audio must produce a warning and leave the
guitar daemon running.

### `AuxAudioRing`

Use a fixed-capacity mono-float single-producer/single-consumer FIFO:

- storage allocated during construction;
- power-of-two capacity;
- monotonic `uint64_t` read/write sequence counters;
- producer exclusively advances the write sequence;
- consumer exclusively advances the read sequence;
- acquire/release publication;
- no locks, allocation, logging, or retries in the consumer; and
- O(1) consumer-side repositioning to discard stale audio.

This should be a separate implementation rather than a generalization of the
current guitar clock-drift code. The existing mechanism operates on ALSA
hardware/application pointer occupancy; auxiliary audio requires a userspace
SPSC FIFO. Sharing them would require an invasive and unnecessary refactor.

## Auxiliary ALSA thread

The worker thread should:

1. Open a stable ALSA name such as `hw:CARD=UAC2Gadget,DEV=0`; validate the
   actual card identifier during Phase 1.
2. Require stereo, 48 kHz, S16_LE.
3. Use an auxiliary-local period such as 240 or 480 frames. It does not need
   to match the 64- or 128-frame guitar period.
4. Use nonblocking ALSA plus `poll()`, ALSA poll descriptors, or
   `snd_pcm_wait()` with a bounded timeout.
5. Check a stop atomic between waits.
6. Recover auxiliary `-EPIPE` conditions locally with `snd_pcm_prepare()`.
7. On `-ENODEV`, `-EIO`, or persistent errors, close and retry with a bounded
   backoff such as 500 ms.
8. Never run at the guitar audio thread's `SCHED_FIFO` priority.
9. Never call into the Amp100 playback handle.

A bounded wait is preferable to an indefinitely blocking read because it
allows reliable daemon shutdown without another thread racing to manipulate a
handle that may be opening or closing.

## Stereo conversion and gain

Perform conversion and downmix on the producer thread:

```cpp
left  = int16Left  * (1.0f / 32768.0f);
right = int16Right * (1.0f / 32768.0f);
mono  = 0.5f * (left + right);
```

The ring then contains mono `float` samples ready to mix. Using `0.5 * (L+R)`
avoids the potential 6 dB increase of a naive sum.

Recommended initial aux gain behavior:

```text
Default:    -30 dB
Range:      -60 to +6 dB
Mute:       exact linear gain 0
Smoothing:  approximately 10-20 ms
```

Convert dB to a linear target outside the realtime callback and publish it
atomically. The consumer applies a bounded linear ramp or existing smoother.

There is currently no dedicated final limiter. Integer conversion in
`AlsaAudioEngine::interleavePlayback()` hard-clamps output, preventing wrap but
not distortion. Version 1 should therefore:

- retain the existing final clamp;
- use a conservative aux default;
- count mixed samples that exceed full scale; and
- avoid adding a lookahead limiter or permanent soft clipper that would add
  latency or alter guitar tone.

## Buffering and clock-domain policy

Recommended initial values at 48 kHz:

| Setting | Frames | Duration |
| --- | ---: | ---: |
| Ring capacity | 16,384 | approximately 341 ms |
| Target occupancy | 4,800 | 100 ms |
| Low watermark | 2,400 | 50 ms |
| High watermark | 7,200 | 150 ms |
| Initial prebuffer | 4,800 | 100 ms |

These values should be configurable. Defaults deliberately favor rare backing
track correction over low backing-track latency.

Consumer states:

```text
Disabled
    aux contributes nothing

Priming
    output aux silence until target occupancy is available

Running
    consume one aux frame per Amp100 output frame
    insufficient data -> Priming
    above high watermark -> discard to target occupancy
```

Failure behavior:

- On underrun, mix silence for missing aux frames, count inserted frames, and
  return to `Priming`.
- On excessive occupancy, the consumer advances its own read sequence to
  target occupancy and counts the discarded frames and reset.
- If the producer reaches a full ring before correction, it drops new aux
  frames and counts the producer overrun.
- On reconnect, the producer increments a stream-generation counter. The
  consumer observes the new generation, discards stale buffered audio, and
  returns to `Priming`.
- A fixed 16-32-sample fade-in after priming or reset may be used to reduce
  clicks. This is bounded local smoothing, not resampling.

No adaptive resampler, PLL, rate servo, libsamplerate, soxr, or SpeexDSP is
planned. All corrections affect auxiliary audio only.

## USB composite gadget provisioning

Create one configfs gadget with one configuration:

```text
configuration 1
├── ecm.usb0
└── uac2.playalong
```

The setup script should:

1. Load `libcomposite`.
2. Verify configfs and a UDC are available.
3. Refuse to overwrite an unknown existing configfs gadget.
4. Create stable manufacturer, product, serial, VID/PID, and version
   descriptors.
5. Create ECM with deterministic host/device MAC addresses and `ifname=usb0`.
6. Create UAC2 using the `c_*` settings above.
7. Link both functions into the same configuration.
8. Bind the completed gadget once to the selected UDC.
9. Log successful composite binding; verify the resulting ALSA card during
   deployment.
10. Be idempotent when called repeatedly.

Verify these kernel facilities on the deployed Pi:

```text
CONFIG_USB_CONFIGFS
CONFIG_USB_CONFIGFS_ECM
CONFIG_USB_CONFIGFS_F_UAC2
libcomposite
usb_f_ecm
usb_f_uac2
u_audio
```

### Network compatibility gate

ECM is the initial recommendation for Apple and Linux hosts, but the current
desktop OS and current gadget function must be identified first. If the
desktop currently depends on RNDIS, Phase 1 must determine whether ECM or NCM
works for every required host or whether another compatibility arrangement is
needed.

Do not expose ECM and RNDIS simultaneously without testing. That can create
multiple interfaces and complicate the existing network configuration.

Preserve:

```text
Pi:    10.55.0.2/24
Host:  10.55.0.1/24
```

The installed gadget script assigns `10.55.0.2/24` directly after creating
`usb0`, making the maintenance address available without coupling gadget
creation to NetworkManager. If the Pi already has a NetworkManager profile for
the same stable `usb0` name or device MAC, it may retain the same address; the
idempotent `ip address replace` operation does not create a duplicate address.

### Pi discovery commands

Run and retain the output before changing the gadget configuration:

```bash
cat /boot/firmware/config.txt
cat /boot/firmware/cmdline.txt
lsmod | grep -E 'dwc2|g_ether|libcomposite|usb_f_'
systemctl list-unit-files | grep -Ei 'gadget|usb'
ls -la /sys/kernel/config/usb_gadget
ls /sys/class/udc
nmcli connection show
nmcli device show usb0
ip -details link show usb0
```

If `g_ether` is loaded from boot configuration, disable only that legacy
function owner. Preserve the device-controller/peripheral-mode configuration
that makes the UDC available.

## systemd design

Add a root-owned `hexcaster-usb-gadget.service`:

- `Type=oneshot`;
- `RemainAfterExit=yes`;
- starts after configfs and module setup;
- creates only the composite gadget;
- runs before ordinary network configuration where practical; and
- on system shutdown, unbinds and removes only the gadget it owns.

Give `hexcaster.service` soft ordering:

```ini
Wants=hexcaster-usb-gadget.service
After=hexcaster-usb-gadget.service
```

Do not use `Requires=`. A gadget setup failure must not prevent the guitar amp
from starting. Reverse systemd shutdown ordering should stop HexCaster before
the gadget is torn down.

Normal host cable unplugging does not require gadget teardown or an amplifier
restart. The aux worker handles the absent host stream independently.

## Runtime configuration

Proposed initial CLI options:

```text
--aux-device <ALSA-name>     absent or "none" means disabled
--aux-gain <dB>              default -30
--aux-buffer-ms <ms>         default approximately 340
--aux-target-ms <ms>         default 100
--aux-low-water-ms <ms>      default 50
--aux-high-water-ms <ms>     default 150
```

These are first-class CLI options. The installed service supplies
`--aux-device` and `--aux-gain` through `HEXCASTER_AUX_DEVICE` and
`HEXCASTER_AUX_GAIN`; the remaining tuning options can be supplied through
`HEXCASTER_EXTRA_ARGS`. Startup validation requires:

```text
0 < low watermark < target < high watermark < capacity
```

`AuxGain_dB` is a first-class parameter with a range of -60 to +6 dB and a
default of -30 dB. No Teensy CC is assigned automatically.

## Metrics and logging

`AuxAudioMetrics` should publish atomically:

- current occupancy;
- minimum and maximum observed occupancy;
- underrun events;
- producer overruns;
- high-water resets;
- frames discarded;
- silence frames inserted;
- ALSA recovery count;
- open/reopen attempts;
- host/device disconnects;
- stream-generation count; and
- combined-output clip count.

The worker or a low-priority monitor prints rate-limited summaries. The audio
thread only updates atomics and never logs.

Example:

```text
[aux] state=running device=hw:CARD=UAC2Gadget,DEV=0
      fill=4821 min=2310 max=7244 target=4800
      underruns=0 resets=1 discarded=2411 inserted=0
      reconnects=0 clips=0
```

## Tests

### Unit tests

Add a host-runnable `hexcaster_aux_audio_tests` target covering:

- FIFO write/read and wraparound;
- exact full and empty behavior;
- partial reads and aux-only silence insertion;
- high-water repositioning to target occupancy;
- producer overflow behavior;
- stream-generation changes discarding stale audio;
- priming after underrun;
- S16 stereo-to-float-mono conversion;
- `0.5 * (L+R)` downmix behavior;
- gain and smoothing;
- disabled source leaving the guitar buffer unchanged;
- combined clipping detection;
- concurrent producer/consumer stress; and
- no allocation in `mixInto()` after initialization.

### Pi integration tests

- Verify desktop USB networking and continuous ping.
- Verify iPad enumeration and playback.
- Exercise host suspend/wake.
- Unplug and reconnect the USB host repeatedly.
- Start and stop HexCaster while the host remains connected.
- Force aux underrun and overrun conditions.
- Run 8-12 hour guitar-plus-aux soaks.
- Verify kernel logs contain no new UDC, USB, ALSA, or I2S DMA faults.
- Verify the Amp100 is owned by only the HexCaster process.
- Verify `EngineStats::playbackRestarts()` remains zero.

## Staged implementation and rollout

### Phase 1: Composite Ethernet and UAC2 gadget

Goal: establish system support without changing HexCaster audio code.

Work:

- identify and document the existing Ethernet gadget owner;
- add the configfs setup script and independent systemd unit;
- replace only the old single-function gadget binding;
- preserve stable `usb0` networking; and
- configure UAC2 host-to-Pi stereo S16_LE at 48 kHz.

Verification:

```bash
ip addr show usb0
ping 10.55.0.1
arecord -l
cat /proc/asound/cards
```

Confirm from each required host that networking still works and HexCaster is
recognized as an audio output. Capture a test stream on the Pi:

```bash
arecord -D hw:CARD=<gadget-card>,DEV=0 \
  -f S16_LE -c 2 -r 48000 -d 30 /tmp/usb-playalong.wav
```

The exact current gadget mechanism and desktop network compatibility are hard
gates for this phase.

### Phase 2: Isolated auxiliary capture

Goal: prove capture, buffering, hotplug, and drift handling without speaker
mixing.

Work:

- add `AuxAudioSource`, ring, metrics, CLI options, and tests;
- start the worker from `main.cpp`; and
- consume/discard for diagnostics without calling `mixInto()`.

Verification:

- compare guitar `EngineStats::maxCycleNs()`, starvations, and capture xruns
  with aux disabled and enabled;
- run at the currently proven 64- and 128-frame guitar settings;
- repeat host connect/disconnect and daemon stop/start cycles;
- soak USB playback for several hours; and
- verify Amp100 playback restarts remain zero.

### Phase 3: Narrow late-mix integration

Goal: add the single realtime integration call.

Work:

- call `auxAudio.mixInto()` after `pipeline.process()`;
- measure output after the mix; and
- publish clipping metrics.

Verification:

- aux disabled must leave the existing output unchanged;
- aux failure or disconnect must not interrupt guitar;
- forced aux underruns and overruns must affect only backing audio;
- compare callback mean, p95, p99, and maximum timing before and after;
- test extended iPad and laptop playback; and
- verify downmix with left-only, right-only, correlated, and opposite-polarity
  stereo test signals.

### Phase 4: Gain control and failure-handling polish

Goal: expose a smooth independent aux level and complete diagnostics.

Implemented work:

- add `AuxGain_dB` to `ParamRegistry`;
- expose it through existing parameter and MIDI-name mechanisms without
  assigning a Teensy control;
- convert the control value to a linear target off the audio thread;
- add gain smoothing and exact mute; and
- add TUI state, fill, underrun, and reset status.

Verification:

- gain changes have no zipper noise;
- mute produces exact silence;
- no gain conversion, allocation, or logging occurs in the callback; and
- disabled aux remains behaviorally equivalent to the current daemon.

## Scope estimate

Implemented scope:

- five new C++ aux files;
- three new gadget deployment files;
- one new unit-test file;
- documentation changes; and
- isolated additions under `hosts/standalone/aux_audio/`.

Existing-code changes are limited to:

- `main.cpp`: lifecycle, configuration, and the narrow final mix point;
- standalone CMake and service/environment templates;
- TUI diagnostics; and
- the `AuxGain_dB` parameter registration.

No substantial modification of an existing DSP or ALSA module is expected.
No existing DSP or ALSA implementation was refactored. Master Volume is now a
shared post-mix control, requiring only its relocation from the stage list to
the callback immediately after the aux sum.

## Rollback

The feature has two independent rollback paths:

1. Run HexCaster without `--aux-device`. The auxiliary subsystem does not
   start, and the callback follows the existing path.
2. Disable `hexcaster-usb-gadget.service` and restore the previously recorded
   Ethernet gadget mechanism.

The original DSP pipeline, iRig capture, Amp100 playback, and Pi-safe
starvation behavior remain intact throughout the implementation.

